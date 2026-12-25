// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// The compositor's share of the GPU's one queue (kern.opd2515.gpu_share, kern.opd2515.gpu_frame_fence; both 0 by default).
//
// Every program's jobs go through one queue in the order they are handed over, and nothing here can interrupt a job. A program that hands over many
// long jobs at once puts the compositor's next frame behind all of them. With gpu_share a program other than the compositor waits, before it hands
// over a job, until it has fewer than a few unfinished ones. With gpu_frame_fence a frame waits for the jobs that were in the queue when it was
// handed over, not for those that others added until the display looked.
#pragma once
#include <stdint.h>

namespace opd2515_gpu_share {

constexpr uint32_t kJobs     = 8u;             // a client's latest jobs that are remembered
constexpr uint32_t kAuto     = 8u;             // gpu_share: 0 off, 1..7 so many jobs, 8 by their length
constexpr uint64_t kLongNs   = 1500000ULL;     // a job from this length on is long: one at a time
constexpr uint64_t kNoJobNs  = 200000000ULL;   // a longer reading is not one job
constexpr uint64_t kDrawsNs  = 100000000ULL;   // the compositor handed over a job within this time: it is drawing
constexpr uint64_t kHoldNs   = 200000000ULL;   // the longest a submission is held; then it goes on as without gpu_share

// One client's jobs. Times are in nanoseconds. All of it is used under the client's own lock.
struct Share {
    uint32_t job[kJobs];      // fences, 0 = none
    uint64_t given[kJobs];    // when each was handed over
    uint32_t next;
    uint64_t lengthNs;        // how long one job takes, 0 = not known
    uint64_t endedNs;         // the last end that was seen
};

inline void give(Share &s, uint32_t fence, uint64_t now) {
    const uint32_t i = s.next++ % kJobs;
    s.job[i] = fence;
    s.given[i] = now;
}

// Forgets the finished jobs. Returns the number of the others and the oldest of them.
template <class Done>
inline uint32_t unfinished(Share &s, Done done, uint32_t &oldest) {
    uint32_t n = 0u;
    oldest = 0u;
    for (uint32_t i = 0u; i < kJobs; ++i) {
        if (s.job[i] == 0u) continue;
        if (done(s.job[i])) { s.job[i] = 0u; continue; }
        if (n++ == 0u || static_cast<int32_t>(s.job[i] - oldest) < 0) oldest = s.job[i];
    }
    return n;
}

// The job somebody waited for has just ended. It began when it was handed over or when the job before it ended. The compositor's jobs in between are
// counted too, so shorter readings weigh more.
inline void ended(Share &s, uint32_t fence, uint64_t now) {
    for (uint32_t i = 0u; i < kJobs && fence != 0u; ++i) {
        if (s.job[i] != fence) continue;
        const uint64_t from = s.given[i] > s.endedNs ? s.given[i] : s.endedNs, took = now > from ? now - from : 1u, was = s.lengthNs;
        if (took <= kNoJobNs) s.lengthNs = was == 0u ? took : took < was ? was - (was - took) / 4u : was + (took - was) / 32u;
        break;
    }
    s.endedNs = now;
}

// How many unfinished jobs a program may have.
inline uint32_t most(uint32_t setting, uint64_t lengthNs) {
    if (setting != kAuto) return setting;
    return lengthNs == 0u ? 2u : lengthNs >= kLongNs ? 1u : 4u;
}

// Is it a submission to hold at all? NativeMetal bounds its own queue, and a submission that has waited for a fence has given way already.
inline bool applies(uint32_t setting, bool compositor, bool nativeMetal, bool hasWaited) {
    return setting != 0u && setting <= kAuto && !compositor && !nativeMetal && !hasWaited;
}

inline bool draws(uint64_t compositorNs, uint64_t now) { return compositorNs != 0u && now - compositorNs <= kDrawsNs; }

// Does the GPU run as fast as it may? Below that more work gets a higher clock, and nobody has to wait. The step below the top counts as well.
inline bool fullSpeed(uint32_t opp, uint32_t cap) { return opp != 0u && opp + 1u >= cap; }

// The job a frame waits for. `seen` is the last one handed over when the frame was (0 = not known: everything up to `now`); `own` is the
// compositor's last one: a job of its own after the hand-over may still belong to the frame.
inline uint32_t frameFence(uint32_t now, uint32_t seen, uint32_t own) {
    if (seen == 0u || static_cast<int32_t>(now - seen) < 0) return now;
    return own != 0u && static_cast<int32_t>(own - seen) > 0 && static_cast<int32_t>(now - own) >= 0 ? own : seen;
}

} // namespace opd2515_gpu_share
