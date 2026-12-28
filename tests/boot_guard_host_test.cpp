// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for shared production Opd2515BootGuardProto.h.

#include <cassert>
#include <cstdio>

#include "../board/opd2515/package/Opd2515BootGuardProto.h"

using namespace opd2515_bootguard;

namespace {

void testPackClassifyAndForeignGuard() {
    assert(bgClassify(0u) == kBgCellEmpty);
    assert(bgClassify(0x12345678u) == kBgCellForeign);
    assert(bgClassify(0xffffffffu) == kBgCellForeign);

    BgRecord r = { kBgSlotNext, true, false, 1u };
    const uint32_t raw = bgPack(r);
    assert(bgClassify(raw) == kBgCellValid);

    BgRecord out = {};
    assert(bgUnpack(raw, &out));
    assert(out.slot == kBgSlotNext);
    assert(out.pending);
    assert(!out.fallbackTripped);
    assert(out.failCount == 1u);

    // Corrupting any single bit in any byte must fail checksum and classify as Foreign!
    for (unsigned bit = 0u; bit < 32u; ++bit) {
        assert(bgClassify(raw ^ (1u << bit)) == kBgCellForeign);
    }

    // Foreign cell must NEVER be overwritten by boot decision, launch, or confirm.
    const uint32_t foreign = 0xdeadbeefu;
    BgBootDecision bd = bgEvaluateOnBoot(foreign, false, 2u);
    assert(bd.foreignBlocked && !bd.shouldWrite && !bd.useFallback);
    uint32_t tmp = 0u;
    assert(!bgComputeOnLaunch(foreign, false, false, 0u, &tmp));
    assert(!bgComputeOnLaunch(foreign, true, false, 0u, &tmp));
    assert(!bgComputeConfirmHealthy(foreign, &tmp));
}

void testMultiBootCrashLoopAndFallback() {
    // Initial empty SDAM cell, default = macos-next, fallback = macos-stable, max_failures = 2.
    uint32_t cell = 0u;

    // Boot #1: UniXNU evaluates empty cell -> tries macos-next, arms pending=1 fails=0.
    BgBootDecision d1 = bgEvaluateOnBoot(cell, false, 2u);
    assert(!d1.useFallback && !d1.trippedNow && !d1.shouldWrite && d1.failCount == 0u);
    assert(bgComputeOnLaunch(cell, false, d1.useFallback, d1.failCount, &cell));
    BgRecord r1 = {};
    assert(bgUnpack(cell, &r1) && r1.slot == kBgSlotNext && r1.pending && !r1.fallbackTripped && r1.failCount == 0u);

    // Boot #1 crashes before WindowServer! cell still has pending=1, failCount=0.
    // Boot #2: UniXNU sees pending=1 -> increments failCount to 1 (< 2), retries macos-next.
    BgBootDecision d2 = bgEvaluateOnBoot(cell, false, 2u);
    assert(!d2.useFallback && !d2.trippedNow && !d2.shouldWrite && d2.failCount == 1u);
    assert(bgComputeOnLaunch(cell, false, d2.useFallback, d2.failCount, &cell));
    BgRecord r2 = {};
    assert(bgUnpack(cell, &r2) && r2.slot == kBgSlotNext && r2.pending && !r2.fallbackTripped && r2.failCount == 1u);

    // Boot #2 ALSO crashes before WindowServer!
    // Boot #3: UniXNU sees pending=1, failCount=1 -> newFails=2 >= max_failures(2) -> TRIPS FALLBACK!
    BgBootDecision d3 = bgEvaluateOnBoot(cell, false, 2u);
    assert(d3.useFallback && d3.trippedNow && d3.shouldWrite && d3.failCount == 2u);
    cell = d3.newRaw;
    BgRecord r3 = {};
    assert(bgUnpack(cell, &r3) && r3.slot == kBgSlotStable && !r3.pending && r3.fallbackTripped && r3.failCount == 2u);

    // Boot #3 launches stable -> pending stays 0, tripped stays 1.
    assert(bgComputeOnLaunch(cell, true, d3.useFallback, d3.failCount, &cell));
    assert(bgUnpack(cell, &r3) && r3.slot == kBgSlotStable && !r3.pending && r3.fallbackTripped && r3.failCount == 2u);

    // Boot #4: unattended reboot still stays on stable fallback!
    BgBootDecision d4 = bgEvaluateOnBoot(cell, false, 2u);
    assert(d4.useFallback && !d4.trippedNow && d4.failCount == 2u);

    // User manually picks macos-next in menu after fixing it -> resets fails=0, arms pending=1.
    assert(bgComputeOnLaunch(cell, false, d4.useFallback, d4.failCount, &cell));
    BgRecord r4 = {};
    assert(bgUnpack(cell, &r4) && r4.slot == kBgSlotNext && r4.pending && !r4.fallbackTripped && r4.failCount == 0u);

    // macos-next boots cleanly and WindowServer confirms healthy!
    uint32_t healthy = 0u;
    assert(bgComputeConfirmHealthy(cell, &healthy));
    cell = healthy;
    BgRecord rh = {};
    assert(bgUnpack(cell, &rh) && rh.slot == kBgSlotNext && !rh.pending && !rh.fallbackTripped && rh.failCount == 0u);

    // Confirming again is a no-op (avoids redundant SPMI writes).
    assert(!bgComputeConfirmHealthy(cell, &healthy));

    // Subsequent normal boot stays on macos-next with 0 failures.
    BgBootDecision d5 = bgEvaluateOnBoot(cell, false, 2u);
    assert(!d5.useFallback && !d5.trippedNow && d5.failCount == 0u);
}

// Every start brings the desktop at 20 s and dies at diesAt (0 = runs on). Returns the starts of macos-next until the boot loader chose the
// stable slot, or 0 if it never did.
unsigned startsUntilFallback(uint32_t diesAt) {
    uint32_t cell = 0u;
    for (unsigned start = 1u; start <= 10u; ++start) {
        const BgBootDecision d = bgEvaluateOnBoot(cell, false, 2u);
        if (d.useFallback) return start - 1u;
        assert(bgComputeOnLaunch(cell, false, d.useFallback, d.failCount, &cell));
        BgWatchdogState wd = {};
        bgWatchdogInit(wd, cell, 120u);
        for (uint32_t up = 6u; up <= 400u && (diesAt == 0u || up < diesAt); up += 2u) {
            const BgWatchdogAction a = bgWatchdogStep(wd, up >= 20u, up);
            assert(a != kBgWdogReboot);
            if (a != kBgWdogConfirm) continue;
            uint32_t healthy = 0u;
            assert(bgComputeConfirmHealthy(cell, &healthy));
            cell = healthy;
        }
    }
    return 0u;
}

void testCrashAfterDesktop() {
    assert(startsUntilFallback(60u) == 2u);    // dies a minute after the start, with the desktop up: max_failures = 2 starts, then stable
    assert(startsUntilFallback(0u) == 0u);     // a kernel that runs on stays the default
    assert(startsUntilFallback(300u) == 0u);   // a crash after five minutes is no failed start
}

void testWatchdogStateMachine() {
    // Timeout clamping
    assert(bgClampTimeout(0u) == 0u);
    assert(bgClampTimeout(5u) == kBgMinTimeoutS);
    assert(bgClampTimeout(120u) == 120u);
    assert(bgClampTimeout(9999u) == kBgMaxTimeoutS);

    // Unarmed (empty cell) -> never reboots even past timeout, confirms passive Done after 3 WS ticks.
    BgWatchdogState passive = {};
    bgWatchdogInit(passive, 0u, 120u);
    assert(!passive.armed);
    assert(bgWatchdogStep(passive, false, 500u) == kBgWdogContinue);
    assert(bgWatchdogStep(passive, true, 502u) == kBgWdogContinue);
    assert(bgWatchdogStep(passive, true, 504u) == kBgWdogContinue);
    assert(bgWatchdogStep(passive, true, 506u) == kBgWdogDone);

    // Armed (next pending=1) -> flapping WS must NOT falsely confirm; timeout triggers reboot.
    const uint32_t armedCell = bgPack({ kBgSlotNext, true, false, 0u });
    BgWatchdogState wd = {};
    bgWatchdogInit(wd, armedCell, 60u);
    assert(wd.armed && wd.timeoutSec == 60u);
    assert(bgWatchdogStep(wd, true, 10u) == kBgWdogContinue);
    assert(bgWatchdogStep(wd, true, 12u) == kBgWdogContinue);
    // WindowServer crashes on tick 3 -> counter resets to 0!
    assert(bgWatchdogStep(wd, false, 14u) == kBgWdogContinue);
    assert(wd.wsStableCnt == 0u && !wd.confirmed);
    assert(bgWatchdogStep(wd, false, 59u) == kBgWdogContinue);
    assert(bgWatchdogStep(wd, false, 60u) == kBgWdogReboot);

    // The look for WindowServer never comes back (a process hangs in exec): the time limit still counts, one turn every 2 s.
    {
        BgWatchdogState hung = {};
        BgLookState look = {};
        bgWatchdogInit(hung, armedCell, 120u);
        uint32_t up = 8u, looks = 0u;
        assert(bgWatchdogTurn(hung, look, ++looks, false, up) == kBgWdogContinue);
        unsigned turns = 0u;
        while (bgWatchdogTurn(hung, look, looks, false, up += 2u) == kBgWdogContinue) assert(++turns < 100u);
        assert(up == 120u);   // the usual limit

        // A longer limit, for a start that is slow on purpose, holds as well.
        BgWatchdogState patient = {};
        look = {};
        bgWatchdogInit(patient, armedCell, 600u);
        for (up = 8u, turns = 0u; bgWatchdogTurn(patient, look, 0u, false, up += 2u) == kBgWdogContinue; ++turns) assert(turns < 400u);
        assert(up == 600u);

        // Late, but it comes: 50 s for one answer right at the limit, the desktop is there.
        BgWatchdogState late = {};
        look = {};
        bgWatchdogInit(late, armedCell, 120u);
        for (up = 100u, turns = 0u; turns < 25u; ++turns) assert(bgWatchdogTurn(late, look, 0u, false, up += 2u) == kBgWdogContinue);
        assert(bgWatchdogTurn(late, look, 1u, true, up += 2u) == kBgWdogContinue && look.turns == 0u);

        // The same after the desktop was there: a system that stands still later is a failed start too.
        BgWatchdogState later = {};
        look = {};
        bgWatchdogInit(later, armedCell, 120u);
        for (up = 10u, looks = 0u; up < 20u; up += 2u) assert(bgWatchdogTurn(later, look, ++looks, true, up) == kBgWdogContinue);
        assert(later.healthy);
        assert(bgConfirmOnReset(later));
        for (turns = 0u; bgWatchdogTurn(later, look, looks, true, up += 2u) == kBgWdogContinue; ++turns) assert(turns < 100u && bgConfirmOnReset(later) == (turns < 4u));
        assert(up == 80u);

        // Slow answers are none of that: every third turn one, the start is confirmed.
        BgWatchdogState slow = {};
        look = {};
        bgWatchdogInit(slow, armedCell, 120u);
        BgWatchdogAction a = kBgWdogContinue;
        for (up = 8u, looks = 0u, turns = 0u; a == kBgWdogContinue; up += 2u, ++turns) a = bgWatchdogTurn(slow, look, looks += (turns % 3u == 0u), true, up);
        assert(a == kBgWdogConfirm && up >= kBgSettleUptimeS && up < kBgSettleUptimeS + 10u);
        assert(bgWatchdogTurn(slow, look, looks, true, up) == kBgWdogDone);

        // Not armed, or without a time limit: never a restart.
        BgWatchdogState calm = {};
        look = {};
        bgWatchdogInit(calm, 0u, 120u);
        for (turns = 0u; turns < 200u; ++turns) assert(bgWatchdogTurn(calm, look, 0u, false, 8u + 2u * turns) == kBgWdogContinue);
        bgWatchdogInit(calm, armedCell, 0u);
        look = {};
        for (turns = 0u; turns < 200u; ++turns) assert(bgWatchdogTurn(calm, look, 0u, false, 8u + 2u * turns) == kBgWdogContinue);
    }

    // Armed + stable WS for 3 ticks -> returns kBgWdogConfirm!
    BgWatchdogState wdOk = {};
    bgWatchdogInit(wdOk, armedCell, 120u);
    assert(bgWatchdogStep(wdOk, true, 20u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdOk, true, 22u) == kBgWdogContinue);
    // The desktop is there, but the start counts as good only after 180 s: a crash or a forced restart before that has to be counted.
    assert(!bgConfirmOnLeaving(wdOk));
    assert(bgWatchdogStep(wdOk, true, 24u) == kBgWdogContinue);
    assert(wdOk.healthy && !wdOk.confirmed && bgConfirmOnLeaving(wdOk));   // an ordered restart now is a good start
    assert(bgConfirmOnReset(wdOk));                                        // and so is "reboot gbl" on the serial console
    // A log-out later than the timeout (WindowServer restarts) must not reboot, and the confirmation waits until it is stable again.
    assert(bgWatchdogStep(wdOk, false, 130u) == kBgWdogContinue);
    assert(!bgConfirmOnReset(wdOk));   // black screen, restarted over ssh: no good start
    assert(bgConfirmOnLeaving(wdOk));  // macOS restarts by itself: WindowServer is always gone by then
    assert(bgWatchdogStep(wdOk, false, 181u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdOk, true, 183u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdOk, true, 185u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdOk, true, 187u) == kBgWdogConfirm);
    assert(!bgConfirmOnLeaving(wdOk));
    assert(wdOk.confirmed);
    assert(bgWatchdogStep(wdOk, false, 200u) == kBgWdogDone);

    // Armed with timeout=0 (reboot disabled) -> never triggers reboot even at 999s, still confirms when WS lives.
    BgWatchdogState wdNoReboot = {};
    bgWatchdogInit(wdNoReboot, armedCell, 0u);
    assert(wdNoReboot.armed && wdNoReboot.timeoutSec == 0u);
    assert(bgWatchdogStep(wdNoReboot, false, 999u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdNoReboot, true, 1001u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdNoReboot, true, 1003u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdNoReboot, true, 1005u) == kBgWdogConfirm);
}

void testHilAutoResetWatchdog() {
    // Clamping bounds: 0 stays OFF, <60 clamps up to 60, >14400 clamps down to 14400.
    assert(bgClampAutoReset(0u) == 0u);
    assert(bgClampAutoReset(10u) == kBgAutoResetMinS);
    assert(bgClampAutoReset(300u) == 300u);
    assert(bgClampAutoReset(99999u) == kBgAutoResetMaxS);

    // Default OFF (0) never fires regardless of uptime.
    BgAutoResetState off = {};
    bgAutoResetInit(off, 0u);
    assert(!off.armed && !off.triggered && off.deadlineSec == 0u);
    assert(bgAutoResetStep(off, 100000u) == kBgAutoResetNone);

    // Armed via boot-arg (`opd-autoreset=300`): fires once at uptime >= 300.
    BgAutoResetState st = {};
    bgAutoResetInit(st, 300u);
    assert(st.armed && !st.triggered && st.deadlineSec == 300u);
    assert(bgAutoResetStep(st, 299u) == kBgAutoResetNone);
    assert(bgAutoResetStep(st, 300u) == kBgAutoResetReboot);
    assert(!st.armed && st.triggered);
    // Subsequent polls never double-fire.
    assert(bgAutoResetStep(st, 305u) == kBgAutoResetNone);

    // Runtime arm from current uptime + disarm cleanly prevents reset.
    BgAutoResetState dyn = {};
    bgAutoResetArmFromNow(dyn, 120u, 180u);
    assert(dyn.armed && dyn.deadlineSec == 300u);
    assert(bgAutoResetStep(dyn, 250u) == kBgAutoResetNone);
    bgAutoResetDisarm(dyn);
    assert(!dyn.armed && dyn.deadlineSec == 0u);
    assert(bgAutoResetStep(dyn, 400u) == kBgAutoResetNone);

    // Runtime arm with deltaSec < kBgAutoResetMinS clamps up to 60s; deltaSec == 0 disarms.
    bgAutoResetArmFromNow(dyn, 100u, 10u);
    assert(dyn.armed && dyn.deadlineSec == 100u + kBgAutoResetMinS);
    bgAutoResetArmFromNow(dyn, 100u, 0u);
    assert(!dyn.armed && !dyn.triggered && dyn.deadlineSec == 0u);

    // Re-arming after a previous trigger resets triggered=false and fires again at new deadline.
    bgAutoResetArmFromNow(st, 500u, 120u);
    assert(st.armed && !st.triggered && st.deadlineSec == 620u);
    assert(bgAutoResetStep(st, 619u) == kBgAutoResetNone);
    assert(bgAutoResetStep(st, 620u) == kBgAutoResetReboot);

    // Overflow saturation near UINT32_MAX.
    bgAutoResetArmFromNow(dyn, UINT32_MAX - 10u, 300u);
    assert(dyn.armed && dyn.deadlineSec == UINT32_MAX);
}

// A round of the monitor ends while its looking thread sleeps or hangs in the process list, and "bootguard autoreset" begins the next one: the old
// thread has to stop when it wakes, not go on beside the new one.
static void testLookRounds() {
    volatile uint32_t round = 0u;
    const uint32_t first = bgLookBegin(&round);
    assert(bgLookGoesOn(&round, first));
    bgLookEnd(&round, first);
    assert(!bgLookGoesOn(&round, first));
    const uint32_t second = bgLookBegin(&round);
    assert(!bgLookGoesOn(&round, first) && bgLookGoesOn(&round, second));

    // The monitor says it every turn while an autoreset still runs, and a round that is over ends no other.
    bgLookEnd(&round, first);
    assert(bgLookGoesOn(&round, second));
    bgLookEnd(&round, second);
    bgLookEnd(&round, second);
    const uint32_t third = bgLookBegin(&round);
    assert(!bgLookGoesOn(&round, first) && !bgLookGoesOn(&round, second) && bgLookGoesOn(&round, third));

    // A round that began without the one before having ended (the thread could not be started) takes over as well.
    const uint32_t fourth = bgLookBegin(&round);
    assert(!bgLookGoesOn(&round, third) && bgLookGoesOn(&round, fourth));

    // Round again after 2^32: the numbers in use still differ.
    round = 0xffffffffu;
    const uint32_t wrapped = bgLookBegin(&round);
    bgLookEnd(&round, 0xffffffffu);
    assert(bgLookGoesOn(&round, wrapped));
}

} // namespace

int main() {
    testPackClassifyAndForeignGuard();
    testMultiBootCrashLoopAndFallback();
    testCrashAfterDesktop();
    testWatchdogStateMachine();
    testLookRounds();
    testHilAutoResetWatchdog();
    std::printf("PASS: boot_guard_host_test (6/6 suites: cell-guard, crash-loop fallback, crash after the desktop, WS watchdog, rounds of the look, HIL autoreset + ASan/UBSan)\n");
    return 0;
}
