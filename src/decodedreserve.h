// SPDX-FileCopyrightText: 2026 Stagelab Coop SCCL
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileContributor: Ion Reguera <ion@stagelab.coop>
//
// The reserve of decoded sound (1amfwm7qc8k + 1amfwm7fe42): a ring of interleaved
// float frames and a short list of the pieces they belong to. One thread writes
// (the worker), one reads (the JACK callback): no locks, no allocation after
// allocate(). A piece is the sound of one pass of the file after the head; when
// it is closed it says why.
//
// reset() is the writer's, and only while the reader keeps its hands off: the
// callback's state "out of use", from the moment a SEEK or RESET is posted until
// its result is taken. Those two hand-overs carry the ordering for it.
#ifndef DECODEDRESERVE_H
#define DECODEDRESERVE_H

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

class DecodedReserve
{
    public:
        // Why a piece ends where it does
        enum class End : int {
            OPEN,           // more may come
            FILE_END,       // the end of the file: the decoded length is where it ends
            CUT,            // the loop period
            READ_ERROR,     // the file could not be read further
            NO_NEXT         // no sound at all: the way back to the start of the file failed
        };
        static constexpr unsigned PIECES = 64;

        // Not with a reader or a writer at work. The memory is touched here.
        void allocate(size_t frames, unsigned channels)
        {
            ch = channels ? channels : 1;
            cap = frames;
            buf.assign(cap * ch, 0.0f);
            reset();
        }
        size_t capacity() const { return cap; }
        size_t bytes() const { return buf.size() * sizeof(float); }

        // ---- the writer ----
        void reset()
        {
            wr.store(0, std::memory_order_relaxed);
            rd.store(0, std::memory_order_relaxed);
            opened.store(0, std::memory_order_relaxed);
            left.store(0, std::memory_order_relaxed);
        }
        // Frames that fit now, and places in the list. (Also asked by the reader: it
        // gets a number that is a moment old.)
        size_t freeFrames() const
        {
            return cap - (size_t)(wr.load(std::memory_order_acquire) - rd.load(std::memory_order_acquire));
        }
        unsigned freePieces() const
        {
            return PIECES - (unsigned)(opened.load(std::memory_order_acquire) - left.load(std::memory_order_acquire));
        }
        // A new piece whose first frame is the file's frame `first`. False: the list is full.
        bool open(int64_t first)
        {
            if (freePieces() == 0) return false;
            const uint64_t n = opened.load(std::memory_order_relaxed);
            Piece& p = list[n % PIECES];
            p.first = first;
            p.start = wr.load(std::memory_order_relaxed);
            p.written.store(0, std::memory_order_relaxed);
            p.end.store((int)End::OPEN, std::memory_order_relaxed);
            opened.store(n + 1, std::memory_order_release);
            return true;
        }
        // Adds to the piece opened last; returns the frames that fitted
        size_t write(const float* in, size_t frames)
        {
            const size_t n = std::min(frames, freeFrames());
            const uint64_t w = wr.load(std::memory_order_relaxed);
            const size_t at = (size_t)(w % std::max<size_t>(1, cap));
            const size_t one = std::min(n, cap - at);
            if (one > 0) memcpy(buf.data() + at * ch, in, one * ch * sizeof(float));
            if (n > one) memcpy(buf.data(), in + one * ch, (n - one) * ch * sizeof(float));
            wr.store(w + n, std::memory_order_release);
            Piece& p = last();
            p.written.store(p.written.load(std::memory_order_relaxed) + (int64_t)n, std::memory_order_release);
            return n;
        }
        void close(End why) { last().end.store((int)why, std::memory_order_release); }

        // ---- the reader ----
        struct Front {
            bool there = false;
            End end = End::OPEN;
            int64_t pos = 0;        // the file's frame that comes next
            int64_t upTo = 0;       // one past the last frame written
        };
        // The piece in hand. `end` is read before `written`: a closed piece is complete.
        Front front() const
        {
            Front f;
            const uint64_t n = left.load(std::memory_order_relaxed);
            if (n == opened.load(std::memory_order_acquire)) return f;
            const Piece& p = list[n % PIECES];
            f.there = true;
            f.end = (End)p.end.load(std::memory_order_acquire);
            const int64_t w = p.written.load(std::memory_order_acquire);
            f.pos = p.first + (int64_t)(rd.load(std::memory_order_relaxed) - p.start);
            f.upTo = p.first + w;
            return f;
        }
        // What can be read in one block (up to the ring's seam) of the piece in hand
        const float* peek(const Front& f, size_t& frames) const
        {
            const size_t at = (size_t)(rd.load(std::memory_order_relaxed) % std::max<size_t>(1, cap));
            frames = std::min((size_t)(f.upTo - f.pos), cap - at);
            return buf.data() + at * ch;
        }
        void take(size_t frames)
        {
            rd.store(rd.load(std::memory_order_relaxed) + frames, std::memory_order_release);
        }
        // Leaves a closed piece, read or not
        void dropFront(const Front& f)
        {
            take((size_t)(f.upTo - f.pos));
            left.store(left.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        }

    private:
        struct Piece {
            int64_t first = 0;
            uint64_t start = 0;                 // ring frame of its first sample
            std::atomic<int64_t> written{0};
            std::atomic<int> end{0};
        };
        Piece& last() { return list[(opened.load(std::memory_order_relaxed) - 1) % PIECES]; }

        std::vector<float> buf;
        size_t cap = 0;
        unsigned ch = 1;
        Piece list[PIECES];
        std::atomic<uint64_t> wr{0}, rd{0};         // frames written and read since reset()
        std::atomic<uint64_t> opened{0}, left{0};   // pieces opened and left since reset()
};

#endif // DECODEDRESERVE_H
