// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure decisions of the control center's ObjC++ bridges, compiled into the app and into tests/panel_policy_host_test.cpp.
#pragma once

#include <cstdint>

namespace opd_panel {

// The touch driver publishes the last system gesture together with a counter. The value stays in the registry, so the
// counter found when the panel attaches belongs to a gesture that is already over.
struct GestureActionGate {
    uint32_t lastSeq = 0u;

    void attach(uint32_t currentSeq) { lastSeq = currentSeq; }

    // True when the panel should carry the gesture out. A gesture seen while `mayAct` is false is dropped for good.
    bool take(uint32_t seq, bool mayAct) {
        if (seq == 0u || seq == lastSeq) return false;
        lastSeq = seq;
        return mayAct;
    }
};

struct ImuRotationInput {
    int32_t  orient = -1;      // 0..3 = quarter turns, anything else = lying flat or unknown
    uint32_t seq = 0u;         // counts orientation changes
    uint32_t lastSeq = 0u;
    int32_t  displayDeg = 0;
    bool     autoRotate = false;
    bool     locked = false;
    bool     align = false;    // at start and when the session comes back: follow the current orientation at once
};

struct ImuRotationPlan {
    bool    noteOrient = false; // the panel's copy of the orientation is out of date
    int32_t rotateToDeg = -1;   // -1 = leave the display alone
};

// The display follows the tablet when the tablet is turned. Between turns it stays where the user put it by hand.
inline ImuRotationPlan planImuRotation(const ImuRotationInput &in) {
    ImuRotationPlan out;
    const bool valid = in.orient >= 0 && in.orient <= 3;
    const bool follow = valid && in.autoRotate && !in.locked && in.orient * 90 != in.displayDeg;
    const bool turned = in.seq != 0u && in.seq != in.lastSeq;
    out.noteOrient = turned || (in.align && follow);
    if (out.noteOrient && follow) out.rotateToDeg = in.orient * 90;
    return out;
}

// One rotation runs at a time; the newest request that arrives meanwhile is carried out afterwards.
struct RotationQueue {
    int32_t pendingDeg = -1;
    bool    pendingFromUser = false;

    void put(int32_t deg, bool fromUser) {
        pendingDeg = deg;
        pendingFromUser = fromUser;
    }

    // Returns the rotation to start now, or -1. An automatic one is dropped when automatic rotation has been switched off.
    int32_t take(int32_t displayDeg, bool autoRotate, bool locked) {
        const int32_t deg = pendingDeg;
        const bool fromUser = pendingFromUser;
        pendingDeg = -1;
        pendingFromUser = false;
        if (deg < 0 || deg == displayDeg) return -1;
        return (fromUser || (autoRotate && !locked)) ? deg : -1;
    }
};

// Reasons to stop background sampling. They overlap: the screen also sleeps and wakes while another session, such as
// the lock screen, is in front.
struct SamplingPause {
    bool screenAsleep = false;
    bool sessionInactive = false;

    bool paused() const { return screenAsleep || sessionInactive; }
};

} // namespace opd_panel
