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

// The panel is mounted upright: 0 and 180 degrees show a portrait desktop, 90 and 270 a landscape one.
inline bool isLandscapeDeg(int32_t deg) { return deg == 90 || deg == 270; }

// Where automatic rotation wants the display, given how the tablet is held and what the display shows. Limited to
// landscape, holding the tablet upright keeps the landscape side in use, and a portrait display turns to 90 degrees.
inline int32_t autoRotationTargetDeg(int32_t orient, int32_t displayDeg, bool landscapeOnly) {
    const bool valid = orient >= 0 && orient <= 3;
    if (valid && (!landscapeOnly || isLandscapeDeg(orient * 90))) return orient * 90;
    return landscapeOnly && !isLandscapeDeg(displayDeg) ? 90 : displayDeg;
}

// A settings change cancels an automatic turn before it reaches the display.
// A manual turn still commits, so its destination counts as the visible side.
struct RotationTarget {
    int32_t deg;
    bool fromUser;

    int32_t displayForSettings(int32_t displayDeg, bool inFlight) const {
        return inFlight && fromUser ? deg : displayDeg;
    }
};

struct ImuRotationInput {
    int32_t  orient = -1;      // 0..3 = quarter turns, anything else = lying flat or unknown
    uint32_t seq = 0u;         // counts orientation changes
    uint32_t lastSeq = 0u;
    int32_t  displayDeg = 0;
    bool     autoRotate = false;
    bool     locked = false;
    bool     landscapeOnly = false;
    bool     align = false;    // at start and when the session comes back: follow the current orientation at once
};

struct ImuRotationPlan {
    bool    noteOrient = false; // the panel's copy of the orientation is out of date
    int32_t rotateToDeg = -1;   // -1 = leave the display alone
};

// The display follows the tablet when the tablet is turned. Between turns it stays where the user put it by hand.
// Limited to landscape, a portrait display that the user chose also stays when the tablet is turned upright; it is only
// corrected on align and on the first orientation, which comes later than the start when the sensors were not ready.
inline ImuRotationPlan planImuRotation(const ImuRotationInput &in) {
    ImuRotationPlan out;
    const int32_t target = autoRotationTargetDeg(in.orient, in.displayDeg, in.landscapeOnly);
    const bool turned = in.seq != 0u && in.seq != in.lastSeq;
    const bool align = in.align || (turned && in.lastSeq == 0u);
    const bool heldLandscape = in.orient >= 0 && in.orient <= 3 && isLandscapeDeg(in.orient * 90);
    const bool follow = in.autoRotate && !in.locked && target != in.displayDeg &&
                        (!in.landscapeOnly || heldLandscape || align);
    out.noteOrient = turned || (align && follow);
    if (out.noteOrient && follow) out.rotateToDeg = target;
    return out;
}

// A new contact during the release interval starts another hold. The display
// server needs the final button-up in the same coordinate space as the drag.
struct RotationInput {
    bool down = false;
    uint64_t resumeMs = 0;

    uint32_t waitMs(bool active, uint64_t nowMs) {
        if (down && !active) resumeMs = nowMs + 150u;
        down = active;
        if (active) return 75u;
        return nowMs < resumeMs ? static_cast<uint32_t>(resumeMs - nowMs) : 0u;
    }
};

// An automatic turn stays pending through the animation so a newer orientation,
// a manual choice or the rotation lock can supersede it before the display moves.
struct RotationQueue {
    int32_t pendingDeg = -1;
    bool    pendingFromUser = false;
    bool    animated = false;

    void put(int32_t deg, bool fromUser, bool animate = true) {
        if (pendingFromUser && !fromUser) return;
        pendingDeg = deg;
        pendingFromUser = fromUser;
        animated = animate;
    }

    void cancelAutomatic() {
        if (!pendingFromUser) pendingDeg = -1;
    }

    int32_t target(int32_t displayDeg, bool autoRotate, bool locked, bool landscapeOnly) const {
        if (pendingDeg < 0 || pendingDeg == displayDeg) return -1;
        return (pendingFromUser || (autoRotate && !locked && (!landscapeOnly || isLandscapeDeg(pendingDeg)))) ? pendingDeg : -1;
    }

    int32_t take(int32_t displayDeg, bool autoRotate, bool locked, bool landscapeOnly) {
        const int32_t deg = target(displayDeg, autoRotate, locked, landscapeOnly);
        *this = {};
        return deg;
    }
};

// Double-tap-and-drag of trackpad mode. Only the control center's own value counts. macOS keeps "Dragging" of
// com.apple.AppleMultitouchTrackpad for trackpads that can be pressed to drag and stores 0 there by default; the panel
// cannot be pressed, so that value would leave it no way to drag.
inline bool trackpadTapDrag(bool panelValueStored, bool panelValue) { return panelValueStored ? panelValue : true; }

// A panel reset leaves macOS preferences and live orientation data intact.
template <typename Config>
inline Config touchDefaultsKeepingDisplay(const Config &current, const Config &defaults) {
    Config out = current;
    out.enableTapDrag = defaults.enableTapDrag;
    out.enableEdgeFilter = defaults.enableEdgeFilter;
    out.enableFourFingerToggle = defaults.enableFourFingerToggle;
    out.fourFingerSingleTapToggle = defaults.fourFingerSingleTapToggle;
    return out;
}

// Reasons to stop background sampling. They overlap: the screen also sleeps and wakes while another session, such as
// the lock screen, is in front.
struct SamplingPause {
    bool screenAsleep = false;
    bool sessionInactive = false;

    bool paused() const { return screenAsleep || sessionInactive; }
};

} // namespace opd_panel
