// SPDX-License-Identifier: BSD-2-Clause-Patent
// Automatic panel rate for ProMotion, chosen in System Settings > Displays > Refresh Rate: 60 Hz while the picture is still,
// 120 Hz otherwise. A fixed rate chosen there keeps the panel at that rate.
// Decisions only, shared by the kernel (Opd2515DpuProbe.cpp) and tests/display_host_test.cpp. All times are nanoseconds.
//
// The display mode stays as macOS set it: vsync notifications do not follow the panel, so no display reconfiguration happens.
// The panel's tearing-effect pulse alone starts the scan of a frame, and a swap is reported complete when its flush clears, at
// either rate.
#pragma once
#include <stdint.h>

namespace opd2515_refresh {

constexpr uint64_t kMs = 1000000ULL;

constexpr uint32_t kLowHz        = 60u;
constexpr uint32_t kIdleMsDefault = 1000u;
constexpr uint32_t kIdleMsMin    = 500u;
constexpr uint32_t kIdleMsMax    = 10000u;

enum Mode : uint32_t {
    kModeOff     = 0u,
    kModeOn      = 1u,
    kModeObserve = 2u, // decide and measure the gap between two frames, send nothing to the panel
};

// A run of frames counts as moving picture. A desktop that only updates a clock or a cursor stays below it.
constexpr uint64_t kFrameGapNs   = 50u * kMs;
constexpr uint32_t kFrameStreak  = 12u;

constexpr uint64_t kDropRetryNs  = 5000u * kMs;
constexpr uint64_t kRaiseRetryNs = 100u * kMs;
constexpr uint32_t kMaxFailures  = 3u;

// Two frames at 60 Hz plus a margin, so that the end of a transfer is seen at every rate.
constexpr uint32_t kGapTimeoutUs = 45000u;
constexpr uint32_t kGapPollUs    = 40u;
constexpr uint32_t kGapStaleUs   = 300u;

// The panel's own rate is read back from the frame counter after a switch.
constexpr uint64_t kVerifySettleNs = 60u * kMs;
constexpr uint64_t kVerifyWindowNs = 250u * kMs;

inline bool validIdleMs(uint32_t ms) { return ms >= kIdleMsMin && ms <= kIdleMsMax; }

struct FrameCadence {
    uint64_t lastNs = 0;
    uint32_t streak = 0;

    // Returns true when the frame belongs to moving picture.
    bool note(uint64_t nowNs) {
        const bool close = lastNs != 0u && nowNs > lastNs && nowNs - lastNs <= kFrameGapNs;
        lastNs = nowNs;
        streak = close ? (streak < kFrameStreak ? streak + 1u : streak) : 0u;
        return streak >= kFrameStreak;
    }
};

struct Policy {
    uint32_t mode = kModeOn;   // kern.opd2515.auto_refresh, on from boot; acts only while ProMotion is selected
    uint64_t idleNs = kIdleMsDefault * kMs;
    uint32_t failures = 0;     // consecutive, cleared by a confirmed switch
    bool     halted = false;   // no further drops until the setting is written again
    uint64_t dropNotBeforeNs = 0;
    uint64_t raiseNotBeforeNs = 0;
};

struct Inputs {
    uint64_t nowNs;
    uint64_t inputNs;  // latest touch, key, pen or pointer
    uint64_t framesNs; // latest frame of moving picture
    uint64_t holdNs;   // latest brightness change: it delays a drop and never causes a raise
    uint32_t selectedHz;
    uint32_t panelHz;
    bool     screenOff;
    bool     variable; // the macOS display mode is ProMotion
};

enum class Action : uint8_t { None, Drop, Raise };

struct Decision {
    Action   action;
    uint64_t wakeNs; // decide again at this time; 0 = the next event decides
};

inline uint64_t latest(uint64_t a, uint64_t b) { return a > b ? a : b; }

inline bool within(uint64_t eventNs, uint64_t nowNs, uint64_t spanNs) {
    return eventNs != 0u && (eventNs >= nowNs || nowNs - eventNs < spanNs);
}

inline Decision decide(const Policy &p, const Inputs &in) {
    const uint64_t active = latest(in.inputNs, in.framesNs);
    if (in.panelHz != in.selectedHz) {
        const bool stay = p.mode == kModeOn && in.variable && !p.halted && in.panelHz == kLowHz && in.selectedHz > kLowHz &&
                          !within(active, in.nowNs, p.idleNs);
        if (stay) return {Action::None, 0u};
        if (in.nowNs < p.raiseNotBeforeNs) return {Action::None, p.raiseNotBeforeNs};
        return {Action::Raise, 0u};
    }
    if (p.mode == kModeOff || !in.variable || p.halted || in.selectedHz <= kLowHz) return {Action::None, 0u};
    if (in.screenOff) return {Action::None, in.nowNs + p.idleNs}; // no event reports the end of a screen transition
    const uint64_t still = latest(active, in.holdNs);
    const uint64_t due = latest(still ? still + p.idleNs : 0u, p.dropNotBeforeNs);
    if (in.nowNs < due) return {Action::None, due};
    return {Action::Drop, 0u};
}

inline void noteDropFailure(Policy &p, uint64_t nowNs) {
    if (++p.failures >= kMaxFailures) p.halted = true;
    p.dropNotBeforeNs = nowNs + kDropRetryNs;
}

inline void noteRaiseFailure(Policy &p, uint64_t nowNs) {
    if (++p.failures >= kMaxFailures) p.halted = true;
    p.raiseNotBeforeNs = nowNs + (p.halted ? kDropRetryNs : kRaiseRetryNs);
}

// The end of a frame transfer: the DSI controller's stream-busy bit goes from 1 to 0. The commands sent right after it reach the
// panel between two frames. An idle bit seen without the busy bit just before says nothing about the time left.
enum class Gap : uint8_t { Edge, NeverBusy, AlwaysBusy, Missed };

// Io: uint64_t nowUs(); bool busy(); void pause(uint32_t us).
template <class Io>
inline Gap waitFrameGap(Io &io, uint32_t timeoutUs, uint32_t *waitedUs, uint64_t *lastBusyUs = nullptr) {
    const uint64_t start = io.nowUs();
    uint64_t busyAt = 0;
    bool prevBusy = false, sawBusy = false, sawIdle = false;
    for (;;) {
        const uint64_t before = io.nowUs();
        const bool busy = io.busy();
        const uint64_t now = io.nowUs();
        if (waitedUs) *waitedUs = static_cast<uint32_t>(now - start);
        if (busy) {
            sawBusy = prevBusy = true;
            busyAt = before;
            if (lastBusyUs) *lastBusyUs = before;
        } else {
            sawIdle = true;
            // A long pause between the two samples (the thread was preempted) hides when the transfer ended.
            if (prevBusy && now - busyAt <= kGapStaleUs) return Gap::Edge;
            prevBusy = false;
        }
        if (now - start >= timeoutUs) return !sawBusy ? Gap::NeverBusy : (!sawIdle ? Gap::AlwaysBusy : Gap::Missed);
        io.pause(kGapPollUs);
    }
}

// Triggers a prepared transfer at the end of a frame transfer. The wait can be preempted; the last look at the stream and the
// trigger cannot, and they contain no loop. Any result but Edge means that nothing was triggered.
// Io adds: void lock(); void fire(); void unlock().
template <class Io>
inline Gap fireAtGap(Io &io, uint32_t timeoutUs, uint32_t *waitedUs) {
    const uint64_t start = io.nowUs();
    for (;;) {
        const uint32_t spent = static_cast<uint32_t>(io.nowUs() - start);
        if (spent >= timeoutUs) return Gap::Missed;
        uint32_t waited = 0u;
        uint64_t busyAt = 0u;
        const Gap gap = waitFrameGap(io, timeoutUs - spent, &waited, &busyAt);
        if (waitedUs) *waitedUs = spent + waited;
        if (gap != Gap::Edge) return spent ? Gap::Missed : gap;
        io.lock();
        const bool fresh = !io.busy() && io.nowUs() - busyAt <= kGapStaleUs;
        if (fresh) io.fire();
        io.unlock();
        if (fresh) return Gap::Edge;
    }
}

// Whether the commands were finished before the next frame transfer started. Sampled while they are sent, because the stream is
// idle again when a thread that lost the processor for a whole frame looks only at the end.
struct FrameWatch {
    bool late = false;   // a command was still to be finished after the next frame transfer had started
    bool unsure = false; // the frame transfer and the completion both happened between two samples

    void sample(bool finished, bool frameStarted) {
        if (!frameStarted) return;
        if (finished) unsure = true;
        else late = true;
    }
};

// Called right after an edge: the time until the next transfer starts, or 0 when none starts before the timeout.
template <class Io>
inline uint32_t measureGapUs(Io &io, uint32_t timeoutUs) {
    const uint64_t start = io.nowUs();
    for (;;) {
        const uint64_t spent = io.nowUs() - start;
        if (io.busy()) return static_cast<uint32_t>(spent ? spent : 1u);
        if (spent >= timeoutUs) return 0u;
        io.pause(kGapPollUs);
    }
}

// The panel mode that a frame count over a time matches, 0 when none does.
inline uint32_t measuredMode(uint32_t frames, uint64_t ns) {
    if (ns == 0u) return 0u;
    const uint64_t hz = (static_cast<uint64_t>(frames) * 1000000000ULL + ns / 2u) / ns;
    static constexpr uint32_t kModes[] = {60u, 90u, 120u, 144u};
    uint32_t best = 0u;
    uint64_t bestErr = 11u;
    for (uint32_t m : kModes) {
        const uint64_t err = hz > m ? hz - m : m - hz;
        if (err < bestErr) { best = m; bestErr = err; }
    }
    return best;
}

} // namespace opd2515_refresh
