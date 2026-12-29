// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run with python3 tests/test_touch_landing.py. Only time, transport and platform callbacks are simulated.
#include "Opd2515TouchGesture.h"
#include "Opd2515KbdProto.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <vector>

namespace tt = opd2515_touch;
namespace kb = opd2515_kbd;
constexpr uint8_t kMaxContacts = tt::kMaxContacts, kMouseReportId = 2;
constexpr uint32_t kTouchReportLen = tt::kTouchReportLen, kMouseReportLen = 7;
constexpr uint32_t kTrackpadReportLen = tt::kTrackpadReportLen;
constexpr int kIOReturnSuccess = 0;
#ifndef USER_ADDR_NULL
constexpr int USER_ADDR_NULL = 0;
#endif
enum DeviceKind { kDevTouch, kDevMouse, kDevTrackpad };
struct sysctl_oid {};
struct sysctl_req { uintptr_t newptr; int value, old, error; };
static int sysctl_io_number(sysctl_req *r, int32_t old, size_t, int32_t *v, void *) {
    r->old = old;
    *v = r->value;
    return r->error;
}

static uint64_t clockMs = 1000, opd2515_ui_touch_abs, opd2515_ui_hid_abs, opd2515_last_hid_inject_us;
static uint32_t hidNowMs() { return uint32_t(clockMs); }
static uint64_t hidNowUs() { return clockMs * 1000u; }
static uint64_t mach_absolute_time() { return hidNowUs() * 1000u; }
static void absolutetime_to_nanoseconds(uint64_t n, uint64_t *p) { *p = n; }
static void IOSleep(unsigned ms) { clockMs += ms; }
static void opd2515_dpu_refresh_activity() {}
static void opd2515_gov_wake_on_input(uint64_t) {}
static void reportPmUserActivity() {}
static void kbdEnqueue(int, int, int) {}
static void IOLog(const char *, ...) {}
static void sm8845_usbcon_printf(const char *, ...) {}
static void execSimGesture(int32_t) { assert(false); }

using Bytes = std::vector<uint8_t>;
static std::vector<Bytes> reports;
struct Gate {
    int rc = 0;
    int runAction(void (*)(), const uint8_t *bytes, void *len) {
        if (!rc) reports.emplace_back(bytes, bytes + reinterpret_cast<uintptr_t>(len));
        return rc;
    }
};
struct Opd2515TouchHid {
    DeviceKind kind;
    Gate *gate;
    bool stopping = false;
    int32_t lastMouseX = 0, lastMouseY = 0;
    uint8_t lastTpButtons = 0;
    tt::TouchSlotState slotState = {};
    static void submitAction() {}
#include "reports.inc"
};
static Gate gateT, gateM, gateP;
static Opd2515TouchHid touch{kDevTouch, &gateT}, mouse{kDevMouse, &gateM}, pad{kDevTrackpad, &gateP};
static Opd2515TouchHid *gTouchDev = &touch, *gMouseDev = &mouse, *gTrackpadDev = &pad;
static uint32_t gActiveMode = tt::kModeTouch, gModeSeq, gDriverMatched = 1u, gSmartZoomed;
static uint32_t gCfgSeq, gAppliedCfgSeq, gGestureNeedsTick, gTpOrphanReleases;
static tt::GestureConfig gActiveCfg = tt::defaultGestureConfig();
static tt::TouchGestureEngine gGesture;
static kb::KbdTouchSplitState gKbdTouchSplit;
static uint64_t gKbdDirectRectPacked, gKbdDirectRect2Packed, gStylusActiveAbs, opd2515_touch_capture_abs;
static uint32_t gStylusPenPalmMode = 2, gStylusCancelledTouch, gStylusMirrorActive, gStylusPalmDrops;
static constexpr uint64_t kStylusPalmRejectNs = 150000000ULL;
static uint32_t opd2515_touch_count, opd2515_touch_seq, opd2515_touch_cancel_mask, opd2515_touch_user_input;
static int32_t opd2515_touch_x[10], opd2515_touch_y[10], opd2515_touch_id[10], opd2515_touch_w[10];
static uint8_t opd2515_touch_ew[10], opd2515_touch_eh[10];
#include "policy.inc"

static void finger(uint32_t count, int x = 453, int y = 913, uint32_t cancel = 0) {
    clockMs += 8;
    opd2515_touch_count = count;
    opd2515_touch_cancel_mask = cancel;
    for (unsigned i = 0; i < count; ++i) {
        opd2515_touch_x[i] = x + 96 * int(i);
        opd2515_touch_y[i] = y;
        opd2515_touch_id[i] = i;
    }
    dispatchTouchSink(nullptr);
}
static void replay(uint8_t op, uint8_t flags, uint8_t n, int x = 453, int y = 913) {
    gExecMulti = {};
    gExecMulti.flags = flags;
    gExecMulti.n = n;
    for (int i = 0; i < n; ++i) {
        gExecMulti.ids[i] = i;
        gExecMulti.x0[i] = x + 96 * i;
        gExecMulti.y0[i] = gExecMulti.y1[i] = y;
        gExecMulti.x1[i] = x + 96 * i + 50;
    }
    execMultiPtrAction(op, 32);
}
static int countReport(int id = 2) {
    int n = 0;
    for (const auto &r : reports) n += r[0] == id;
    return n;
}
static int word(const Bytes &r, unsigned i) { return r.at(i) | r.at(i + 1) << 8; }
static void move(int x = 453, int y = 913) {
    assert(reports.size() >= 2 && reports[0][0] == 1 && reports[0].back() == 1);
    const auto &m = reports[1];
    assert(m.size() == 7 && m[0] == 2 && !m[1] && !m[6] && countReport() == 1);
    assert(word(m, 2) == x && word(m, 4) == y);
}
static void cfg(int value, int expected = 0, int error = 0) {
    auto *var = const_cast<uint32_t *>(&opd2515_touch_pointer_first);
    sysctl_req write{1, value, 0, error};
    assert(sysctlSetting(nullptr, var, 1, &write) == expected);
    sysctl_req read{0, 0, 0, 0};
    assert(sysctlSetting(nullptr, var, 1, &read) == 0);
    assert(read.old == (expected ? write.old : value));
}
static void fresh(uint32_t mode = tt::kModeTouch) {
    finger(0);
    replay(kPtrFrame, 1, 0);
    clockMs += 1000;
    tt::initGestureEngine(gGesture);
    kb::initKbdTouchSplitState(gKbdTouchSplit);
    gActiveCfg = tt::defaultGestureConfig();
    ++gCfgSeq;
    applyModeChangeInternal(mode, "host");
    reports.clear();
}

static void toggleAndContact() {
    fresh();
    assert(!opd2515_touch_pointer_first);
    cfg(2, EINVAL);
    cfg(-1, EINVAL);
    cfg(1, EIO, EIO);
    finger(1);
    cfg(1);
    finger(1, 512);
    finger(0);
    assert(countReport() == 0 && countReport(1) == 3);
    reports.clear();
    finger(1);
    for (int i = 1; i < 20; ++i) finger(1, 453 + 2 * i);
    finger(2);
    finger(1);
    finger(0);
    move();
    assert(reports.back().back() == 0 && reports.back()[1] == tt::kFlagConfidence);
    reports.clear();
    finger(2);
    finger(1);
    finger(0);
    assert(!countReport());
    reports.clear();
    finger(1);
    finger(0);
    move();
}

static void rejection() {
    fresh();
    finger(1, 453, 913, 1);
    assert(reports.empty());
    finger(1);
    finger(0);
    assert(!countReport());
    reports.clear();
    finger(1, 453, 913, 2);
    finger(0);
    assert(!countReport() && countReport(1) == 2);
    reports.clear();
    finger(1);
    finger(0, 0, 0, 1);
    move();
    assert(!reports.back()[1] && !reports.back().back());
    reports.clear();
    finger(1);
    ++opd2515_touch_seq;
    finger(0);
    ++opd2515_touch_seq;
    finger(1);
    finger(0);
    move();
    for (int caseNo = 0; caseNo < 5; ++caseNo) {
        fresh();
        gateT.rc = caseNo == 0 ? 1 : 0;
        touch.stopping = caseNo == 1;
        gTouchDev = caseNo == 2 ? nullptr : &touch;
        gDriverMatched = caseNo != 3;
        gMouseDev = caseNo == 4 ? nullptr : &mouse;
        finger(1);
        gateT.rc = 0;
        touch.stopping = false;
        gTouchDev = &touch;
        gDriverMatched = 1;
        gMouseDev = &mouse;
        finger(1);
        finger(0);
        assert(!countReport());
        reports.clear();
        finger(1);
        finger(0);
        move();
    }
}

static void edgesAndPen() {
    fresh();
    gActiveCfg.enableEdgeFilter = true;
    finger(1, 2);
    assert(reports.empty());
    finger(1, 180);
    finger(0);
    assert(!countReport() && countReport(1) > 0);
    for (int x : {40, 800, 1620}) {
        for (int y : {20, 2500}) {
            fresh();
            finger(1, x, y);
            assert(gGesture.directEdgeZone && countReport(1) == 1);
            finger(1, x, y == 20 ? 480 : 2020);
            finger(0);
            assert(!countReport());
        }
    }
    fresh();
    finger(1, 800, 2500);
    finger(1, 800, 2160);
    assert(!reports.back()[1] && !reports.back().back());
    finger(0);
    assert(!countReport());
    fresh();
    gStylusActiveAbs = mach_absolute_time();
    finger(1);
    assert(gStylusPalmDrops > 0 && reports.empty());
    IOSleep(160);
    finger(1);
    assert(!countReport());
    gStylusActiveAbs = mach_absolute_time();
    finger(0);
    IOSleep(160);
    reports.clear();
    finger(1);
    finger(0);
    move();
    gStylusActiveAbs = 0;
    fresh();
    gStylusPenPalmMode = 0;
    gStylusMirrorActive = 1;
    finger(1);
    gStylusMirrorActive = 0;
    finger(1);
    finger(0);
    assert(!countReport());
    gStylusPenPalmMode = 2;
}

static void geometry() {
    const int expected[][2] = {{453, 913}, {1070, 680}, {1226, 1606}, {609, 1839}};
    for (int rot = 0; rot < 4; ++rot) {
        fresh();
        gActiveCfg.displayRotation = rot;
        finger(1);
        finger(0);
        move(expected[rot][0], expected[rot][1]);
        assert(word(reports[0], 3) == 453 && word(reports[0], 5) == 913);
        gKbdDirectRectPacked = kb::packDirectRect({240, 800, 453, 913});
        gKbdDirectRect2Packed = kb::packDirectRect({953, 913, 1199, 1120});
        for (int x : {453, 953}) {
            reports.clear();
            finger(1, x);
            finger(1, 740);
            finger(0);
            assert(!countReport() && countReport(1) == 3);
        }
        gKbdDirectRectPacked = gKbdDirectRect2Packed = 0;
    }
}

static void modesAndReplay() {
    for (auto mode : {tt::kModeMouse, tt::kModeBoth}) {
        fresh(mode);
        finger(1);
        finger(0);
        assert(countReport() == 2 && countReport(1) == (mode == tt::kModeBoth ? 2 : 0));
        assert(reports.back()[1] == 0 && reports[mode == tt::kModeBoth ? 1 : 0][1] == 1);
    }
    fresh(tt::kModeTrackpad);
    finger(1);
    finger(1, 610);
    applyModeChangeInternal(tt::kModeTouch, "host");
    finger(1);
    finger(0);
    assert(!countReport());
    reports.clear();
    finger(1);
    finger(0);
    move();
    const PtrAction tap{kPtrTap, 453, 913, 0, 0, 0, 0, 0};
    fresh(tt::kModeTrackpad);
    gKbdDirectRect2Packed = kb::packDirectRect({300, 800, 610, 1130});
    execOnePtrAction(tap);
    assert(!countReport() && countReport(1) == 2 && !countReport(5));
    gKbdDirectRect2Packed = 0;
    fresh(tt::kModeTrackpad);
    execOnePtrAction(tap);
    assert(!countReport() && !countReport(1) && countReport(5) > 0);
    fresh();
    execOnePtrAction(tap);
    assert(!countReport() && countReport(1) == 2);
    for (int flags : {0, 1}) {
        fresh();
        replay(kPtrFrame, flags, 1);
        replay(kPtrFrame, flags, 1);
        replay(kPtrFrame, flags, 0);
        assert(countReport() == flags && countReport(1) == 3);
        fresh();
        replay(kPtrMulti, flags, 1);
        assert(countReport() == flags && countReport(1) == 6 && reports.back().back() == 0);
        fresh();
        replay(kPtrMulti, flags | 2, 1);
        assert(countReport() == flags && countReport(1) == 5 && reports.back().back() == 1);
        replay(kPtrFrame, flags, 1);
        replay(kPtrFrame, flags, 0);
        assert(countReport() == flags && reports.back().back() == 0);
        fresh();
        replay(kPtrMulti, flags, 2);
        assert(!countReport());
    }
    fresh();
    finger(1);
    replay(kPtrFrame, 1, 0);
    finger(1);
    finger(0);
    move();
}

int main() {
    toggleAndContact();
    rejection();
    edgesAndPen();
    geometry();
    modesAndReplay();
    cfg(0);
    fresh();
    finger(1);
    finger(0);
    assert(countReport(1) == 2 && !countReport());
    std::puts("PASS touch landing: toggle, contacts, cancellation, edges, pen, rotation, keyboard, modes, tap/frame/multi");
}
