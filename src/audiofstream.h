/* LICENSE TEXT

    audioplayer for linux based using RtAudio and RtMidi libraries to
    process audio and receive MTC sync. It also uses oscpack to receive
    some configurations through osc commands.
    Copyright (C) 2020  Stage Lab Coop.

    Authors:
        Alex Ramos <alex@stagelab.coop>
        Ion Reguera <ion@stagelab.coop>

    Portions of the file reading and audio decoding code are based on mpv
    (https://mpv.io/), which is licensed under GPLv2+ and LGPLv2.1+.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <https://www.gnu.org/licenses/>.

*/
// SPDX-FileContributor: Ion Reguera <ion@stagelab.coop>

//////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////
// Stage Lab Cuems audio file stream class header file
//////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////
#ifndef AUDIOFSTREAM_H
#define AUDIOFSTREAM_H

#include <iostream>
#include <vector>
#include <iomanip>
#include <string>
#include <atomic>
#include <thread>
#include <functional>
#include <cstdint>
#include <semaphore.h>
#include <soxr.h>

#include "cuems_mediadecoder/MediaFileReader.h"
#include "cuems_mediadecoder/AudioDecoder.h"
#include "cuems_mediadecoder/FFmpegUtils.h"

extern "C" {
#include <libavutil/avutil.h>
#include <libswresample/swresample.h>
}

#include "cuemslogger.h"
#include "decodedreserve.h"
#include "cuems_errors.h"

using namespace std;

class AudioFstream
{
    public:
        AudioFstream(   const string filename = "", 
                        ios_base::openmode openmode = ios_base::in | ios_base::binary );
        ~AudioFstream();

        // Stream-like interface for compatibility
        void read(char* buffer, size_t bytes);  // Outputs 32-bit float samples
        void seekg(long long pos, ios_base::seekdir dir);
        streamsize gcount() const;
        bool eof() const;
        bool good() const;
        bool bad() const;
        void clear();
        void close();
        void open(const string path, ios_base::openmode mode);
        bool loadFile( const string path );

        // Methods for resampling
        void setTargetSampleRate(unsigned int rate);
        void setResampleQuality(const string& quality);
        void setTargetChannels(unsigned int channels);  // Set target channel count for downmixing
        
        // File information accessors (for compatibility with audioplayer.cpp)
        unsigned long long getFileSize() const;
        unsigned int getChannels() const;
        unsigned int getSampleRate() const;
        unsigned int getBitsPerSample() const;

        // Frames delivered by the decoder (after swr, at the FILE rate, below
        // soxr) since open() or the last seek. At the true end of the stream
        // this is the decoded length L (plan 869ejxng3 rev 3, step-0 gate).
        int64_t getDecodedFrames() const;

        // The loop's wrap seek: back to the audio stream's first packet, with
        // no soxr_clear (soxr sees one continuous input). False when the seek
        // fails or lands anywhere but the first packet (plan rev 3 section
        // 4.3h, h.2 WRAP steps 1-4; the caller takes the failed-wrap path).
        bool seekToFirstPacket();
        // File-sample index (content sample 0 = the first sample delivered
        // after open(), at the file rate) of the first sample delivered since
        // open() or the last seek; INT64_MIN if unknown.
        int64_t getFirstDeliveredSample() const;

        ////////////////////////////////////////////////////////////
        // Feed engine (plan 869ejxng3 + 1amfwm7e6cw rev 3, sections
        // 4.3b, 4.3c and the normative 4.3h v2.1). Positions are input
        // samples at the FILE rate; "absolute" = pass index x P_s + the
        // pass-relative content sample. prepareFeed() completes E1 (the
        // head cache, the VR soxr, the worker) before startStream; from
        // then on the legacy read()/seekg() are refused.
        //
        // The file, the decoder and the conversion buffer are the worker's from
        // prepareFeed() on: it keeps the reserve (decodedreserve.h) full, and the
        // audio thread only takes finished sound from it, so a disk that stops
        // answering is not heard while the reserve lasts (1amfwm7qc8k).
        //
        // Threads: everything except the worker's own work runs on ONE
        // thread, the audio thread (the step-2 callback), which latches
        // the OSC events and calls, per period and in h.3's order:
        //   serviceWorker(ctx)   E15-E17, the pickup, the SEEK retry
        //   setLoop / start / stopOutput / offsetChanged / reenable / endNow
        //   process(out, n, r, ctx)   E12-E14, E18, E21, the output
        // The MTC state (mtc, followingMtc), target, the lock loop, E10,
        // E11, E22's decision and the start condition live in step 2.
        ////////////////////////////////////////////////////////////
        enum class Ps { HOLD, PLAY, SEEKING, PASTEND };
        enum class Feed { CACHE, DECODER, PAD, DRAIN, ENDED };
        // WRAP is no job any more (the worker wraps by itself): its name for the
        // step hook and for failNextJob()
        enum class JobKind { NONE, SEEK, WRAP, RESET };
        // Sound kept in memory after the head, and what is asked for on top so that
        // all of it is there when the worker is woken
        static constexpr double RESERVE_S = 3.0;
        static constexpr double RESERVE_WAKE_S = 0.25;
        static constexpr size_t RESERVE_MAX_BYTES = 32u << 20;
        // No start after a SEEK with less than this written after the target
        static constexpr double START_MIN_S = 0.1;
        // Resampler calls to fill one period, at most. A call that asks for little gives little: a start with
        // 1 frame left, a halving stage added in a period's last frames, or packets of 32 frames need up to 265
        // (1amfwm7qc41; it was 64). A period that fills sooner makes no more calls than before.
        static constexpr int FEED_CALLS_MAX = 1024;
        // The resampler is made for this much over the nominal ratio (the lock loop's u is +-3000 ppm at most).
        // It also fixes how many halving stages it has: PlayerCore's FIFO band counts on it.
        static constexpr double SOXR_RATIO_HEADROOM = 1.01;
        enum class StartKind { REVEAL, OFFSET, RETURN, CORRECTION, FIFO, REENABLE };
        enum class LoopMode { PENDING, ONCE, WRAP, OFF };
        // What the audio thread knows this period (step 2 fills it)
        struct LiveCtx {
            int64_t target = 0;     // absolute input samples (live, or extrapolated in SUSPENDED)
            bool mtcLive = false;   // mtc in {LIVE, SUSPENDED}
        };
        // Audio-thread events for step 2's ring (h.6); drained with takeEvents()
        enum class EvType { CACHE_START, SEEK_PICKUP, HANDOVER_LATE, PASS_CROSSED, END,
                            DRAINED, SEEK_FAILED, WRAP_FAILED, RESET_FAILED, LP_MISMATCH,
                            TINY_LOOP, HEADER_SHORT, FIRST_EOF, MODE_CHANGED, PAST_END_START,
                            INVARIANT };
        struct FeedEvent { EvType type; int64_t a; int64_t b; int kind; };
        static const int MAX_EVENTS = 64;

        // E1 completion: head cache, VR soxr (create-time ratio = the maximum,
        // set to nominal at once), buffers, the pos constant c, the worker.
        // threaded=false: no worker thread, the test drives the worker with
        // workerRunPending() (the fake worker clock).
        bool prepareFeed(unsigned outRate, unsigned periodFrames, bool threaded = true);
        bool feedPrepared() const { return feedReady; }

        // E5 (applied on the audio thread): passes <= 0 = infinite, 1 = once;
        // num = 0: the period is the decoded length. Tiny-loop guard, header
        // check, the mode (off latched per file).
        void setLoop(int passes, int64_t num, int64_t den);
        LoopMode loopMode() const { return mode; }
        int loopPassesValue() const { return loopPasses; }
        int takeWrapCount();

        // h.4, the one start rule. t absolute.
        void start(int64_t t, StartKind kind);
        // CAPS selfgate (869feynrj, plan section 4.1b): sample 0 falls inside this
        // period (-frames x ratio < t < 0, t in file samples). From HOLD with soxr
        // pristine and the decoder at H, the start happens this period: K =
        // round(-t / ratio) zero frames, then soxr's output from sample 0; owed and
        // sum(rN) count frames - K, origin, cursor and pos count from sample 0.
        // Clean (no fade). False (nothing changed) when not possible this period.
        bool startPadded(int64_t t, StartKind kind, double ratio, unsigned frames);
        // CAPS selfgate snap (869feynrj step 5, the padded-window edge): a first start
        // whose target t (file samples, t > 0) is only a jitter step past sample 0
        // starts at sample 0 this period anyway, t samples late with the head kept,
        // instead of t samples into the file. Same preconditions as startPadded
        // (HOLD, soxr pristine, the decoder at H, sample 0 a cache start); clean (no
        // fade). The caller bounds t. False (nothing changed) when not possible.
        bool startAtZero(int64_t t, StartKind kind);
        // /cancelstart (869feynrj, 4.1d) in PLAY or in the PASTEND drain: fade out
        // over fadeFrames output frames, then HOLD (PLAY) or ENDED (the drain), soxr
        // cleared by a RESET. A fade already running is left as it is.
        void cancelOutput(int64_t fadeFrames);
        bool cancelFading() const { return cancelFadingFlag; }
        // Output frames of content since the last start (the padding excluded)
        int64_t soundFramesSinceStart() const { return soundFrames; }
        // E3 / E7 / E8: out <- SILENCE, ps <- HOLD; a SEEKING job is abandoned.
        void stopOutput();
        // E4 in PLAY or SEEKING (HOLD: step 2's condition does it; PASTEND: reenable()).
        void offsetChanged(int64_t t);
        // E2 / E4 / E5 in PASTEND: the re-enable test (N11). True -> ps = HOLD.
        bool reenable(int64_t target);
        // E22 (decided by step 2): as E13.
        void endNow();
        // E2 / E4 / E20 clear the latch (T3).
        void clearSeekFailed() { seekFailed = false; }
        // E15-E17 and the SEEK retry; the pickup when ctx.mtcLive.
        void serviceWorker(const LiveCtx& ctx);
        // One output period: exactly `frames` interleaved float frames at the
        // output rate. ratio = the lock loop's r (input/output). Returns frames.
        size_t process(float* out, size_t frames, double ratio, const LiveCtx& ctx);
        int takeEvents(FeedEvent* out, int max);

        // State (audio thread)
        Ps ps() const { return psState; }
        Feed feed() const { return feedSrc; }
        bool outPlaying() const { return outPlay; }
        bool soxrPristine() const { return soxrPristineFlag; }
        bool decAtH() const { return ringState == Rs::HEAD; }   // the reserve's next frame is the first after the head
        bool seekFailedLatched() const { return seekFailed; }
        int64_t passIndex() const { return passIdx; }
        int64_t origin() const { return originAbs; }
        double pos() const;                 // origin + sum(r*N) + c
        double fifo() const { return sumIdone - sumRN + fifoShift; }   // FIFO health: 241, 601 or 1321 by halving stage, +-10
        // Output frames that process() could not fill while playing, since the last start:
        // the content is late by as much, and pos() does not know it
        int64_t shortFrames() const { return shortSinceStart; }
        int lastPeriodCalls() const { return lastCalls; }    // resampler calls of the last process()
        int64_t feedPassIndex() const { return feedPass; }   // the feed's pass (test-build feed trace, T7-9)
        double inputConsumed() const { return sumIdone; }    // input fed to soxr since the last start
        double posConstant() const { return posC; }
        int64_t cursor() const;             // pass-relative feed position
        int64_t cacheLength() const { return cacheH; }
        int64_t periodSamples() const;      // P_s at the pass boundary (L_dec for num = 0 once known)
        int64_t periodForStart() const;     // P_s for t mod P_s (the header length before the first EOF)
        int64_t decodedLength() const { return lDec; }   // -1 until the first EOF
        int64_t endSamples() const;         // end (h.1)
        int64_t wrapsLeft() const;
        bool looping() const;
        unsigned outputRate() const { return outRateFeed; }
        int jobsOutstanding() const { return outstanding; }
        JobKind runningOrPendingJob() const;
        uint64_t generation() const { return gen.load(); }
        int invariantViolations() const { return invViolations; }
        int soxrClearsOutsideWorker() const { return clearsOutsideWorker.load(); }
        // Seek attempts beyond the first (the retry ladder of section 4.3a)
        int seekRetryCount() const { return seekRetries.load(); }
        // The last accepted SEEK landing's distance before its target (samples)
        int64_t lastSeekLeadSamples() const { return lastSeekLead.load(); }
        const std::vector<float>& headCache() const { return cache; }
        bool seekStreamIsVideo() const { return seekStreamIndex != audioStreamIndex; }
        bool demuxDiscardsNonAudio() const { return discardSet; }

        // Test hooks (the fake worker clock)
        void workerRunPending();                      // threaded=false only: a job, then the filling
        // The worker's filling: -1 as much as fits (the player), 0 none, n > 0 that
        // many steps each time (threaded=false only). Jobs are not held.
        void setFillBudget(int n) { fillBudget.store(n); nudgeWorker(); }
        void holdWrap(bool on) { if (wrapHeld.exchange(on) != on) nudgeWorker(); }   // the worker does not go back to the start
        bool workerAtWrap() const { return atWrap.load(); }             // a piece is closed, the next one not open yet
        void setReadHook(std::function<void()> h) { readHook = h; }     // before every read or seek of the file
        size_t reserveFrames() const { return reserve.capacity() - reserve.freeFrames(); }
        size_t reserveCapacity() const { return reserve.capacity(); }
        void setWorkerStepHook(std::function<void(JobKind, int)> h) { stepHook = h; }
        void failNextJob(JobKind k) { failNext.store((int)k); }
        void failNextRead() { failRead.store(true); }                  // a read error while the reserve is filled
        unsigned reservePieces() const { return DecodedReserve::PIECES - reserve.freePieces(); }
        // Publish the live target for the worker's chase (process/serviceWorker do it too)
        void publishTarget(int64_t t) { liveTarget.store(t, std::memory_order_release); }
        // Frames soxr produced in the last process() (the rest was silence)
        size_t lastPeriodProduced() const { return lastProduced; }
        void shiftFifo(double frames) { fifoShift = frames; }     // what fifo() reads, not the sound
        void limitFeedCalls(int n) { feedCallsMax = n; }          // resampler calls per period
        void cutNextPeriod(size_t frames) { cutNext = frames; }   // it comes out this much short
        // Test: every input block fed to soxr (below the resampler), with the
        // feed's pass and the pass-relative cursor of the block's first sample
        // AFTER consumption is reported as `cursorAfter`
        void setInputTap(void (*tap)(void*, const float*, size_t, int64_t, int64_t), void* user)
        { inputTap = tap; inputTapUser = user; }

    private:
        // cuems-mediadecoder members
        cuems_mediadecoder::MediaFileReader fileReader;
        cuems_mediadecoder::AudioDecoder audioDecoder;
        AVPacket* packet;
        AVFrame* frame;
        SwrContext* swrContext;
        int audioStreamIndex;
        
        // File state
        bool fileOpen;
        bool eofReached;        // decoder AND swr fully drained (below soxr)
        bool demuxEof;          // av_read_frame hit EOF, flush packet sent: draining
        bool decoderDrained;    // the decoder returned AVERROR_EOF after the flush
        bool resamplerDrained;  // soxr's tail delivered after eofReached
        int64_t decodedFrames;

        // First-packet seek state
        int64_t firstAudioTs;        // pts (else dts) of the stream's first audio packet
        bool firstAudioTsKnown;
        int64_t streamFirstTs;       // the same, read at open before any seek (S10-1)
        bool streamFirstTsKnown;
        bool firstSeekFallbackLogged;
        int64_t audioStartTime;      // stream start_time: the fallback position reference
        int64_t contentStartTs;      // ts of content sample 0, taken at the first delivery after open
        bool calibratePending;
        bool hasDecoded;             // the decoder has output a frame since open()
        int64_t pendingDiscard;      // frames to drop at the head of the decoded output
        int64_t lastFrameTs;         // timestamp of the last decoded frame (its pts)
        int64_t firstDeliveredSample;
        bool firstDeliveredKnown;
        std::atomic<bool> errorState;
        streamsize lastBytesRead;
        
        // Audio properties
        unsigned int fileChannels;
        unsigned int fileSampleRate;
        unsigned int fileBitsPerSample;
        int64_t totalSamples;
        unsigned long long fileSize;  // For boundary checks (in bytes, for 32-bit float output)
        int64_t currentSamplePos;
        
        // Format conversion buffer (FFmpeg decoded → float for libsoxr)
        float* conversionBuffer;
        size_t conversionBufferSize;  // in floats
        size_t conversionBufferUsed;  // floats currently in buffer
        size_t conversionBufferPos;   // read position in buffer

        // Resampling members (libsoxr - unchanged)
        unsigned int targetSampleRate;
        unsigned int targetChannels;  // Target channel count for downmixing (0 = use file's channels)
        soxr_t resampler;
        bool resamplingEnabled;
        soxr_quality_spec_t qualitySpec;
        float* resampleInputBuffer;
        float* resampleOutputBuffer;
        size_t resampleBufferSize;

        // Helper methods
        void initializeResampler();
        void cleanupResampler();
        void cleanupFFmpeg();
        soxr_quality_spec_t parseQualityString(const string& quality);
        bool decodeNextFrame();  // Decode one frame from FFmpeg
        bool refillConversionBuffer();  // false once decoder and swr are drained
        bool firstPacketSeek(bool atOpen);
        int64_t tsToFileSample(int64_t ts) const;
        string getFFmpegError(int errnum);  // Translate FFmpeg error codes

        // Content-sample bookkeeping of conversionBuffer (pass-relative file samples)
        int64_t convStartSample;     // sample index of conversionBuffer[0]
        bool convKnown;
        bool fromFirstPacket;        // the next first delivery follows a first-packet seek
        int64_t nextSampleIndex() const;
        bool discardTo(int64_t s, const uint64_t* g);   // false on EOF, an error, or when it is not wanted any more

        // Matroska index choice by density (M4) and the demux discard (I5)
        int seekStreamIndex;
        double gopSeconds;
        bool discardSet;
        bool isMatroska;
        void chooseSeekIndex();

        // ---- feed engine state (audio thread) ----
        bool feedReady;
        bool threadedWorker;
        unsigned outRateFeed, periodFramesFeed;
        double rNom;
        soxr_t vrs;
        double posC;
        std::vector<float> cache;    // [0, H) x channels, immutable after prepareFeed
        int64_t cacheH;
        int64_t lDec;                // decoded length, -1 until the first EOF is heard
        int64_t codecFrame;          // samples per codec frame, 0 if it varies
        int64_t headerLen;
        int loopPasses;
        int64_t loopNum, loopDen;
        int64_t pS;                  // P_s for num > 0
        LoopMode mode;
        bool offLatched;
        bool lpChecked;
        Ps psState;
        Feed feedSrc;
        bool outPlay;
        int64_t cur;                 // cursor for CACHE / PAD (DECODER: nextSampleIndex())
        int64_t feedPass;            // pass of the feed (for the alignment invariant)
        bool soxrPristineFlag;
        // What this thread knows about the reserve. HEAD: the next frame is the first
        // after the head. READING: in the middle of a piece. LEAVING: throwing away what
        // is left of it. NEXT: waiting for the next one. OUT: from the moment a job is
        // posted, the worker may be emptying it: neither read nor moved.
        enum class Rs { HEAD, READING, LEAVING, NEXT, OUT };
        Rs ringState;
        uint64_t postSeq;            // the last job posted: only its result counts
        bool seekFailed;
        int seekTries;
        int64_t retryFramesLeft;     // SEEK retry after 1 s of output
        int64_t passIdx;
        int wrapCountPending;
        int64_t originAbs;
        double sumRN, sumIdone, owed, consumed;
        int64_t fadeLeft, fadeLen;
        double lastRatio;
        int passesAtEnd;
        StartKind waitingKind;
        bool waitingStart;
        bool pickupPending;
        bool chasing;                // after a pickup: looking for the live target in the reserve
        int64_t chaseLanding;
        int64_t lateAtFrames;        // output frames counter when E18 fired (-1 none)
        int64_t framesOut;           // output frames produced since prepareFeed
        bool resetAfterStart;        // the eventual start comes after a RESET (fades)
        std::vector<float> zeros;
        FeedEvent events[MAX_EVENTS];
        int nEvents;
        int invViolations;
        void ev(EvType t, int64_t a = 0, int64_t b = 0, int kind = 0);
        void violate(int64_t code);

        // ---- worker (h.2) ----
        struct Job {
            JobKind kind = JobKind::NONE;
            int64_t tPass = 0;
            int64_t endAbs = INT64_MAX;
            int64_t pS = 0;
            uint64_t gen = 0;
            uint64_t seq = 0;
        };
        enum class JobStatus { DONE, FAILED, ABANDONED };
        struct JobResult {
            JobKind kind = JobKind::NONE;
            JobStatus status = JobStatus::DONE;
            uint64_t gen = 0;
            uint64_t seq = 0;
            int64_t landing = 0;     // SEEK: first sample available (pass-relative)
            bool hitEof = false;
            bool pastEnd = false;
            int64_t lDec = -1;
            double ms = 0;
        };
        Job jobs[3];
        std::atomic<int> pendingIdx;
        std::atomic<int> holdingIdx;
        JobResult result;
        std::atomic<bool> resultReady;
        int outstanding;             // audio thread: posted, result not consumed
        int outstandingKind[4];
        std::atomic<uint64_t> gen;
        std::atomic<int64_t> liveTarget;
        std::atomic<bool> workerQuit;
        std::atomic<int> failNext;
        std::atomic<int> clearsOutsideWorker;
        std::atomic<int> seekRetries;
        std::atomic<int64_t> lastSeekLead;
        bool inWorker;               // written by the worker thread only
        std::function<void(JobKind, int)> stepHook;
        std::thread workerThread;
        sem_t workerSem;
        bool semInit;

        // ---- the reserve (1amfwm7qc8k) ----
        DecodedReserve reserve;
        size_t wakeFrames;                       // free frames that wake the worker
        // the worker's own
        bool fillActive;                         // a piece is open or was closed in order: go on from there
        bool fillClosed;                         // the last piece is closed: back to the start of the file
        bool fillSawFull;                        // it has been full since the last job
        int64_t workerLDec;                      // the decoded length as the worker knows it (seconds before it is heard)
        double slowestReadMs, slowWarnedMs;
        // between the two
        std::atomic<int64_t> fillPeriod{0};      // cut every piece here; 0: at the end of the file
        std::atomic<bool> fillMayWrap{true};
        enum { FILL_NOTHING, FILL_FRAMES, FILL_PASSES };
        std::atomic<int> fillNeed{FILL_NOTHING}; // what the sleeping worker waits for
        std::atomic<bool> failRead{false};      // test hook
        std::atomic<bool> workerIdle{false};
        std::atomic<unsigned> nudges{0};
        std::atomic<bool> inRead{false};         // inside a read or a seek of the file
        std::atomic<bool> atWrap{false};
        std::atomic<int> fillBudget{-1};         // test hooks
        std::atomic<bool> wrapHeld{false};
        std::function<void()> readHook;
        struct ReadMark {                        // around every read and seek of the file
            AudioFstream& a;
            double t0;
            explicit ReadMark(AudioFstream& s);
            ~ReadMark();
        };
        bool interrupted() const;
        bool fillStep();
        void runFill();
        bool fillWanted() const;
        size_t framesAhead() const;
        void openPiece(int64_t first);
        void closePiece(DecodedReserve::End why);
        void warnSlowRead();
        void wakeWorker();
        void nudgeWorker();
        void advanceRing();                      // audio thread: LEAVING -> NEXT -> HEAD
        void chaseTarget(size_t frames, const LiveCtx& ctx);
        void handoverLate(const LiveCtx& ctx, bool newPeriod = false);

        void post(JobKind k, int64_t tPass = 0);
        void workerLoop();
        void runPendingJobs();
        void runJob(const Job& j);
        bool stepOk(const Job& j, int step);
        void publishResult(const JobResult& r);
        bool midFileSeek(const Job& j, JobResult& r);
        void clearSoxr();
        void stopWorker();
        void resetFeedState();

        // ---- audio-thread helpers ----
        // startPadded / startAtZero: a clean start at sample 0 is possible now (HOLD,
        // soxr pristine, the decoder at H, no SEEK or RESET outstanding, sample 0 a
        // cache start)
        bool cleanZeroStartPossible() const;
        // evTarget: the target the start event reports (the padded start: the
        // period's negative target; the snap: its positive one); pad: the zero
        // frames before soxr's output
        void beginOutput(int64_t t, int64_t tPass, Feed src, StartKind kind, bool clean,
                         int64_t evTarget = INT64_MIN, int64_t pad = 0);
        void finishCancel();
        int64_t padFrames;           // selfgate: zero frames before soxr's output, next process()
        bool cancelFadingFlag;
        int64_t cancelFadeLeft, cancelFadeLen;
        int64_t soundFrames;         // content output frames since the last start
        void enterPastEnd(bool drain);
        void onE12orE13();
        void pickup(const LiveCtx& ctx, const JobResult& r);
        bool feedInput(const float*& ptr, size_t& avail, const LiveCtx& ctx);
        void consumeInput(size_t n);
        bool cacheOnly() const;
        int64_t boundaryLimit() const;
        void calibratePosConstant();
        void checkInvariants();
        bool wrapFailed;
        int64_t fadeOutLeft, fadeOutLen;
        double drainEndContent;     // E13: absolute content index one past the last fed sample (T7-1)
        size_t lastProduced;
        int64_t shortSinceStart = 0;
        int lastCalls = 0;
        double fifoShift = 0.0;              // test hook, 0 in the player
        int feedCallsMax = FEED_CALLS_MAX;   // test hook
        size_t cutNext = 0;                  // test hook
        JobResult pendingPickup;
        void (*inputTap)(void*, const float*, size_t, int64_t, int64_t);
        void* inputTapUser;
};

#endif // AUDIOFSTREAM_H
