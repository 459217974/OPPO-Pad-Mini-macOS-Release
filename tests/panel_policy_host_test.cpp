// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for tools/tablet/OPDTouchControl/OPDPanelPolicy.h.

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

static void testRotationQueue() {
    RotationQueue q;
    CHECK(q.take(0, true, false) == -1, "nothing waiting");
    q.put(90, false);
    q.put(180, false);
    CHECK(q.take(90, true, false) == 180, "the newest request wins");
    CHECK(q.take(90, true, false) == -1, "taken once");
    q.put(90, false);
    CHECK(q.take(90, true, false) == -1, "already there");
    q.put(0, false);
    CHECK(q.take(90, true, true) == -1, "locked meanwhile");
    q.put(0, true);
    CHECK(q.take(90, false, true) == 0, "a choice by hand is always carried out");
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

int main() {
    testSamplingPause();
    testGestureGate();
    testImuRotation();
    testRotationQueue();
    if (gFailed) return 1;
    std::printf("PASS: panel_policy_host_test\n");
    return 0;
}
