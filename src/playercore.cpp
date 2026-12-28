// SPDX-FileCopyrightText: 2026 Stagelab Coop SCCL
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileContributor: Ion Reguera <ion@stagelab.coop>
//
// See playercore.h. Cell names (E2, E10, ...) are those of plan 869ejxng3 +
// 1amfwm7e6cw rev 3, section 4.3h v2.1, h.3.

#include "playercore.h"
#include <cmath>
#include <cstdio>
#include "mtcreceiver.h"

using lockloop::Mtc;
using A = AudioFstream;

namespace {
const int64_t INF_SAMPLES = INT64_MAX / 4;
// FIFO health (section 4.3a, 1amfwm7qc41). libsoxr 0.1.3 needs 241 input frames ahead, and its halving
// stages, one more each time the created ratio passes 2, 4, 8, need 241 + 360 (2^n - 1): 241, 601, 1321
// (vr32.c: 240 frames for the first stage, 2 x + 120 for each next one). At 96 and 192 kHz the ratio is
// exactly 2 or 4 and u moves it across, so the queue steps between two healthy levels: a band from the
// lowest to the highest, not one value. SoxrFeeding.FifoLevelsByFileRate watches these numbers.
const double FIFO_FIRST = 241.0, FIFO_STAGE = 360.0, FIFO_MARGIN = 256.0;
const double FIFO_STILL_OUT_S = 1.0;                    // the second line, this much sound after the restart
const int SETTLE_PERIODS = 3;
const double RESYNC_MS = 80.0;                          // D3
const int RESYNC_PERIODS = 3;
const int64_t UNRESOLVED_WARN_NS = 2000000000LL;          // day alignment, logging 3
// selfgate snap (869feynrj step 5): a first start at most this far past sample 0
// starts at sample 0 (head kept, late by the target). Above the MTC-reception
// jitter seen on node01 (2 samples idle, 57 under load, 44.1 kHz), far below a
// late follow (R16: 7.4 ms) or an unarmed cue (R2: ~300 ms), which keep today's
// start from the target.
const int64_t SNAP_MAX_MS = 2;

// The cue start as ms modulo 24 h (the START line, 869feynrj §4.1e)
int64_t startMsModDay(int64_t offsetNs)
{
    int64_t ms = (-offsetNs) / 1000000;
    ms %= dayalign::DAY_MS;
    if (ms < 0) ms += dayalign::DAY_MS;
    return ms;
}

bool mtcToLocalDay(void*, long engineMs, long& localMs, long& k)
{
    long int l = 0, kk = 0;
    if (!MtcReceiver::toLocalDay(engineMs, l, kk)) return false;
    localMs = l;
    k = kk;
    return true;
}
}  // namespace

const char* PlayerCore::modeName(A::LoopMode m)
{
    switch (m) {
    case A::LoopMode::PENDING: return "pending";
    case A::LoopMode::ONCE: return "once";
    case A::LoopMode::WRAP: return "wrap";
    case A::LoopMode::OFF: return "off";
    }
    return "?";
}

PlayerCore::PlayerCore(AudioFstream& engine, unsigned outRate, unsigned periodFrames)
    : engine_(engine), outRate_(outRate), period_(periodFrames)
{
    rNom_ = engine_.getSampleRate() > 0 && outRate_ > 0 ? (double)engine_.getSampleRate() / outRate_ : 1.0;
    T_ = outRate_ > 0 ? (double)period_ / outRate_ : 0.0;
    const int stages = std::max(0, (int)std::floor(std::log2(rNom_ * A::SOXR_RATIO_HEADROOM)));
    fifoLo_ = FIFO_FIRST - FIFO_MARGIN;
    fifoHi_ = FIFO_FIRST + FIFO_STAGE * (std::pow(2.0, stages) - 1.0) + FIFO_MARGIN;
    modeWord_.store((uint64_t)A::LoopMode::PENDING);
    day_.fn = &mtcToLocalDay;
}

std::string PlayerCore::loopAckLine(const std::string& slug, int passes, int num, int den) const
{
    // the mode and its version, read together (one 64-bit atomic, J11, K12)
    const uint64_t w = modeWord_.load();
    char buf[256];
    snprintf(buf, sizeof buf, "[%s] [OK] LOOP %llu %d %d %d %s\n", slug.c_str(),
             (unsigned long long)(w >> 8), passes, num, den, modeName((A::LoopMode)(w & 0xff)));
    return buf;
}

void PlayerCore::push(LogEvent::Type t, int64_t a, int64_t b, int64_t c, double x, double y, double z, int kind)
{
    LogEvent e;
    e.type = t; e.a = a; e.b = b; e.c = c; e.x = x; e.y = y; e.z = z; e.kind = kind;
    log_.push(e);
}

int64_t PlayerCore::computeTarget(int64_t nowNs) const
{
    return lockloop::targetSamples(live_.mtcNowNs(nowNs), offsetNs_, latencyNs_, engine_.getSampleRate());
}

int64_t PlayerCore::endEff() const
{
    const int passes = engine_.loopPassesValue();
    const int64_t p = engine_.periodForStart();
    if (passes <= 0 || p >= INF_SAMPLES) return INF_SAMPLES;
    return (int64_t)std::max<int64_t>(passes, engine_.passIndex() + 1) * p;
}

// h.3 cells of the OSC events (E2-E5, E25, E26); E20 and E19 are the OSC
// thread's and the main loop's.
void PlayerCore::applyOsc(const OscEvent& e, const A::LiveCtx& ctx)
{
    const A::Ps ps = engine_.ps();
    switch (e.type) {
    case OscEvent::MTCFOLLOW:
        if (e.a != 0) {                                   // E2
            engine_.clearSeekFailed();
            followingMtc_ = true;                         // in every column (T4)
            setKind(A::StartKind::REVEAL);
            // a follow repeated while it plays or seeks starts nothing
            if ((ps != A::Ps::PLAY && ps != A::Ps::SEEKING) || engine_.cancelFading()) allowFifoRestart();
            if (ps == A::Ps::PASTEND) {
                if (engine_.reenable(ctx.target)) setKind(A::StartKind::REENABLE);
            }
            // selfgate: the next start is the first since this follow (a repeated
            // /mtcfollow 1 while playing is not; a cancel's fade ends in HOLD)
            firstStartPending_ = engine_.ps() != A::Ps::PLAY || engine_.cancelFading();
            // the target when the follow lands: how early the engine committed it
            // (869feynrj step 3 measures delta from it, plan §6)
            if (firstStartPending_ && live_.live()) {
                push(LogEvent::FOLLOW, target_, lastHeadMs_, (int64_t)engine_.getSampleRate());
            }
        } else {                                          // E3
            followingMtc_ = false;
            firstStartPending_ = false;
            if (!engine_.cancelFading()) engine_.stopOutput();   // a cancel's fade runs to its end
        }
        break;
    case OscEvent::CANCELSTART: {                         // 869feynrj §4.1d: the engine's cancel is final
        int fadeMs = e.nargs >= 2 ? e.b : 5;
        fadeMs = std::max(0, std::min(fadeMs, 1000));
        followingMtc_ = false;
        firstStartPending_ = false;
        int state = 0;                                    // 0 hold, 1 play, 2 pastend
        int64_t ms = 0;
        switch (ps) {
        case A::Ps::HOLD:                                 // following off, silent (E3's path)
            break;
        case A::Ps::SEEKING:                              // nothing has sounded: the job is abandoned
            engine_.stopOutput();
            break;
        case A::Ps::PLAY:                                 // the start began: fade out, then HOLD
            state = 1;
            ms = engine_.soundFramesSinceStart() * 1000 / std::max(1u, outRate_);
            engine_.cancelOutput((int64_t)fadeMs * outRate_ / 1000);
            break;
        case A::Ps::PASTEND:                              // following off; the drain, if any, fades
            state = 2;
            ms = engine_.soundFramesSinceStart() * 1000 / std::max(1u, outRate_);
            engine_.cancelOutput((int64_t)fadeMs * outRate_ / 1000);
            break;
        }
        push(LogEvent::CANCEL, e.a, state, ms);
        break;
    }
    case OscEvent::OFFSET_F:
    case OscEvent::START_TOD: {                           // E4, once the start is in this day
        // the raw value is kept (latest wins) and converted at first use, once
        // the head is authoritative (day alignment §3.3 row 2, §7.2)
        int64_t raw = e.a;
        // a float the OSC thread should have rejected (NaN, Inf, huge): ignored
        // here too, never cast (review finding 2)
        if (e.type == OscEvent::OFFSET_F && !dayalign::floorMs(e.f, &raw)) break;
        pendWire_ = (e.type == OscEvent::OFFSET_F) ? dayalign::Wire::OFFSET_F : dayalign::Wire::START_TOD;
        pendRaw_ = raw;
        pendSinceNs_ = lastNowNs_;
        pendKindSeq_ = kindSeq_;
        unresolvedWarned_ = false;                        // both warnings are per start value: the
        implausibleWarned_ = false;                       // legacy loop re-sends one every pass
        resolvePendingOffset();
        break;
    }
    case OscEvent::LOOP: {                                // E5
        const int passes = e.nargs >= 1 ? e.a : 1;
        const int num = e.nargs >= 3 ? e.b : 0;
        const int den = e.nargs >= 3 ? e.c : 0;
        lastLoopArgs_[0] = passes; lastLoopArgs_[1] = num; lastLoopArgs_[2] = den;
        engine_.setLoop(passes, num, den);
        if (ps == A::Ps::PASTEND && live_.live()) {
            if (engine_.reenable(ctx.target)) { setKind(A::StartKind::REENABLE); allowFifoRestart(); }
        }
        break;
    }
    case OscEvent::PLAY_STOP:                             // E25
        if (!playStopWarned_) { playStopWarned_ = true; push(LogEvent::PLAY_STOP_REFUSED); }
        break;
    case OscEvent::STOPONLOST:                            // E26
        if (!stopOnLostWarned_) { stopOnLostWarned_ = true; push(LogEvent::STOPONLOST_IGNORED, e.a); }
        break;
    }
}

// The pending start converted into this process's day, then E4's cell. False
// while the head is not authoritative: the value stays pending, the start
// condition waits (a running pass keeps its previous offset until then).
bool PlayerCore::resolvePendingOffset()
{
    if (pendWire_ == dayalign::Wire::NONE) return false;
    const int64_t engineMs = dayalign::engineStartMs(pendWire_, pendRaw_);
    long localMs = 0, k = 0;
    if (!day_.fn || !day_.fn(day_.ctx, (long)engineMs, localMs, k)) return false;
    const dayalign::Wire w = pendWire_;
    pendWire_ = dayalign::Wire::NONE;
    const int64_t newOffsetNs = dayalign::offsetNsFor(localMs);   // int64; k = 0 on /offset = floor(f) * 1e6
    // selfgate §4.1c: the same start again while a pass plays (or seeks) changes
    // nothing: no offsetChanged, so no reset job and no second glitch on a re-GO
    const A::Ps ps0 = engine_.ps();
    const bool equalStart = newOffsetNs == offsetNs_ && (ps0 == A::Ps::PLAY || ps0 == A::Ps::SEEKING) &&
                            !engine_.cancelFading();
    offsetNs_ = newOffsetNs;
    dayConversions_++;
    // logging 1: one line per k value per process; k = 0 is the aligned case, no line
    bool seen = (k == 0);
    for (int i = 0; i < nSeenK_ && !seen; i++) seen = (seenK_[i] == k);
    if (!seen) {
        if (nSeenK_ < 8) seenK_[nSeenK_++] = k;
        push(LogEvent::DAY_REALIGN, k, engineMs, lastHeadMs_, (double)dayConversions_, 0, 0,
             w == dayalign::Wire::START_TOD ? 1 : 0);
    }
    if (equalStart) {
        startsEqual_++;
        push(LogEvent::START_EQUAL, startMsModDay(offsetNs_));
        return true;
    }
    // E4. A follow (E2) or an MTC return (E9) that arrived while the value was
    // pending set the start's kind after the latch: keep it, do not relabel it
    // OFFSET (review finding 1)
    engine_.clearSeekFailed();
    allowFifoRestart();
    if (kindSeq_ == pendKindSeq_) setKind(A::StartKind::OFFSET);
    if (!live_.live()) return true;                       // HOLD by E7/E8: the condition starts it later
    target_ = computeTarget(lastNowNs_);
    // a cancel's fade ends in HOLD: the start condition takes the new start from there
    if (engine_.cancelFading()) return true;
    const A::Ps ps = engine_.ps();
    if (ps == A::Ps::PLAY || ps == A::Ps::SEEKING) {
        engine_.offsetChanged(target_);
    } else if (ps == A::Ps::PASTEND) {
        if (engine_.reenable(target_)) setKind(A::StartKind::REENABLE);
    }
    return true;
}

void PlayerCore::drainEngineEvents()
{
    A::FeedEvent ev[A::MAX_EVENTS];
    int n;
    while ((n = engine_.takeEvents(ev, A::MAX_EVENTS)) > 0) {
        for (int i = 0; i < n; i++) {
            const A::FeedEvent& f = ev[i];
            switch (f.type) {
            case A::EvType::CACHE_START:
            case A::EvType::SEEK_PICKUP:
                // every start: SETTLE, the E10 counter reset, e_f <- 0 (h.4 step 5)
                settle_ = SETTLE_PERIODS;
                e10_ = 0;
                loop_.resetFilter();
                starts_++;
                behindLogged_ = false;
            {
                // the snap's start event: a cache start at sample 0 reporting its positive target
                const bool snapped = snapStart_ && f.type == A::EvType::CACHE_START;
                snapStart_ = false;
                // c = the file rate, so the log's ms are right at any rate (T7-11); x = 1: the snap
                push(f.type == A::EvType::CACHE_START ? LogEvent::CACHE_START : LogEvent::SEEK_PICKUP,
                     f.a, f.b, (int64_t)engine_.getSampleRate(), snapped ? 1.0 : 0.0, 0, 0, f.kind);
                // selfgate §4.1e: the first start since the follow, with its target
                // (negative or 0: on time; > 0: that many samples late: head lost, or
                // kept when snapped to sample 0, x = 1 and a trailing "snap" field)
                if (firstStartPending_) {
                    firstStartPending_ = false;
                    push(LogEvent::START, startMsModDay(offsetNs_), f.a, (int64_t)engine_.getSampleRate(),
                         snapped ? 1.0 : 0.0);
                }
                break;
            }
            case A::EvType::HANDOVER_LATE:
                push(LogEvent::HANDOVER_LATE, f.a, f.b, (int64_t)engine_.getSampleRate(), 0, 0, 0, f.kind);
                break;
            case A::EvType::END: push(LogEvent::END, f.a); break;
            case A::EvType::SEEK_FAILED: push(LogEvent::SEEK_FAILED, f.a); break;
            case A::EvType::WRAP_FAILED: push(LogEvent::WRAP_FAILED); break;
            case A::EvType::RESET_FAILED: push(LogEvent::RESET_FAILED); break;
            // c = the file rate, for the tail in ms (R17)
            case A::EvType::LP_MISMATCH:
                push(LogEvent::LP_MISMATCH, f.a, f.b, (int64_t)engine_.getSampleRate());
                break;
            case A::EvType::TINY_LOOP: push(LogEvent::TINY_LOOP, f.a, f.b); break;
            case A::EvType::HEADER_SHORT: push(LogEvent::HEADER_SHORT, f.a, f.b); break;
            case A::EvType::INVARIANT: push(LogEvent::INVARIANT, f.a); break;
            case A::EvType::PAST_END_START: push(LogEvent::PAST_END_START, f.a); break;
            default: break;
            }
        }
    }
}

void PlayerCore::callback(float* out, unsigned frames, int64_t nowNs, long headMs, const TickSample& tick)
{
    lastNowNs_ = nowNs;
    lastHeadMs_ = headMs;
    periods_++;
    // 1. MTC events (E6-E9)
    const lockloop::MtcLiveness::Edges ed = live_.update(nowNs, headMs, tick);
    if (ed.lost || ed.invalid) {
        engine_.stopOutput();                             // E7 / E8: silence, u frozen, I kept
        if (ed.lost) { lostCount_++; push(LogEvent::MTC_LOST, (int64_t)(target_)); invalidLogged_ = false; }
        if (ed.invalid && !invalidLogged_) {
            invalidLogged_ = true;
            invalidErrors_++;
            push(LogEvent::MTC_INVALID, live_.invalidForNs(nowNs) / 1000000);
        }
    }
    if (ed.returned) {
        setKind(A::StartKind::RETURN);
        allowFifoRestart();
        invalidLogged_ = false;
        push(LogEvent::MTC_RETURN);
    }
    if (live_.state() == Mtc::SUSPENDED) suspendedPeriods_++;
    if (live_.live()) target_ = computeTarget(nowNs);
    A::LiveCtx ctx;
    ctx.target = target_;
    ctx.mtcLive = live_.live();

    // 2. the worker's hand-back (E15-E17)
    engine_.serviceWorker(ctx);

    // 3. the latched OSC events, in arrival order
    OscEvent oe;
    while (osc_.pop(oe)) {
        applyOsc(oe, ctx);
        ctx.target = target_;
    }

    // a start still waiting for an authoritative head (day alignment): resolved
    // here, after the worker's hand-back and the OSC events, so E4 runs where an
    // OSC event's cell runs (review finding 1)
    if (pendWire_ != dayalign::Wire::NONE) {
        resolvePendingOffset();
        if (pendWire_ != dayalign::Wire::NONE && !unresolvedWarned_ && live_.live() &&
            nowNs - pendSinceNs_ > UNRESOLVED_WARN_NS) {   // logging 3
            unresolvedWarned_ = true;
            push(LogEvent::DAY_UNRESOLVED, pendRaw_, (nowNs - pendSinceNs_) / 1000000, 0, 0, 0, 0,
                 pendWire_ == dayalign::Wire::START_TOD ? 1 : 0);
        }
    }

    // 4. the start condition (h.3)
    if (engine_.ps() == A::Ps::HOLD && followingMtc_ && live_.live() && !implausibleWarned_ &&
        pendWire_ == dayalign::Wire::NONE &&
        target_ < -(int64_t)engine_.getSampleRate() * (dayalign::HOUR_MS / 1000)) {   // logging 2
        implausibleWarned_ = true;
        push(LogEvent::DAY_IMPLAUSIBLE, target_ * 1000 / engine_.getSampleRate());
    }
    if (engine_.ps() == A::Ps::HOLD && followingMtc_ && live_.live() &&
        pendWire_ == dayalign::Wire::NONE && !engine_.seekFailedLatched()) {
        if (target_ >= 0) {
            const int64_t snapMax = (int64_t)engine_.getSampleRate() * SNAP_MAX_MS / 1000;
            if (firstStartPending_ && target_ > 0 && target_ <= snapMax && engine_.startAtZero(target_, lastKind_)) {
                // selfgate snap: the jitter stepped over the padded window's edge
                snapStart_ = true;
                snaps_++;
                settle_ = SETTLE_PERIODS;
            } else {
                engine_.start(target_, lastKind_);
            }
        } else if (firstStartPending_ && engine_.startPadded(target_, lastKind_, loop_.ratio(rNom_), frames)) {
            // selfgate §4.1b: sample 0 falls in this period and starts at its frame.
            // No lock-loop step before the first output (pos() is defined after it)
            settle_ = SETTLE_PERIODS;
        }
    }

    // 5. the lock loop and the feed / output events (E10, E11, E22); none during
    // a cancel's fade (it ends in HOLD, no correction may restart the output)
    if (engine_.ps() == A::Ps::PLAY && engine_.outPlaying() && !engine_.cancelFading()) {
        const double eMs = (engine_.pos() - (double)target_) * 1000.0 / engine_.getSampleRate();
        lastEMs_ = eMs;
        if (settle_ > 0) {
            settle_--;                                    // SETTLE: the loop off
        } else if (live_.state() == Mtc::LIVE) {
            if (std::fabs(eMs) > RESYNC_MS) {
                if (++e10_ >= RESYNC_PERIODS) {           // E10
                    e10_ = 0;
                    resyncs_++;
                    push(LogEvent::RESYNC, (int64_t)std::llround(eMs), target_ * 1000 / engine_.getSampleRate());
                    allowFifoRestart();
                    engine_.start(target_, A::StartKind::CORRECTION);
                }
            } else {
                e10_ = 0;
                if (loop_.step(eMs, T_)) push(loop_.locked() ? LogEvent::LOCKED : LogEvent::UNLOCKED, 0, 0, 0, loop_.ef());
            }
        } else {
            loop_.hold();                                 // SUSPENDED: u frozen, I kept
        }
        if (!fifoRestartAllowed_) playedSinceFifo_ += T_;
        if (engine_.ps() == A::Ps::PLAY && live_.live() &&
            (engine_.fifo() < fifoLo_ || engine_.fifo() > fifoHi_)) {   // E11
            if (fifoRestartAllowed_) {
                fifoRestartAllowed_ = false;
                playedSinceFifo_ = 0;
                push(LogEvent::FIFO_DRIFT, (int64_t)engine_.fifo(), (int64_t)fifoLo_, (int64_t)fifoHi_);
                engine_.start(target_, A::StartKind::FIFO);
            } else if (!fifoStillLogged_ && playedSinceFifo_ > FIFO_STILL_OUT_S) {
                // the restart did not help: the band is wrong or soxr is; go on, a cut in every period is worse
                fifoStillLogged_ = true;
                push(LogEvent::FIFO_STILL_OUT, (int64_t)engine_.fifo(), (int64_t)fifoLo_, (int64_t)fifoHi_);
            }
        }
        const int64_t ee = endEff();
        if (engine_.ps() == A::Ps::PLAY && live_.state() == Mtc::LIVE && ee < INF_SAMPLES &&
            target_ > ee + (int64_t)engine_.getSampleRate() * 80 / 1000) {   // E22
            if (!safetyOnce_) { safetyOnce_ = true; push(LogEvent::SAFETY_END, target_, ee); }
            engine_.endNow();
        }
    }
    engine_.process(out, frames, loop_.ratio(rNom_), ctx);
    drainEngineEvents();
    // periods that came out short: the sound is late by that much until the next start, and neither pos()
    // nor the lock loop can see it
    if (!behindLogged_ && engine_.shortFrames() * 1000 >= (int64_t)outRate_) {
        behindLogged_ = true;
        push(LogEvent::SOUND_BEHIND, engine_.shortFrames(), (int64_t)outRate_);
    }

    // the loop mode and its version: a change is a MODE event for the main loop's ack line
    const A::LoopMode m = engine_.loopMode();
    if (m != lastMode_) {
        lastMode_ = m;
        const uint64_t ver = (modeWord_.load() >> 8) + 1;
        modeWord_.store((ver << 8) | (uint64_t)m);
        push(LogEvent::MODE, (int64_t)ver, lastLoopArgs_[0], lastLoopArgs_[1], lastLoopArgs_[2], 0, 0, (int)m);
    }

    // E21's -w timer: from the end of the drain, as today
    if (engine_.ps() == A::Ps::PASTEND && engine_.feed() == A::Feed::ENDED) {
        const long w = endWaitMs_.load();
        if (endSinceNs_ == 0) {
            endSinceNs_ = nowNs;
            push(LogEvent::END_WAIT, w);
        }
        if (w != __LONG_MAX__ && (nowNs - endSinceNs_) / 1000000 >= w) endOfPlay_.store(true);
    } else {
        endSinceNs_ = 0;
    }

    // a DEBUG line every 10 s (the drift row)
    if (nowNs - lastStatsNs_ >= 10000000000LL) {
        lastStatsNs_ = nowNs;
        push(LogEvent::STATS, engine_.passIndex(), loop_.slewHits(), loop_.clampHits(), loop_.ef(), loop_.u(),
             engine_.fifo(), (int)live_.state());
    }
}

std::string PlayerCore::capsLine(const std::string& slug)
{
    // selfgate: the padded start, /cancelstart, the START / CANCEL / LATENCY lines (869feynrj)
    return "[" + slug + "] [OK] CAPS: loop varispeed dayalign selfgate\n";
}

std::string PlayerCore::latencyLine(const std::string& slug, long frames, unsigned rate, unsigned period,
                                    bool override)
{
    char b[160];
    snprintf(b, sizeof b, "[%s] [OK] LATENCY %ld %u %u%s\n", slug.c_str(), frames, rate, period,
             override ? " override" : "");
    return b;
}

std::string PlayerCore::describe(const LogEvent& e, const std::string& slug, bool* stdoutLine, int* level,
                                 std::string* journal)
{
    // level: 3 error, 4 warning, 6 info, 7 debug
    char b[320];
    *stdoutLine = false;
    *level = 6;
    if (journal) journal->clear();
    static const char* kinds[] = {"reveal", "offset", "return", "correction", "fifo", "re-enable"};
    const char* kind = (e.kind >= 0 && e.kind < 6) ? kinds[e.kind] : "?";
    switch (e.type) {
    case LogEvent::CACHE_START:
        if (e.a < 0) {   // selfgate's padded start: sample 0 inside the period
            snprintf(b, sizeof b, "cache start at 0 ms, padded %.2f ms (%s) origin=%lld",
                     (double)-e.a * 1000.0 / (double)(e.c > 0 ? e.c : 48000), kind, (long long)e.b);
        } else if (e.x != 0.0) {   // selfgate's snap: sample 0, the target a jitter step past it
            snprintf(b, sizeof b, "cache start at 0 ms, snapped %.2f ms late, head kept (%s) origin=%lld",
                     (double)e.a * 1000.0 / (double)(e.c > 0 ? e.c : 48000), kind, (long long)e.b);
        } else {
            snprintf(b, sizeof b, "cache start at %lld ms (%s) origin=%lld", (long long)(e.a * 1000 / (e.c > 0 ? e.c : 48000)),
                     kind, (long long)e.b);
        }
        break;
    case LogEvent::SEEK_PICKUP:
        snprintf(b, sizeof b, "seek to %lld ms (%s) done, origin=%lld", (long long)(e.a * 1000 / (e.c > 0 ? e.c : 48000)),
                 kind, (long long)e.b);
        break;
    case LogEvent::RESYNC:
        snprintf(b, sizeof b, "resync \xce\x94=%lld ms at %lld ms", (long long)e.a, (long long)e.b);
        break;
    case LogEvent::HANDOVER_LATE:
        *level = (e.kind == 2 && !e.b) ? 4 : 3;
        if (e.b) snprintf(b, sizeof b, "sound back after %lld ms", (long long)e.a);
        else if (e.kind == 2) snprintf(b, sizeof b, "a longer loop period while it plays: silent until the file is read on");
        else snprintf(b, sizeof b, "the reserve ran out at %lld ms: silent (%s)",
                      (long long)(e.a * 1000 / (e.c > 0 ? e.c : 48000)),
                      e.kind ? "waiting for the disk" : "the decoder is behind");
        break;
    case LogEvent::LOCKED: snprintf(b, sizeof b, "lock: locked (e_f %.2f ms)", e.x); break;
    case LogEvent::UNLOCKED: snprintf(b, sizeof b, "lock: unlocked (e_f %.2f ms)", e.x); break;
    case LogEvent::MTC_LOST: snprintf(b, sizeof b, "MTC lost (head frozen 150 ms)"); break;
    case LogEvent::MTC_RETURN: snprintf(b, sizeof b, "MTC returned"); break;
    case LogEvent::MTC_INVALID:
        *level = 3;
        snprintf(b, sizeof b, "MTC quarter frames invalid for %lld ms (doubled rtpmidid subscription?)", (long long)e.a);
        break;
    case LogEvent::FIFO_DRIFT:
        *level = 3;
        snprintf(b, sizeof b, "soxr input fifo drifting: %lld frames (healthy %lld to %lld), sound restarted",
                 (long long)e.a, (long long)e.b, (long long)e.c);
        break;
    case LogEvent::FIFO_STILL_OUT:
        *level = 3;
        snprintf(b, sizeof b, "soxr input fifo still out of band: %lld frames (healthy %lld to %lld), playing on",
                 (long long)e.a, (long long)e.b, (long long)e.c);
        break;
    case LogEvent::SOUND_BEHIND:
        *level = 3;
        snprintf(b, sizeof b, "sound at least %.1f ms behind: short periods", e.b > 0 ? (double)e.a * 1000.0 / (double)e.b : 0.0);
        break;
    case LogEvent::LP_MISMATCH:
        // A period longer than the decoded audio pads silence to the loop
        // point every pass: by design for a same-file A/V pair whose video is
        // the longer track by more than 0.5 s (869ejxng3 D15), so a WARNING
        // with the tail (R17). Shorter cannot reach this line (the cut at P_s
        // comes before the end of the file); kept as an ERROR for safety.
        if (e.a > e.b) {
            *level = 4;
            snprintf(b, sizeof b,
                     "loop period P=%lld is %.1f ms longer than the decoded audio L=%lld: padding silence "
                     "to the loop point every pass (an A/V pair whose video is the longer track)",
                     (long long)e.a, e.c > 0 ? (double)(e.a - e.b) * 1000.0 / (double)e.c : 0.0,
                     (long long)e.b);
        } else {
            *level = 3;
            snprintf(b, sizeof b, "loop period differs from decoded length: P=%lld L=%lld", (long long)e.a,
                     (long long)e.b);
        }
        break;
    case LogEvent::MODE:
        *stdoutLine = true;
        snprintf(b, sizeof b, "[%s] [OK] LOOP %lld %lld %lld %lld %s\n", slug.c_str(), (long long)e.a,
                 (long long)e.b, (long long)e.c, (long long)e.x, modeName((A::LoopMode)e.kind));
        break;
    case LogEvent::SEEK_FAILED: *level = 3; snprintf(b, sizeof b, "seek failed (attempt %lld)", (long long)e.a); break;
    case LogEvent::WRAP_FAILED: *level = 3; snprintf(b, sizeof b, "wrap seek failed: looping off for this file"); break;
    case LogEvent::RESET_FAILED: *level = 3; snprintf(b, sizeof b, "reset failed"); break;
    case LogEvent::TINY_LOOP:
        *level = 3;
        snprintf(b, sizeof b, "loop period %lld samples below the minimum %lld: looping off", (long long)e.a, (long long)e.b);
        break;
    case LogEvent::HEADER_SHORT:
        *level = 4;
        snprintf(b, sizeof b, "loop period %lld more than 1 s short of the header %lld", (long long)e.a, (long long)e.b);
        break;
    case LogEvent::END: snprintf(b, sizeof b, "end of the cue: draining"); break;
    case LogEvent::END_WAIT: snprintf(b, sizeof b, "Out of file boundaries, waiting %lld ms", (long long)e.a); break;
    case LogEvent::SAFETY_END:
        snprintf(b, sizeof b, "safety-net end: target %lld past the end %lld + 80 ms", (long long)e.a, (long long)e.b);
        break;
    case LogEvent::STATS:
        *level = 7;
        snprintf(b, sizeof b, "e_f %.2f ms u %.1f ppm fifo %.1f passIndex %lld slew-limit hits %lld clamp hits %lld mtc %s",
                 e.x, e.y, e.z, (long long)e.a, (long long)e.b, (long long)e.c, lockloop::mtcName((Mtc)e.kind));
        break;
    case LogEvent::PLAY_STOP_REFUSED: *level = 4; snprintf(b, sizeof b, "/play and /stop are refused (MTC drives the player)"); break;
    case LogEvent::STOPONLOST_IGNORED:
        *level = 4;
        snprintf(b, sizeof b, "/stoponlost %lld ignored in this release (silence on MTC loss)", (long long)e.a);
        break;
    case LogEvent::INVARIANT: *level = 3; snprintf(b, sizeof b, "feed invariant violated (code %lld)", (long long)e.a); break;
    case LogEvent::PAST_END_START: snprintf(b, sizeof b, "start past the end (target %lld)", (long long)e.a); break;
    case LogEvent::DAY_REALIGN:
        *level = dayalign::realignIsWarning(e.kind ? dayalign::Wire::START_TOD : dayalign::Wire::OFFSET_F, e.a) ? 4 : 6;
        snprintf(b, sizeof b, "MTC day realign k=%lld (engine %lld ms, local head %lld ms, phase=%s); %lld conversions",
                 (long long)e.a, (long long)e.b, (long long)e.c, e.kind ? "tod" : "ext", (long long)e.x);
        break;
    case LogEvent::DAY_UNRESOLVED:
        *level = 4;
        snprintf(b, sizeof b, "cue start %s %lld ms still unresolved after %lld ms with MTC running "
                 "(MTC head not authoritative): the cue stays silent", e.kind ? "/start_tod" : "/offset",
                 (long long)e.a, (long long)e.b);
        break;
    case LogEvent::DAY_IMPLAUSIBLE:
        *level = 4;
        snprintf(b, sizeof b, "cue start resolved %lld ms in the future (more than 1 h): a wrong MTC day?",
                 (long long)-e.a);
        break;
    case LogEvent::START:
        *stdoutLine = true;
        // a 4th field "snap" when snapped to sample 0 (engines parse >= 3 fields)
        snprintf(b, sizeof b, "[%s] [OK] START %lld %lld %lld%s\n", slug.c_str(), (long long)e.a, (long long)e.b,
                 (long long)e.c, e.x != 0.0 ? " snap" : "");
        if (journal) {
            char j[200];
            snprintf(j, sizeof j, "first start since the follow: target %lld samples at %lld Hz (%s), start %lld ms",
                     (long long)e.b, (long long)e.c,
                     e.x != 0.0 ? "late, head kept: snapped to sample 0" : e.b > 3 ? "late, head lost" : "on time",
                     (long long)e.a);
            *journal = j;
        }
        break;
    case LogEvent::CANCEL: {
        static const char* states[] = {"hold", "play", "pastend"};
        const char* st = (e.b >= 0 && e.b < 3) ? states[e.b] : "?";
        *stdoutLine = true;
        snprintf(b, sizeof b, "[%s] [OK] CANCEL %lld %s %lld\n", slug.c_str(), (long long)e.a, st, (long long)e.c);
        if (journal) {
            char j[200];
            snprintf(j, sizeof j, "cancelstart seq=%lld: %s, %lld ms of output", (long long)e.a, st, (long long)e.c);
            *journal = j;
        }
        break;
    }
    case LogEvent::FOLLOW:
        snprintf(b, sizeof b, "follow at target %lld samples = %.1f ms before sample 0 (head %lld ms)",
                 (long long)e.a, -(double)e.a * 1000.0 / (double)(e.c > 0 ? e.c : 48000), (long long)e.b);
        break;
    case LogEvent::START_EQUAL:
        *level = 7;
        snprintf(b, sizeof b, "start %lld ms unchanged: no new start", (long long)e.a);
        break;
    }
    return b;
}
