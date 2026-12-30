// SPDX-FileCopyrightText: 2026 Stagelab Coop SCCL
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileContributor: Ion Reguera <ion@stagelab.coop>
//
// The always-on VR soxr and its demand feeding (plan 869ejxng3 +
// 1amfwm7e6cw rev 3, section 4.3b, the feeding bullets of 4.3g): every
// period returns exactly N frames, the FIFO health metric sits at 241, pos
// = origin + sum(r N) + c matches the real output (impulse trains, +-2000
// ppm wobble), pos is exact after a seek and after a RESET, the sums
// restart at every clear (I7), soxr_clear never runs outside the worker
// (L10), and the end drain delivers the tail.

#include <gtest/gtest.h>
#include <algorithm>
#include <cstdio>
#include <ctime>
#if defined(__SSE2__)
#include <pmmintrin.h>
#endif
#include "feed_test_util.h"

using namespace feedtest;

namespace {

// An impulse every `spacing` samples from `first`, mono float WAV.
std::string impulseWav(unsigned rate, long seconds, long first, long spacing)
{
    std::vector<float> x((size_t)rate * seconds, 0.0f);
    for (size_t p = first; p < x.size(); p += spacing) x[p] = 1.0f;
    const std::string path = tmpPath("imp" + std::to_string(rate));
    writeWavF32(path, rate, 1, x);
    return path;
}

struct PosCheck { int peaks = 0; double maxRes = 0; double meanRes = 0; };

// Plays the rig for `periods`, with the ratio wobbling by `ppm`; returns the
// residual of every output impulse against pos's prediction.
PosCheck playAndCheckImpulses(Rig& g, int periods, double ppm, long first, long spacing)
{
    std::vector<float> all;
    std::vector<double> posAt, rAt;
    for (int k = 0; k < periods && g.s.ps() == A::Ps::PLAY; k++) {
        const double r = g.r * (1.0 + ppm * 1e-6 * std::sin(2.0 * M_PI * k / 400.0));
        posAt.push_back(g.s.pos());
        rAt.push_back(r);
        g.period(r);
        all.insert(all.end(), g.out.begin(), g.out.end());
    }
    PosCheck c;
    double sum = 0;
    for (size_t q = 1; q + 1 < all.size(); q++) {
        if (all[q] > 0.5f && all[q] >= all[q - 1] && all[q] > all[q + 1]) {
            const double y0 = all[q - 1], y1 = all[q], y2 = all[q + 1];
            const double qq = q + 0.5 * (y0 - y2) / (y0 - 2 * y1 + y2);
            const size_t k = q / g.N;
            const double pred = posAt[k] + (qq - (double)k * g.N) * rAt[k];
            const double nearest = first + std::round((pred - first) / spacing) * spacing;
            const double res = pred - nearest;
            c.maxRes = std::max(c.maxRes, std::fabs(res));
            sum += res;
            c.peaks++;
        }
    }
    c.meanRes = c.peaks ? sum / c.peaks : 0;
    return c;
}

bool needGate() { return !gateDir().empty(); }

}  // namespace

// Demand feeding: every period exactly N frames over 10 min of periods with
// the ratio wobbling +-2000 ppm, at 48 -> 48 and 44.1 -> 48; FIFO 241 +- 4.
TEST(SoxrFeeding, EveryPeriodIsExactlyNFramesForTenMinutes) {
    if (!needGate()) GTEST_SKIP() << "STEP0_GATE_DIR not set";
    for (const char* n : {"a.wav", "a_44k.wav"}) {
        SCOPED_TRACE(n);
        Rig g;
        ASSERT_TRUE(g.open(fixturePath(n)));
        g.s.setLoop(-1, 0, 0);
        g.s.start(0, A::StartKind::REVEAL);
        double fmin = 1e9, fmax = -1e9;
        const long periods = 10L * 60 * 48000 / 512;
        for (long k = 0; k < periods; k++) {
            g.period(g.r * (1.0 + 2000e-6 * std::sin(2.0 * M_PI * k / 3000.0)));
            if (k > 100) { fmin = std::min(fmin, g.s.fifo()); fmax = std::max(fmax, g.s.fifo()); }
        }
        EXPECT_EQ(g.shortPeriods, 0);
        EXPECT_GE(fmin, 241.0 - 4.0);
        EXPECT_LE(fmax, 241.0 + 4.0);
        EXPECT_EQ(g.s.invariantViolations(), 0);
        EXPECT_EQ(g.count(A::EvType::HANDOVER_LATE), 0);
    }
}

// pos against the real output: impulse trains at 48 and 44.1 kHz, the ratio
// steady and wobbling +-2000 ppm; residual <= 4 input frames (c calibrated
// at prepareFeed: measured -2.0 at 48 -> 48 and +0.2 at 44.1 -> 48).
TEST(SoxrFeeding, PosMatchesTheOutputUnderWobble) {
    for (unsigned rate : {48000u, 44100u}) {
        for (double ppm : {0.0, 2000.0}) {
            SCOPED_TRACE(std::to_string(rate) + " Hz, " + std::to_string((int)ppm) + " ppm");
            const std::string path = impulseWav(rate, 20, 2000, 3001);
            Rig g;
            ASSERT_TRUE(g.open(path));
            g.s.setLoop(1, 0, 0);
            g.s.start(0, A::StartKind::REVEAL);
            const PosCheck c = playAndCheckImpulses(g, 1500, ppm, 2000, 3001);
            unlink(path.c_str());
            EXPECT_GT(c.peaks, 200);
            EXPECT_LE(c.maxRes, 4.0);
            if (rate == 48000) EXPECT_NEAR(g.s.posConstant(), -2.0, 1.0);
            else EXPECT_NEAR(g.s.posConstant(), 0.2, 1.0);
        }
    }
}

// pos exact (+-1 frame) after a worker seek (the clear) and after a cache
// start that went through a RESET; the FIFO metric restarts at each (I7).
TEST(SoxrFeeding, PosIsExactAfterASeekAndAfterAReset) {
    for (unsigned rate : {48000u, 44100u}) {
        for (int which : {0, 1}) {
            SCOPED_TRACE(std::to_string(rate) + (which ? " reset" : " seek"));
            const std::string path = impulseWav(rate, 20, 2000, 3001);
            Rig g;
            ASSERT_TRUE(g.open(path));
            g.s.setLoop(1, 0, 0);
            g.s.start(0, A::StartKind::REVEAL);
            for (int k = 0; k < 60; k++) g.period();
            const int64_t t = which ? (int64_t)(0.31 * rate) : (int64_t)(5.3 * rate);
            g.ctx.target = t;
            g.s.offsetChanged(t);
            ASSERT_TRUE(g.untilPlay());
            const PosCheck c = playAndCheckImpulses(g, 400, 500.0, 2000, 3001);
            unlink(path.c_str());
            EXPECT_GT(c.peaks, 50);
            EXPECT_LE(c.maxRes, 1.0);
            EXPECT_NEAR(g.s.fifo(), 241.0, 4.0);
        }
    }
}

// After two hard seeks the FIFO metric still reads 241 (the sums restart at
// the clear; without the restart it falls by 241 per seek, I7).
TEST(SoxrFeeding, FifoAfterTwoSeeksStillReads241) {
    if (!needGate()) GTEST_SKIP() << "STEP0_GATE_DIR not set";
    Rig g;
    ASSERT_TRUE(g.open(fixturePath("a.wav")));
    g.s.setLoop(-1, 0, 0);
    g.s.start(0, A::StartKind::REVEAL);
    for (int k = 0; k < 100; k++) g.period();
    for (int64_t t : {(int64_t)(4 * 48000), (int64_t)(8 * 48000)}) {
        g.ctx.target = t;
        g.s.offsetChanged(t);
        ASSERT_TRUE(g.untilPlay());
        for (int k = 0; k < 200; k++) g.period();
        EXPECT_NEAR(g.s.fifo(), 241.0, 4.0);
    }
    EXPECT_EQ(g.count(A::EvType::SEEK_PICKUP), 2);
}

// L10: soxr_clear (13-43 allocations) never runs outside the worker, also
// with the real worker thread through seeks, resets and wraps.
TEST(SoxrFeeding, SoxrClearRunsOnlyOnTheWorker) {
    if (!needGate()) GTEST_SKIP() << "STEP0_GATE_DIR not set";
    Rig g;
    ASSERT_TRUE(g.open(fixturePath("a.wav"), true));
    g.runWorker = false;
    g.s.setLoop(-1, 0, 0);
    g.s.start(0, A::StartKind::REVEAL);
    for (int k = 0; k < 3000; k++) {
        if (k % 500 == 250) { g.ctx.target = (k % 1000 == 250) ? 9600 : 5 * 48000; g.s.offsetChanged(g.ctx.target); }
        g.period();
        usleep(100);
    }
    usleep(20000);
    g.s.serviceWorker(g.ctx);
    EXPECT_EQ(g.s.soxrClearsOutsideWorker(), 0);
    EXPECT_EQ(g.s.invariantViolations(), 0);
    EXPECT_GE(g.count(A::EvType::SEEK_PICKUP) + g.count(A::EvType::CACHE_START), 6);
}

// The end drain delivers the tail: a play-once cue resampled 48 -> 44.1 kHz
// produces L x 44.1 / 48 frames (+-2), then zero-fill.
TEST(SoxrFeeding, TheEndDrainDeliversTheTail) {
    if (!needGate()) GTEST_SKIP() << "STEP0_GATE_DIR not set";
    for (unsigned outRate : {44100u, 48000u}) {
        SCOPED_TRACE(outRate);
        Rig g;
        ASSERT_TRUE(g.open(fixturePath("a.wav"), false, outRate));
        g.s.setLoop(1, 0, 0);
        g.s.start(0, A::StartKind::REVEAL);
        long produced = 0;
        for (long k = 0; k < 4000 && !(g.s.ps() == A::Ps::PASTEND && g.s.feed() == A::Feed::ENDED); k++) {
            g.period();
            produced += (long)g.s.lastPeriodProduced();
        }
        // all of the content, plus the drain's short ring-out (DRAIN_TAIL = 32 input samples,
        // T7-1); an exact count was the wrong gate: soxr's VR flush matched it and still cut
        // the last samples (the content test below checks which samples come out)
        const double expected = 576000.0 * outRate / 48000.0;
        const double tail = 32.0 * outRate / 48000.0;
        EXPECT_GE(produced, expected - 0.5) << "produced " << produced;
        EXPECT_LE(produced, expected + tail + 8.0) << "produced " << produced;
    }
}

// T7-1: the end drain must play the content to its last sample. A float32 ramp (value = content
// index) through the feed engine at r = nominal x {1, 1 + 178 ppm, 1 - 255 ppm}, 48 and 44.1 kHz
// files, play-once and passes = 3. The ramp line is fitted over the last pass; the output must
// carry on past the frame where that line reaches index L - 1 (the ring-out of the fixture's own
// step to silence, never a cut before it), end within a short tail, and be silent after E21.
// Counting frames alone (the test above) passes a stream whose content is cut: soxr's VR flush
// stopped about 8 samples short at r ~ 1.
TEST(SoxrFeeding, TheEndDrainPlaysTheLastContentSample) {
    const long L = 30000;
    const double scale = 0.8;
    for (unsigned fileRate : {48000u, 44100u}) {
        std::vector<float> ramp((size_t)L);
        for (long i = 0; i < L; i++) ramp[(size_t)i] = (float)(scale * (i + 0.5) / L);
        const std::string path = tmpPath("t71ramp" + std::to_string(fileRate));
        writeWavF32(path, fileRate, 1, ramp);
        for (int passes : {1, 3}) {
            for (double ppm : {0.0, 178.0, -255.0}) {
                SCOPED_TRACE("file " + std::to_string(fileRate) + " passes " + std::to_string(passes) +
                             " ppm " + std::to_string(ppm));
                Rig g;
                ASSERT_TRUE(g.open(path, false, 48000));
                const double rr = g.r * (1.0 + ppm * 1e-6);
                if (passes == 1) g.s.setLoop(1, 0, 0);
                else g.s.setLoop(passes, L, fileRate);
                g.s.start(0, A::StartKind::REVEAL);
                std::vector<float> outAll;
                long afterEnd = -1;
                for (long k = 0; k < 20000; k++) {
                    g.period(rr);
                    outAll.insert(outAll.end(), g.out.begin(), g.out.begin() + g.N);
                    if (afterEnd < 0 && g.s.ps() == A::Ps::PASTEND && g.s.feed() == A::Feed::ENDED) afterEnd = k;
                    if (afterEnd >= 0 && k >= afterEnd + 3) break;
                }
                ASSERT_GE(afterEnd, 0) << "the drain never completed (E21)";
                const long n = (long)outAll.size();
                // the last pass starts after the last wrap: a drop of more than half the ramp over 8
                // frames after which the ramp resumes (the final step to silence is not a wrap)
                long s0 = 0;
                int wraps = 0;
                for (long k = 8; k + 400 < n; k++) {
                    if (outAll[(size_t)k - 8] - outAll[(size_t)k] > 0.4 && k - s0 > 1000 &&
                        outAll[(size_t)k + 400] > 0.005f) { s0 = k; wraps++; }
                }
                EXPECT_EQ(wraps, passes - 1);
                const long a0 = s0 + (long)(0.2 * L / rr), a1 = s0 + (long)(0.8 * L / rr);
                ASSERT_LT(a1, n);
                double sx = 0, sy = 0, sxx = 0, sxy = 0;
                for (long k = a0; k < a1; k++) {
                    const double y = outAll[(size_t)k] / scale * L - 0.5;
                    sx += k; sy += y; sxx += (double)k * k; sxy += k * y;
                }
                const double m = (double)(a1 - a0);
                const double b = (m * sxy - sx * sy) / (m * sxx - sx * sx), a = (sy - b * sx) / m;
                const double lineEnd = ((double)(L - 1) - a) / b;    // output frame of content L - 1
                long lastNZ = -1;
                for (long k = n - 1; k >= 0; k--) {
                    if (std::fabs(outAll[(size_t)k]) > 1e-6f) { lastNZ = k; break; }
                }
                EXPECT_GE((double)lastNZ, lineEnd + 16.0)
                    << "the output stops " << lineEnd - lastNZ << " frames before the content's last sample";
                EXPECT_LE((double)lastNZ, lineEnd + 64.0) << "tail " << lastNZ - lineEnd << " frames";
            }
        }
        std::remove(path.c_str());
    }
}

// ---- 1amfwm7qc41: files over 88.2 kHz. The create-time ratio 1.01 x (file / output) gives soxr
// one halving stage more each time it passes 2, 4, 8, and each stage holds more input.

namespace {

// The healthy queue with n halving stages in use: 241, 601, 1321
double fifoLevel(int n) { return 241.0 + 360.0 * ((1 << n) - 1); }

std::string toneWav(unsigned rate, double seconds, unsigned ch = 1)
{
    const size_t n = (size_t)(rate * seconds);
    std::vector<float> x(n * ch);
    for (size_t i = 0; i < n; i++)
        for (unsigned c = 0; c < ch; c++) x[i * ch + c] = 0.2f * (float)std::sin(2.0 * M_PI * 440.0 * i / rate);
    const std::string path = tmpPath("tone" + std::to_string(rate) + "x" + std::to_string(ch));
    writeWavF32(path, rate, ch, x);
    return path;
}

}  // namespace

// AC4. At 96 and 192 kHz the ratio is exactly 2 or 4 and the speed correction moves it across:
// the queue steps between two levels, both healthy. A change here means another libsoxr.
TEST(SoxrFeeding, FifoLevelsByFileRate) {
    struct { unsigned rate; int slow, fast; } const cases[] = {{48000, 0, 0}, {96000, 0, 1}, {192000, 1, 2}};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.rate);
        const std::string path = toneWav(c.rate, 12);
        Rig g;
        ASSERT_TRUE(g.open(path));
        g.s.setLoop(-1, 0, 0);
        g.s.start(0, A::StartKind::REVEAL);
        for (int pass = 0; pass < 3; pass++) {
            for (double ppm : {-3000.0, 3000.0}) {
                const double want = fifoLevel(ppm < 0 ? c.slow : c.fast);
                for (int k = 0; k < 150; k++) {
                    g.period(g.r * (1.0 + ppm * 1e-6));
                    if (k >= 50) ASSERT_NEAR(g.s.fifo(), want, 10.0) << "ppm " << ppm << " period " << k << " pass " << pass;
                }
            }
            if (pass < 2) {                             // and after a seek
                g.ctx.target = (int64_t)(4 + 3 * pass) * c.rate;
                g.s.offsetChanged(g.ctx.target);
                ASSERT_TRUE(g.untilPlay());
            }
        }
        EXPECT_EQ(g.shortPeriods, 0);
        unlink(path.c_str());
    }
}

// AC9. The padded start may leave the period's last 1 to 4 frames only: soxr then has to be filled
// with calls that ask for that little.
TEST(SoxrFeeding, AStartWithFewFramesLeftFillsThem) {
    for (unsigned rate : {44100u, 48000u, 96000u, 192000u}) {
        const std::string path = toneWav(rate, 3);
        for (int left = 1; left <= 4; left++) {
            SCOPED_TRACE(std::to_string(rate) + " Hz, " + std::to_string(left) + " frames left");
            Rig g;
            ASSERT_TRUE(g.open(path));
            g.s.setLoop(1, 0, 0);
            const int64_t t = -(int64_t)std::llround((g.N - left) * g.r);
            ASSERT_TRUE(g.s.startPadded(t, A::StartKind::REVEAL, g.r, g.N));
            const size_t want = g.N - (size_t)std::llround(-t / g.r);   // t is whole input frames: at 44.1 kHz one more or less
            g.period();
            EXPECT_EQ(g.s.lastPeriodProduced(), want);
            EXPECT_EQ(g.s.shortFrames(), 0);
            for (int k = 0; k < 20; k++) {
                g.period();
                EXPECT_EQ(g.s.lastPeriodProduced(), (size_t)g.N);
            }
        }
        unlink(path.c_str());
    }
}

// AC9. Many channels: the WAV demuxer (libavformat 59.27, bookworm) gives packets of 4096 bytes, 32
// frames with 32 channels.
TEST(SoxrFeeding, SmallPacketsFillEveryPeriod) {
    const std::string path = toneWav(192000, 2.5, 32);
    Rig g;
    ASSERT_TRUE(g.open(path));
    g.s.setLoop(1, 0, 0);
    g.s.start(0, A::StartKind::REVEAL);
    int most = 0;
    for (int k = 0; k < 220; k++) {                      // 2.3 s: past the head cache, in the decoder
        g.period(g.r * (1.0 + 200e-6 * std::sin(2.0 * M_PI * k / 100.0)));
        most = std::max(most, g.s.lastPeriodCalls());
    }
    EXPECT_EQ(g.s.feed(), A::Feed::DECODER);
    EXPECT_EQ(g.shortPeriods, 0);
    EXPECT_EQ(g.s.shortFrames(), 0);
    EXPECT_LE(most, 8);                                  // the reserve gives whole blocks: the size of a packet
                                                         // does not reach the callback (it was more than 64 calls)
    unlink(path.c_str());
}

// AC12. What a period with many calls costs: figures for the slowest box, no limit asserted.
TEST(SoxrFeeding, CostOfThePeriodsWithManyCalls) {
    const auto cost = [](Rig& g, double ratio, int& calls) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        g.s.process(g.out.data(), g.N, ratio, g.ctx);
        clock_gettime(CLOCK_MONOTONIC, &b);
        calls = g.s.lastPeriodCalls();
        return (b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) / 1e3;
    };
    for (unsigned rate : {48000u, 192000u}) {
        const std::string path = toneWav(rate, 2, 2);
        double worst = 0;
        int most = 0;
        for (int i = 0; i < 40; i++) {
            Rig g;
            ASSERT_TRUE(g.open(path));
            g.s.setLoop(1, 0, 0);
            const int left = 1 + i % 4;
            ASSERT_TRUE(g.s.startPadded(-(int64_t)std::llround((g.N - left) * g.r), A::StartKind::REVEAL, g.r, g.N));
            int calls = 0;
            worst = std::max(worst, cost(g, g.r, calls));
            most = std::max(most, calls);
        }
        std::printf("[ COST     ] %u Hz stereo, start with 1 to 4 frames left: %d calls, %.0f us at most\n", rate, most, worst);
        unlink(path.c_str());
    }
    const std::string path = toneWav(192000, 2.5, 32);
    for (int limit : {64, A::FEED_CALLS_MAX}) {
        Rig g;
        ASSERT_TRUE(g.open(path));
        g.s.limitFeedCalls(limit);
        g.s.setLoop(1, 0, 0);
        g.s.start(0, A::StartKind::REVEAL);
        double worst = 0, sum = 0;
        int most = 0;
        for (int k = 0; k < 220; k++) {
            const double ratio = g.r * (1.0 + 200e-6 * std::sin(2.0 * M_PI * k / 100.0));
            g.s.serviceWorker(g.ctx);
            int calls = 0;
            const double us = cost(g, ratio, calls);
            worst = std::max(worst, us);
            sum += us;
            most = std::max(most, calls);
            g.s.workerRunPending();
            g.ctx.target += (int64_t)std::llround(g.N * ratio);
        }
        std::printf("[ COST     ] 192000 Hz 32 channels, limit %d: %d calls, %.0f us at most, %.0f on average\n", limit, most, worst, sum / 220);
    }
    unlink(path.c_str());
}

// AC9. The position constant, against the values of ade0d2a (measured there with denormals on, libsoxr
// 0.1.3), and the processor's mode as it was before the call. That the arm is faster is not tested here.
TEST(SoxrFeeding, PosConstantIsTheSameAndTheModeComesBack) {
    struct { unsigned rate; double c; } const cases[] = {
        {8000, 0.083329618113566539},
        {22050, 0.22687447225155211},
        {44100, 0.20745456513395766},
        {48000, -2.0330524699536454},
        {88200, -3.8556874322040358},
        {96000, -4.0671451455054921},
        {176400, -7.6902636643881124},
        {192000, -8.1342902910109842},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.rate);
        const std::string path = toneWav(c.rate, 1.5);
#if defined(__SSE2__)
        const unsigned was = _mm_getcsr();
        for (unsigned mode : {was & ~0x8040u, was | 0x8040u}) {   // flush-to-zero and denormals-are-zero off, on
            _mm_setcsr(mode);
            Rig g;
            ASSERT_TRUE(g.open(path));
            EXPECT_EQ(_mm_getcsr() & 0x8040u, mode & 0x8040u);
            EXPECT_NEAR(g.s.posConstant(), c.c, 1e-9);
        }
        _mm_setcsr(was);
#endif
        unlink(path.c_str());
    }
}
