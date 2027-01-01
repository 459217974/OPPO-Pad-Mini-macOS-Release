// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for tools/tablet/OPDTouchControl/OPDPanelPolicy.h.

#include "../board/opd2515/package/Opd2515TouchGesture.h"
#include "../tools/tablet/OPDTouchControl/OPDPanelPolicy.h"

#include <cstdio>

using namespace opd_panel;

static int gFailed = 0;
#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); \
            ++gFailed;                                                         \
        }                                                                      \
    } while (0)

static void testGestureGate() {
    GestureActionGate g;
    g.attach(7u);
    CHECK(!g.take(7u, true), "a gesture from before the app started is not repeated");
    CHECK(g.take(8u, true), "the next gesture runs");
    CHECK(!g.take(8u, true), "once");
    CHECK(!g.take(9u, false), "behind the lock screen it does not run");
    CHECK(!g.take(9u, true), "nor after unlocking");
    CHECK(g.take(10u, true), "later gestures run again");

    GestureActionGate fresh;
    fresh.attach(0u);
    CHECK(fresh.take(1u, true), "the first gesture after boot runs");
}

static void testImuRotation() {
    ImuRotationInput in;
    in.orient = 0;
    in.seq = in.lastSeq = 5u;
    in.displayDeg = 90; // turned by hand
    in.autoRotate = true;
    ImuRotationPlan p = planImuRotation(in);
    CHECK(!p.noteOrient && p.rotateToDeg == -1, "a rotation by hand stays until the tablet is turned");

    in.align = true;
    p = planImuRotation(in);
    CHECK(p.noteOrient && p.rotateToDeg == 0, "start and unlock follow the current orientation");
    in.align = false;

    in.seq = 6u;
    in.orient = 3;
    p = planImuRotation(in);
    CHECK(p.noteOrient && p.rotateToDeg == 270, "turning the tablet rotates");

    in.locked = true;
    p = planImuRotation(in);
    CHECK(p.noteOrient && p.rotateToDeg == -1, "locked: noted, not rotated");
    in.locked = false;
    in.autoRotate = false;
    CHECK(planImuRotation(in).rotateToDeg == -1, "automatic rotation off");
    in.autoRotate = true;
    in.orient = -1;
    p = planImuRotation(in);
    CHECK(p.noteOrient && p.rotateToDeg == -1, "lying flat");
}

static void testLandscapeOnlyTarget() {
    // Measured on the tablet: the desktop is 1260x840 at 90 and 270 degrees and upright at 0 and 180.
    CHECK(isLandscapeDeg(90) && isLandscapeDeg(270) && !isLandscapeDeg(0) && !isLandscapeDeg(180), "landscape angles");
    for (int32_t orient = 0; orient <= 3; ++orient) {
        for (int32_t shown = 0; shown < 360; shown += 90) {
            CHECK(autoRotationTargetDeg(orient, shown, false) == orient * 90, "all four directions are followed");
            const int32_t deg = autoRotationTargetDeg(orient, shown, true);
            CHECK(deg == 90 || deg == 270, "landscape only never asks for portrait");
        }
    }
    CHECK(autoRotationTargetDeg(1, 270, true) == 90 && autoRotationTargetDeg(3, 90, true) == 270, "landscape to landscape");
    CHECK(autoRotationTargetDeg(3, 0, true) == 270, "from portrait to the side the tablet is held on");
    CHECK(autoRotationTargetDeg(0, 270, true) == 270 && autoRotationTargetDeg(2, 90, true) == 90, "held upright: kept");
    CHECK(autoRotationTargetDeg(-1, 180, true) == 90 && autoRotationTargetDeg(-1, 270, true) == 270, "lying flat");
    CHECK(autoRotationTargetDeg(-1, 180, false) == 180, "lying flat, all directions: nothing to follow");
    const RotationTarget automatic{0, false};
    CHECK(autoRotationTargetDeg(0, automatic.displayForSettings(270, true), true) == 270,
          "enabling landscape only during an automatic portrait turn keeps the displayed landscape side");
    const RotationTarget manual{270, true};
    CHECK(autoRotationTargetDeg(0, manual.displayForSettings(90, true), true) == 270,
          "a pending manual turn selects the new landscape side");
    CHECK(autoRotationTargetDeg(0, manual.displayForSettings(90, false), true) == 90,
          "a completed turn uses the actual display");
}

static void testLandscapeOnlyPlan() {
    ImuRotationInput in;
    in.autoRotate = true;
    in.landscapeOnly = true;
    in.lastSeq = 5u;
    in.seq = 6u;
    in.displayDeg = 270;
    in.orient = 0;
    ImuRotationPlan p = planImuRotation(in);
    CHECK(p.noteOrient && p.rotateToDeg == -1, "turned upright: noted, not rotated");
    in.orient = 1;
    CHECK(planImuRotation(in).rotateToDeg == 90, "turned to the other landscape side");

    in.displayDeg = 0; // chosen by hand
    in.orient = 2;
    CHECK(planImuRotation(in).rotateToDeg == -1, "portrait chosen by hand stays while the tablet is upright");
    in.orient = 3;
    CHECK(planImuRotation(in).rotateToDeg == 270, "and ends when the tablet is turned to landscape");

    in.seq = in.lastSeq;
    in.orient = 0;
    CHECK(planImuRotation(in).rotateToDeg == -1, "nothing moves between turns");
    in.align = true;
    CHECK(planImuRotation(in).rotateToDeg == 90, "start and unlock leave portrait");
    in.orient = -1;
    CHECK(planImuRotation(in).rotateToDeg == 90, "also while the direction is unknown");
    in.locked = true;
    CHECK(planImuRotation(in).rotateToDeg == -1, "the lock comes first");
    in.locked = false;
    in.autoRotate = false;
    CHECK(planImuRotation(in).rotateToDeg == -1, "automatic rotation off");
    in.autoRotate = true;
    in.displayDeg = 270;
    CHECK(planImuRotation(in).rotateToDeg == -1, "landscape already");

    in.align = false;
    in.displayDeg = 0;
    in.orient = 0;
    in.lastSeq = 0u;
    in.seq = 1u;
    CHECK(planImuRotation(in).rotateToDeg == 90, "sensors that come up after the start");
}

static void testRotationQueue() {
    RotationQueue q;
    CHECK(q.take(0, true, false, false) == -1, "nothing waiting");
    q.put(90, false);
    q.put(180, false);
    CHECK(q.take(90, true, false, false) == 180, "the newest request wins");
    CHECK(q.take(90, true, false, false) == -1, "taken once");
    q.put(90, false);
    CHECK(q.take(90, true, false, false) == -1, "already there");
    q.put(0, false);
    CHECK(q.take(90, true, true, false) == -1, "locked meanwhile");
    q.put(0, true);
    CHECK(q.take(90, false, true, false) == 0, "a choice by hand is always carried out");
    q.put(0, false);
    CHECK(q.take(90, true, false, true) == -1, "switched to landscape only meanwhile");
    q.put(270, false);
    CHECK(q.take(90, true, false, true) == 270, "landscape is still carried out");
    q.put(0, true);
    CHECK(q.take(90, true, false, true) == 0, "portrait by hand too");
}

static void testRotationDuringInput() {
    RotationInput input;
    RotationQueue q;
    CHECK(input.waitMs(false, 10) == 0, "idle rotation is immediate");
    q.put(90, false);
    CHECK(input.waitMs(true, 20) > 0, "a drag keeps the display still");
    CHECK(input.waitMs(true, 10020) > 0, "a long hold does not time out");
    q.put(180, false);
    CHECK(input.waitMs(false, 10040) == 150, "let the release reach its original display");
    CHECK(input.waitMs(false, 10189) == 1, "no early rotation");
    CHECK(input.waitMs(true, 10189) > 0, "a new finger interrupts the wait");
    CHECK(input.waitMs(false, 10200) == 150, "wait from the final release");
    CHECK(input.waitMs(false, 10350) == 0, "the display may turn");
    CHECK(q.take(270, true, false, false) == 180, "only the last orientation runs");
    CHECK(q.take(270, true, false, false) == -1, "no duplicate on retry");

    q.put(90, false);
    CHECK(q.target(270, true, false, false) == 90, "animation can start");
    CHECK(input.waitMs(true, 10425) > 0, "press during animation blocks commit");
    CHECK(input.waitMs(false, 10450) == 150, "wait after releasing in the animation");
    q.cancelAutomatic();
    CHECK(q.take(270, true, false, false) == -1, "return to the displayed side cancels a queued turn");
    q.put(90, false);
    CHECK(q.take(270, true, true, false) == -1, "lock during a drag");
    q.put(90, false);
    CHECK(q.take(270, false, false, false) == -1, "automatic rotation disabled during a drag");
    q.put(0, true, false);
    q.put(90, false);
    q.cancelAutomatic();
    CHECK(!q.animated && q.take(270, false, true, true) == 0, "manual orientation takes precedence");
    input = {};
    CHECK(input.waitMs(false, 1) == 0, "wake starts without stale contact");
}

static void testSamplingPause() {
    SamplingPause p;
    CHECK(!p.paused(), "running");
    p.sessionInactive = true; // locked
    p.screenAsleep = true;
    p.screenAsleep = false; // the lock screen lights up
    CHECK(p.paused(), "the screen waking on the lock screen does not resume the desktop's sampling");
    p.sessionInactive = false;
    CHECK(!p.paused(), "unlocked");
}

static void testTouchDefaults() {
    const opd2515_touch::GestureConfig defaults = opd2515_touch::defaultGestureConfig();
    opd2515_touch::GestureConfig c = defaults;
    c.gainNum = 30;
    c.scrollStepPx = 47u;
    c.naturalScroll = false;
    c.enableThreeFingerDrag = true;
    c.enableSwipeNav = false;
    c.enableTapDrag = false;
    c.enableFourFingerToggle = false;
    c.fourFingerSingleTapToggle = true;
    c.enableEdgeFilter = false;
    c.displayRotation = 1u;
    c.autoRotateEnable = false;
    c.rotationLocked = true;
    c.dynamicVolumeKeys = false;
    c.imuOrient = 3u;
    c.imuValid = true;
    const opd2515_touch::GestureConfig out = touchDefaultsKeepingDisplay(c, defaults);
    CHECK(out.gainNum == c.gainNum && out.scrollStepPx == c.scrollStepPx && !out.naturalScroll,
          "System Settings owns pointer speed and scrolling");
    CHECK(out.enableThreeFingerDrag && !out.enableSwipeNav, "System Settings owns gestures");
    CHECK(out.enableEdgeFilter && out.enableTapDrag && out.enableFourFingerToggle && !out.fourFingerSingleTapToggle,
          "the touchscreen controls return to their defaults");
    CHECK(!out.autoRotateEnable && out.rotationLocked && !out.dynamicVolumeKeys, "rotation and volume keys are kept");
    CHECK(out.displayRotation == 1u && out.imuOrient == 3u && out.imuValid, "the orientation in use is kept");
}

// Apple 102341: "Dragging" is an option of real trackpads, which can also be pressed to drag. macOS stores 0 there by
// default; the panel has no button, so a value the control center never stored means on.
static void testTapDragDefault() {
    CHECK(opd_panel::trackpadTapDrag(false, false), "nothing stored in the control center: double-tap-and-drag is on");
    CHECK(opd_panel::trackpadTapDrag(true, true), "switched on in the control center");
    CHECK(!opd_panel::trackpadTapDrag(true, false), "switched off in the control center");
    CHECK(opd2515_touch::defaultGestureConfig().enableTapDrag, "the driver starts with double-tap-and-drag on");
}

int main() {
    testTapDragDefault();
    testTouchDefaults();
    testSamplingPause();
    testGestureGate();
    testImuRotation();
    testLandscapeOnlyTarget();
    testLandscapeOnlyPlan();
    testRotationQueue();
    testRotationDuringInput();
    if (gFailed) return 1;
    std::printf("PASS: panel_policy_host_test\n");
    return 0;
}
