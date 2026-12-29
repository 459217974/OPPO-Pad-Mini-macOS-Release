// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the panel worker against a single XNU THREAD_CALL_OPTIONS_ONCE call, with time in ns.
#include "Opd2515RefreshPolicy.h"
#include <cassert>
#include <initializer_list>

using namespace opd2515_refresh;
using thread_call_param_t = void *;
static constexpr int gDsiLock = 1, gRefreshCall = 2;
static Policy gRefresh;
static struct { unsigned stage; uint64_t atNs; } gRefreshVerify;
static uint32_t gRefreshLow, gFpsCur, gFpsSelected, gFpsVariable;
static uint64_t opd2515_ui_touch_abs, opd2515_ui_hid_abs, gRefreshFramesNs, gRefreshHoldNs;
static bool gPanelAsleep, locked, pending;
static uint64_t now, deadline;
static unsigned raises, drops;

static void IOLockLock(int) { assert(!locked); locked = true; }
static void IOLockUnlock(int) { assert(locked); locked = false; }
static uint64_t nowNs() { return now; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
static void stepRefreshVerifyLocked() {
    assert(locked);
    if (now >= gRefreshVerify.atNs) gRefreshVerify = {};
}
static void raiseRefreshLocked(const Inputs &in) {
    assert(locked && !gPanelAsleep);
    ++raises;
    gFpsCur = in.selectedHz;
    gRefreshLow = 0;
}
static void dropRefreshLocked() {
    assert(locked && !gPanelAsleep);
    ++drops;
    gFpsCur = kLowHz;
    gRefreshLow = 1;
}

// While the worker runs, each submission replaces the deadline. Zero means immediate.
static void thread_call_enter(int call) {
    assert(call == gRefreshCall);
    pending = true;
    deadline = 0;
}

REFRESH_KICK

static uint64_t absToNs(uint64_t t) { return t; }
static int opd2515_buttons_is_screen_off() { return 0; }
static struct { bool live; } gDir = {true};

REFRESH_INPUTS

REFRESH_ACTIVITY

enum class Event { None, Input, Frames, Disable, ShorterIdle };
static Event event;
static uint64_t pauseNs;
static bool afterArm;

static void submit() {
    switch (event) {
        case Event::Input: opd2515_ui_hid_abs = now; opd2515_dpu_refresh_activity(); break;
        case Event::Frames: gRefreshFramesNs = now; opd2515_dpu_refresh_activity(); break;
        case Event::Disable: gRefresh.mode = kModeOff; kickRefresh(); break;
        case Event::ShorterIdle: gRefresh.idleNs = kIdleMsMin * kMs; kickRefresh(); break;
        case Event::None: return;
    }
    event = Event::None;
    now += pauseNs;
}

static bool thread_call_enter_delayed(int call, uint64_t at) {
    assert(call == gRefreshCall && !locked);
    if (!afterArm) submit();
    const bool wasPending = pending;
    pending = true;
    deadline = at;
    if (afterArm) submit();
    return wasPending;
}

REFRESH_WORK

static void run() {
    pending = false;
    deadline = 0;
    refreshWork(nullptr, nullptr);
    assert(!locked && event == Event::None);
}

static void reset(Event e) {
    now = 20000 * kMs;
    pauseNs = 30 * kMs;
    event = e;
    gPanelAsleep = afterArm = false;
    gRefresh = {};
    gFpsCur = kLowHz;
    gFpsSelected = 120;
    gRefreshLow = gFpsVariable = 1;
    opd2515_ui_touch_abs = opd2515_ui_hid_abs = gRefreshFramesNs = gRefreshHoldNs = 0;
    gRefreshVerify = {2, now + kVerifyWindowNs};
    raises = drops = 0;
}

int main() {
    for (const auto e : {Event::Input, Event::Frames, Event::Disable}) {
        for (bool after : {false, true}) {
            for (uint64_t window : {kVerifySettleNs, kVerifyWindowNs}) {
                for (uint64_t gap = 0; gap < window; gap += kMs) {
                    reset(e);
                    afterArm = after;
                    pauseNs = gap;
                    gRefreshVerify.atNs = now + window;
                    run();
                    assert(pending && deadline == 0 && !raises);
                    run();
                    assert(raises == 1 && pending && deadline == gRefreshVerify.atNs);
                }
            }
        }
    }
    reset(Event::ShorterIdle);
    gRefreshVerify = {};
    gFpsCur = gFpsSelected;
    gRefreshLow = 0;
    gRefresh.idleNs = kIdleMsMax * kMs;
    opd2515_ui_hid_abs = now - 1000 * kMs;
    run();
    assert(pending && deadline == 0 && !drops);
    run();
    assert(drops == 1 && !pending);

    reset(Event::Input);
    const uint64_t retry = now + kRaiseRetryNs;
    gRefresh.raiseNotBeforeNs = retry;
    run();
    assert(pending && deadline == 0 && !raises);
    run();
    assert(pending && deadline == retry && !raises);
    now = retry;
    run();
    assert(raises == 1);

    reset(Event::None);
    run();
    assert(pending && deadline == gRefreshVerify.atNs);
    now = deadline;
    run();
    assert(!pending && !raises && !drops);
    reset(Event::None);
    gPanelAsleep = true;
    opd2515_ui_hid_abs = now;
    run();
    assert(!pending && !raises && !drops && !gRefreshVerify.stage);
}
