// SPDX-FileCopyrightText: 2026 Stagelab Coop SCCL
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileContributor: Ion Reguera <ion@stagelab.coop>
//
// The reserve alone (1amfwm7qc8k, step 1): full, empty, the seam, the list full,
// a piece left half read, and one writer against one reader (for ThreadSanitizer too).

#include <gtest/gtest.h>
#include <thread>
#include "decodedreserve.h"

using R = DecodedReserve;

namespace {
// two channels: the frame number, and the same with the sign changed
std::vector<float> frames(int64_t first, size_t n)
{
    std::vector<float> v;
    for (size_t i = 0; i < n; i++) { v.push_back((float)(first + (int64_t)i)); v.push_back(-(float)(first + (int64_t)i)); }
    return v;
}
// takes up to n frames of the piece in hand and checks each one; how many it took
size_t takeAndCheck(R& r, size_t n, int64_t* bad)
{
    size_t got = 0;
    while (got < n) {
        const R::Front f = r.front();
        size_t avail = 0;
        if (!f.there) break;
        const float* p = r.peek(f, avail);
        if (avail == 0) break;
        avail = std::min(avail, n - got);
        for (size_t i = 0; i < avail; i++)
            if (p[2 * i] != (float)(f.pos + (int64_t)i) || p[2 * i + 1] != -(float)(f.pos + (int64_t)i)) (*bad)++;
        r.take(avail);
        got += avail;
    }
    return got;
}
}  // namespace

TEST(DecodedReserve, EmptyThenFullThenAcrossTheSeam)
{
    R r;
    r.allocate(100, 2);
    EXPECT_FALSE(r.front().there);
    ASSERT_TRUE(r.open(1000));
    EXPECT_TRUE(r.front().there);
    EXPECT_EQ(r.front().pos, 1000);
    EXPECT_EQ(r.front().upTo, 1000);
    EXPECT_EQ(r.write(frames(1000, 130).data(), 130), 100u);     // only what fits
    EXPECT_EQ(r.freeFrames(), 0u);
    EXPECT_EQ(r.write(frames(1100, 1).data(), 1), 0u);
    int64_t bad = 0;
    EXPECT_EQ(takeAndCheck(r, 70, &bad), 70u);
    EXPECT_EQ(r.write(frames(1100, 60).data(), 60), 60u);        // goes over the seam
    EXPECT_EQ(r.front().pos, 1070);
    EXPECT_EQ(r.front().upTo, 1160);
    EXPECT_EQ(takeAndCheck(r, 1000, &bad), 90u);
    EXPECT_EQ(bad, 0);
    EXPECT_EQ(r.front().end, R::End::OPEN);                      // empty, and more may come
    r.close(R::End::FILE_END);
    EXPECT_EQ(r.front().end, R::End::FILE_END);
}

TEST(DecodedReserve, PiecesFollowOneAnotherAndOneCanBeLeftHalfRead)
{
    R r;
    r.allocate(100, 2);
    r.open(10); r.write(frames(10, 40).data(), 40); r.close(R::End::CUT);
    r.open(10); r.write(frames(10, 30).data(), 30);
    int64_t bad = 0;
    EXPECT_EQ(takeAndCheck(r, 15, &bad), 15u);
    r.dropFront(r.front());                                      // 25 frames nobody heard
    EXPECT_EQ(r.freeFrames(), 70u);
    EXPECT_EQ(r.front().pos, 10);
    EXPECT_EQ(takeAndCheck(r, 1000, &bad), 30u);
    EXPECT_EQ(bad, 0);
    r.close(R::End::READ_ERROR);
    r.dropFront(r.front());
    EXPECT_FALSE(r.front().there);
    ASSERT_TRUE(r.open(10));
    r.close(R::End::NO_NEXT);
    EXPECT_EQ(r.front().end, R::End::NO_NEXT);
}

TEST(DecodedReserve, TheListFillsBeforeTheRingAndGivesItsPlacesBack)
{
    R r;
    r.allocate(1000, 2);
    for (unsigned i = 0; i < R::PIECES; i++) {
        ASSERT_TRUE(r.open(5));
        r.write(frames(5, 3).data(), 3);
        r.close(R::End::CUT);
    }
    EXPECT_FALSE(r.open(5));
    EXPECT_EQ(r.freePieces(), 0u);
    EXPECT_GT(r.freeFrames(), 500u);
    r.dropFront(r.front());
    EXPECT_EQ(r.freePieces(), 1u);
    EXPECT_TRUE(r.open(5));
    r.reset();
    EXPECT_FALSE(r.front().there);
    EXPECT_EQ(r.freeFrames(), 1000u);
    EXPECT_EQ(r.freePieces(), R::PIECES);
}

// One writer and one reader at full speed: pieces of many lengths, some left half read
TEST(DecodedReserve, OneWriterOneReader)
{
    R r;
    r.allocate(777, 2);
    const int PASSES = 4000;
    auto lengthOf = [](int k) { return (size_t)(k * 37 % 1500); };
    std::thread w([&] {
        for (int k = 0; k < PASSES; k++) {
            while (!r.open(100 + k)) std::this_thread::yield();
            const std::vector<float> v = frames(100 + k, lengthOf(k));
            for (size_t at = 0; at < lengthOf(k);) {
                const size_t n = r.write(v.data() + 2 * at, std::min<size_t>(lengthOf(k) - at, 64));
                if (n == 0) std::this_thread::yield();
                at += n;
            }
            r.close(k % 2 ? R::End::CUT : R::End::FILE_END);
        }
    });
    int64_t bad = 0;
    for (int k = 0; k < PASSES; k++) {
        size_t got = 0;
        const size_t want = k % 5 == 0 ? lengthOf(k) / 2 : lengthOf(k);     // every fifth is left half way
        while (true) {
            const R::Front f = r.front();
            if (!f.there) { std::this_thread::yield(); continue; }
            if (got < want) {
                got += takeAndCheck(r, want - got, &bad);
                if (got < want) std::this_thread::yield();
                continue;
            }
            if (f.end != R::End::OPEN) {
                if (f.upTo != 100 + k + (int64_t)lengthOf(k)) bad++;
                if (f.end != (k % 2 ? R::End::CUT : R::End::FILE_END)) bad++;
                r.dropFront(f);
                break;
            }
            r.take((size_t)(f.upTo - f.pos));                               // makes room for the writer
            std::this_thread::yield();
        }
    }
    w.join();
    EXPECT_EQ(bad, 0);
    EXPECT_EQ(r.freeFrames(), 777u);
    EXPECT_EQ(r.freePieces(), R::PIECES);
}
