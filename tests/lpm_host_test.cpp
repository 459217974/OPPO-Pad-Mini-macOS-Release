// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host unit tests for OPD2515 B5 Deep Sleep & DDR/LLCC policy (Opd2515LpmProto.h).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "Opd2515ButtonsProto.h"
#include "Opd2515LpmProto.h"
#include "Opd2515WakeSource.h"
#include "qcom/QcomScm.h"

using namespace opd2515_lpm;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

static void testPsciOsiSelection() {
    uint64_t pops[8];
    const uint64_t now = 1000000ULL;
    const uint64_t resCl5 = 9144ULL;
    const uint64_t resSs3 = 10150ULL;
    for (int i = 0; i < 8; ++i) pops[i] = now + 20000ULL;

    // OSI disabled or mode < 2 -> always C4 (1).
    CHECK(selectPsciOsiState(3u, false, true, 0x3fu, 0xc0u, 0xffu, pops, now, resCl5, resSs3) == 1u);
    CHECK(selectPsciOsiState(1u, true,  true, 0x3fu, 0xc0u, 0xffu, pops, now, resCl5, resSs3) == 1u);

    // Partial cluster0 idle -> C4 (not last man!).
    CHECK(selectPsciOsiState(2u, true, false, 0x3fu, 0xc0u, 0x1fu, pops, now, resCl5, resSs3) == 1u);
    // All 6 Perf CPUs idle -> CL5 (2).
    CHECK(selectPsciOsiState(2u, true, false, 0x3fu, 0xc0u, 0x3fu, pops, now, resCl5, resSs3) == 2u);
    // One Perf CPU waking in 5000 us (< 9144 us) -> C4 (1).
    pops[2] = now + 5000ULL;
    CHECK(selectPsciOsiState(2u, true, false, 0x3fu, 0xc0u, 0x3fu, pops, now, resCl5, resSs3) == 1u);
    pops[2] = now + 20000ULL;

    // Cluster1 (Prime, cpu6..7) only -> CL5 when both idle, even if cluster0 awake.
    CHECK(selectPsciOsiState(2u, true, true, 0x3fu, 0xc0u, 0x40u, pops, now, resCl5, resSs3) == 1u);
    CHECK(selectPsciOsiState(2u, true, true, 0x3fu, 0xc0u, 0xc0u, pops, now, resCl5, resSs3) == 2u);

    // Incomplete cluster mask seen (e.g. only 1 prime CPU seen during boot) -> refuse CL5.
    CHECK(selectPsciOsiState(2u, true, true, 0x3fu, 0x40u, 0x40u, pops, now, resCl5, resSs3) == 1u);

    // SS3 requires mode >= 3, all 8 CPUs idle, and min_pop >= 10150 us.
    CHECK(selectPsciOsiState(3u, true, true, 0x3fu, 0xc0u, 0xc0u, pops, now, resCl5, resSs3) == 2u);
    CHECK(selectPsciOsiState(3u, true, true, 0x3fu, 0xc0u, 0xffu, pops, now, resCl5, resSs3) == 3u);
    // One Perf CPU waking in 9500 us (>= CL5, < SS3) -> drops to CL5 (2).
    pops[0] = now + 9500ULL;
    CHECK(selectPsciOsiState(3u, true, true, 0x3fu, 0xc0u, 0xffu, pops, now, resCl5, resSs3) == 2u);
}

static void testDdrFloorsAnd4cc() {
    auto d0 = clampDdrSleepPair(0u);
    CHECK(d0.mcKbps == 0u && d0.shKbps == 0u);
    auto d1 = clampDdrSleepPair(1000000u); // clamped to 2188800 MC0, 4512000 SH0
    CHECK(d1.mcKbps == kDdrMinSleepMcKbps && d1.shKbps == kDdrMinSleepShKbps);
    auto d2 = clampDdrSleepPair(8171875u);
    CHECK(d2.mcKbps == 8171875u && d2.shKbps == 8171875u);

    CHECK(!isLitDdrVoteAllowed(4800000u, 0u)); // refused before SwapEnd
    CHECK(!isLitDdrVoteAllowed(2500000u, 5u)); // refused below min LLCC OPP
    CHECK(isLitDdrVoteAllowed(4512000u, 1u));
    CHECK(isLitDdrVoteAllowed(16500000u, 1u));
    CHECK(!isLitDdrVoteAllowed(99999999u, 1u));

    // 'apss' = 0x73737061 LE
    CHECK(isPrintable4cc(0x73737061u));
    CHECK(isPrintable4cc(0x20726464u)); // 'ddr '
    CHECK(!isPrintable4cc(0u));
    CHECK(!isPrintable4cc(0xffffffffu));
    CHECK(!isPrintable4cc(0x00737061u));
    CHECK(qtimerTicksToMs(19200000ULL) == 1000ULL);
}

// A blank at 60 s, 2 s after input, on a panel that has been on for a minute. Both signals reported on at 1 s.
static BlankInput blankInput() {
    return { kIdleSystem, false, false, 2000u, 60000u, 60000u, 60000u, { 1000u, 0u }, { 1000u, 0u } };
}

template <typename Change> static BlankDecision decide(uint64_t lateMs, Change change) {
    BlankInput in = blankInput();
    in.nowMs = in.blankMs + lateMs;
    change(in);
    return blankDecide(in);
}

// Sleep from the Apple menu with the screen on: WindowServer blanks it 74 to 83 ms after macOS announced the sleep, and
// the touch driver's 45 s report of activity came 1376 ms after it in the log of upstream PR #166; macOS waits up to
// 30 s for its programs. Either one in that time called the sleep off.
static void testSleepOnItsWay() {
    for (uint64_t ms : {0ull, 46ull, 83ull, 1376ull, 30000ull, 59999ull}) {
        CHECK(sleepOnItsWay(ms));
        CHECK(!blankWakesScreen(true, false, ms));
    }
    CHECK(!sleepOnItsWay(~0ull));
    CHECK(!sleepOnItsWay(60000u));                  // an announcement that nothing came of
    CHECK(blankWakesScreen(true, false, ~0ull));     // the display timeout: woken as before
    CHECK(blankWakesScreen(true, false, 60000u));
    CHECK(!blankWakesScreen(true, true, ~0ull));     // off by the power key
    CHECK(!blankWakesScreen(false, false, ~0ull));   // `fb autowake 0`
}

static bool is(BlankDecision d, BlankAction action, BlankWhy why) { return d.action == action && d.why == why; }

static void testBlank() {
    using In = BlankInput;
    // "Turn display off" 2 s after input. Either signal is enough, before or after the blank, once the wait is over.
    CHECK(is(decide(40u, [](In &i) { i.power.offMs = 59998u; }), kBlankOff, kWhyPower));
    CHECK(is(decide(40u, [](In &i) { i.power.offMs = 60039u; }), kBlankOff, kWhyPower));
    CHECK(is(decide(40u, [](In &i) { i.display.offMs = 59980u; }), kBlankOff, kWhyDisplay));
    CHECK(is(decide(40u, [](In &i) { i.power.offMs = 59998u; i.display.offMs = 59980u; }), kBlankOff, kWhyBoth));
    CHECK(is(decide(40u, [](In &i) { i.mode = kIdleScreen; i.power.offMs = 60000u; }), kBlankOff, kWhyPower));
    // One signal alone works when the other never reported anything.
    CHECK(is(decide(40u, [](In &i) { i.power = { 1000u, 60000u }; i.display = {}; }), kBlankOff, kWhyPower));
    CHECK(is(decide(40u, [](In &i) { i.display = { 1000u, 60000u }; i.power = {}; }), kBlankOff, kWhyDisplay));
    // Nothing is decided earlier, not even with both.
    CHECK(decide(0u, [](In &i) { i.power.offMs = i.display.offMs = 59990u; }).action == kBlankWait);
    CHECK(decide(39u, [](In &i) { i.power.offMs = i.display.offMs = 59990u; }).action == kBlankWait);
    // The login window and the desktop change places: no signal, or one from an earlier display-off. The picture stays
    // while a report may still come, and the display is woken only kBlankReportMs after the blank.
    for (uint64_t late : {40ull, 1000ull, 1999ull}) {
        CHECK(decide(late, [](In &) {}).action == kBlankWait);
        CHECK(decide(late, [](In &i) { i.power = {}; i.display = {}; }).action == kBlankWait);
        CHECK(decide(late, [](In &i) { i.power.offMs = i.display.offMs = 59749u; }).action == kBlankWait);
    }
    CHECK(is(decide(2000u, [](In &) {}), kBlankWake, kWhyNoSignal));
    CHECK(is(decide(2000u, [](In &i) { i.power = {}; i.display = {}; }), kBlankWake, kWhyNoSignal));
    CHECK(is(decide(2000u, [](In &i) { i.power = { 50000u, 40000u }; i.display = { 50000u, 40000u }; }), kBlankWake, kWhyNoSignal));
    CHECK(is(decide(40u, [](In &i) { i.power.offMs = 59750u; }), kBlankOff, kWhyPower));
    CHECK(is(decide(2000u, [](In &i) { i.power.offMs = i.display.offMs = 59749u; }), kBlankWake, kWhyNoSignal));
    // A report that comes late, as when opd-unlockd is held up by a busy system: the panel goes off when it comes.
    CHECK(is(decide(600u, [](In &i) { i.display.offMs = 60550u; }), kBlankOff, kWhyDisplay));
    CHECK(is(decide(1999u, [](In &i) { i.display.offMs = 61990u; }), kBlankOff, kWhyDisplay));
    CHECK(is(decide(1999u, [](In &i) { i.power.offMs = 61990u; }), kBlankOff, kWhyPower));
    // ... and an on that comes in the wait instead keeps the picture.
    CHECK(is(decide(600u, [](In &i) { i.display.onMs = 60550u; }), kBlankKeep, kWhyOnAgain));
    // Off and on again: an on of either signal cancels the off of both, before the blank and within the wait.
    CHECK(is(decide(40u, [](In &i) { i.power = { 59900u, 59800u }; }), kBlankWake, kWhyTooSoon));
    CHECK(is(decide(40u, [](In &i) { i.power.offMs = 59800u; i.display.onMs = 59900u; }), kBlankWake, kWhyTooSoon));
    CHECK(is(decide(40u, [](In &i) { i.power = { 60010u, 60001u }; }), kBlankKeep, kWhyOnAgain));
    CHECK(is(decide(40u, [](In &i) { i.display.offMs = 59980u; i.power.onMs = 60010u; }), kBlankKeep, kWhyOnAgain));
    CHECK(is(decide(40u, [](In &i) { i.power.offMs = 59998u; i.display.onMs = 60010u; }), kBlankKeep, kWhyOnAgain));
    // An off counts only a second after an on, and not without one: a new WindowServer sets the display up.
    CHECK(is(decide(40u, [](In &i) { i.power = { 59001u, 60000u }; }), kBlankWake, kWhyTooSoon));
    CHECK(is(decide(40u, [](In &i) { i.power = { 59000u, 60000u }; }), kBlankOff, kWhyPower));
    CHECK(is(decide(40u, [](In &i) { i.power.offMs = 60000u; i.display.onMs = 59001u; }), kBlankWake, kWhyTooSoon));
    // Without an on of its own an off waits kFirstOffHoldMs: a new WindowServer sets the display up with an off and an on.
    CHECK(is(decide(40u, [](In &i) { i.power = { 0u, 60000u }; }), kBlankWait, kWhyTooSoon));
    CHECK(is(decide(999u, [](In &i) { i.power = { 0u, 60000u }; }), kBlankWait, kWhyTooSoon));
    CHECK(is(decide(1000u, [](In &i) { i.power = { 0u, 60000u }; }), kBlankOff, kWhyPower));
    CHECK(is(decide(600u, [](In &i) { i.power = { 60500u, 60000u }; }), kBlankKeep, kWhyOnAgain));
    // A new install without opd-unlockd: only WindowServer reports, maybe without ever having asked for on.
    CHECK(is(decide(40u, [](In &i) { i.power = { 0u, 60003u }; i.display = {}; }), kBlankWait, kWhyTooSoon));
    CHECK(is(decide(1003u, [](In &i) { i.power = { 0u, 60003u }; i.display = {}; }), kBlankOff, kWhyPower));
    CHECK(is(decide(40u, [](In &i) { i.power = { 1000u, 60003u }; i.display = {}; }), kBlankOff, kWhyPower));
    // An off that comes late in the wait gets its hold too, past kBlankReportMs.
    CHECK(is(decide(2500u, [](In &i) { i.power = { 0u, 61900u }; i.display = {}; }), kBlankWait, kWhyTooSoon));
    CHECK(is(decide(2900u, [](In &i) { i.power = { 0u, 61900u }; i.display = {}; }), kBlankOff, kWhyPower));
    // The first state from opd-unlockd is off: the same hold.
    CHECK(is(decide(1000u, [](In &i) { i.display = { 0u, 60000u }; i.power = {}; }), kBlankOff, kWhyDisplay));
    CHECK(is(decide(40u, [](In &i) { i.power = { 60010u, 60020u }; }), kBlankWake, kWhyTooSoon));
    // The black frame about 10 ms after the panel lit up.
    CHECK(is(decide(40u, [](In &i) { i.sinceOnMs = 999u; i.power.offMs = 60000u; }), kBlankWake, kWhyJustLit));
    CHECK(is(decide(40u, [](In &i) { i.sinceOnMs = 1000u; i.power.offMs = 60000u; }), kBlankOff, kWhyPower));
    // Mode 0 and a panel that is off never wait; the Sleep command needs no signal.
    CHECK(is(decide(0u, [](In &i) { i.mode = kIdleAwake; i.power.offMs = 60000u; }), kBlankWake, kWhyMode));
    CHECK(is(decide(0u, [](In &i) { i.mode = kIdleModes; i.sinceInputMs = 60000u; }), kBlankWake, kWhyMode));
    CHECK(is(decide(0u, [](In &i) { i.screenOff = true; i.sinceInputMs = 60000u; }), kBlankWake, kWhyPanelOff));
    // Typing on a USB or Bluetooth keyboard leaves the touch driver quiet for minutes. A blank without macOS's display-off
    // keeps the panel on, and display sleep, which comes with one, turns it off.
    CHECK(decide(0u, [](In &i) { i.sinceInputMs = i.sinceOnMs = 600000u; }).action == kBlankWait);
    CHECK(decide(40u, [](In &i) { i.sinceInputMs = i.sinceOnMs = 600000u; }).action == kBlankWait);
    CHECK(is(decide(2000u, [](In &i) { i.sinceInputMs = i.sinceOnMs = 600000u; }), kBlankWake, kWhyNoSignal));
    CHECK(is(decide(40u, [](In &i) { i.sinceInputMs = i.sinceOnMs = 600000u; i.display.offMs = 60000u; }), kBlankOff, kWhyDisplay));
    CHECK(is(decide(0u, [](In &i) { i.noGraphics = true; i.sinceInputMs = 0u; i.sinceOnMs = 1000u; }), kBlankOff, kWhySleep));
    CHECK(decide(0u, [](In &i) { i.noGraphics = true; i.sinceInputMs = 0u; i.sinceOnMs = 999u; }).action == kBlankWait);
    // Every reason has a name of its own in `pm sys status`.
    for (uint32_t a = 0; a < kWhyCount; ++a)
        for (uint32_t b = 0; b < a; ++b) CHECK(std::strcmp(blankWhyName(a), blankWhyName(b)) != 0);
    CHECK(std::strcmp(blankWhyName(kWhyCount), "?") == 0 && std::strcmp(blankWhyName(kWhyTooSoon), "off-too-close-to-on") == 0);
    CHECK(std::strcmp(blankActionName(kBlankOff), "OFF") == 0 && std::strcmp(blankActionName(kBlankWake), "relight") == 0);
}

// The two signals of macOS reach the record that the decision reads.
static void testMacSignals() {
    MacSignals s = {};
    CHECK(s.displayState == -1 && macRelights(s, false, false));
    macPowerNote(s, true, 100u);
    macPowerNote(s, false, 200u);
    CHECK(s.power.onAt == 100u && s.power.offAt == 200u && s.power.ons == 1u && s.power.offs == 1u);
    CHECK(s.display.ons == 0u && s.display.offs == 0u && s.displayState == -1);
    macDisplayNote(s, true, 300u);
    macDisplayNote(s, true, 310u); // opd-unlockd started again
    CHECK(s.display.onAt == 300u && s.display.ons == 1u && s.displayState == 1);
    macDisplayNote(s, false, 400u);
    macDisplayNote(s, false, 410u);
    CHECK(s.display.offAt == 400u && s.display.offs == 1u && s.displayState == 0);
    CHECK(s.power.onAt == 100u && s.power.offAt == 200u && s.power.ons == 1u && s.power.offs == 1u);

    // Both said off, so both have to say on, in either order.
    CHECK(!macRelights(s, false, false));
    macPowerNote(s, true, 500u); // WindowServer changes sessions behind the lock
    CHECK(!macRelights(s, false, false));
    macDisplayNote(s, true, 510u);
    CHECK(macRelights(s, false, false));
    CHECK(!macRelights(s, true, false) && !macRelights(s, false, true));
    macDisplayNote(s, false, 600u);
    macPowerNote(s, false, 610u);
    macDisplayNote(s, true, 700u);
    CHECK(!macRelights(s, false, false));
    macPowerNote(s, true, 710u);
    CHECK(macRelights(s, false, false));

    // A login where only WindowServer goes off and on: the panel went off for it and goes on again.
    macPowerNote(s, false, 5000u);
    CHECK(!macRelights(s, false, false));
    macPowerNote(s, true, 5300u);
    CHECK(macRelights(s, false, false));

    // One signal alone, when the other never reported anything.
    MacSignals power = {}, display = {};
    macPowerNote(power, false, 10u);
    macDisplayNote(display, false, 10u);
    CHECK(!macRelights(power, false, false) && !macRelights(display, false, false));
    macPowerNote(power, true, 20u);
    macDisplayNote(display, true, 20u);
    CHECK(macRelights(power, false, false) && macRelights(display, false, false));
}

// The slot the display's work loop and the decision's thread call share, run the way Opd2515ThermalPower.cpp runs it.
// Times are milliseconds on both clocks.
struct BlankRig {
    BlankSlot slot = {};
    BlankInput in = blankInput();
    uint64_t timer = 0u;          // when the decision's thread call is due, 0 when it is not
    BlankDecision last = {};
    uint32_t decisions = 0u;      // final ones

    void arm(uint64_t at) { if (blankSlotArm(slot, at)) timer = at + kBlankOffWaitMs; }
    // The work loop: a blank at `at` that keeps its picture.
    void blank(uint64_t at) {
        BlankInput b = in;
        b.blankMs = b.nowMs = at;
        CHECK(blankDecide(b).action == kBlankWait);
        arm(at);
    }
    // The thread call at `now`; `during` runs between the look and the settling, as the work loop may.
    template <typename During> void decide(uint64_t now, During during) {
        timer = 0u;
        uint32_t arms = 0u;
        const uint64_t at = blankSlotPeek(slot, &arms);
        if (at == 0u) return;
        BlankInput d = in;
        d.blankMs = at;
        d.nowMs = now;
        last = blankDecide(d);
        during();
        const uint64_t next = blankSlotSettle(slot, at, arms, last.action);
        if (last.action == kBlankWait) timer = now + kBlankOffWaitMs;
        else decisions++;
        if (next != 0u) arm(next);
    }
    void decide(uint64_t now) { decide(now, [] {}); }
    // Runs the thread call whenever it is due, until `until`.
    void runUntil(uint64_t until) { while (timer != 0u && timer <= until) decide(timer); }
};

static void testBlankSlot() {
    // WindowServer's first off, without an on of its own, 100 ms before the blank: it counts once it has stood for
    // kFirstOffHoldMs. Blanks that come in the wait, also while a look is being made, leave the first blank in the slot.
    BlankRig r;
    r.in.power = { 0u, 59900u };
    r.in.display = {};
    r.blank(60000u);
    CHECK(r.slot.at == 60000u && r.timer == 60040u);
    r.runUntil(60400u);
    CHECK(r.last.action == kBlankWait && r.last.why == kWhyTooSoon && r.slot.at == 60000u);
    r.decide(r.timer, [&] { r.blank(60420u); }); // a blank in the middle of a look that waits
    CHECK(r.last.action == kBlankWait && r.slot.at == 60000u);
    for (uint64_t t = 60500u; t < 60900u; t += 7u) r.blank(t);
    CHECK(r.slot.at == 60000u && r.slot.latest == 60899u);
    r.runUntil(61000u);
    // Off at 60900 (kFirstOffHoldMs after the off), for the first blank: with a later one in its place, the off would be
    // too far before the blank and the display woken at kBlankReportMs.
    CHECK(r.last.action == kBlankOff && r.last.why == kWhyPower && r.decisions == 1u);
    CHECK(r.slot.at == 0u && r.timer == 0u);
    BlankInput late = r.in;
    late.blankMs = 60420u;
    late.nowMs = 62420u;
    CHECK(is(blankDecide(late), kBlankWake, kWhyNoSignal));

    // A blank that comes while a final decision is being made gets one of its own.
    BlankRig k;
    k.blank(60000u);
    k.in.power.onMs = 60100u; // macOS turned its display on again
    k.decide(60140u, [&] { k.blank(60141u); });
    CHECK(k.last.action == kBlankKeep && k.decisions == 1u);
    CHECK(k.slot.at == 60141u && k.timer == 60181u);
    k.runUntil(62141u);
    CHECK(is(k.last, kBlankWake, kWhyNoSignal) && k.decisions == 2u && k.slot.at == 0u);
    // ... and one that came before the look is covered by it.
    BlankRig c;
    c.blank(60000u);
    c.blank(60020u);
    c.in.display.offMs = 60030u;
    c.decide(60040u);
    CHECK(is(c.last, kBlankOff, kWhyDisplay) && c.decisions == 1u && c.slot.at == 0u && c.timer == 0u);
    // A blank in the moment after the slot is free arms it by itself; the settling then hands nothing back twice.
    BlankRig f;
    f.blank(60000u);
    f.in.power.offMs = 60010u;
    uint32_t arms = 0u;
    const uint64_t at = blankSlotPeek(f.slot, &arms);
    uint64_t held = at;
    CHECK(__atomic_compare_exchange_n(&f.slot.at, &held, 0u, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    f.blank(60041u);
    held = 0u;
    CHECK(__atomic_compare_exchange_n(&f.slot.at, &held, at, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) == false);
    CHECK(blankSlotSettle(f.slot, at, arms, kBlankOff) == 60041u && f.slot.at == 60041u);
    CHECK(!blankSlotArm(f.slot, 60041u)); // handing it back does not schedule a second decision
}

// The panel, the system's graphics capability and the two signals, run the way Opd2515ThermalPower.cpp and
// Opd2515Buttons.cpp run them, for a panel that went off for the blank on the way into sleep.
struct PanelRig {
    uint32_t mode = kIdleSystem;
    bool off = false, asked = false, noGraphics = false, lid = false, wakeDue = false;
    uint64_t epoch = 0u, macOffEpoch = 0u;
    MacSignals mac = {};
    uint64_t now = 100000u;

    void change(bool toOff) { off = toOff; epoch++; }
    // idleScreenOff and sysSleep: opd2515_buttons_system_sleep, then idleMacOff.
    void systemSleepOff() {
        if (off) return;
        change(true);
        macOffEpoch = epoch;
        asked = true;
    }
    // The blank that follows the loss of the graphics capability.
    void blankIntoSleep() {
        if (idleBlankTurnsOff(mode, off, noGraphics, 60000u)) systemSleepOff();
        look();
    }
    // idleMacMayBeOn -> idleRelight -> opd2515_buttons_follow_mac_display(true).
    void look() {
        if (!asked || wakeDue) return;
        if (macRelights(mac, noGraphics, lid) && opd2515_buttons::macLightsPanel(off, macOffEpoch, epoch)) change(false);
    }
    void graphics(bool on) { noGraphics = !on; if (on) look(); }
    void calledOff() { look(); }      // kIOMessageSystemWillNotSleep
    void poweredOn() { look(); }      // kIOMessageSystemHasPoweredOn
    void power(bool on) { macPowerNote(mac, on, ++now); if (on) look(); }
    void display(bool on) { macDisplayNote(mac, on, ++now); if (on) look(); }
    void powerKey() { change(!off); }
    // sysScreenOn: a wake that is not dark lights the panel with a wake key, then it looks again.
    void driverWake(bool dark) {
        wakeDue = false;
        if (!dark && off) change(false);
        look();
    }
};

static void testButtonDisplay() {
    using B = ButtonDisplay;
    constexpr uint64_t key = 1000u;
    MacSignals m = {};
    CHECK(buttonDisplay(m, key, 0, 1u) == B::None);
    macDisplayNote(m, true, 10u);
    CHECK(buttonDisplay(m, key, 0, 1u) == B::None);
    macPowerNote(m, true, 11u);
    CHECK(buttonDisplay(m, 0, 0, 1u) == B::None);
    CHECK(buttonDisplay(m, key, 0, 1u) == B::RequestSleep);
    CHECK(buttonDisplay(m, key, 4999u, 1u) == B::RequestSleep);
    CHECK(buttonDisplay(m, key, 5000u, 1u) == B::None);

    // An on without a corresponding off, or a cycle from one source alone, cannot relight.
    macPowerNote(m, true, 1100u);
    macDisplayNote(m, true, 1110u);
    CHECK(buttonDisplay(m, key, 6000u, 1u) == B::None);
    macPowerNote(m, false, 1200u);
    CHECK(buttonDisplay(m, key, 3000u, 1u) == B::None);
    macPowerNote(m, true, 1300u);
    CHECK(buttonDisplay(m, key, 3100u, 1u) == B::None);
    macDisplayNote(m, false, 1400u);
    macDisplayNote(m, true, 1500u);
    CHECK(buttonDisplay(m, key, 3200u, 1u) == B::None); // disjoint intervals

    macPowerNote(m, true, 1550u); // A repeated on cannot make disjoint intervals overlap.
    CHECK(buttonDisplay(m, key, 3200u, 1u) == B::None);

    // A delayed old report cannot make a repeated on into a new rising edge.
    macPowerNote(m, true, 6u);
    macPowerNote(m, true, 1560u);
    CHECK(buttonDisplay(m, key, 3210u, 1u) == B::None);

    MacSignals stale = {};
    macPowerNote(stale, true, 300u);
    macDisplayNote(stale, true, 400u);
    macPowerNote(stale, false, 900u);
    macPowerNote(stale, false, 1100u);
    macDisplayNote(stale, false, 1200u);
    macDisplayNote(stale, true, 1600u);
    macPowerNote(stale, true, 1700u);
    CHECK(buttonDisplay(stale, key, 3500u, 1u) == B::None);
    CHECK(buttonDisplay(stale, 800u, 3500u, 1u) == B::Relight);

    for (const bool powerFirst : {false, true}) {
        for (const bool powerLast : {false, true}) {
            MacSignals s = m;
            macPowerNote(s, false, powerFirst ? 1600u : 1700u);
            macDisplayNote(s, false, powerFirst ? 1700u : 1600u);
            CHECK(buttonDisplay(s, key, 3300u, 1u) == B::None);
            if (powerLast) macDisplayNote(s, true, 1800u);
            else macPowerNote(s, true, 1800u);
            CHECK(buttonDisplay(s, key, 3400u, 1u) == B::None);
            if (powerLast) macPowerNote(s, true, 1900u);
            else macDisplayNote(s, true, 1900u);
            CHECK(buttonDisplay(s, key, 10000u, 1u) == B::Relight);
            CHECK(buttonDisplay(s, 1600u, 10000u, 1u) == B::None);
            CHECK(buttonDisplay(s, 1650u, 10000u, 1u) == B::None);
            CHECK(buttonDisplay(s, 2000u, 0, 1u) == B::RequestSleep);
            CHECK(buttonDisplay(s, 2000u, 10000u, 1u) == B::None);
            macPowerNote(s, false, 2100u);
            CHECK(buttonDisplay(s, key, 10000u, 1u) == B::None);
        }
    }

    // The first rise, rather than a late read or a repeated on, ends the shared blank.
    for (const uint64_t scale : {1ULL, 24000ULL}) {
        for (const uint64_t after : {749ULL, 750ULL, 751ULL, 3800ULL}) {
            for (const uint64_t width : {1ULL, 20ULL, 29ULL, 30ULL, 31ULL, 500ULL}) {
                MacSignals pulse = {};
                const uint64_t press = key * scale;
                const uint64_t rise = press + after * scale;
                macPowerNote(pulse, true, 1u);
                macDisplayNote(pulse, true, 2u);
                macPowerNote(pulse, false, rise - width * scale - 1);
                macDisplayNote(pulse, false, rise - width * scale);
                macPowerNote(pulse, true, rise);
                macDisplayNote(pulse, true, rise + scale);
                macPowerNote(pulse, true, rise + 2000 * scale);
                const auto expected = after >= 750u && width >= 30u ? B::Relight : B::None;
                CHECK(buttonDisplay(pulse, press, 9000u, scale) == expected);
                CHECK(buttonDisplay(pulse, press, 9000u, 0u) == B::None);
                CHECK(beginMacSignal(pulse.power));
                CHECK(buttonDisplay(pulse, press, 9000u, scale) == B::None);
                CHECK(beginMacSignal(pulse.display));
                CHECK(!beginMacSignal(pulse.power));
                endMacSignal(pulse.power);
                endMacSignal(pulse.power);
                CHECK(buttonDisplay(pulse, press, 9000u, scale) == B::None);
                endMacSignal(pulse.display);
                CHECK(buttonDisplay(pulse, press, 9000u, scale) == expected);
            }
        }
    }
}

static void testPanelAfterSleepBlank() {
    // A driver vetoes the sleep, or input of an external keyboard calls it off, before either signal said off: macOS
    // stays in a dark wake, then wakes fully.
    PanelRig v;
    v.display(true);
    v.power(true);
    v.graphics(false);
    v.blankIntoSleep();
    CHECK(v.off);
    v.calledOff();
    v.poweredOn();
    CHECK(v.off); // no graphics yet: macOS's display is off
    v.graphics(true);
    CHECK(!v.off);

    // Called off after both signals said off: the panel waits until neither does.
    PanelRig b;
    b.display(true);
    b.power(true);
    b.display(false);
    b.power(false);
    b.graphics(false);
    b.blankIntoSleep();
    CHECK(b.off);
    b.graphics(true);
    CHECK(b.off);
    b.power(true);
    CHECK(b.off);
    b.display(true);
    CHECK(!b.off);

    // idle_sleep=1: sleep from the Apple menu with the screen on, the driver's sleep does not run, an external keyboard
    // wakes the system. Neither signal changes; the graphics capability coming back lights the panel.
    PanelRig m;
    m.mode = kIdleScreen;
    m.display(true);
    m.power(true);
    m.graphics(false);
    m.blankIntoSleep();
    CHECK(m.off);
    m.graphics(true);
    CHECK(!m.off);

    // The driver's sleep, then a dark wake that a keyboard turns into a full one later.
    PanelRig d;
    d.graphics(false);
    d.blankIntoSleep();
    CHECK(d.off);
    d.wakeDue = true;
    d.poweredOn();
    d.driverWake(true);
    CHECK(d.off);
    d.graphics(true);
    CHECK(!d.off);
    // A full wake within the driver's wake: the graphics capability comes back first, sysScreenOn lights the panel.
    PanelRig w;
    w.graphics(false);
    w.blankIntoSleep();
    w.wakeDue = true;
    w.graphics(true);
    CHECK(w.off);
    w.driverWake(false);
    CHECK(!w.off);
    // The capability back while the panel goes off.
    PanelRig r;
    r.graphics(false);
    r.noGraphics = false;
    r.systemSleepOff();
    r.look();
    CHECK(!r.off);

    // What keeps it dark: a closed cover, a press of the power key, and a panel the power key had turned off before.
    PanelRig c;
    c.graphics(false);
    c.blankIntoSleep();
    c.lid = true;
    c.graphics(true);
    CHECK(c.off);
    PanelRig k;
    k.graphics(false);
    k.blankIntoSleep();
    k.powerKey();
    k.powerKey();
    CHECK(k.off);
    k.graphics(true);
    k.power(true);
    k.display(true);
    CHECK(k.off);
    PanelRig p;
    p.powerKey();
    p.graphics(false);
    p.blankIntoSleep();
    p.graphics(true);
    CHECK(p.off && !p.asked);
}

static void testFreeze() {
    CHECK(clampFreezeSec(0u) == kFreezeMinSec);
    CHECK(clampFreezeSec(30u) == 30u);
    CHECK(clampFreezeSec(100000u) == kFreezeMaxSec);

    // A short press wakes on the release; an unreadable sample changes nothing.
    FreezeKey k = {};
    CHECK(freezeKeyPoll(k, true, false) == 0u);
    CHECK(freezeKeyPoll(k, true, false) == 0u);
    CHECK(freezeKeyPoll(k, true, true) == 0u);
    CHECK(freezeKeyPoll(k, false, false) == 0u);
    CHECK(freezeKeyPoll(k, true, false) == kFreezeWakeKey);

    // Down at the freeze: not a wake until it was released and pressed again.
    k = {};
    for (int i = 0; i < 200; ++i) CHECK(freezeKeyPoll(k, true, true) == 0u);
    CHECK(freezeKeyPoll(k, true, false) == 0u);
    CHECK(freezeKeyPoll(k, true, true) == 0u);
    CHECK(freezeKeyPoll(k, true, false) == kFreezeWakeKey);

    // Held down: wakes after 3 s.
    k = {};
    CHECK(freezeKeyPoll(k, true, false) == 0u);
    for (uint32_t i = 1; i < kFreezeKeyHoldPolls; ++i) CHECK(freezeKeyPoll(k, true, true) == 0u);
    CHECK(freezeKeyPoll(k, true, true) == kFreezeWakeKey);
    // Woken by the key's interrupt: a tap that is over, and one that is still held.
    k = {};
    freezeKeyIrq(k);
    CHECK(freezeKeyPoll(k, true, false) == kFreezeWakeKey);
    k = {};
    freezeKeyIrq(k);
    CHECK(freezeKeyPoll(k, true, true) == 0u);
    CHECK(freezeKeyPoll(k, true, false) == kFreezeWakeKey);
    CHECK(kIntidSpmi0 == 778u);
    const RailVote mem[] = { { 0x50000u, 0u, 0u }, { 0x50010u, 0u, 0u } }, bus = { 0x50010u, 0u, 0u }, mmcx = { kRpmhMmcx, 0u, 0u };
    CHECK(!railAllowed(mem, 2u, false, false) && railAllowed(mem, 2u, true, false) && !railAllowed(mem, 1u, false, false));
    const uint32_t sysN = sizeof(kRailSystemSleep) / sizeof(kRailSystemSleep[0]);
    CHECK(sysN <= kRailSetMax && railAllowed(kRailSystemSleep, sysN, true, false) && !railAllowed(kRailSystemSleep, sysN, false, false));
    // A blank with the graphics capability on never turns the panel off by itself, however long the panel has been on.
    CHECK(!idleBlankTurnsOff(kIdleScreen, false, false, 600000u) && !idleBlankTurnsOff(kIdleSystem, false, false, 600000u));
    // The Sleep command right after a touch: the blank that follows the loss of the graphics capability turns the panel off.
    CHECK(idleBlankTurnsOff(kIdleSystem, false, true, 60000u) && idleBlankTurnsOff(kIdleScreen, false, true, 1000u));
    CHECK(!idleBlankTurnsOff(kIdleSystem, false, true, 999u) && !idleBlankTurnsOff(kIdleSystem, true, true, 60000u));
    CHECK(!idleBlankTurnsOff(kIdleAwake, false, true, 60000u) && !idleBlankTurnsOff(kIdleModes, false, true, 60000u));
    CHECK(railAllowed(&bus, 1u, false, false) && !railAllowed(&mmcx, 1u, true, false));
    // The display's rail: only with the display switched off, and never without a way back.
    const RailVote off = { kRpmhMmcx, 0u, kMmcxWake }, low = { kRpmhMmcx, 1u, kMmcxWake };
    CHECK(railAllowed(&off, 1u, true, true) && !railAllowed(&off, 1u, true, false) && !railAllowed(&off, 1u, false, true));
    CHECK(!railAllowed(&mmcx, 1u, true, true) && !railAllowed(&low, 1u, true, false));
    CHECK(gccGroupsAllowed(kGccAll, true, true, true) == kGccAll && gccGroupsAllowed(~0u, true, true, true) == kGccAll);
    CHECK(gccGroupsAllowed(kGccAll, false, true, true) == (kGccBus | kGccDisplay | kGccUsb | kGccGpu));
    CHECK(gccGroupsAllowed(kGccAll, true, false, true) == (kGccBus | kGccUfs | kGccUsb | kGccGpu));
    CHECK(gccGroupsAllowed(kGccPll, true, true, true) == 0u && gccGroupsAllowed(0u, true, true, true) == 0u &&
          gccGroupsAllowed(kGccAll, true, true, false) == (kGccBus | kGccUfs | kGccDisplay | kGccGpu));
    for (const GccGate &g : kGccGates) CHECK((g.offset & 3u) == 0u && g.offset < 0x100000u && g.mask != 0u && g.branch == (g.mask == 1u));
    CHECK(rscNextWakeHi(0x0000001234567890ULL) == 0x80000012u);
    CHECK(tcsCmdOffset(3u, 0u, kTcsCmdEnable) == 0xd00u + 3u * 0x2a0u + 0x2cu);
    CHECK(tcsCmdOffset(6u, 15u, kTcsCmdData) == 0xd00u + 6u * 0x2a0u + 15u * 24u + 0x3cu);

    // 1000 uAh at 4000 mV in 14.4 s = 1000 mW.
    CHECK(avgPowerMw(5001000, 5000000, 4000, 14400ULL) == 1000u);
    CHECK(avgPowerMw(5000000, 5001000, 4000, 14400ULL) == 0u);
    CHECK(avgPowerMw(5001000, 5000000, 4000, 0ULL) == 0u);
    CHECK(avgPowerMw(8000000, 0, 4500, 300000ULL) == 432000u);
}

static uint32_t railFind(const RailVote *v, uint32_t n, uint32_t addr) {
    uint32_t at = n, hits = 0u;
    for (uint32_t i = 0; i < n; ++i) if (v[i].addr == addr) { at = i; ++hits; }
    return hits <= 1u ? at : ~0u;
}

static void testDeepVotes() {
    constexpr uint32_t sysN = sizeof(kRailSystemSleep) / sizeof(kRailSystemSleep[0]);
    const RailDeep base = { false, false, false, false, false, { 0x50014u, 0x50024u, 0x5003cu }, 9u, 10u };
    RailVote v[kRailSetMax] = {};
    CHECK(railSystemSet(v, base) == sysN && memcmp(v, kRailSystemSleep, sizeof(kRailSystemSleep)) == 0); // off: the votes of an ordinary sleep
    for (uint32_t k = 0; k < 32u; ++k) {
        RailDeep d = base;
        d.on = (k & 1u) != 0u; d.buses = (k & 2u) != 0u; d.nsp2 = (k & 4u) != 0u; d.mmcx = (k & 8u) != 0u; d.kept = (k & 16u) != 0u;
        const uint32_t n = railSystemSet(v, d);
        const bool buses = d.kept || (d.on && d.buses), mmcx = d.on && d.mmcx;
        CHECK(n <= 30u && n == sysN - (d.on || d.kept ? 3u : 0u) + (buses ? 3u : 0u) + (d.on && d.nsp2 ? 1u : 0u) + (mmcx ? 1u : 0u));
        CHECK(railFind(v, n, kRpmhMmcx) == (mmcx ? n - 1u : n));      // the last one, or absent
        CHECK(railAllowed(v, n, true, true) && railAllowed(v, n, true, false) == !mmcx && !railAllowed(v, n, false, true));
        if (mmcx) CHECK(railAllowed(v, n - 1u, true, false) && v[n - 1u].sleep == 0u && v[n - 1u].wake == kMmcxWake);
        for (uint32_t i = 0; i < n; ++i) CHECK(railFind(v, n, v[i].addr) == i);
        for (uint32_t a : base.addr) CHECK((railFind(v, n, a) != n) == buses);
        for (uint32_t a : { 0x46004u, 0x46504u, 0x46604u }) CHECK(railFind(v, n, a) == n);
        for (const RailVote &s : kRailSystemSleep) {
            const uint32_t at = railFind(v, n, s.addr);
            const bool left = (d.on || d.kept) && (s.addr == 0x30060u || s.addr == 0x30090u || s.addr == 0x300d0u);
            CHECK((at == n) == left);
            if (left) CHECK(s.sleep == 0u && s.wake == 0u);
            else CHECK(v[at].sleep == s.sleep && (d.on || v[at].wake == s.wake));
        }
        if (!d.on) continue;
        CHECK(v[railFind(v, n, kRpmhCx)].wake == 9u && v[railFind(v, n, kRpmhMx)].wake == 10u);
        for (uint32_t i = 0; i < n; ++i) {     // no bus is left without a vote after the wake; MC0 and SH0 get exactly what stood
            if ((v[i].addr >> 16) != 5u) continue;
            if (v[i].addr <= 0x50004u) CHECK(v[i].wake == kRailWakeStanding);
            else CHECK((railWakeVote(v[i], nullptr, nullptr, 0u) & kBusValid) != 0u);
        }
    }
    const uint32_t addrs[] = { 0x50010u, 0x50018u }, vals[] = { 0x61234567u, kBusNone };
    CHECK(railWakeVote({ 0x50010u, kBusNone, kRailWakeOrLow }, addrs, vals, 2u) == 0x61234567u);
    CHECK(railWakeVote({ 0x50018u, kBusNone, kRailWakeOrLow }, addrs, vals, 2u) == kBusLow);
    CHECK(railWakeVote({ 0x50018u, 5u, kRailWakeStanding }, addrs, vals, 2u) == kBusNone);
    CHECK(railWakeVote({ 0x50030u, 5u, kRailWakeStanding }, addrs, vals, 2u) == 5u);
    CHECK(pcieSmReachable(0xfa22f801u) && !pcieSmReachable(0x0222f801u) && !pcieSmReachable(~0u) && !pcieSmReachable(0x80000000u) && !pcieSmReachable(0u));
}

// The registers of the RSC, and the order they were written in.
struct FakeRsc {
    static constexpr uint32_t kWords = 0x2000u / 4u;
    uint32_t reg[kWords];
    uint32_t off[512], val[512], n;
    uint32_t rd(uint32_t at) { CHECK(at / 4u < kWords); return reg[at / 4u]; }
    void wr(uint32_t at, uint32_t v) {
        CHECK(at / 4u < kWords && n < 512u);
        reg[at / 4u] = v;
        off[n] = at;
        val[n++] = v;
    }
};

static void testRailSets() {
    // rpmh-rsc.c, rpmh_rsc_reg_offset_ver_3_0: WAIT_FOR_CMPL 0x20, CMD_ENABLE 0x2c, CMD_STATUS 0x40; tcs-offset 0xd00, sleep 3..4, wake 5..6.
    constexpr uint32_t kSet = 672u;
    const auto wake = [](const RailVote &v) { return v.wake + 1u; };
    for (uint32_t n : { 1u, 16u, 17u, 28u, 30u, 32u }) {
        RailVote v[kRailSetMax];
        for (uint32_t i = 0; i < n; ++i) v[i] = { 0x50000u + 4u * i, 0x100u + i, 0x200u + i };
        const uint32_t m0 = n >= 16u ? 0xffffu : (1u << n) - 1u, m1 = n > 16u ? static_cast<uint32_t>((1ull << (n - 16u)) - 1u) : 0u;
        for (bool wait : { false, true }) {
            static FakeRsc r;
            r = {};
            for (uint32_t t = 0; t < 8u; ++t) r.reg[(0xd00u + kSet * t + 0x20u) / 4u] = 0xaaaau; // left by somebody else
            railSetsWrite(r, v, n, wait, wake);
            for (uint32_t t = 0; t < 8u; ++t) {
                const uint32_t at = 0xd00u + kSet * t, mask = (t & 1u) ? m0 : m1; // sets 3 and 5 are the first ones
                const bool ours = t >= 3u && t <= 6u;
                CHECK(r.reg[(at + 0x2cu) / 4u] == (ours ? mask : 0u));
                CHECK(r.reg[(at + 0x20u) / 4u] == (!ours || !wait ? 0xaaaau : t >= 5u ? mask : 0u));
                if (!ours) for (uint32_t i = 0; i < r.n; ++i) CHECK(r.off[i] < at || r.off[i] >= at + kSet);
            }
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t s = 0xd00u + kSet * (3u + i / 16u) + 24u * (i % 16u), w = s + 2u * kSet;
                CHECK(r.rd(s + 0x34u) == 0x10008u && r.rd(s + 0x38u) == v[i].addr && r.rd(s + 0x3cu) == v[i].sleep);
                CHECK(r.rd(w + 0x34u) == 0x10108u && r.rd(w + 0x38u) == v[i].addr && r.rd(w + 0x3cu) == v[i].wake + 1u);
            }
            // The last four writes are the enables, and nothing is enabled before.
            uint32_t enables = 0u;
            for (uint32_t i = 0; i < r.n; ++i) {
                if ((r.off[i] - 0xd00u) % kSet != 0x2cu) continue;
                CHECK(i < 4u ? r.val[i] == 0u : i >= r.n - 4u);
                ++enables;
            }
            CHECK(enables == 8u && r.n == (wait ? 14u : 8u) + 6u * n); // without `wait` its register is not touched
            uint32_t sent = 1u, done = 1u;
            railSetsSeen(r, n, &sent, &done);
            CHECK(sent == 0u && done == 0u);
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t s = 0xd00u + kSet * (3u + i / 16u) + 24u * (i % 16u) + 0x40u;
                r.reg[s / 4u] = 0x101u;
                r.reg[(s + 2u * kSet) / 4u] = i == n - 1u ? 0x101u : 0x10101u;
            }
            railSetsSeen(r, n, &sent, &done);
            const uint32_t all = n == 32u ? ~0u : (1u << n) - 1u;
            CHECK(sent == all && done == (all & ~(1u << (n - 1u))));
            railSetsOff(r, wait);
            for (uint32_t t = 3u; t <= 6u; ++t) CHECK(r.rd(0xd00u + kSet * t + 0x2cu) == 0u && r.rd(0xd00u + kSet * t + 0x20u) == (wait ? 0u : 0xaaaau));
        }
    }
}

static void testRemoteWake() {
    CHECK(remoteWake(true, false, true, true) == kRemoteLid);
    CHECK(remoteWake(true, true, false, false) == kRemoteNone);   // opened and closed again
    CHECK(remoteWake(false, false, false, true) == kRemoteCharger);
    CHECK(remoteWake(false, true, false, true) == kRemoteNone);   // charger with the cover closed
    CHECK(remoteWake(false, false, true, false) == kRemoteNone);  // unplugged
    CHECK(wakeIsDark(kAlarmNone, kRemoteNet) && wakeIsDark(kAlarmMaintenance, kRemoteNone));
    CHECK(!wakeIsDark(kAlarmNone, kRemoteLid) && !wakeIsDark(kAlarmUser, kRemoteNone));
}

static void testNetRetry() {
    // A firmware that refuses all night: due times double up to the limit.
    NetRetry r;
    const uint32_t due[] = { 10u, 30u, 70u, 150u, 310u, 630u, 1230u, 1830u };
    for (const uint32_t at : due) {
        CHECK(!netRetryDue(r, at - 1u) && netRetryDue(r, at));
        netRetryDone(r, at);
    }
    CHECK(r.count == 8u && r.dueSec == 2430u);
    r.count = 0xfffffff0u; // no shift by more than the table covers
    netRetryDone(r, 5000u);
    CHECK(r.dueSec == 5600u);
    // Seven hours: under 50 requests.
    NetRetry night;
    for (uint32_t s = 0u; s < 7u * 3600u; ++s) if (netRetryDue(night, s)) netRetryDone(night, s);
    CHECK(night.count > 30u && night.count < 50u);

    const NetRetry first;
    CHECK(netRetryFreezeSec(first, 0u, kFreezeMaxSec) == 10u);   // not the 300 s without an interrupt
    CHECK(netRetryFreezeSec(first, 0u, 5u) == 5u);               // an alarm comes first
    CHECK(netRetryFreezeSec(first, 9u, kFreezeMaxSec) == kFreezeMinSec);
    CHECK(netRetryFreezeSec(first, 60u, kFreezeMaxSec) == kFreezeMinSec); // overdue
    CHECK(clampFreezeSec(netRetryFreezeSec(first, 8u, 3u)) == 3u);
}

static void testAlarms() {
    CHECK(calendarToUtc(1970u, 1u, 1u, 0u, 0u, 0u) == 0u);
    CHECK(calendarToUtc(1973u, 1u, 1u, 0u, 0u, 0u) == 94694400u);
    CHECK(calendarToUtc(2026u, 12u, 23u, 7u, 38u, 21u) == 1798011501u);
    CHECK(calendarToUtc(2028u, 2u, 29u, 0u, 0u, 0u) == 1835395200u);
    CHECK(calendarToUtc(2028u, 3u, 1u, 0u, 0u, 0u) == 1835481600u);
    CHECK(calendarToUtc(2026u, 13u, 1u, 0u, 0u, 0u) == 0u);
    uint32_t sec = 0u;
    const uint64_t none[kAlarmCount] = {};
    CHECK(nextAlarm(none, 1000u, &sec) == kAlarmNone);
    ChargeRetry retry = {};
    CHECK(retry.step(true, false, false) == 0u);
    const uint32_t kWaits[] = { 60u, 120u, 240u, 480u, 960u, 1920u, 3600u, 3600u, 3600u };
    for (const uint32_t w : kWaits) CHECK(retry.step(false, true, false) == w);
    CHECK(retry.step(true, true, false) == 0u && retry.step(false, true, false) == 60u && retry.step(false, true, false) == 120u);
    CHECK(retry.step(false, false, false) == 60u); // the screen was on in between
    CHECK(retry.step(false, true, false) == 120u);
    CHECK(retry.step(false, true, true) == 60u);   // turned on in a wake that began with the screen off
    uint64_t charge[kAlarmCount] = { 5000u };
    charge[kAlarmCharge] = 1060u;
    CHECK(nextAlarm(charge, 1000u, &sec) == kAlarmCharge && sec == 60u && wakeIsDark(kAlarmCharge, kRemoteNone));
    charge[kAlarmUser] = 1030u; // the user's own alarm comes first and lights the screen
    CHECK(nextAlarm(charge, 1000u, &sec) == kAlarmUser && sec == 30u);
    const uint64_t two[kAlarmCount] = { 5000u, 1500u, 0u, 0u };
    CHECK(nextAlarm(two, 1000u, &sec) == kAlarmMaintenance && sec == 500u);
    CHECK(nextAlarm(two, 1520u, &sec) == kAlarmMaintenance && sec == kFreezeMinSec); // rang on the way into sleep
    CHECK(nextAlarm(two, 1600u, &sec) == kAlarmUser && sec == 3400u);                // left over
    CHECK(!alarmIsDark(kAlarmUser) && alarmIsDark(kAlarmService) && !alarmIsDark(kAlarmNone));
}

static void testGrid() {
    // Pollers that start at different times and with different multiples meet on the same points.
    for (uint64_t t = 12345u; t < 12345u + 600u; ++t) {
        for (uint32_t mult = 1u; mult <= 4u; ++mult) {
            const uint32_t grids[2] = { kGridOnMs * mult, kGridOffMs * mult };
            for (const uint32_t grid : grids) {
                const uint32_t d = gridDelayMs(t, grid);
                CHECK(d >= kGridMinMs && d <= grid + 1u && (t + d) % grid == 0u);
            }
        }
    }
    CHECK(gridDelayMs(15u, 16u) == 17u && gridDelayMs(16u, 16u) == 16u); // 1 ms before a point: never spin
    CHECK(kGridOnMs * 1000u > kResCl5Us && kGridOffMs * 1000u > 3u * kResCl5Us);

    QuietState st = {};
    CHECK(quietStep(st, 5000u, 1u, 0u, false, false) == 0u);              // starts as "something is going on"
    CHECK(quietStep(st, 5990u, 1u, 50u, false, false) == 0u);
    CHECK(quietStep(st, 6000u, 1u, 50u, false, false) == kGridOnMs);
    CHECK(quietStep(st, 6010u, 0u, 50u, false, false) == 0u);             // the switch
    CHECK(quietStep(st, 6016u, 1u, 800u, false, false) == kGridOnMs);     // one short job does not end it
    CHECK(quietStep(st, 6032u, 1u, 950u, false, false) == 0u);            // a core busy for a whole tick does
    uint64_t t = 6032u;
    unsigned n = 0u;
    do { t += 12u; ++n; } while (quietStep(st, t, 1u, 50u, false, false) == 0u && n < 1000u);
    CHECK(t - 6032u >= kQuietLoadMs && t - 6032u < kQuietLoadMs + 200u);
    CHECK(quietStep(st, t + 12u, 1u, 50u, true, false) == 0u);            // input: at once, back after a second
    CHECK(quietStep(st, t + 900u, 1u, 50u, false, false) == 0u && quietStep(st, t + 1012u, 1u, 50u, false, false) == kGridOnMs);
    t += 1024u;
    CHECK(quietStep(st, t, 2u, 50u, false, true) == 0u);                  // the screen goes off
    CHECK(quietStep(st, t + 1000u, 1u, 50u, false, true) == 0u && quietStep(st, t + 1000u, 2u, 50u, false, true) == kGridOffMs);
    CHECK(quietStep(st, t + 1012u, 2u, 50u, false, false) == 0u);         // and on again
    n = 0u;
    t += 5000u;
    (void)quietStep(st, t, 1u, 0u, false, false);
    while (quietStep(st, t += 12u, 1u, 600u, false, false) != 0u && n < 1000u) ++n;
    CHECK(n > 0u && n < 16u);                                             // lasting load below a full core ends it too
}

// The remote processors' clients and signals: live.dts (`mboxes` / `interrupts-extended` of the SMP2P and GLINK nodes).
static void testWakeSources() {
    using namespace opd2515_wake;
    const struct { uint32_t client, signal; const char *name; } k[] = {
        {QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP, "aop-qmp"}, {13u, 2u, "soccp-smp2p"}, {13u, 0u, "soccp-glink"},
        {QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P, "adsp-smp2p"}, {3u, 0u, "adsp-glink"}, {17u, 2u, "wpss-smp2p"}, {17u, 0u, "wpss-glink"},
    };
    CHECK(sizeof(k) / sizeof(k[0]) == kKnown && kNoId == QCOM_IPCC_NONE);
    for (const auto &e : k) CHECK(std::strcmp(sourceName(sourceOf(qcom_ipcc_id(e.client, e.signal))), e.name) == 0);

    const uint32_t soccp = qcom_ipcc_id(13u, 0u), adsp = qcom_ipcc_id(3u, 0u);
    WakeLog w = {};
    const auto handler = [&w](std::initializer_list<uint32_t> ids) { // as ipccIrqHandler() reads them, up to the empty answer
        uint32_t n = 0u;
        for (uint32_t id : ids) w.take(id, n++ == 0u);
        w.take(kNoId, n == 0u);
    };
    handler({soccp, adsp});                                              // awake: rings, no wake
    const Counts then = w.n;
    w.woke();
    handler({soccp, adsp});
    handler({soccp});                                                    // the answer to a question, still awake
    w.woke();
    handler({0x00060000u});
    w.woke();
    handler({});
    CHECK(w.lastId == kNoId && w.otherId == 0x00060000u && w.armed == 0u);
    char buf[160];
    (void)formatCounts(buf, sizeof(buf), 0u, since(w.n, then));
    CHECK(std::strcmp(buf, "ipcc=3 soccp-glink=1/2 adsp-glink=0/1 other=1/1 empty=1/1") == 0);

    for (uint32_t cap = 1u; cap < 70u; ++cap) {                          // cut short, never past the end
        std::memset(buf, 'x', sizeof(buf));
        const uint32_t n = formatCounts(buf, cap, 0u, since(w.n, then));
        CHECK(n < cap && (cap == 1u || buf[n] == '\0') && buf[cap] == 'x');
    }

    const BatteryMsgs b = since(BatteryMsgs{12u, 30u, 4u, 0x32u}, BatteryMsgs{10u, 25u, 4u, 0x30u});
    CHECK(b.reports == 2u && b.answers == 5u && b.others == 0u && b.lastCode == 0x32u);
    CHECK(since(BatteryMsgs{12u, 30u, 4u, 0x32u}, BatteryMsgs{12u, 25u, 4u, 0x32u}).lastCode == 0u); // no report in this sleep
}

static void testSettle() {
    using namespace opd2515_wake;
    const auto run = [](uint32_t busy, uint32_t gap) { // questions open for `busy` looks, with one look between two of them at `gap`
        Settle s = {};
        for (uint32_t n = 0u; s.wait(n < busy && n != gap); ++n) CHECK(n < 1000u);
        return s.ms;
    };
    CHECK(run(0u, ~0u) == kSettleStepMs);
    CHECK(run(10u, ~0u) == 11u * kSettleStepMs && run(10u, 5u) == 11u * kSettleStepMs);
    CHECK(run(~0u, ~0u) == kSettleMaxMs); // no answer comes

    // Plugged in during the wait: that ends the sleep now, and is not taken for known at the next event.
    CHECK(remoteWake(false, false, false, onlineAfter(false, 7u, 8u, true)) == kRemoteCharger);
    CHECK(!onlineAfter(true, 7u, 8u, false) && onlineAfter(true, 7u, 7u, false) && !onlineAfter(false, 7u, 7u, true));
}

// kern.opd2515.sleep_battery_mute over one sleep: what is sent to the firmware, and when a charger is asked for.
static void testMute() {
    using namespace opd2515_wake;
    // Only without a charger, with an answer about it, and without our own power on the port.
    CHECK(reportsOff(1u, true, false, false));
    CHECK(!reportsOff(0u, true, false, false) && !reportsOff(1u, false, false, false));
    CHECK(!reportsOff(1u, true, true, false) && !reportsOff(1u, true, false, true));

    Mute m = {};
    CHECK(!m.due(true, 5u, 900u));                                           // reports on: they tell of a charger
    CHECK(m.step(true, 4u) && m.off && m.others == 4u && !m.step(true, 9u) && m.turns == 1u && m.others == 4u);
    CHECK(m.due(false, 5u, 0u));                                             // a USB-C message after the reports went off
    m.others = 5u;
    CHECK(!m.due(true, 5u, 20u) && !m.due(true, 5u, 299u));                  // pieces of 20 s: no question before 300 s
    CHECK(m.due(true, 5u, 300u) && !m.due(false, 5u, 300u));                 // only when a freeze ran its time
    m.looked(5u, 300u);
    CHECK(m.lookSec == 300u && m.looks == 1u && !m.due(true, 5u, 599u) && m.due(true, 5u, 600u));
    m.looked(6u, 310u);                                                      // a USB-C message that came meanwhile is that question's
    CHECK(!m.due(false, 6u, 310u) && m.looks == 2u);
    CHECK(m.step(false, 0u) && !m.off && m.turns == 2u && !m.step(false, 0u)); // a charger found, or the wake: on again
    CHECK(!m.due(true, 9u, 2000u));

    // The end of a freeze that ran its time: with CX off always; with the reports off when a question is due and the sleep goes on.
    CHECK(freezeEndLook(true, false, true) && freezeEndLook(false, true, false));
    CHECK(!freezeEndLook(false, false, false) && !freezeEndLook(false, true, true));
}

// The charging firmware and the battery driver as sysRemoteEvent() sees them, in ms. ask() only signals the driver's work loop,
// which sends the question while the caller sleeps next: sent (asks()) moves then, as onlineAsks does. A question that goes
// out is answered lagMs later with the charger as it is then; busy: the driver has a question open, so a refresh sends nothing.
struct FakeSoccp {
    uint32_t t = 0u, lagMs = 10u, answerAt = ~0u;
    bool charger = false, busy = false, pending = false;
    uint32_t seq = 0u, online = 0u, sent = 0u, reports = 0u, other = 0u, sleeps = 0u;
    void sleep(uint32_t ms) {
        if (pending) {
            pending = false;
            ++sent;
            answerAt = t + lagMs;
        }
        t += ms;
        sleeps += ms;
        if (t >= answerAt) {
            ++seq;
            online = charger ? 1u : 0u;
            answerAt = ~0u;
        }
    }
    uint32_t notifs() const { return reports; }
    uint32_t answers(uint32_t *o) const { *o = online; return seq; }
    uint32_t others() const { return other; }
    void ask() { pending = !busy; }
    uint32_t asks() const { return sent; }
    void settle(uint32_t, bool *) {} // kern.opd2515.sleep_battery_settle=0
};

// One event of a sleep, as sysRemoteEvent() runs it, with kern.opd2515.sleep_battery_mute=mode: returns the answers seen, and
// whether a charger is there in *online. *notifs: the reports seen, as sysSleep() keeps them.
static uint32_t lookAt(FakeSoccp &f, opd2515_wake::Mute &m, bool timeUp, uint32_t sec, uint32_t seen, bool *online,
                       uint32_t *notifs = nullptr, uint32_t mode = 1u) {
    bool known = false;
    uint32_t own = f.reports;
    f.sleeps = 0u;
    const uint32_t seq = opd2515_wake::remoteLook(f, m, timeUp, sec, notifs ? notifs : &own, seen, online, &known);
    (void)m.step(opd2515_wake::reportsOff(mode, true, *online, false), f.other);
    return seq;
}

// sysRemoteEvent() with the reports off: which answer counts, when the question counts as asked, how long the CPUs stay up.
static void testRemoteLook() {
    using namespace opd2515_wake;
    {   // A charger plugged in at 60 s without a USB-C message; the answer to the question at 300 s comes 250 ms later, after the
        // wait. Its message wakes the CPUs again, and then it counts: the reports go on.
        FakeSoccp f;
        Mute m = {};
        (void)m.step(true, 0u);
        f.charger = true;
        f.lagMs = 250u;
        bool online = false;
        uint32_t seen = lookAt(f, m, true, 300u, 0u, &online);
        CHECK(!online && seen == 0u && m.off && m.looks == 1u && m.lookSec == 300u && f.sleeps == 200u);
        f.sleep(60u); // the answer arrives in the next freeze
        CHECK(f.seq == 1u);
        seen = lookAt(f, m, false, 300u, seen, &online);
        CHECK(online && seen == 1u && !m.off && m.turns == 2u && f.sleeps == 2u);
    }
    {   // The refresh finds a question of the driver open: nothing went out, so the next freeze end asks again.
        FakeSoccp f;
        Mute m = {};
        (void)m.step(true, 0u);
        f.busy = true;
        bool online = false;
        uint32_t seen = lookAt(f, m, true, 300u, 0u, &online);
        CHECK(!online && seen == 0u && m.looks == 0u && m.lookSec == 0u && f.sleeps == 200u);
        f.busy = false;
        CHECK(m.due(true, f.other, 320u));
        seen = lookAt(f, m, true, 320u, seen, &online);
        CHECK(!online && seen == 1u && m.off && m.looks == 1u && m.lookSec == 320u && f.sleeps == 12u);
        CHECK(!m.due(true, f.other, 619u));
    }
    {   // An answer that came after the wait is still unseen when a USB-C message wakes the CPUs, and no charger is ever found.
        // The question the message leads to counts once the work loop sends it, so the answer to it asks nothing more: no
        // question and answer, one after the other, until the wake.
        FakeSoccp f;
        Mute m = {};
        (void)m.step(true, 0u);
        f.lagMs = 250u;
        bool online = false;
        uint32_t seen = lookAt(f, m, true, 300u, 0u, &online);
        CHECK(seen == 0u && m.looks == 1u && f.sent == 1u);
        f.sleep(60u); // the late answer arrives in the next freeze
        CHECK(f.seq == 1u);
        f.other = 1u;
        f.lagMs = 10u;
        seen = lookAt(f, m, false, 301u, seen, &online);
        CHECK(!online && m.off && m.looks == 2u && m.others == 1u && f.sent == 2u);
        uint32_t events = 0u;
        while (events < 10u && (f.pending || f.answerAt != ~0u)) {
            while (f.pending || f.answerAt != ~0u) f.sleep(1u); // a freeze, until the answer's message wakes the CPUs
            ++events;
            seen = lookAt(f, m, false, 301u, seen, &online);
        }
        CHECK(events == 1u && f.sent == 2u && seen == f.seq && m.looks == 2u && m.off && !m.due(false, f.other, 301u));
    }
    {   // A USB-C message wakes the CPUs: asked at once, charger found, reports on.
        FakeSoccp f;
        Mute m = {};
        (void)m.step(true, 3u);
        f.other = 3u;
        bool online = false;
        uint32_t seen = lookAt(f, m, false, 40u, 0u, &online);
        CHECK(!online && m.looks == 0u && f.sleeps == 50u);  // another processor's message: 50 ms, no question
        f.other = 4u;
        f.charger = true;
        seen = lookAt(f, m, false, 41u, seen, &online);
        CHECK(online && seen == 1u && m.looks == 1u && m.others == 4u && !m.off);
    }
    {   // Reports on (mode 0): an answer counts only with a report before it, as the driver asks after a report.
        FakeSoccp f;
        Mute m = {};
        f.charger = true;
        f.seq = 1u;
        f.online = 1u;
        bool online = false;
        uint32_t notifs = 0u;
        CHECK(lookAt(f, m, false, 10u, 0u, &online, &notifs, 0u) == 1u && !online && !m.off && f.sent == 0u && f.sleeps == 50u);
        f.reports = 1u;
        f.seq = 2u;
        CHECK(lookAt(f, m, false, 11u, 1u, &online, &notifs, 0u) == 2u && online && notifs == 1u && !m.off);
    }
    {   // 900 s on battery in freezes of 20 s, without an alarm: a question at 300, 600 and 900 s, and no other look.
        FakeSoccp f;
        Mute m = {};
        (void)m.step(true, 0u);
        bool online = false;
        uint32_t seen = 0u, looks = 0u;
        for (uint32_t sec = 20u; sec <= 900u; sec += 20u) {
            if (!freezeEndLook(false, m.due(true, f.other, sec), false)) continue;
            ++looks;
            seen = lookAt(f, m, true, sec, seen, &online);
        }
        CHECK(looks == 3u && m.looks == 3u && f.sent == 3u && seen == 3u && m.off);
        // A sleep with an alarm at 300 s: its last freeze ends at the alarm, and the wake follows without a question.
        Mute a = {};
        (void)a.step(true, 0u);
        CHECK(a.due(true, 0u, 300u) && !freezeEndLook(false, a.due(true, 0u, 300u), 300u + kFreezeMinSec > 300u));
    }
}

// The battery driver's requests: sent again after a start of the channel or a failed send; "reports on" until it is answered.
static void testReportsLink() {
    using namespace opd2515_wake;
    using L = ReportsLink;
    L l = {};
    CHECK(l.next(false, true, 1u, 0u, true) == L::kNone);                       // on, as the channel's start asked
    CHECK(l.next(true, false, 1u, 0u, false) == L::kNone);                      // channel down: nothing
    CHECK(l.next(true, true, 1u, 0u, false) == L::kSendOff);
    CHECK(!l.done(L::kSendOff, false, 1u, 0u) && l.next(true, true, 1u, 0u, false) == L::kSendOff); // not sent: again
    CHECK(!l.done(L::kSendOff, true, 1u, 0u) && l.isOff(1u) && l.next(true, true, 1u, 0u, true) == L::kNone);
    // The firmware started again: the reports are on, so "off" goes out again.
    CHECK(!l.isOff(2u) && l.next(true, true, 2u, 0u, false) == L::kSendOff);
    CHECK(!l.done(L::kSendOff, true, 2u, 0u));
    // On again: the USB driver hears of it once; until the firmware replies, each pass of the timer sends it again.
    CHECK(l.next(false, true, 2u, 0u, false) == L::kSendOn && l.done(L::kSendOn, true, 2u, 0u));
    CHECK(l.onOpen && l.onTries == 1u && l.next(false, true, 2u, 0u, false) == L::kNone);
    CHECK(l.next(false, true, 2u, 0u, true) == L::kSendOn && !l.done(L::kSendOn, true, 2u, 0u) && l.onTries == 2u);
    CHECK(l.next(false, true, 2u, 1u, true) == L::kNone && !l.onOpen);         // replied
    CHECK(l.next(false, true, 2u, 1u, true) == L::kNone);
    // Never replied: kOnTries sends in all, then the next pass of the timer gives up, once.
    CHECK(l.next(true, true, 2u, 1u, false) == L::kSendOff && !l.done(L::kSendOff, true, 2u, 1u));
    CHECK(l.next(false, true, 2u, 1u, false) == L::kSendOn && l.done(L::kSendOn, true, 2u, 1u));
    uint32_t sends = 1u, gaveUp = 0u, gaveUpAt = 0u;
    for (uint32_t pass = 0u; pass < 10u; ++pass) {
        CHECK(l.next(false, true, 2u, 1u, false) == L::kNone); // only the timer sends it again or gives up
        const L::Act a = l.next(false, true, 2u, 1u, true);
        if (a == L::kSendOn) ++sends;
        if (a == L::kGiveUp) {
            ++gaveUp;
            gaveUpAt = pass;
        }
        CHECK(!l.done(a, true, 2u, 1u));
    }
    CHECK(sends == kOnTries && gaveUp == 1u && gaveUpAt == kOnTries - 1u && !l.onOpen && !l.isOff(2u));
    // A reply that comes after that changes nothing; "off" goes out again when wanted.
    CHECK(l.next(false, true, 2u, 2u, true) == L::kNone && l.next(true, true, 2u, 2u, false) == L::kSendOff);
    // A send of "on" that fails is tried again at the next pass, and is not one of the tries.
    L f = {};
    (void)f.done(L::kSendOff, true, 1u, 0u);
    CHECK(f.next(false, true, 1u, 0u, false) == L::kSendOn && !f.done(L::kSendOn, false, 1u, 0u) && f.isOff(1u));
    CHECK(f.next(false, true, 1u, 0u, false) == L::kSendOn && f.done(L::kSendOn, true, 1u, 0u) && f.onTries == 1u);
    // Back and forth before a reply: each change goes out, and a pending "on" ends with "off".
    CHECK(f.next(true, true, 1u, 0u, false) == L::kSendOff && !f.done(L::kSendOff, true, 1u, 0u) && !f.onOpen);
    CHECK(f.next(false, true, 1u, 0u, false) == L::kSendOn && f.done(L::kSendOn, true, 1u, 0u) && f.onTries == 1u);
    // The channel starts again while "on" waits for its reply: the start asked for the reports.
    CHECK(f.next(false, true, 2u, 0u, true) == L::kNone);
}

int main() {
    testWakeSources();
    testSettle();
    testMute();
    testRemoteLook();
    testReportsLink();
    testGrid();
    testFreeze();
    testBlank();
    testSleepOnItsWay();
    testMacSignals();
    testBlankSlot();
    testPanelAfterSleepBlank();
    testButtonDisplay();
    testPsciOsiSelection();
    testDdrFloorsAnd4cc();
    testAlarms();
    testDeepVotes();
    testRailSets();
    testRemoteWake();
    testNetRetry();
    std::printf("lpm_host_test: ALL PASS (20/20 suites)\n");
    return 0;
}
