// SPDX-FileCopyrightText: 2026 Stagelab Coop SCCL
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileContributor: Ion Reguera <ion@stagelab.coop>
//
// The reserve inside the feed engine (1amfwm7qc8k + 1amfwm7fe42, steps 2 and 3):
// every block given to the resampler is compared with a plain decode of the file
// at the place it says it comes from, blocks must follow one another, and the
// first one of a start must be at its target. With the fake worker clock: jumps,
// stops, loops and a disk that stops at random. With the real thread: the worker
// held inside a read at every moment that matters.

#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <random>
#include <thread>
#include "feed_test_util.h"

using namespace feedtest;

namespace {

// Noise that never repeats: a block at the wrong place cannot look right
std::vector<float> noise(size_t n, unsigned seed = 1)
{
    std::mt19937 r(seed);
    std::uniform_real_distribution<float> d(-0.4f, 0.4f);
    std::vector<float> v(n);
    for (float& x : v) x = d(r);
    return v;
}

struct NoiseFile {
    std::string path;
    std::vector<float> ref;
    explicit NoiseFile(double seconds, const char* name = "reserve") : path(tmpPath(name)), ref(noise((size_t)(seconds * 48000)))
    {
        writeWavF32(path, 48000, 1, ref);
    }
    ~NoiseFile() { std::remove(path.c_str()); }
};

// A Rig whose every input block is checked
struct Checked : Rig {
    const std::vector<float>* ref = nullptr;
    int64_t L = 0;
    double tol = 0.0;          // the codec's own difference between two decodes
    double tolSeek = 0.0;      // the same after a seek (Opus does not converge exactly)
    int64_t shift = 0;         // a 1 ms time base: how far a seek may land from its sample
    int64_t P = 0;             // the period now (0: the file)
    int64_t next = -1, first = -1;
    bool afterSeek = false;
    int64_t curShift = 0;
    long blocks = 0, wrong = 0, gaps = 0, badStarts = 0;
    std::string firstBad;
    struct B { int64_t at; size_t n; };
    std::vector<B> blocksNow;
    std::vector<std::vector<float>> soundNow;

    static void cb(void* u, const float* p, size_t n, int64_t, int64_t cursor)
    {
        Checked* c = (Checked*)u;
        c->blocksNow.push_back({cursor, n});
        c->soundNow.emplace_back(p, p + n * c->ch);
    }
    bool openChecked(const std::string& path, const std::vector<float>& r, bool threaded = false)
    {
        if (!open(path, threaded)) return false;
        ref = &r;
        L = (int64_t)(r.size() / ch);
        s.setInputTap(&Checked::cb, this);
        return true;
    }
    double diff(const std::vector<float>& v, int64_t at, int64_t d) const
    {
        double m = 0;
        for (size_t i = 0; i < v.size() / ch; i++) {
            const int64_t k = at + (int64_t)i + d;
            for (unsigned c = 0; c < ch; c++) {
                const double want = (k >= 0 && k < L) ? (*ref)[(size_t)k * ch + c] : 0.0;
                m = std::max(m, std::fabs(v[i * ch + c] - want));
            }
        }
        return m;
    }
    void bad(const char* what, int64_t a, int64_t b)
    {
        if (firstBad.empty())
            firstBad = std::string(what) + " " + std::to_string(a) + " / " + std::to_string(b) + " in period " + std::to_string(periods);
    }
    void step(double ratio = 0.0)
    {
        const size_t e0 = events.size();
        const int64_t target = ctx.target;
        blocksNow.clear();
        soundNow.clear();
        period(ratio);
        for (size_t i = e0; i < events.size(); i++) {
            if (events[i].type != A::EvType::CACHE_START && events[i].type != A::EvType::SEEK_PICKUP) continue;
            next = -1;
            first = events[i].b;
            afterSeek = events[i].type == A::EvType::SEEK_PICKUP;
            curShift = 0;
            if (events[i].b != events[i].a || events[i].a != target) { badStarts++; bad("start", events[i].b, target); }
        }
        // a 1 ms time base measures the file up to 1 ms off when its end is first reached after a jump
        const int64_t lDec = s.decodedLength();
        if (lDec >= 0 && std::llabs(lDec - L) > shift) { badStarts++; bad("length", lDec, L); }
        const int64_t per = P > 0 ? P : lDec >= 0 ? lDec : L;
        for (size_t i = 0; i < blocksNow.size(); i++) {
            const B& b = blocksNow[i];
            blocks++;
            if (next < 0) {
                const int64_t want = s.looping() ? first % per : first;
                if (b.at != want) { badStarts++; bad("first block", b.at, want); }
            } else if (b.at != next && !(b.at == 0 && std::llabs(next - per) <= (afterSeek ? shift : 0))) {
                gaps++;
                bad("block after", b.at, next);
            }
            if (b.at == 0 && next > 0) { afterSeek = false; curShift = 0; }   // a wrap starts at the first packet again
            next = b.at + (int64_t)b.n;
            const double t = afterSeek ? std::max(tol, tolSeek) : tol;
            double d = diff(soundNow[i], b.at, curShift);
            if (d > t && afterSeek && shift > 0) {
                for (int64_t k = -shift; k <= shift && d > t; k++) {
                    const double e = diff(soundNow[i], b.at, k);
                    if (e < d) { d = e; if (d <= t) curShift = k; }
                }
            }
            if (d > t) { wrong++; bad("wrong sound at", b.at, (int64_t)(d * 1e6)); }
        }
    }
    void expectClean(const std::string& where = "")
    {
        EXPECT_GT(blocks, 0) << where;
        EXPECT_EQ(wrong, 0) << where << " " << firstBad;
        EXPECT_EQ(gaps, 0) << where << " " << firstBad;
        EXPECT_EQ(badStarts, 0) << where << " " << firstBad;
        EXPECT_EQ(s.invariantViolations(), 0) << where << " code " << (last(A::EvType::INVARIANT) ? last(A::EvType::INVARIANT)->a : -1);
        EXPECT_EQ(s.soxrClearsOutsideWorker(), 0) << where;
    }
};

// The worker stops inside its next read, and stays there until it is let go
struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool shut = false, inside = false;
    int skip = 0;                      // reads to let through first
    void operator()()
    {
        std::unique_lock<std::mutex> l(m);
        if (!shut) return;
        if (skip > 0) { skip--; return; }
        inside = true;
        cv.notify_all();
        cv.wait(l, [&] { return !shut; });
        inside = false;
    }
    void close(int after = 0) { std::lock_guard<std::mutex> l(m); skip = after; shut = true; }
    void open() { { std::lock_guard<std::mutex> l(m); shut = false; } cv.notify_all(); }
    bool waitInside(int ms = 2000)
    {
        std::unique_lock<std::mutex> l(m);
        return cv.wait_for(l, std::chrono::milliseconds(ms), [&] { return inside; });
    }
};

struct Threaded : Checked {
    Gate gate;
    double worstMs = 0;
    bool start(const NoiseFile& f, int passes = -1)
    {
        s.setReadHook([this] { gate(); });
        if (!openChecked(f.path, f.ref, true)) return false;
        runWorker = false;
        s.setLoop(passes, 0, 0);
        return true;
    }
    ~Threaded() { gate.open(); }
    void run(int n, int us = 200)
    {
        for (int i = 0; i < n; i++) {
            const auto t0 = std::chrono::steady_clock::now();
            step();
            worstMs = std::max(worstMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            usleep(us);
        }
    }
    bool full(int ms = 2000)
    {
        const size_t room = 48000 / 4 + 1024;                    // the worker is woken when 0.25 s is free
        for (int i = 0; i < ms && s.reserveFrames() + room < s.reserveCapacity(); i++) usleep(1000);
        return s.reserveFrames() + room >= s.reserveCapacity();
    }
    bool plays(int max = 2000)
    {
        for (int i = 0; i < max && s.ps() != A::Ps::PLAY; i++) run(1);
        return s.ps() == A::Ps::PLAY;
    }
};

const int S1 = 94;             // periods in a second
}  // namespace

// The disk stops with the reserve full: 3 s are heard from the end of the head on, and the
// rest of the head before. Then only silence, and the sound comes back by itself, in its place.
TEST(Reserve, ThreeSecondsAreHeardWithoutTheDisk)
{
    NoiseFile f(20);
    Checked g;
    ASSERT_TRUE(g.openChecked(f.path, f.ref));
    g.s.setLoop(1, 0, 0);
    g.s.start(0, A::StartKind::REVEAL);
    for (int i = 0; i < 5 * S1; i++) g.step();
    for (int hold : {S1 / 2, 2 * S1, (int)(2.95 * S1)}) {        // 0.5, 2 and 2.95 s
        g.s.setFillBudget(0);
        for (int i = 0; i < hold; i++) g.step();
        g.s.setFillBudget(-1);
        g.step();
        EXPECT_EQ(g.count(A::EvType::HANDOVER_LATE), 0) << hold;
        EXPECT_EQ(g.shortPeriods, 0);
    }
    g.s.setFillBudget(0);
    for (int i = 0; i < 5 * S1; i++) g.step();                   // 5 s
    EXPECT_EQ(g.count(A::EvType::HANDOVER_LATE), 1);
    EXPECT_NE(g.s.ps(), A::Ps::PLAY);
    g.s.setFillBudget(-1);
    for (int i = 0; i < 3; i++) g.step();
    EXPECT_EQ(g.s.ps(), A::Ps::PLAY);
    ASSERT_EQ(g.count(A::EvType::HANDOVER_LATE), 2);
    EXPECT_EQ(g.last(A::EvType::HANDOVER_LATE)->b, 1);           // "sound back after": about 2 s less the ring's 0.25
    EXPECT_NEAR(g.last(A::EvType::HANDOVER_LATE)->a, 1800, 200);
    g.expectClean();
}

// The same through the wraps: a pause that begins anywhere in the pass, loops of
// three lengths, the period shorter than, equal to and longer than the file
TEST(Reserve, APauseIsNotHeardAtAnyPointOfALoop)
{
    for (double secs : {1.01, 1.5, 3.0, 10.0}) {
        NoiseFile f(secs);
        for (int64_t P : {(int64_t)0, (int64_t)f.ref.size() - 333, (int64_t)f.ref.size() + 4800}) {
            if (P > 0 && P <= 48000) continue;                   // it would live in the head
            SCOPED_TRACE(std::to_string(secs) + " s, period " + std::to_string(P));
            Checked g;
            ASSERT_TRUE(g.openChecked(f.path, f.ref));
            g.P = P;
            g.s.setLoop(-1, P, P ? 48000 : 0);
            g.s.start(0, A::StartKind::REVEAL);
            for (int k = 0; k < 40; k++) {
                g.s.setFillBudget(-1);
                for (int i = 0; i < 30 + 7 * k; i++) g.step();
                g.s.setFillBudget(0);
                for (int i = 0; i < 2 * S1 + S1 / 2; i++) g.step();   // 2.5 s
            }
            EXPECT_EQ(g.count(A::EvType::HANDOVER_LATE), 0);
            EXPECT_EQ(g.shortPeriods, 0);
            g.expectClean();
        }
    }
}

// AC1 b: jumps, stops and starts, the timecode lost, starts again after the end,
// and a disk that stops or crawls at random; every block is the right one.
TEST(Reserve, EveryBlockIsTheRightPartOfTheFile)
{
    if (gateDir().empty()) GTEST_SKIP() << "STEP0_GATE_DIR not set";
    std::mt19937 rng(20261228);
    std::uniform_real_distribution<double> u(0, 1);
    long allLates = 0, allLosses = 0;
    for (const Fixture& f : manifest()) {
        unsigned ch = 0;
        const std::vector<float> ref = linearDecode(fixturePath(f.name), &ch);
        const int64_t L = (int64_t)(ref.size() / ch);
        long lates = 0, starts = 0, inState[4] = {}, slowPeriods = 0, losses = 0;
        for (int trial = 0; trial < 6; trial++) {
            SCOPED_TRACE(f.name + " trial " + std::to_string(trial));
            Checked g;
            ASSERT_TRUE(g.openChecked(fixturePath(f.name), ref));
            g.tol = tolFor(f);
            g.tolSeek = f.codec.find("opus") != std::string::npos ? 0.01 : f.cls == "aac" ? 0.1 : 1e-4;
            g.shift = f.name.find(".mkv") != std::string::npos || f.name.find(".weba") != std::string::npos ? 49 : 0;
            const int passes = trial % 3 == 0 ? 1 : -1;
            g.P = trial % 3 == 2 ? L - 5000 : 0;
            g.s.setLoop(passes, g.P, g.P ? f.rate : 0);
            // the period is asked for by its number from the first EOF on: play one pass's end first
            bool following = true;
            int slow = 0, lost = 0;
            const int64_t span = passes == 1 ? L : 4 * L;
            for (int k = 0; k < 6000; k++) {
                const double x = u(rng);
                // the timecode is lost, most often while a SEEK is on its way: nothing starts until it is back
                if (lost > 0) {
                    if (--lost == 0) g.ctx.mtcLive = true;
                } else if (u(rng) < (g.s.ps() == A::Ps::SEEKING ? 0.02 : 0.0005)) {
                    lost = 1 + (int)(u(rng) * S1);
                    g.ctx.mtcLive = false;
                    losses += g.s.ps() == A::Ps::SEEKING;
                    if (g.s.ps() == A::Ps::PLAY) g.s.stopOutput();   // as PlayerCore: silence
                }
                if (x < 0.002) {
                    g.ctx.target = (int64_t)(u(rng) * span);
                    if (g.s.ps() == A::Ps::PASTEND) g.s.reenable(g.ctx.target); else g.s.offsetChanged(g.ctx.target);
                } else if (x < 0.003) {
                    g.ctx.target += (int64_t)(u(rng) * 60000);    // inside the head, or just after it
                    if (g.s.ps() == A::Ps::PASTEND) g.s.reenable(g.ctx.target); else g.s.offsetChanged(g.ctx.target);
                } else if (x < (following ? 0.004 : 0.03)) {
                    following = !following;
                    if (!following) g.s.stopOutput();
                } else if (x > 0.999 && g.s.ps() == A::Ps::PASTEND) {
                    g.ctx.target = (int64_t)(u(rng) * L * 0.8);
                    g.s.reenable(g.ctx.target);
                }
                if (slow > 0) {
                    if (--slow == 0) g.s.setFillBudget(-1);
                } else if (u(rng) < 0.006) {
                    slow = (int)(u(rng) * 9 * S1);
                    g.s.setFillBudget(u(rng) < 0.6 ? 0 : 1);      // stopped, or one block a period
                    g.runWorker = u(rng) < 0.5;                   // jobs wait too, or not
                }
                if (slow == 0) g.runWorker = true;
                if (g.ctx.target >= span) g.ctx.target = (int64_t)(u(rng) * L / 2), g.s.ps() == A::Ps::PASTEND
                    ? (void)g.s.reenable(g.ctx.target) : g.s.offsetChanged(g.ctx.target);
                // before the first EOF the start arithmetic uses the header's length: only
                // files whose header is right, or with the period known, may be asked past it
                if (passes == -1 && g.P == 0 && g.s.decodedLength() < 0 && g.s.periodForStart() != L && g.ctx.target >= L - 48000) {
                    g.ctx.target = 0;
                    g.s.ps() == A::Ps::PASTEND ? (void)g.s.reenable(0) : g.s.offsetChanged(0);
                }
                if (g.s.ps() == A::Ps::HOLD && following && g.ctx.mtcLive && !g.s.seekFailedLatched()) g.s.start(g.ctx.target, A::StartKind::OFFSET);
                g.step();
                inState[(int)g.s.ps()]++;
                if (slow > 0) slowPeriods++;
            }
            g.expectClean(f.name);
            lates += g.count(A::EvType::HANDOVER_LATE);
            starts += g.count(A::EvType::CACHE_START) + g.count(A::EvType::SEEK_PICKUP);
            // the disk and the timecode are back: it sounds
            g.ctx.mtcLive = true;
            g.s.setFillBudget(-1);
            g.runWorker = true;
            g.s.stopOutput();
            g.ctx.target = L / 2;
            if (g.s.ps() == A::Ps::PASTEND) g.s.reenable(g.ctx.target);
            for (int k = 0; k < 20; k++) {
                if (g.s.ps() == A::Ps::HOLD) g.s.start(g.ctx.target, A::StartKind::OFFSET);
                g.step();
            }
            EXPECT_EQ(g.s.ps(), A::Ps::PLAY);
            g.expectClean(f.name);
        }
        printf("  %s: %ld late hand-overs and returns, %ld starts; periods hold/play/seeking/pastend %ld/%ld/%ld/%ld, disk slow %ld\n", f.name.c_str(), lates, starts, inState[0], inState[1], inState[2], inState[3], slowPeriods);
        EXPECT_GT(lates, 0) << f.name;                           // the stalls did reach the end of the reserve
        allLates += lates;
        EXPECT_GT(starts, 50) << f.name;
        allLosses += losses;
    }
    EXPECT_GT(allLates, 100);
    EXPECT_GT(allLosses, 100);
}

// A start again in the milliseconds in which the end still rings out (the engine's
// repeated /mtcfollow 1): it plays, and the feed's own checks have nothing to say.
TEST(Reserve, StartsAgainWhileTheEndRingsOut)
{
    int ringing = 0;
    for (int d = 0; d < 512; d += 16) {                          // the ring-out must cross the end of a period
        NoiseFile f((96000 + d) / 48000.0);
        Checked g;
        ASSERT_TRUE(g.openChecked(f.path, f.ref));
        g.s.setLoop(1, 0, 0);
        g.s.start(0, A::StartKind::REVEAL);
        for (int i = 0; i < 4 * S1 && g.s.ps() != A::Ps::PASTEND; i++) g.step();
        if (g.s.feed() != A::Feed::DRAIN) continue;
        ringing++;
        g.ctx.target = 1000;
        ASSERT_TRUE(g.s.reenable(g.ctx.target));
        g.s.start(g.ctx.target, A::StartKind::REENABLE);
        for (int i = 0; i < 10; i++) g.step();
        EXPECT_EQ(g.s.ps(), A::Ps::PLAY);
        g.expectClean(std::to_string(d));
    }
    EXPECT_GT(ringing, 0);
}

// While a job is on its way the reserve is the worker's: a start inside the head waits
// for it, also after a stop, and also when the result of an older job comes in first.
TEST(Reserve, AStartWaitsForTheJobOnItsWay)
{
    NoiseFile f(12);
    {
        SCOPED_TRACE("a SEEK left behind by a stop");
        Checked g;
        ASSERT_TRUE(g.openChecked(f.path, f.ref));
        g.s.setLoop(1, 0, 0);
        for (int i = 0; i < 3; i++) g.step();
        g.runWorker = false;
        g.s.start(g.ctx.target = 5 * 48000, A::StartKind::OFFSET);
        g.s.stopOutput();
        g.s.start(g.ctx.target = 0, A::StartKind::OFFSET);
        for (int i = 0; i < 5; i++) g.step();
        EXPECT_NE(g.s.ps(), A::Ps::PLAY);
        g.runWorker = true;
        for (int i = 0; i < 6 * S1; i++) g.step();
        EXPECT_EQ(g.s.ps(), A::Ps::PLAY);
        g.expectClean();
    }
    {
        SCOPED_TRACE("two RESETs, the first one's result still to be read");
        Checked g;
        ASSERT_TRUE(g.openChecked(f.path, f.ref));
        g.s.setLoop(1, 0, 0);
        g.s.start(0, A::StartKind::REVEAL);
        for (int i = 0; i < 3 * S1; i++) g.step();
        g.runWorker = false;
        g.s.offsetChanged(g.ctx.target = -48000);                // before the start: HOLD, and a RESET
        g.s.workerRunPending();
        g.s.start(g.ctx.target, A::StartKind::OFFSET);           // again: a second RESET
        g.step();                                                // the first one's result is read here
        g.s.start(g.ctx.target = 0, A::StartKind::OFFSET);
        for (int i = 0; i < 5; i++) g.step();
        EXPECT_NE(g.s.ps(), A::Ps::PLAY);
        g.runWorker = true;
        for (int i = 0; i < 6 * S1; i++) g.step();
        EXPECT_EQ(g.s.ps(), A::Ps::PLAY);
        g.expectClean();
    }
}

// A new period while it plays: shorter than what is written, longer than the
// file, longer than a cut already made
TEST(Reserve, ANewPeriodWhileItPlays)
{
    NoiseFile f(4);
    const int64_t L = (int64_t)f.ref.size();
    struct { int64_t before, after; int lates; } const cases[] = {
        {0, 2 * 48000, 0}, {0, L + 9600, 0}, {2 * 48000, 3 * 48000, 1}, {2 * 48000, 0, 1}, {3 * 48000, 60000, 0}};
    for (const auto& c : cases) {
        SCOPED_TRACE(std::to_string(c.before) + " -> " + std::to_string(c.after));
        Checked g;
        ASSERT_TRUE(g.openChecked(f.path, f.ref));
        g.P = c.before;
        g.s.setLoop(-1, c.before, c.before ? 48000 : 0);
        g.s.start(0, A::StartKind::REVEAL);
        for (int i = 0; i < 20; i++) g.step();
        g.P = c.after;
        g.s.setLoop(-1, c.after, c.after ? 48000 : 0);
        for (int i = 0; i < 20 * S1; i++) g.step();
        g.expectClean();
        // at most one hand-over, and its return
        EXPECT_EQ(g.count(A::EvType::HANDOVER_LATE), 2 * c.lates);
        EXPECT_EQ(g.s.ps(), A::Ps::PLAY);
    }
}

// A file read slower than it is heard: silence, not stuttering; and with the disk
// back, sound. From a start and from a SEEK.
TEST(Reserve, ASlowFileStaysSilentInsteadOfStuttering)
{
    NoiseFile f(30);
    for (int64_t from : {(int64_t)0, (int64_t)5 * 48000}) {
        Checked g;
        ASSERT_TRUE(g.openChecked(f.path, f.ref));
        g.s.setLoop(1, 0, 0);
        g.ctx.target = from;
        g.s.start(from, A::StartKind::OFFSET);
        for (int i = 0; i < 12 * S1; i++) {
            g.s.setFillBudget(i % 4 == 0 ? 1 : 0);               // far less than what is heard
            g.step();
        }
        EXPECT_LE(g.count(A::EvType::HANDOVER_LATE), 2) << from;
        EXPECT_LE(g.count(A::EvType::SEEK_PICKUP), 2) << from;
        g.s.setFillBudget(-1);
        for (int i = 0; i < 5; i++) g.step();
        EXPECT_EQ(g.s.ps(), A::Ps::PLAY) << from;
        g.expectClean();
    }
}

// A read error, and a file cut short while it plays: what was read is heard, in its
// place, and the cue ends there. Nothing else sounds, and it does not hang.
TEST(Reserve, TheFileFailsWhileItPlays)
{
    for (int what = 0; what < 2; what++) {
        for (int passes : {1, -1}) {
            SCOPED_TRACE(std::string(what ? "cut short" : "read error") + ", passes " + std::to_string(passes));
            NoiseFile f(20);
            Checked g;
            ASSERT_TRUE(g.openChecked(f.path, f.ref));
            g.shift = 1 << 30;                                   // its length is not the one it began with
            g.s.setLoop(passes, 0, 0);
            g.s.start(0, A::StartKind::REVEAL);
            for (int i = 0; i < 2 * S1; i++) g.step();
            const long heard = g.blocks;
            if (what) ASSERT_EQ(truncate(f.path.c_str(), 44 + 4 * 8 * 48000), 0);   // 8 s are left
            else g.s.failNextRead();
            for (int i = 0; i < 9 * S1 && g.s.ps() != A::Ps::PASTEND; i++) g.step();
            EXPECT_GT(g.blocks, heard + 2 * S1);                 // the 3 s in hand were heard
            EXPECT_EQ(g.wrong, 0) << g.firstBad;
            EXPECT_EQ(g.badStarts, 0) << g.firstBad;
            EXPECT_EQ(g.s.invariantViolations(), 0);
            if (what == 0 || passes == 1) EXPECT_EQ(g.s.ps(), A::Ps::PASTEND);
        }
    }
}

// Short files: the passes in hand are enough, the list of pieces is not filled for its own sake
TEST(Reserve, AShortFileIsNotReadDozensOfTimes)
{
    struct { double secs; unsigned most; } const cases[] = {{1.01, 5}, {1.5, 4}, {3.0, 3}, {10.0, 1}};
    for (const auto& c : cases) {
        NoiseFile f(c.secs);
        Checked g;
        ASSERT_TRUE(g.openChecked(f.path, f.ref));
        for (int i = 0; i < 20; i++) g.step();
        EXPECT_LE(g.s.reservePieces(), c.most) << c.secs;
        EXPECT_GE(g.s.reserveFrames() + (size_t)(g.s.reservePieces() - 1) * 48000, (size_t)3 * 48000) << c.secs;
    }
}

// ---- the real thread, held inside a read ----

// At the head's end, in the middle, and at its own wrap: nothing is heard, and the
// callback never waits. Then the reserve ends, and the sound comes back with the disk.
TEST(ReserveThread, HeldAtAnyMomentOfAPass)
{
    NoiseFile f(6);
    for (int at : {0, 100, 150, 200, 250, 300, 420, 540, 700}) {   // periods; the worker wraps 3.25 s before the end
        SCOPED_TRACE(at);
        Threaded g;
        ASSERT_TRUE(g.start(f));
        ASSERT_TRUE(g.full());
        g.s.start(0, A::StartKind::REVEAL);
        g.run(at);
        EXPECT_TRUE(g.full());
        g.gate.close();
        g.worstMs = 0;
        g.run((int)(2.9 * S1));
        EXPECT_EQ(g.count(A::EvType::HANDOVER_LATE), 0);
        EXPECT_EQ(g.shortPeriods, 0);
        EXPECT_TRUE(g.gate.waitInside());
        g.run(4 * S1);                                           // now it runs out
        EXPECT_EQ(g.count(A::EvType::HANDOVER_LATE), 1);
        EXPECT_EQ(g.last(A::EvType::HANDOVER_LATE)->kind, 1);    // "waiting for the disk"
        EXPECT_LT(g.worstMs, 100.0);                             // held for more than 100 ms all along
        g.gate.open();
        EXPECT_TRUE(g.plays());
        g.run(8 * S1);
        g.expectClean();
    }
}

// A loop just longer than the head: the list of pieces fills long before the ring
// does. The worker must be woken for its places too, over many passes.
TEST(ReserveThread, ManyShortPieces)
{
    NoiseFile f(1.01);
    Threaded g;
    ASSERT_TRUE(g.start(f));
    g.s.start(0, A::StartKind::REVEAL);
    g.run(200 * S1);                                             // three times the list
    EXPECT_EQ(g.count(A::EvType::HANDOVER_LATE), 0);
    EXPECT_EQ(g.shortPeriods, 0);
    g.expectClean();
}

// The third review's finding: the worker is held just after a SEEK has opened its
// piece, for longer than the whole reserve. The sound must come back.
TEST(ReserveThread, HeldAfterASeekOpenedItsPiece)
{
    NoiseFile f(30);
    for (int skip : {0, 1, 2, 3, 5, 20}) {                       // from inside the SEEK itself to well into its filling
        SCOPED_TRACE(skip);
        Threaded g;
        ASSERT_TRUE(g.start(f, 1));
        ASSERT_TRUE(g.full());
        g.s.start(0, A::StartKind::REVEAL);
        g.run(20);
        g.gate.close(skip);
        g.ctx.target = 8 * 48000;
        g.s.offsetChanged(g.ctx.target);
        EXPECT_TRUE(g.gate.waitInside());
        g.run(4 * S1);                                           // more than 3.25 s
        g.gate.open();
        EXPECT_TRUE(g.plays());
        g.run(3 * S1);
        EXPECT_EQ(g.s.ps(), A::Ps::PLAY);
        g.expectClean();
    }
}

// Held during a RESET, and in it a stop, a new start, a /loop, and the end of the file
TEST(ReserveThread, HeldDuringAResetAStopALoopAndAClose)
{
    NoiseFile f(8);
    for (int what = 0; what < 5; what++) {
        SCOPED_TRACE(what);
        Threaded g;
        ASSERT_TRUE(g.start(f));
        ASSERT_TRUE(g.full());
        g.s.start(0, A::StartKind::REVEAL);
        g.run(150);
        g.gate.close();
        g.ctx.target = 4800;
        g.s.offsetChanged(g.ctx.target);                         // inside the head: a RESET
        ASSERT_TRUE(g.gate.waitInside());
        g.run(20);
        EXPECT_NE(g.s.ps(), A::Ps::PLAY);
        if (what == 1) { g.s.stopOutput(); g.run(20); g.ctx.target = 5 * 48000; g.s.start(g.ctx.target, A::StartKind::OFFSET); }
        if (what == 2) { g.s.offsetChanged(g.ctx.target = 6 * 48000); g.run(5); g.s.offsetChanged(g.ctx.target = 9600); }
        if (what == 3) { g.P = 3 * 48000; g.s.setLoop(-1, g.P, 48000); }
        if (what == 4) {                                         // closed while it is held: it ends when the read does
            std::thread t([&] { usleep(50000); g.gate.open(); });
            g.s.close();
            t.join();
            EXPECT_GT(g.blocks, 0);
            EXPECT_EQ(g.wrong, 0) << g.firstBad;
            continue;
        }
        g.run(20);
        g.gate.open();
        EXPECT_TRUE(g.plays());
        g.run(12 * S1);
        g.expectClean();
    }
}

// Starts, stops, jumps, loops and holds at random against the real thread
TEST(ReserveThread, RandomEventsAndHolds)
{
    NoiseFile f(7);
    const int64_t L = (int64_t)f.ref.size();
    std::mt19937 rng(8);
    std::uniform_real_distribution<double> u(0, 1);
    long lates = 0, failed = 0, latched = 0;
    for (int trial = 0; trial < 6; trial++) {
        SCOPED_TRACE(trial);
        Threaded g;
        ASSERT_TRUE(g.start(f));
        bool following = true, held = false;
        for (int k = 0; k < 6000; k++) {
            const double x = u(rng);
            if (x < 0.004) { g.ctx.target = (int64_t)(u(rng) * 3 * L); g.s.offsetChanged(g.ctx.target); }
            else if (x < 0.007) { following = !following; if (!following) g.s.stopOutput(); }
            else if (x < 0.010) { g.P = u(rng) < 0.5 ? 0 : (int64_t)(L * (0.4 + 0.8 * u(rng))); g.s.setLoop(-1, g.P, g.P ? 48000 : 0);
                                  g.s.offsetChanged(g.ctx.target); }
            else if (x < 0.018) { held = !held; if (held) g.gate.close((int)(u(rng) * 20)); else g.gate.open(); }
            // half of the trials: jobs that fail (a SEEK tries again after 1 s, then waits for a new order)
            if (trial % 2 && u(rng) < 0.004) g.s.failNextJob(u(rng) < 0.5 ? A::JobKind::SEEK : A::JobKind::RESET);
            if (g.s.seekFailedLatched() && u(rng) < 0.05) { g.s.clearSeekFailed(); latched++; }
            if (g.s.ps() == A::Ps::HOLD && following && !g.s.seekFailedLatched()) g.s.start(g.ctx.target, A::StartKind::OFFSET);
            g.run(1, 100);
        }
        lates += g.count(A::EvType::HANDOVER_LATE);
        failed += g.count(A::EvType::SEEK_FAILED) + g.count(A::EvType::RESET_FAILED);
        g.gate.open();
        g.s.failNextJob(A::JobKind::NONE);
        g.s.clearSeekFailed();
        g.s.stopOutput();
        g.s.start(g.ctx.target, A::StartKind::OFFSET);
        EXPECT_TRUE(g.plays());
        g.run(2 * S1);
        EXPECT_LT(g.worstMs, 100.0);
        g.expectClean();
    }
    EXPECT_GT(lates, 0);
    EXPECT_GT(failed, 5);
    EXPECT_GT(latched, 0);
}
