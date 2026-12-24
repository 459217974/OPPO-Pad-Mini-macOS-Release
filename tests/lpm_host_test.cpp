// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host unit tests for OPD2515 B5 Deep Sleep & DDR/LLCC policy (Opd2515LpmProto.h).
#include <cstdio>
#include <cstdlib>
#include "Opd2515LpmProto.h"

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

// What happens `lateMs` after a blank at `blankMs`, with the system awake and the panel on.
static BlankAction blankAt(uint32_t mode, uint64_t blankMs, uint64_t sinceInputMs, uint64_t sinceOnMs, uint64_t macOnMs,
                           uint64_t macOffMs, uint64_t lateMs) {
    return blankAction(mode, false, false, sinceInputMs, sinceOnMs, blankMs + lateMs, blankMs, macOnMs, macOffMs);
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
    CHECK(!railAllowed(mem, 2u, false) && railAllowed(mem, 2u, true) && !railAllowed(mem, 1u, false));
    const uint32_t sysN = sizeof(kRailSystemSleep) / sizeof(kRailSystemSleep[0]);
    CHECK(sysN <= kRailSetMax && railAllowed(kRailSystemSleep, sysN, true) && !railAllowed(kRailSystemSleep, sysN, false));
    CHECK(idleBlankTurnsOff(kIdleScreen, false, false, 60000u, 60000u) && idleBlankTurnsOff(kIdleSystem, false, false, 30000u, 30000u));
    CHECK(!idleBlankTurnsOff(kIdleAwake, false, false, 60000u, 60000u) && !idleBlankTurnsOff(kIdleModes, false, false, 60000u, 60000u));
    CHECK(!idleBlankTurnsOff(kIdleSystem, true, false, 60000u, 60000u));
    CHECK(!idleBlankTurnsOff(kIdleSystem, false, false, 2000u, 60000u) && !idleBlankTurnsOff(kIdleSystem, false, false, 60000u, 2000u));
    // The Sleep command right after a touch: the blank that follows the loss of the graphics capability turns the panel off.
    CHECK(idleBlankTurnsOff(kIdleSystem, false, true, 0u, 60000u) && idleBlankTurnsOff(kIdleScreen, false, true, 200u, 1000u));
    CHECK(!idleBlankTurnsOff(kIdleSystem, false, true, 60000u, 999u) && !idleBlankTurnsOff(kIdleSystem, true, true, 0u, 60000u));
    CHECK(!idleBlankTurnsOff(kIdleAwake, false, true, 60000u, 60000u) && !idleBlankTurnsOff(kIdleModes, false, true, 0u, 60000u));
    // "Turn display off" 2 s after input: the off request follows the blank, or comes first when the blank had to queue.
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 1000u, 0u, 0u) == kBlankWait);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 1000u, 60000u, 0u) == kBlankOff);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 1000u, 60001u, 1u) == kBlankOff);
    CHECK(blankAt(kIdleScreen, 60000u, 0u, 60000u, 1000u, 60039u, 40u) == kBlankOff);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 1000u, 59750u, 0u) == kBlankOff);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 1000u, 59749u, 0u) == kBlankWait);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 1000u, 59749u, 40u) == kBlankWake);
    // Off and on again while the blank queued: macOS lights the display, so the request no longer counts.
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 59900u, 59800u, 0u) == kBlankWait);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 59900u, 59800u, 40u) == kBlankWake);
    // The login window switches to the desktop: no request, so the display wakes once the wait is over.
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 1000u, 0u, 39u) == kBlankWait);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 1000u, 0u, 40u) == kBlankWake);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 50000u, 40000u, 40u) == kBlankWake);
    // Off and on again within the wait, or only on: macOS lights the display by itself.
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 60010u, 60001u, 40u) == kBlankKeep);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 60010u, 0u, 40u) == kBlankKeep);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 60010u, 0u, 39u) == kBlankWait);
    // On and then off within the wait: an off request this soon after an on request does not count.
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 60010u, 60020u, 20u) == kBlankWait);
    CHECK(blankAt(kIdleSystem, 60000u, 2000u, 60000u, 60010u, 60020u, 40u) == kBlankWake);
    // An off request before WindowServer has asked for on at all.
    CHECK(blankAt(kIdleSystem, 9000u, 9000u, 9000u, 0u, 9000u, 0u) == kBlankWait);
    CHECK(blankAt(kIdleSystem, 9000u, 9000u, 9000u, 0u, 9000u, 40u) == kBlankWake);
    // Just lit: the black frame about 10 ms after the on request, also when an off request comes that early.
    CHECK(blankAt(kIdleSystem, 60000u, 0u, 10u, 59990u, 0u, 0u) == kBlankWait);
    CHECK(blankAt(kIdleSystem, 60000u, 0u, 10u, 59990u, 30000u, 40u) == kBlankWake);
    CHECK(blankAt(kIdleSystem, 60000u, 0u, 60000u, 59990u, 60001u, 40u) == kBlankWake);
    CHECK(blankAt(kIdleSystem, 60000u, 0u, 999u, 1000u, 60001u, 40u) == kBlankWake);
    // Mode 0 and a panel that is off already never wait; the quiet time and the Sleep command need no request.
    CHECK(blankAt(kIdleAwake, 60000u, 2000u, 60000u, 1000u, 60000u, 0u) == kBlankWake);
    CHECK(blankAt(kIdleModes, 60000u, 60000u, 60000u, 1000u, 60000u, 0u) == kBlankWake);
    CHECK(blankAction(kIdleSystem, true, false, 60000u, 60000u, 60000u, 60000u, 1000u, 60000u) == kBlankWake);
    CHECK(blankAt(kIdleSystem, 60000u, 30000u, 30000u, 0u, 0u, 0u) == kBlankOff);
    CHECK(blankAction(kIdleSystem, false, true, 0u, 1000u, 60000u, 60000u, 0u, 0u) == kBlankOff);
    CHECK(blankAction(kIdleSystem, false, true, 0u, 999u, 60000u, 60000u, 0u, 0u) == kBlankWait);
    // WindowServer's requests count both ways; the framebuffer's own only lights the display.
    CHECK(macPowerCounts(true, false) && macPowerCounts(false, false));
    CHECK(macPowerCounts(true, true) && !macPowerCounts(false, true));
    CHECK(railAllowed(&bus, 1u, false) && !railAllowed(&mmcx, 1u, true));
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

static void testRemoteWake() {
    CHECK(remoteWake(true, false, true, true) == kRemoteLid);
    CHECK(remoteWake(true, true, false, false) == kRemoteNone);   // opened and closed again
    CHECK(remoteWake(false, false, false, true) == kRemoteCharger);
    CHECK(remoteWake(false, true, false, true) == kRemoteNone);   // charger with the cover closed
    CHECK(remoteWake(false, false, true, false) == kRemoteNone);  // unplugged
    CHECK(wakeIsDark(kAlarmNone, kRemoteNet) && wakeIsDark(kAlarmMaintenance, kRemoteNone));
    CHECK(!wakeIsDark(kAlarmNone, kRemoteLid) && !wakeIsDark(kAlarmUser, kRemoteNone));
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
    const uint64_t two[kAlarmCount] = { 5000u, 1500u, 0u, 0u };
    CHECK(nextAlarm(two, 1000u, &sec) == kAlarmMaintenance && sec == 500u);
    CHECK(nextAlarm(two, 1520u, &sec) == kAlarmMaintenance && sec == kFreezeMinSec); // rang on the way into sleep
    CHECK(nextAlarm(two, 1600u, &sec) == kAlarmUser && sec == 3400u);                // left over
    CHECK(!alarmIsDark(kAlarmUser) && alarmIsDark(kAlarmService) && !alarmIsDark(kAlarmNone));
}

int main() {
    testFreeze();
    testPsciOsiSelection();
    testDdrFloorsAnd4cc();
    testAlarms();
    testRemoteWake();
    std::printf("lpm_host_test: ALL PASS (5/5 suites)\n");
    return 0;
}
