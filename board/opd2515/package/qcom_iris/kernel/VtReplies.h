// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// The dfrms of a decoder session not answered yet (VtHost.cpp). Portable: tests/video_host_test.cpp.
//
// The guest takes a reply on the thread its messages arrive on (vtParavirtualizationGuestDispatchOneMessageFromHost, macOS 27.3),
// but hands a Demt to a queue. A synchronous VTDecompressionSessionDecodeFrame answered right behind its frame's Demt can so
// return before the output callback has run, with a frameRefCon that may be on the caller's stack. Its dfrm therefore waits for
// the guest's answer to the Demt.
#pragma once
#include <stdint.h>

namespace vtwire {

// Replies held for the player's pace (the guest sends the next frame only once one is answered: one at a time per thread).
constexpr unsigned MaxSyncReplies = 8;

// The caller locks.
class FrameReplies {
public:
    unsigned count() const { return count_; }
    int64_t firstFrame() const { return count_ ? replies_[0].frame : 0; }

    // A dfrm to be answered later: a synchronous one with its frame, an asynchronous one when fewer frames are out (takeOldestAsync).
    // False: no place, to be answered at once.
    bool hold(int64_t frame, uint64_t request, bool async) { return count_ < MaxSyncReplies && add(frame, request, async); }

    // A synchronous dfrm whose frame failed before it was queued, held for the Demt about to say so, if hold() has not kept it. It
    // has places of its own: this wait is only as long as the guest takes to answer the Demt.
    bool holdFailed(int64_t frame, uint64_t request) { return waits(frame) || add(frame, request, false); }

    // Whether `frame` is a synchronous dfrm's, held.
    bool waits(int64_t frame) const {
        for (unsigned i = 0; i < count_; ++i) if (!replies_[i].async && replies_[i].frame == frame) return true;
        return false;
    }

    // `frame` goes to the guest in the Demt with this request ID.
    void sent(int64_t frame, uint64_t demt) {
        for (unsigned i = 0; i < count_; ++i) if (!replies_[i].async && replies_[i].frame == frame) replies_[i].demt = demt;
    }

    // Taken off, the dfrm's request ID in `request`: the synchronous one of `frame`; the one whose Demt was answered; the
    // asynchronous one that came first.
    bool takeFrame(int64_t frame, uint64_t &request) {
        for (unsigned i = 0; i < count_; ++i) if (!replies_[i].async && replies_[i].frame == frame) return take(i, request);
        return false;
    }
    bool takeDemt(uint64_t demt, uint64_t &request) {
        for (unsigned i = 0; i < count_; ++i) if (!replies_[i].async && demt && replies_[i].demt == demt) return take(i, request);
        return false;
    }
    bool takeOldestAsync(uint64_t &request) {
        unsigned oldest = count_;
        for (unsigned i = 0; i < count_; ++i)
            if (replies_[i].async && (oldest == count_ || replies_[i].request < replies_[oldest].request)) oldest = i;
        return oldest < count_ && take(oldest, request);
    }

private:
    static constexpr unsigned Places = 2 * MaxSyncReplies;
    struct Reply { int64_t frame; uint64_t request, demt; bool async; } replies_[Places];
    unsigned count_ = 0;

    bool add(int64_t frame, uint64_t request, bool async) {
        if (count_ == Places) return false;
        replies_[count_++] = {frame, request, 0, async};
        return true;
    }
    bool take(unsigned i, uint64_t &request) {
        request = replies_[i].request;
        replies_[i] = replies_[--count_];
        return true;
    }
};

}  // namespace vtwire
