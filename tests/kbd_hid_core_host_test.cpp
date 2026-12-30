// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDKeyboardHIDCore.h, checked against the decoders the driver uses.

#include "../tools/tablet/OPDKeyboard/OPDKeyboardHIDCore.h"

#include <array>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string>
#include <vector>

using namespace opd_kbd_hid;

static void testModeReportCarriesNoSettings() {
    uint8_t pkt[opd2515_touch::kTouchCtrlReportLen];
    assert(encodeModeOnlyReport(opd2515_touch::kModeTrackpad, 7u, pkt));
    opd2515_touch::GestureConfig base = opd2515_touch::defaultGestureConfig();
    base.naturalScroll = !base.naturalScroll;
    base.scrollStepPx = 33;
    opd2515_touch::TouchControlDecoded dec = {};
    assert(opd2515_touch::decodeTouchControlReport(pkt, base, dec));
    assert(dec.applyMask == opd2515_touch::kCtrlApplyMode);
    assert(dec.mode == opd2515_touch::kModeTrackpad && dec.modeSeq == 7u);
    assert(dec.cfg.naturalScroll == base.naturalScroll && dec.cfg.scrollStepPx == 33);
    assert(!encodeModeOnlyReport(0u, 0u, pkt));
    assert(!encodeModeOnlyReport(5u, 0u, pkt));
}

static opd2515_kbd::KbdInjectDecoded decodeRect(const ScreenRect &panel, const ScreenRect &screen, int rot, bool secondary) {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen];
    encodePanelRect(panel, screen, rot, secondary, pkt);
    opd2515_kbd::KbdInjectDecoded dec = {};
    assert(opd2515_kbd::decodeKbdInjectReport(pkt, dec));
    assert(dec.op == opd2515_kbd::kKbdOpSetDirectRect);
    return dec;
}

static void testPanelRect() {
    const ScreenRect screen = {0, 0, 672, 1008};
    const ScreenRect bottomThird = {0, 0, 672, 336};
    const auto upright = decodeRect(bottomThird, screen, 0, false);
    assert(upright.rect.y0 > opd2515_touch::kPanelMaxY / 2 && upright.rect.y1 >= opd2515_touch::kPanelMaxY);
    assert(upright.rectFlags == 0u);
    const auto flipped = decodeRect(bottomThird, screen, 180, true);
    assert(flipped.rect.y0 == 0 && flipped.rect.y1 < opd2515_touch::kPanelMaxY / 2);
    assert(flipped.rectFlags == (2u | opd2515_kbd::kKbdRectFlagSecondary));

    // A second display to the left moves the origin, not the result.
    const auto shifted = decodeRect({-1000, 50, 672, 336}, {-1000, 50, 672, 1008}, 0, false);
    assert(opd2515_kbd::packDirectRect(shifted.rect) == opd2515_kbd::packDirectRect(upright.rect));

    assert(!opd2515_kbd::isDirectRectEnabled(decodeRect({0, 0, 0, 0}, screen, 90, false).rect));
    const auto clearedWing = decodeRect({0, 0, 0, 0}, screen, 90, true);
    assert(!opd2515_kbd::isDirectRectEnabled(clearedWing.rect));
    assert(clearedWing.rectFlags == opd2515_kbd::kKbdRectFlagSecondary);
    assert(!opd2515_kbd::isDirectRectEnabled(decodeRect(bottomThird, {0, 0, 0, 0}, 0, false).rect));
}

static void testExternalKeyboardFilter() {
    assert(!isExternalKeyboard(0x0627, 0x0001, "QEMU USB Keyboard"));
    assert(!isExternalKeyboard(0x00d2, 0x0580, nullptr));
    assert(!isExternalKeyboard(0x1234, 0x0001, "OPD2515 Virtual Keyboard"));
    assert(!isExternalKeyboard(0x1234, 0x0001, "oppo pencil 3"));
    assert(!isExternalKeyboard(0x16c0, 0x27db, "Karabiner DriverKit VirtualHIDKeyboard 6.0.0"));
    assert(!isExternalKeyboard(0, 0, "Karabiner DriverKit VirtualHIDKeyboard"));
    assert(!isExternalKeyboard(0x05ac, 0x029c, "Karabiner DriverKit VirtualHIDKeyboard 10.1.2"));
    assert(isExternalKeyboard(0x16c0, 0x27db, "USB Keyboard"));
    assert(isExternalKeyboard(0, 0, "Karabiner DriverKit VirtualHIDKeyboard Pro"));
    assert(isExternalKeyboard(0, 0, "Karabiner DriverKit VirtualHIDKeyboardPlus"));
    assert(isExternalKeyboard(0x05ac, 0x029c, "Magic Keyboard"));
    assert(isExternalKeyboard(0, 0, nullptr));
    assert(isExternalKeyboard(0x1234, 0x0001, "OPPO Pen"));
}

// kVK_ANSI_* codes and kCGEventFlagMask* values.
enum : uint16_t { kA = 0x00, kC = 0x08, kE = 0x0E, kOne = 0x12, kM = 0x2E, kZero = 0x1D, kSection = 0x0A,
                  kEqual = 0x18, kReturn = 0x24, kSpace = 0x31, kKeypad1 = 0x53 };
constexpr uint64_t kCapsLock = 0x10000, kShift = 0x20000, kControl = 0x40000, kOption = 0x80000,
                   kCommand = 0x100000, kNumericPad = 0x200000, kFn = 0x800000;

static void testTypingKeys() {
    int typing = 0;
    for (uint16_t code = 0; code < 256; ++code) typing += isTypingKeyDown(code, 0) ? 1 : 0;
    assert(typing == 36);
    for (uint16_t code : {kA, kC, kE, kOne, kM, kZero}) {
        assert(isTypingKeyDown(code, 0));
        assert(isTypingKeyDown(code, kShift | kCapsLock));
        for (uint64_t mod : {kControl, kOption, kCommand, kFn}) assert(!isTypingKeyDown(code, kShift | mod));
    }
    for (uint16_t code : {kSection, kEqual, kReturn, kSpace, kKeypad1}) assert(!isTypingKeyDown(code, 0));
    assert(!isTypingKeyDown(kKeypad1, kNumericPad));
}

static void testRemapperAndPhysicalKeyboard() {
    TypedKeyboards t;
    const std::string usb = keyboardIdentity(0x05ac, 0x029c, 1, 6, "USB", "physical");
    const std::string remapper = keyboardIdentity(0x05ac, 0x029c, 1, 6, "Virtual", "remapper");
    t.setRemembered({remapper});
    if (isExternalKeyboard(0x05ac, 0x029c, "Karabiner DriverKit VirtualHIDKeyboard 6.0.0")) {
        t.matched(1, remapper);
    }
    assert(!t.hasTyped() && !t.awaitsTyping() && !t.keyDown(1, kA, 0));
    assert(!t.matched(2, usb) && t.keyDown(2, kA, 0) && t.hasTyped());
    assert(t.removed(2) && !t.hasTyped());
    assert(t.matched(3, usb) && t.isTyped(3));
    assert(!t.removed(1) && t.hasTyped());
    assert(t.removed(3) && !t.hasTyped());
}

static void testTypedKeyboards() {
    const uint64_t mouse = 0x1000001a2, keyboard = 0x1000001b7, virtualKeyboard = 0x100000099;
    const std::string mouseId = keyboardIdentity(0x046d, 0xb01b, 1, 2, "Bluetooth Low Energy", "c8:1f:aa:00:00:01");
    const std::string keyboardId = keyboardIdentity(0x05ac, 0x029c, 1, 6, "Bluetooth", "a0:4e:cf:00:00:02");
    TypedKeyboards t;
    assert(!t.hasTyped() && !t.awaitsTyping());
    assert(!t.matched(mouse, mouseId));
    assert(!t.matched(keyboard, keyboardId));
    assert(!t.matched(keyboard, keyboardId));
    assert(!t.matched(0, ""));
    assert(t.count() == 2u && !t.hasTyped() && t.awaitsTyping());

    // A mouse button that sends a shortcut, a key-down that no keyboard sent and a key of the tablet's own
    // keyboard leave every device unmarked.
    assert(!t.keyDown(mouse, kC, kCommand));
    assert(!t.keyDown(mouse, kReturn, 0));
    assert(!t.keyDown(0, kA, 0));
    assert(!t.keyDown(virtualKeyboard, kA, 0));
    assert(!t.hasTyped() && t.remembered().empty());

    assert(t.keyDown(keyboard, kA, kShift) && t.hasTyped());
    assert(!t.keyDown(keyboard, kE, 0) && t.hasTyped());
    assert(t.awaitsTyping());
    assert(t.remembered().size() == 1u && t.remembered()[0] == keyboardId);

    // The mouse goes away unmarked; the keyboard that typed still counts.
    assert(!t.removed(mouse) && t.hasTyped() && !t.awaitsTyping());
    assert(!t.removed(mouse));
    assert(t.removed(keyboard) && !t.hasTyped() && t.count() == 0u);

    // The keyboard reconnects after sleep under a new registry ID and counts at once; the mouse still has to type.
    const uint64_t keyboardAgain = 0x1000002c4, mouseAgain = 0x1000002c9;
    assert(t.matched(keyboardAgain, keyboardId) && t.hasTyped() && !t.awaitsTyping());
    assert(!t.matched(mouseAgain, mouseId) && t.awaitsTyping());
    assert(t.isTyped(keyboardAgain) && !t.isTyped(mouseAgain) && !t.isTyped(keyboard));
    assert(t.removed(keyboardAgain) && !t.hasTyped());

    // A device of the same model with another serial number, or with no identity, has to type itself.
    assert(!t.matched(keyboard, keyboardIdentity(0x05ac, 0x029c, 1, 6, "Bluetooth", "a0:4e:cf:00:00:03")));
    assert(!t.matched(virtualKeyboard, ""));
    assert(!t.keyDown(keyboard, kSpace, 0) && !t.hasTyped());
    assert(t.keyDown(keyboard, kOne, 0) && t.hasTyped());
    assert(t.keyDown(virtualKeyboard, kM, 0) && t.remembered().size() == 2u);

    // A second keyboard types; the first one leaving changes nothing while the second counts.
    assert(t.keyDown(mouseAgain, kM, 0) && t.hasTyped());
    assert(!t.removed(keyboard) && t.hasTyped());
    t.clear();
    assert(!t.hasTyped() && !t.awaitsTyping() && t.count() == 0u && t.remembered().size() == 3u);
}

static void testKeyboardIdentity() {
    assert(keyboardIdentity(0, 0, 1, 6, "USB", "x").empty());
    assert(keyboardIdentity(0x05ac, 0x029c, 1, 6, nullptr, nullptr) == "05ac:029c:1:6::");
    assert(keyboardIdentity(0x046d, 0xc52b, 1, 6, "USB", "") != keyboardIdentity(0x046d, 0xc52b, 1, 2, "USB", ""));
    assert(keyboardIdentity(0x046d, 0xc52b, 1, 6, "USB", "") != keyboardIdentity(0x046d, 0xc52b, 1, 6, "Bluetooth", ""));
}

// The remembered identities survive a launch, are capped, and a remembered one that types again moves to the end.
static void testRememberedKeyboards() {
    std::vector<std::string> saved;
    for (int i = 0; i < 20; ++i) saved.push_back(keyboardIdentity(0x1000 + i, 1, 1, 6, "USB", ""));
    saved.push_back("");
    TypedKeyboards t;
    assert(!t.matched(7, saved[19]) && !t.hasTyped());
    t.setRemembered(saved);
    assert(t.remembered().size() == TypedKeyboards::kRememberedLimit && t.remembered().front() == saved[4]);
    assert(t.hasTyped() && !t.awaitsTyping());
    assert(!t.matched(8, saved[0]) && t.awaitsTyping());
    assert(!t.matched(9, saved[5]));
    assert(t.keyDown(8, kA, 0) && t.remembered().back() == saved[0] && t.remembered().front() == saved[5]);
}

// Under Secure Event Input no event tap sees keys; typing that the counter shows silences the keyboard until it goes off.
static void testSecureTyping() {
    TypedKeyboards t;
    assert(!t.setSecureTyping(true) && !t.hasTyped());
    assert(!t.setSecureTyping(false));
    const uint64_t mouse = 0x10, keyboard = 0x20;
    t.matched(mouse, "m");
    assert(t.setSecureTyping(true) && t.hasTyped());
    assert(t.setSecureTyping(false) && !t.hasTyped());
    assert(t.setSecureTyping(true));
    assert(t.removed(mouse) && !t.hasTyped());
    t.matched(keyboard, "k");
    assert(t.hasTyped() && t.keyDown(keyboard, kA, 0));
    assert(!t.setSecureTyping(false) && t.hasTyped());
    t.clear();
    t.matched(mouse, "m");
    assert(!t.hasTyped());

    SecureKeyCounter c;
    const double never = -1e9;
    // Off: nothing counts, whatever the counter does.
    assert(!c.sample(false, 100, 10.0, false, never));
    // The first sample after it goes on only takes the counter.
    assert(!c.sample(true, 100, 10.5, false, never));
    assert(!c.sample(true, 100, 11.0, false, never));
    // Keys of the on-screen keyboard: a finger on the glass, or a key sent just before.
    assert(!c.sample(true, 101, 11.5, true, never));
    assert(!c.sample(true, 102, 12.0, false, 11.9));
    // A key sent just before the earlier sample can reach the counter after it.
    assert(!c.sample(true, 103, 12.5, false, 11.8));
    assert(!c.sample(true, 103, 13.0, false, 11.8));
    // A rise that nothing on the tablet explains is typing, and stays so while Secure Event Input stays on.
    assert(c.sample(true, 104, 13.5, false, 11.8));
    assert(c.sample(true, 104, 14.0, true, 13.9));
    assert(!c.sample(false, 104, 14.5, false, never));
    assert(!c.sample(true, 110, 15.0, false, never));
    assert(!c.sample(true, 110, 15.5, false, never));
    c.reset();
    assert(!c.sample(true, 111, 16.0, false, never));
    assert(c.sample(true, 112, 16.5, false, never));
}

static void setFinger(uint8_t *report, unsigned slot, int x, int y) {
    uint8_t *s = report + 1u + slot * opd2515_touch::kTouchSlotBytes;
    s[0] = opd2515_touch::kFlagTip;
    s[2] = static_cast<uint8_t>(x);
    s[3] = static_cast<uint8_t>(x >> 8);
    s[4] = static_cast<uint8_t>(y);
    s[5] = static_cast<uint8_t>(y >> 8);
}

static TouchEdge feed(TouchEdgeTracker &t, const uint8_t *report, size_t length, int rotationDeg) {
    return t.feed(report, length, [&] { return rotationDeg; });
}

static void testTouchEdges() {
    const uint8_t none[opd2515_touch::kTouchReportLen] = {1};
    uint8_t one[opd2515_touch::kTouchReportLen] = {1};
    uint8_t two[opd2515_touch::kTouchReportLen] = {1};
    setFinger(one, 1, 0, opd2515_touch::kPanelMaxY);
    setFinger(two, 0, 100, 100);
    setFinger(two, 1, 200, 200);

    TouchEdgeTracker t;
    assert(feed(t, none, sizeof(none), 0) == TouchEdge::none);
    assert(feed(t, one, sizeof(one), 0) == TouchEdge::down);
    assert(fabs(t.normX) < 1e-9 && fabs(t.normY - 1.0) < 1e-9);
    assert(feed(t, one, sizeof(one), 0) == TouchEdge::none);
    assert(feed(t, two, sizeof(two), 0) == TouchEdge::extraDown);
    assert(feed(t, none, sizeof(none), 0) == TouchEdge::up);

    // Two fingers landing together are a gesture, not a tap.
    assert(!t.isTouched());
    assert(feed(t, two, sizeof(two), 0) == TouchEdge::none && t.isTouched());
    assert(feed(t, none, sizeof(none), 0) == TouchEdge::up && !t.isTouched());

    assert(feed(t, one, sizeof(one), 180) == TouchEdge::down);
    assert(fabs(t.normX - 1.0) < 1e-9 && fabs(t.normY) < 1e-9);
    assert(feed(t, none, 3, 0) == TouchEdge::none);
    assert(feed(t, nullptr, 44, 0) == TouchEdge::none);
}

static void testFingerJoiningOthers() {
    const uint8_t none[opd2515_touch::kTouchReportLen] = {1};
    uint8_t palm[opd2515_touch::kTouchReportLen] = {1};
    setFinger(palm, 1, 0, 0);
    uint8_t both[opd2515_touch::kTouchReportLen];
    memcpy(both, palm, sizeof(both));
    setFinger(both, 0, opd2515_touch::kPanelMaxX, opd2515_touch::kPanelMaxY);
    uint8_t four[opd2515_touch::kTouchReportLen];
    memcpy(four, both, sizeof(four));
    setFinger(four, 2, 10, 10);
    setFinger(four, 3, 20, 20);

    TouchEdgeTracker t;
    int rotationCalls = 0;
    const auto rotation = [&] { ++rotationCalls; return 0; };
    assert(t.feed(palm, sizeof(palm), rotation) == TouchEdge::down);
    assert(t.feed(both, sizeof(both), rotation) == TouchEdge::extraDown);
    assert(fabs(t.extraX - 1.0) < 1e-9 && fabs(t.extraY - 1.0) < 1e-9);
    assert(t.normX == 0.0 && t.normY == 0.0);
    assert(t.feed(both, sizeof(both), rotation) == TouchEdge::none && rotationCalls == 2);
    // The palm stays while the finger taps again.
    assert(t.feed(palm, sizeof(palm), rotation) == TouchEdge::none);
    assert(t.feed(both, sizeof(both), rotation) == TouchEdge::extraDown);
    assert(t.feed(four, sizeof(four), rotation) == TouchEdge::none);
    assert(t.feed(none, sizeof(none), rotation) == TouchEdge::up);

    // A finger whose lifting was never reported does not swallow the next touch.
    assert(t.feed(palm, sizeof(palm), rotation) == TouchEdge::down);
    t.forget();
    assert(t.feed(palm, sizeof(palm), rotation) == TouchEdge::down);
}

// The lift of a touch tells whether it was a tap: OPDFocusMonitor looks at the focus again only after one.
static void testTapTravel() {
    const uint8_t none[opd2515_touch::kTouchReportLen] = {1};
    const int slop = TouchEdgeTracker::kTapSlop;
    auto at = [](unsigned slot, int x, int y) {
        std::array<uint8_t, opd2515_touch::kTouchReportLen> r{};
        r[0] = 1;
        setFinger(r.data(), slot, x, y);
        return r;
    };
    TouchEdgeTracker t;
    const auto rotation = [] { return 0; };

    // A tap: the finger wobbles within the slop and lifts.
    auto down = at(2, 800, 1200), wobble = at(2, 800 + slop, 1200);
    assert(t.feed(down.data(), down.size(), rotation) == TouchEdge::down && !t.moved);
    assert(t.feed(wobble.data(), wobble.size(), rotation) == TouchEdge::none && !t.moved);
    assert(t.feed(none, sizeof(none), rotation) == TouchEdge::up && !t.moved);

    // A drag or a scroll: the finger travels farther, even when it comes back before lifting.
    auto far = at(2, 800, 1200 + slop + 1);
    assert(t.feed(down.data(), down.size(), rotation) == TouchEdge::down && !t.moved);
    assert(t.feed(far.data(), far.size(), rotation) == TouchEdge::none && t.moved);
    assert(t.feed(down.data(), down.size(), rotation) == TouchEdge::none && t.moved);
    assert(t.feed(none, sizeof(none), rotation) == TouchEdge::up && t.moved);

    // The next touch starts as a tap again.
    assert(t.feed(down.data(), down.size(), rotation) == TouchEdge::down && !t.moved);
    assert(t.feed(none, sizeof(none), rotation) == TouchEdge::up && !t.moved);

    // Another finger joins (the five-finger gesture begins this way), or the first one lifts before the other.
    auto both = at(2, 800, 1200);
    setFinger(both.data(), 3, 300, 300);
    auto other = at(3, 300, 300);
    assert(t.feed(down.data(), down.size(), rotation) == TouchEdge::down);
    assert(t.feed(both.data(), both.size(), rotation) == TouchEdge::extraDown && t.moved);
    assert(t.feed(none, sizeof(none), rotation) == TouchEdge::up && t.moved);
    assert(t.feed(down.data(), down.size(), rotation) == TouchEdge::down && !t.moved);
    assert(t.feed(both.data(), both.size(), rotation) == TouchEdge::extraDown);
    assert(t.feed(other.data(), other.size(), rotation) == TouchEdge::none && t.moved);
    assert(t.feed(none, sizeof(none), rotation) == TouchEdge::up && t.moved);

    // Fingers that land together.
    assert(t.feed(down.data(), down.size(), rotation) == TouchEdge::down && !t.moved);
    assert(t.feed(none, sizeof(none), rotation) == TouchEdge::up);
    assert(t.feed(both.data(), both.size(), rotation) == TouchEdge::none && t.moved);
    assert(t.feed(none, sizeof(none), rotation) == TouchEdge::up && t.moved);
}

// The password field of the login window is centered near the bottom edge, whichever way the tablet is
// held: 110 pt up on the 1260 pt tall portrait screen, 84 pt up on the 840 pt tall landscape screen.
// OPDFocusMonitor turns these positions into screen points.
static void testPasswordFieldPositionFollowsRotation() {
    const int midX = opd2515_touch::kPanelMaxX / 2, midY = opd2515_touch::kPanelMaxY / 2;
    const double maxX = opd2515_touch::kPanelMaxX, maxY = opd2515_touch::kPanelMaxY;
    const double portrait = 110.0 / 1260.0, landscape = 84.0 / 840.0;
    const struct { int rotation, x, y; double fromBottom; } cases[] = {
        {0, midX, static_cast<int>(maxY * (1.0 - portrait)), portrait},
        {90, static_cast<int>(maxX * (1.0 - landscape)), midY, landscape},
        {180, midX, static_cast<int>(maxY * portrait), portrait},
        {270, static_cast<int>(maxX * landscape), midY, landscape},
    };
    for (const auto &c : cases) {
        uint8_t report[opd2515_touch::kTouchReportLen] = {1};
        setFinger(report, 0, c.x, c.y);
        TouchEdgeTracker t;
        assert(feed(t, report, sizeof(report), c.rotation) == TouchEdge::down);
        assert(fabs(t.normX - 0.5) < 0.001 && fabs(t.normY - (1.0 - c.fromBottom)) < 0.001);
    }
}

// Each case is the bottom-right corner of the upright display.
static void testCornerFollowsRotation() {
    const int maxX = opd2515_touch::kPanelMaxX, maxY = opd2515_touch::kPanelMaxY;
    const struct { int rotation, x, y; } cases[] = {{0, maxX, maxY}, {90, maxX, 0}, {180, 0, 0}, {270, 0, maxY}};
    for (const auto &c : cases) {
        uint8_t report[opd2515_touch::kTouchReportLen] = {1};
        setFinger(report, 0, c.x, c.y);
        TouchEdgeTracker t;
        assert(feed(t, report, sizeof(report), c.rotation) == TouchEdge::down);
        assert(fabs(t.normX - 1.0) < 1e-9 && fabs(t.normY - 1.0) < 1e-9);
    }
}

int main() {
    testModeReportCarriesNoSettings();
    testPanelRect();
    testExternalKeyboardFilter();
    testTypingKeys();
    testRemapperAndPhysicalKeyboard();
    testTypedKeyboards();
    testKeyboardIdentity();
    testRememberedKeyboards();
    testSecureTyping();
    testTouchEdges();
    testFingerJoiningOthers();
    testTapTravel();
    testCornerFollowsRotation();
    testPasswordFieldPositionFollowsRotation();
    puts("PASS: kbd_hid_core_host_test");
    return 0;
}
