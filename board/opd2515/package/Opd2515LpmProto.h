// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency protocol & policy core for OPD2515 B5 Deep Sleep (CL5/SS3) & DDR/LLCC scaling.
// Shared directly between Opd2515Lpm.cpp (kernel) and tests/lpm_host_test.cpp (Gate C).
// Verified against capture/live.dts, qcom_lpm.ko, and capture/groundtruth/thermal_power/cmd_db.txt.
#ifndef OPD2515_LPM_PROTO_H
#define OPD2515_LPM_PROTO_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_lpm {

// ---------------------------------------------------------------------------
// 1. Hardware read-only sleep-stats addresses (capture/live.dts)
// ---------------------------------------------------------------------------
constexpr uint64_t kRpmhStatsPhys      = 0x0c3f0000ULL; // qcom,rpmh-stats-v4 (size 0x400)
constexpr uint32_t kRpmhStatsSize      = 0x400u;
constexpr uint64_t kCpussSleepPhys     = 0x18870000ULL; // qcom,cpuss-sleep-stats-v6 (size 0x4000)
constexpr uint32_t kCpussSleepSize     = 0x4000u;
constexpr uint64_t kSysPmVxPhys        = 0x0c320000ULL; // qcom,sys-pm-violators (size 0x400)
constexpr uint32_t kSysPmVxSize        = 0x400u;
constexpr uint32_t kQtimerHz           = 19200000u;     // 19.2 MHz always-on arch timer

// ---------------------------------------------------------------------------
// 2. PSCI CPU_SUSPEND OSI state selection (matches 0014-opd2515-psci-cpu-idle.patch)
// ---------------------------------------------------------------------------
constexpr uint32_t kPsciMaxCpus        = 8u;
constexpr uint32_t kPsciStateC4        = 0x00000004u;
constexpr uint32_t kPsciStateCl5       = 0x01000054u; // cluster-pd0 / cluster-pd1 (level 1)
constexpr uint32_t kPsciStateSs3       = 0x0200b354u; // cluster-pd2 (level 2, do NOT OR with CL5!)

constexpr uint32_t kResC4PerfUs        = 560u;
constexpr uint32_t kResC4PrimeUs       = 686u;
constexpr uint32_t kResCl5Us           = 9144u;
constexpr uint32_t kResSs3Us           = 10150u;

constexpr uint32_t kCluster0Size       = 6u; // cpu@0..500 (Aff2=0)
constexpr uint32_t kCluster1Size       = 2u; // cpu@10000..10100 (Aff2=1)
constexpr uint32_t kAllCpusSize        = 8u;

static inline uint32_t popcount8(uint32_t m) {
    m &= 0xffu;
    uint32_t c = 0u;
    while (m) { m &= (m - 1u); ++c; }
    return c;
}

static inline uint64_t minPopForMask(uint32_t mask, const uint64_t nextPop[kPsciMaxCpus]) {
    uint64_t best = ~0ULL;
    for (uint32_t i = 0u; i < kPsciMaxCpus; ++i) {
        if ((mask & (1u << i)) != 0u && nextPop[i] < best) {
            best = nextPop[i];
        }
    }
    return best;
}

// Pure OSI last-man decision mirroring 0014-opd2515-psci-cpu-idle.patch.
// Caller has already verified cpu is C4-eligible and added cpu's bit into idleMask.
// Returns 1=C4, 2=CL5, 3=SS3.
static inline uint32_t selectPsciOsiState(uint32_t mode, bool osiEnabled, bool isPrime,
                                          uint32_t cl0Mask, uint32_t cl1Mask, uint32_t idleMask,
                                          const uint64_t nextPop[kPsciMaxCpus], uint64_t nowTicks,
                                          uint64_t resCl5Ticks, uint64_t resSs3Ticks) {
    if (!osiEnabled || mode < 2u) return 1u;
    const uint32_t allMask = (cl0Mask | cl1Mask) & 0xffu;
    if (mode >= 3u && popcount8(allMask) == kAllCpusSize && (idleMask & allMask) == allMask) {
        const uint64_t mp = minPopForMask(allMask, nextPop);
        if (mp > nowTicks && (mp - nowTicks) >= resSs3Ticks) {
            return 3u;
        }
    }
    const uint32_t clMask = isPrime ? (cl1Mask & 0xffu) : (cl0Mask & 0xffu);
    const uint32_t clNeed = isPrime ? kCluster1Size : kCluster0Size;
    if (popcount8(clMask) == clNeed && (idleMask & clMask) == clMask) {
        const uint64_t mp = minPopForMask(clMask, nextPop);
        if (mp > nowTicks && (mp - nowTicks) >= resCl5Ticks) {
            return 2u;
        }
    }
    return 1u;
}

// ---------------------------------------------------------------------------
// 3. DDR / LLCC paired safety floors (live.dts ddr-freq-table / llcc-freq-table)
// ---------------------------------------------------------------------------
constexpr uint32_t kDdrMinLitKbps      = 4512000u;  // LLCC min OPP 282 MHz @ buswidth=16
constexpr uint32_t kDdrMinSleepMcKbps  = 2188800u;  // DDR min OPP 547.2 MHz @ buswidth=4 (Android idle)
constexpr uint32_t kDdrMinSleepShKbps  = 4512000u;  // LLCC min OPP 282 MHz @ buswidth=16
constexpr uint32_t kDdrRestoreKbps     = 16500000u; // safe active high floor (AB=IB)
constexpr uint32_t kDdrMaxKbps         = 20832031u; // matches iceland max

struct DdrVotePair {
    uint32_t mcKbps;
    uint32_t shKbps;
};

// Clamp a requested sleep floor (when display is dark & in DSI ULPS).
// mcKbps == 0 means disabled (returns {0, 0}).
static inline DdrVotePair clampDdrSleepPair(uint32_t reqMcKbps) {
    if (reqMcKbps == 0u) return { 0u, 0u };
    uint32_t mc = reqMcKbps;
    if (mc < kDdrMinSleepMcKbps) mc = kDdrMinSleepMcKbps;
    if (mc > kDdrMaxKbps)        mc = kDdrMaxKbps;
    uint32_t sh = (mc < kDdrMinSleepShKbps) ? kDdrMinSleepShKbps : mc;
    return { mc, sh };
}

static inline bool isLitDdrVoteAllowed(uint32_t reqKbps, uint32_t swapAcceptedCount) {
    return swapAcceptedCount > 0u && reqKbps >= kDdrMinLitKbps && reqKbps <= kDdrMaxKbps;
}

// ---------------------------------------------------------------------------
// 4. rpmh-stats-v4 4CC helper (qcom_stats.c: stat_type is 4 printable ASCII chars)
// ---------------------------------------------------------------------------
static inline bool isPrintable4cc(uint32_t v) {
    if (v == 0u || v == 0xffffffffu) return false;
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint8_t c = static_cast<uint8_t>((v >> (i * 8u)) & 0xffu);
        if (c < 0x20u || c > 0x7eu) return false;
    }
    return true;
}

static inline uint64_t qtimerTicksToMs(uint64_t ticks) {
    return ticks / 19200ULL;
}

// ---------------------------------------------------------------------------
// 5. Suspend-to-idle (`pm freeze`, 0043-opd2515-s2idle-core.patch)
// ---------------------------------------------------------------------------
constexpr uint32_t kFreezeMinSec       = 3u;
constexpr uint32_t kFreezeMaxSec       = 300u;
constexpr uint32_t kWdtFreezeMaxMs     = 25000u;
constexpr uint32_t kFreezePollMs       = 50u;  // shorter than a quick tap of the power key
constexpr uint32_t kFreezeKeyHoldPolls = 60u;  // 3 s: a key that stays down still wakes
constexpr uint32_t kFreezeWakeKey      = 1u;

static inline uint32_t clampFreezeSec(uint32_t sec) {
    return sec < kFreezeMinSec ? kFreezeMinSec : (sec > kFreezeMaxSec ? kFreezeMaxSec : sec);
}

// The power key wakes on its release, so the buttons driver never sees the press and does not lock the screen
// again. A key that is already down at the freeze has to come up first.
struct FreezeKey {
    bool     armed;
    uint32_t heldPolls;
};

static inline uint32_t freezeKeyPoll(FreezeKey &k, bool readOk, bool down) {
    if (!readOk) return 0u;
    if (!k.armed) {
        k.armed = !down;
        return 0u;
    }
    if (down) return ++k.heldPolls >= kFreezeKeyHoldPolls ? kFreezeWakeKey : 0u;
    return k.heldPolls != 0u ? kFreezeWakeKey : 0u;
}

// The key raised its wake interrupt: a tap that was already over when it was read still wakes.
static inline void freezeKeyIrq(FreezeKey &k) {
    k.armed = true;
    if (k.heldPolls == 0u) k.heldPolls = 1u;
}

// ---------------------------------------------------------------------------
// 6. Wake sources that work with the application processor subsystem off (qcom,pdc + qcom,rpmh-rsc)
// ---------------------------------------------------------------------------
constexpr uint64_t kPdcPhys            = 0x0b220000ULL;
constexpr uint64_t kApssRscPhys        = 0x18920000ULL; // drv-2, the HLOS client
constexpr uint32_t kPdcEnableBank      = 0x010u;        // one bit per pin before version 3.2; absent from 3.2 on, where a read resets the SoC
constexpr uint32_t kPdcCfg             = 0x110u;        // one word per pin
constexpr uint32_t kPdcVersion         = 0x1000u;
constexpr uint32_t kPdcVersion32       = 0x00030200u;
constexpr uint32_t kPdcLevelHigh       = 4u;
constexpr uint32_t kPdcCfgEnable       = 1u << 3;       // version 3.2 and later
constexpr uint32_t kPdcPinSpmi0        = 1u;            // spmi@c426000 periph_irq: level high
constexpr uint32_t kIntidSpmi0         = 32u + 0x2e9u + kPdcPinSpmi0; // qcom,pdc-ranges <0 0x2e9 0x26>

// The RSC's wake timer: the counter value goes into 32 low and 24 high bits, valid with bit 31 of the high word.
constexpr uint32_t kRscNextWakeHi      = 0x038u;
constexpr uint32_t kRscNextWakeLo      = 0x040u;
static inline uint32_t rscNextWakeHi(uint64_t cval) {
    return (static_cast<uint32_t>(cval >> 32) & 0x00ffffffu) | 0x80000000u;
}

// The sleep and wake request sets the RSC sends by itself when the subsystem goes off and comes back.
// apps_rsc tcs-config <ACTIVE 3> <SLEEP 2> <WAKE 2> <CONTROL 0> <FAST_PATH 1>.
constexpr uint32_t kTcsBase            = 0xd00u;
constexpr uint32_t kTcsStride          = 672u;
constexpr uint32_t kTcsCmdStride       = 24u;
constexpr uint32_t kTcsWaitForCmpl     = 0x20u; // one bit per command: it completes before the next one starts
constexpr uint32_t kTcsCmdEnable       = 0x2cu;
constexpr uint32_t kTcsCmdMsgid        = 0x34u;
constexpr uint32_t kTcsCmdAddr         = 0x38u;
constexpr uint32_t kTcsCmdData         = 0x3cu;
constexpr uint32_t kTcsCmdStatus       = 0x40u; // bit 0 issued, 8 sent, 16 completed
constexpr uint32_t kTcsSleepFirst      = 3u;
constexpr uint32_t kTcsWakeFirst       = 5u;
constexpr uint32_t kTcsCmds            = 16u;
constexpr uint32_t kTcsMsgWrite        = 8u | (1u << 16);
constexpr uint32_t kTcsMsgResponse     = 1u << 8;
constexpr uint32_t kRailSetMax         = 2u * kTcsCmds;

constexpr uint32_t kRailWakeStanding   = 0xffffffffu;
constexpr uint32_t kRailWakeOrLow      = 0xfffffffeu; // a bus: the standing vote if it asks for anything, else kBusLow
constexpr uint32_t kBusNone            = 0x40000000u; // commit
constexpr uint32_t kBusValid           = 1u << 29;
constexpr uint32_t kBusLow             = 0x60004001u; // commit, valid, one unit of average and of peak bandwidth

struct RailVote {
    uint32_t addr;
    uint32_t sleep;
    uint32_t wake;
};

// `kern.opd2515.idle_sleep`: what an idle macOS may do.
enum IdleSleepMode : uint32_t {
    kIdleAwake  = 0u, // the panel stays on
    kIdleScreen = 1u, // macOS's display-sleep timer turns the panel off and locks
    kIdleSystem = 2u, // and its system-sleep timer powers the SoC down until the power key
    kIdleModes  = 3u,
};
// From boot, as on a Mac: the display-sleep and system-sleep times of System Settings decide. A write of the sysctl replaces it.
constexpr uint32_t kIdleDefault = kIdleSystem;
// Alarms powerd sets before the system sleeps, each for one point in time. It chooses them by the user's settings
// (powernap, tcpkeepalive, scheduled wakes), so the board only has to keep the earliest.
// Every remote processor's message to the CPUs arrives on this interrupt (IPCC, SPI 246).
constexpr uint32_t kIntidIpcc = 278u;
// Interrupt of pipe 2 of the Wi-Fi chip (SPI 0x382, third of `interrupts` of qcom,wcn7750 in live.dts): its firmware asks
// for the host with a message there. The driver polls, so it is enabled only while the system sleeps.
constexpr uint32_t kIntidWifiCe2 = 32u + 0x382u;

// Why a sleep ended other than by the power key, an alarm or its limit.
enum RemoteWake : uint32_t { kRemoteNone = 0u, kRemoteLid = 1u, kRemoteCharger = 2u, kRemoteNet = 3u };

// The cover decides first. Plugging in a charger wakes only with the cover open, as on a MacBook.
inline uint32_t remoteWake(bool lidOpened, bool lidClosed, bool wasOnline, bool isOnline) {
    if (lidOpened && !lidClosed) return kRemoteLid;
    return !lidClosed && !wasOnline && isOnline ? kRemoteCharger : kRemoteNone;
}

// The Wi-Fi chip did not suspend when the system went to sleep: it can neither save power nor wake the system. It is asked
// again between two freezes. The wait doubles, so that a firmware that keeps refusing costs little.
constexpr uint32_t kNetRetryFirstSec = 10u;
constexpr uint32_t kNetRetryMaxSec   = 600u;
struct NetRetry {
    uint32_t count  = 0u;
    uint32_t dueSec = kNetRetryFirstSec; // seconds since the sleep began
};
inline bool netRetryDue(const NetRetry &r, uint32_t gone) { return gone >= r.dueSec; }
inline void netRetryDone(NetRetry &r, uint32_t gone) {
    ++r.count;
    const uint32_t wait = r.count < 6u ? kNetRetryFirstSec << r.count : kNetRetryMaxSec;
    r.dueSec = gone + (wait < kNetRetryMaxSec ? wait : kNetRetryMaxSec);
}
// The length of the next freeze: it ends when the next request is due, even if no other processor interrupts it.
inline uint32_t netRetryFreezeSec(const NetRetry &r, uint32_t gone, uint32_t sec) {
    const uint32_t left = r.dueSec > gone + kFreezeMinSec ? r.dueSec - gone : kFreezeMinSec;
    return left < sec ? left : sec;
}

enum WakeAlarm : uint32_t {
    kAlarmUser        = 0u, // a scheduled wake: the screen goes on
    kAlarmMaintenance = 1u, // the system wakes with the screen off and goes back to sleep by itself
    kAlarmService     = 2u,
    kAlarmTest        = 3u, // `kern.opd2515.sleep_alarm`
    kAlarmNone        = 4u, // no alarm; its place in the list stays empty
    kAlarmCharge      = 5u, // the charging session did not end before the sleep, see ChargeRetry
    kAlarmCount       = 6u,
};
static inline bool alarmIsDark(uint32_t kind) { return kind != kAlarmUser && kind != kAlarmNone && kind < kAlarmCount; }
static inline bool wakeIsDark(uint32_t alarm, uint32_t remote) { return alarmIsDark(alarm) || remote == kRemoteNet; }

// kern.opd2515.sleep_charge_retry: a charging session that does not end before a sleep leaves the charger's input off until
// the wake. Such a sleep is short: a wake with the screen off lets the charger start over and the next sleep asks again. The
// wait doubles from one failure to the next, up to an hour.
constexpr uint32_t kChargeRetryFirstSec = 60u;
constexpr uint32_t kChargeRetryMaxSec   = 3600u;
struct ChargeRetry {
    uint32_t fails; // in a row

    // Before a sleep. `ended`: the session has ended. `wasDark`: the last sleep ended with the screen off. `lit`: the
    // screen was on since, also when somebody turned it on in that wake; the count then starts again. Returns the seconds
    // until the wake, 0 for none.
    uint32_t step(bool ended, bool wasDark, bool lit) {
        if (ended) { fails = 0u; return 0u; }
        if (!wasDark || lit) fails = 0u;
        const uint32_t sec = fails < 6u ? kChargeRetryFirstSec << fails : kChargeRetryMaxSec;
        if (fails < 6u) ++fails;
        return sec < kChargeRetryMaxSec ? sec : kChargeRetryMaxSec;
    }
};

// The UTC time of an IOPMCalendarStruct, in seconds since 1970; 0 when it is not a date.
static inline uint64_t calendarToUtc(uint32_t year, uint32_t month, uint32_t day, uint32_t hour, uint32_t min, uint32_t sec) {
    constexpr uint16_t kBefore[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    if (year < 1970u || year > 2099u || month < 1u || month > 12u || day < 1u || day > 31u) return 0u;
    const uint64_t days = (year - 1970u) * 365u + (year - 1969u) / 4u + kBefore[month - 1u] +
                          ((year % 4u == 0u && month > 2u) ? 1u : 0u) + day - 1u;
    return days * 86400u + hour * 3600u + min * 60u + sec;
}

// The earliest alarm, and the seconds until it. An alarm that has just passed rings after the shortest sleep; one
// further back is left over and does not count.
static inline uint32_t nextAlarm(const uint64_t utc[kAlarmCount], uint64_t now, uint32_t *sec) {
    constexpr uint64_t kLate = 60u;
    uint32_t kind = kAlarmNone;
    for (uint32_t i = 0; i < kAlarmCount; ++i) {
        if (utc[i] == 0u || utc[i] + kLate < now) continue;
        if (kind == kAlarmNone || utc[i] < utc[kind]) kind = i;
    }
    if (kind == kAlarmNone) return kind;
    const uint64_t left = utc[kind] > now + kFreezeMinSec ? utc[kind] - now : kFreezeMinSec;
    *sec = left > 0xffffffffu ? 0xffffffffu : static_cast<uint32_t>(left);
    return kind;
}

constexpr uint32_t kSleepOffOnMs   = 1000u;  // the panel has been on for this long before a sleep turns it off

// A blank alone does not turn the panel off: macOS also blanks the display while it switches between the desktop and the
// login window, and the touch driver does not see input from a USB or Bluetooth keyboard or mouse. Display sleep, "turn
// display off" and a lock come with macOS's report that its display is off (blankDecide), and its report that the display
// is on lights the panel again.
// `noGraphics`: the system gave up its graphics capability on the way into sleep. That blank turns the panel off without
// a report; waking the display for it would cancel the sleep.
inline bool idleBlankTurnsOff(uint32_t mode, bool screenOff, bool noGraphics, uint64_t sinceOnMs) {
    if (mode == kIdleAwake || mode >= kIdleModes || screenOff) return false;
    return noGraphics && sinceOnMs >= kSleepOffOnMs;
}

// macOS tells its programs that it is going to sleep (kIOMessageSystemWillSleep) long before the drivers go down, and
// WindowServer blanks a lit screen some 80 ms later. In that time a wake of the display for the blank (`fb autowake`)
// or the touch driver's report that somebody is there (`kbd keepalive`, every 45 s) makes macOS call the sleep off, so
// both wait from the announcement until the sleep has come or been called off. sinceMs: how long ago the announcement
// was, ~0 = none. One that has led to neither after kOnItsWayMs no longer counts.
constexpr uint64_t kOnItsWayMs = 60000u;
constexpr bool sleepOnItsWay(uint64_t sinceMs) { return sinceMs < kOnItsWayMs; }
constexpr bool blankWakesScreen(bool wanted, bool screenOff, uint64_t sinceMs) { return wanted && !screenOff && !sleepOnItsWay(sinceMs); }

// macOS turns its display off for display sleep and for "Turn display off" (hot corner, pmset displaysleepnow), which can
// come right after input. Two parts of macOS say so, and neither does when the picture switches between the login window
// and the desktop:
//   - WindowServer asks the built-in display for power state 0, within a few milliseconds of the blank.
//   - powerd publishes the display state, which opd-unlockd writes to kern.opd2515.mac_display, some 20 ms before it.
// Either is enough. A request can come before the blank by more than that: the blank queues behind the previous frame,
// whose GPU fence (CPU copy path, 200 ms) and latch (50 ms) both have timeouts.
// The decision always waits until kBlankOffWaitMs after the blank, so a display that goes on again at once stays lit.
// Without a report by then it keeps waiting, every kBlankOffWaitMs, until kBlankReportMs after the blank: powerd's state
// passes through opd-unlockd, which a busy system (an on-tablet build) can hold up. Only then is the display woken
// (kBlankWake): the wake is user activity to macOS and calls off display sleep and idle system sleep. It exists for a
// display that macOS has turned off without either report: the panel would go on showing the old picture, also over a
// lock, while macOS draws nothing new.
constexpr uint32_t kBlankOffBeforeMs = 250u;
constexpr uint32_t kBlankOffWaitMs   = 40u;
constexpr uint32_t kBlankReportMs    = 2000u;
// A signal without an on of its own (WindowServer when it has not turned this display on yet, powerd before opd-unlockd
// wrote its first state) has its off count once it has stood this long. A new WindowServer sets the display up with an
// off and an on.
constexpr uint32_t kFirstOffHoldMs   = 1000u;

enum BlankAction : uint32_t {
    kBlankWake = 0u, // keep the picture and wake the display
    kBlankOff  = 1u, // draw the blank and turn the panel off
    kBlankWait = 2u, // keep the picture and decide again kBlankOffWaitMs later
    kBlankKeep = 3u, // keep the picture; macOS turned the display on again by itself
};

enum BlankWhy : uint32_t {
    kWhySleep    = 0u, // the system is on its way into sleep
    kWhyPower    = 1u, // WindowServer asked for power state 0
    kWhyDisplay  = 2u, // powerd reported the display off
    kWhyBoth     = 3u,
    kWhyMode     = 4u, // idle_sleep is 0
    kWhyPanelOff = 5u,
    kWhyJustLit  = 6u, // the panel has been on for less than kSleepOffOnMs
    kWhyOnAgain  = 7u, // macOS turned the display on after the blank
    kWhyNoSignal = 8u, // neither part of macOS reported off near the blank, until kBlankReportMs after it
    kWhyTooSoon  = 9u, // an off came near the blank, but without an on before it or too close to one
    kWhyCount    = 10u,
};

inline const char *blankWhyName(uint32_t why) {
    constexpr const char *kNames[kWhyCount] = { "system-sleep", "windowserver", "powerd", "windowserver+powerd",
        "idle_sleep=0", "panel-already-off", "panel-just-lit", "macos-on-again", "no-off-signal", "off-too-close-to-on" };
    return why < kWhyCount ? kNames[why] : "?";
}
inline const char *blankActionName(uint32_t action) {
    return action == kBlankOff ? "OFF" : action == kBlankKeep ? "keep" : action == kBlankWait ? "wait" : "relight";
}

// One signal's latest on and off, on the same clock as the blank; 0 when there was none.
struct MacSignal {
    uint64_t onMs;
    uint64_t offMs;
};

struct BlankInput {
    uint32_t  mode;
    bool      screenOff;
    bool      noGraphics;
    uint64_t  sinceInputMs; // at the blank, since the touch driver's latest input; for `pm sys status` only
    uint64_t  sinceOnMs;    // at the blank
    uint64_t  nowMs;
    uint64_t  blankMs;
    MacSignal power;        // WindowServer
    MacSignal display;      // powerd
};

struct BlankDecision {
    BlankAction action;
    BlankWhy    why;
};

inline bool offNearBlank(const MacSignal &s, uint64_t blankMs) {
    return s.offMs != 0u && s.offMs + kBlankOffBeforeMs >= blankMs;
}

// An off counts only a second after the latest on of either signal, so one contradicts the other's off. Without an on of
// its own it counts after kFirstOffHoldMs, so an on that follows contradicts it.
inline bool offFollowsOn(const MacSignal &s, uint64_t lastOnMs, uint64_t blankMs) {
    return offNearBlank(s, blankMs) && s.offMs >= lastOnMs + kSleepOffOnMs;
}
inline bool offCounts(const MacSignal &s, uint64_t lastOnMs, uint64_t blankMs, uint64_t nowMs) {
    return offFollowsOn(s, lastOnMs, blankMs) && (s.onMs != 0u || nowMs >= s.offMs + kFirstOffHoldMs);
}
inline bool offHeld(const MacSignal &s, uint64_t lastOnMs, uint64_t blankMs, uint64_t nowMs) {
    return offFollowsOn(s, lastOnMs, blankMs) && !offCounts(s, lastOnMs, blankMs, nowMs);
}

inline BlankDecision blankDecide(const BlankInput &in) {
    if (idleBlankTurnsOff(in.mode, in.screenOff, in.noGraphics, in.sinceOnMs)) return { kBlankOff, kWhySleep };
    if (in.mode == kIdleAwake || in.mode >= kIdleModes) return { kBlankWake, kWhyMode };
    if (in.screenOff) return { kBlankWake, kWhyPanelOff };
    if (in.nowMs < in.blankMs + kBlankOffWaitMs) return { kBlankWait, kWhyNoSignal };

    const uint64_t lastOn = in.power.onMs > in.display.onMs ? in.power.onMs : in.display.onMs;
    const uint64_t lastOff = in.power.offMs > in.display.offMs ? in.power.offMs : in.display.offMs;
    const bool lit = in.sinceOnMs >= kSleepOffOnMs;
    const bool power = lit && offCounts(in.power, lastOn, in.blankMs, in.nowMs);
    const bool display = lit && offCounts(in.display, lastOn, in.blankMs, in.nowMs);
    if (power || display) return { kBlankOff, power && display ? kWhyBoth : power ? kWhyPower : kWhyDisplay };
    if (lastOn >= in.blankMs && lastOn >= lastOff) return { kBlankKeep, kWhyOnAgain };
    if (!offNearBlank(in.power, in.blankMs) && !offNearBlank(in.display, in.blankMs))
        return { in.nowMs < in.blankMs + kBlankReportMs ? kBlankWait : kBlankWake, kWhyNoSignal };
    if (lit && (offHeld(in.power, lastOn, in.blankMs, in.nowMs) || offHeld(in.display, lastOn, in.blankMs, in.nowMs)))
        return { kBlankWait, kWhyTooSoon };
    return { kBlankWake, lit ? kWhyTooSoon : kWhyJustLit };
}

// The blank that waits for a decision, on the display's work loop and the decision's thread call. The first blank holds it
// through every kBlankWait until a final decision; the blanks that come meanwhile are covered by that decision. A blank
// that comes while the final decision is being made gets one of its own: blankSlotSettle returns it.
struct BlankSlot {
    uint64_t at;     // 0 when no blank waits
    uint64_t latest; // the latest blank that asked to wait
    uint32_t arms;   // blanks that asked to wait
};

// A blank that keeps its picture asks for a decision. True: it holds the slot, and its decision has to be scheduled.
inline bool blankSlotArm(BlankSlot &s, uint64_t at) {
    __atomic_store_n(&s.latest, at, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&s.arms, 1u, __ATOMIC_SEQ_CST);
    uint64_t none = 0u;
    return __atomic_compare_exchange_n(&s.at, &none, at, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

// The blank to decide about now, 0 for none, and the count of blanks that asked so far.
inline uint64_t blankSlotPeek(BlankSlot &s, uint32_t *arms) {
    *arms = __atomic_load_n(&s.arms, __ATOMIC_SEQ_CST);
    return __atomic_load_n(&s.at, __ATOMIC_SEQ_CST);
}

// After the decision about `at`: kBlankWait keeps the slot for the next look. Any other decision frees it and returns a
// blank that asked after blankSlotPeek, 0 when none did; that blank needs blankSlotArm again.
inline uint64_t blankSlotSettle(BlankSlot &s, uint64_t at, uint32_t arms, BlankAction action) {
    if (action == kBlankWait) return 0u;
    uint64_t held = at;
    (void)__atomic_compare_exchange_n(&s.at, &held, 0u, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return __atomic_load_n(&s.arms, __ATOMIC_SEQ_CST) != arms ? __atomic_load_n(&s.latest, __ATOMIC_SEQ_CST) : 0u;
}

// The latest on and off of one signal in mach time, 0 when there was none, and how many came.
struct MacSignalLog {
    uint64_t onAt;
    uint64_t offAt;
    uint64_t roseAt; // first on after an off, excluding repeated reports
    uint64_t fellAt; // first off after an on
    uint32_t writers;
    uint32_t ons;
    uint32_t offs;
};

struct MacSignals {
    MacSignalLog power;        // WindowServer's power requests
    MacSignalLog display;      // powerd's display state, from kern.opd2515.mac_display
    int32_t displayState = -1; // -1 until the first write
};

// Start before sampling the clock. Overlapping reports from the same source
// cannot establish the order of edges, even if their final timestamps agree.
inline bool beginMacSignal(MacSignalLog &s) {
    return __atomic_fetch_add(&s.writers, 1u, __ATOMIC_SEQ_CST) == 0u;
}

inline void endMacSignal(MacSignalLog &s) {
    __atomic_fetch_sub(&s.writers, 1u, __ATOMIC_SEQ_CST);
}

inline void macSignalNote(MacSignalLog &s, bool on, uint64_t at) {
    auto *stamp = on ? &s.onAt : &s.offAt;
    uint64_t last = __atomic_load_n(stamp, __ATOMIC_SEQ_CST);
    while (at > last && !__atomic_compare_exchange_n(stamp, &last, at, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
    const uint64_t other = __atomic_load_n(on ? &s.offAt : &s.onAt, __ATOMIC_SEQ_CST);
    if (at > other && other > last) {
        __atomic_store_n(on ? &s.roseAt : &s.fellAt, at, __ATOMIC_SEQ_CST);
    }
    __atomic_fetch_add(on ? &s.ons : &s.offs, 1u, __ATOMIC_RELAXED);
}

inline void macPowerNote(MacSignals &s, bool on, uint64_t at) { macSignalNote(s.power, on, at); }

// Only a change is an event: opd-unlockd writes the state again when it starts.
inline void macDisplayNote(MacSignals &s, bool on, uint64_t at) {
    if (__atomic_exchange_n(&s.displayState, on ? 1 : 0, __ATOMIC_ACQ_REL) != (on ? 1 : 0)) macSignalNote(s.display, on, at);
}

inline bool macSignalIsOff(const MacSignalLog &s) {
    return __atomic_load_n(&s.offAt, __ATOMIC_SEQ_CST) > __atomic_load_n(&s.onAt, __ATOMIC_SEQ_CST);
}

// A panel that went off for macOS, for a signal or for the blank on the way into sleep, is looked at again (macRelights)
// whenever macOS may have turned its display on: either signal reports on, the system gets its graphics capability back,
// macOS calls a sleep off, or the system has powered on. The graphics capability comes back with every full wake: after
// the driver's sleep, after a dark wake, after a sleep called off once the capability was gone, and with idle_sleep=1,
// where the driver's sleep does not run.
// Whether such a panel goes on again. Neither signal may still say off: WindowServer may light the
// display for a moment while it changes sessions behind a lock, and powerd's state stays off if nobody uses the system.
// A closed cover and a system without graphics keep the panel off.
inline bool macRelights(const MacSignals &s, bool noGraphics, bool lidClosed) {
    return !noGraphics && !lidClosed && !macSignalIsOff(s.power) && !macSignalIsOff(s.display);
}

// A short power press darkens the panel independently of macOS. A change of
// session or a repeated "on" is not a display wake. Both reports must cover
// the same dark interval, strictly after the press and before either "on".
enum class ButtonDisplay : uint8_t { None, RequestSleep, Relight };

// The control app waits for the session transition before asking for display
// sleep. A short pulse during the transition does not count as a wake.
constexpr uint32_t kButtonDisplayDelayMs = 750u;
constexpr uint32_t kButtonDisplayOverlapMs = 30u;

inline ButtonDisplay buttonDisplay(const MacSignals &s, uint64_t buttonAt, uint64_t ageMs, uint64_t ticksPerMs) {
    const auto stable = [&] {
        return !__atomic_load_n(&s.power.writers, __ATOMIC_SEQ_CST) &&
               !__atomic_load_n(&s.display.writers, __ATOMIC_SEQ_CST) &&
               __atomic_load_n(&s.displayState, __ATOMIC_ACQUIRE) == 1;
    };
    if (!buttonAt || !ticksPerMs || !stable()) return ButtonDisplay::None;
    const uint64_t wsOff = __atomic_load_n(&s.power.offAt, __ATOMIC_SEQ_CST);
    const uint64_t pdOff = __atomic_load_n(&s.display.offAt, __ATOMIC_SEQ_CST);
    const uint64_t wsOn = __atomic_load_n(&s.power.onAt, __ATOMIC_SEQ_CST);
    const uint64_t pdOn = __atomic_load_n(&s.display.onAt, __ATOMIC_SEQ_CST);
    if (wsOn <= wsOff || pdOn <= pdOff) return ButtonDisplay::None;
    // The display work loop and powerd can publish on different threads.
    // A partial snapshot cannot authorize a delayed request or a relight.
    const auto current = [&] {
        return stable() &&
               wsOn == __atomic_load_n(&s.power.onAt, __ATOMIC_SEQ_CST) &&
               pdOn == __atomic_load_n(&s.display.onAt, __ATOMIC_SEQ_CST) &&
               wsOff == __atomic_load_n(&s.power.offAt, __ATOMIC_SEQ_CST) &&
               pdOff == __atomic_load_n(&s.display.offAt, __ATOMIC_SEQ_CST);
    };
    if (wsOff < buttonAt && pdOff < buttonAt && ageMs < 5000u && current()) return ButtonDisplay::RequestSleep;
    const uint64_t wsFall = __atomic_load_n(&s.power.fellAt, __ATOMIC_SEQ_CST);
    const uint64_t pdFall = __atomic_load_n(&s.display.fellAt, __ATOMIC_SEQ_CST);
    const uint64_t wsRise = __atomic_load_n(&s.power.roseAt, __ATOMIC_SEQ_CST);
    const uint64_t pdRise = __atomic_load_n(&s.display.roseAt, __ATOMIC_SEQ_CST);
    const uint64_t dark = wsFall > pdFall ? wsFall : pdFall;
    const uint64_t light = wsRise < pdRise ? wsRise : pdRise;
    if (wsFall > buttonAt && pdFall > buttonAt && wsFall <= wsOff && pdFall <= pdOff &&
        wsRise > wsOff && pdRise > pdOff && wsRise <= wsOn && pdRise <= pdOn &&
        light > dark && light - buttonAt >= kButtonDisplayDelayMs * ticksPerMs &&
        light - dark >= kButtonDisplayOverlapMs * ticksPerMs && current()) return ButtonDisplay::Relight;
    return ButtonDisplay::None;
}

// Global clock controller (gcc-alor.ko, base 0x00100000). One running branch keeps the crystal and CX on, so a deep
// sleep needs them stopped. `lpm clk <mask>` selects the groups that a freeze stops.
enum GccGroup : uint32_t {
    kGccBus     = 1u << 0, // the application processors' votes: serial engines, boot ROM, PCIe
    kGccUfs     = 1u << 1, // only with the storage link in HIBERN8
    kGccDisplay = 1u << 2, // only with the DPU clock stopped
    kGccUsb     = 1u << 3, // only with the USB controller halted
    kGccGpu     = 1u << 4,
    kGccPll     = 1u << 5, // the application processors' PLL votes
    kGccAll     = 0x3fu,
};
struct GccGate {
    uint32_t group;
    uint32_t offset;
    uint32_t mask; // bits to clear
    bool     branch; // the register reports its own state in bit 31
};
constexpr GccGate kGccGates[] = {
    { kGccGpu, 0x71010u, 1u, true },
    { kGccUsb, 0x39018u, 1u, true }, { kGccUsb, 0x3902cu, 1u, true }, { kGccUsb, 0x39068u, 1u, true },
    { kGccUsb, 0x3906cu, 1u, true }, { kGccUsb, 0x39070u, 1u, true }, { kGccUsb, 0x39094u, 1u, true },
    { kGccUsb, 0x39090u, 1u, true }, { kGccUsb, 0x39028u, 1u, true },
    { kGccDisplay, 0x27008u, 1u, true }, { kGccDisplay, 0x2701cu, 1u, true },
    { kGccUfs, 0x7702cu, 1u, true }, { kGccUfs, 0x77030u, 1u, true }, { kGccUfs, 0x770d8u, 1u, true },
    { kGccUfs, 0x7707cu, 1u, true }, { kGccUfs, 0x7706cu, 1u, true }, { kGccUfs, 0x770bcu, 1u, true },
    { kGccUfs, 0x77018u, 1u, true }, { kGccUfs, 0x770f0u, 1u, true }, { kGccUfs, 0x77028u, 1u, true },
    { kGccBus, 0x52000u, ~0u, false }, { kGccBus, 0x52008u, ~0u, false }, { kGccBus, 0x52010u, ~0u, false },
    { kGccBus, 0x52018u, ~0u, false }, { kGccBus, 0x52028u, ~0u, false },
    { kGccPll, 0x52020u, ~0u, false },
};
constexpr uint32_t kGccGateCount = sizeof(kGccGates) / sizeof(kGccGates[0]);

inline uint32_t gccGroupsAllowed(uint32_t want, bool ufsAsleep, bool dpuStopped, bool usbHalted) {
    uint32_t g = want & kGccAll;
    if (!ufsAsleep) g &= ~static_cast<uint32_t>(kGccUfs);
    if (!dpuStopped) g &= ~static_cast<uint32_t>(kGccDisplay);
    if (!usbHalted) g &= ~static_cast<uint32_t>(kGccUsb);
    // Every other user of the PLLs has to be stopped first.
    constexpr uint32_t users = kGccBus | kGccUfs | kGccDisplay | kGccUsb;
    if ((g & users) != users) g &= ~static_cast<uint32_t>(kGccPll);
    return g;
}

// Every branch gcc-alor.ko can report on; bit 31 set: stopped.
constexpr uint32_t kGccBranches[] = {
    0x10050u, 0x10058u, 0x10068u, 0x1007cu, 0x14004u, 0x14014u, 0x17004u, 0x17020u, 0x1703cu, 0x17058u, 0x17074u, 0x18004u,
    0x18140u, 0x1827cu, 0x18290u, 0x183ccu, 0x18508u, 0x18644u, 0x18780u, 0x188bcu, 0x1e004u, 0x1e140u, 0x1e27cu, 0x1e3b8u,
    0x1e4f4u, 0x1e630u, 0x1e76cu, 0x1e8a8u, 0x23000u, 0x23004u, 0x23140u, 0x23144u, 0x23148u, 0x2315cu, 0x23298u, 0x2329cu,
    0x232a0u, 0x232b4u, 0x233f0u, 0x233f4u, 0x233f8u, 0x2340cu, 0x26014u, 0x26028u, 0x26040u, 0x27008u, 0x2701cu, 0x32018u,
    0x3202cu, 0x33004u, 0x33008u, 0x3300cu, 0x38004u, 0x39018u, 0x39028u, 0x3902cu, 0x39068u, 0x3906cu, 0x39070u, 0x39090u,
    0x39094u, 0x64000u, 0x65000u, 0x66000u, 0x6b01cu, 0x6b020u, 0x6b030u, 0x6b040u, 0x6b044u, 0x6b054u, 0x6b064u, 0x6b074u,
    0x6b0d8u, 0x71010u, 0x77018u, 0x77028u, 0x7702cu, 0x77030u, 0x7706cu, 0x7707cu, 0x770bcu, 0x770d8u, 0x770f0u, 0x7d000u,
    0x7d02cu, 0x9f008u, 0x9f01cu, 0xa8004u, 0xa8140u, 0xa827cu, 0xa83b8u, 0xa84f4u, 0xa8630u, 0xa876cu, 0xa8770u, 0xa8774u,
    0xa8778u,
};
constexpr uint32_t kGccBranchCount = sizeof(kGccBranches) / sizeof(kGccBranches[0]);

// The PCIe power state manager (region pcie_sm of pcie@1c00000 in live.dts) keeps a vote for CX until its power control is overridden.
// pci-msm-drv.ko writes 1 to both words when it loads, with or without a PCIe device: pcie_sm_regs=0x1D07000,0x1040,0x1048,0x3000,0x1.
// The region is only reachable while PCIe0 has power (its domain's control register in GCC, gcc-alor.ko).
constexpr uint64_t kPcieSmPhys      = 0x01d07000ULL;
constexpr uint32_t kPcieSmPwrCtrl   = 0x1040u;
constexpr uint32_t kPcieSmPwrMask   = 0x1048u;
constexpr uint32_t kPcie0Domain     = 0x6b004u;
constexpr bool pcieSmReachable(uint32_t domain) {
    return domain != ~0u && (domain >> 31) != 0u && (domain & (0xfffu << 12)) == (0x22fu << 12); // powered, and its wait times: 2, 2, 15
}

// Without the memory votes the SoC can drop its rails: only with the storage link asleep.
constexpr uint32_t kRpmhMmcx           = 0x30080u;

// What system sleep gives up: the bus votes the boot chain left standing, the crystal, and the rails nothing here uses.
constexpr RailVote kRailSystemSleep[] = {
    { 0x50018u, 0x40000000u, kRailWakeStanding }, { 0x50030u, 0x40000000u, kRailWakeStanding },
    { 0x50008u, 0x40000000u, kRailWakeStanding }, { 0x50010u, 0x40000000u, kRailWakeStanding },
    { 0x50004u, 0x40000000u, kRailWakeStanding }, { 0x50000u, 0x40000000u, kRailWakeStanding },
    { 0x50028u, 0x40000000u, kRailWakeStanding },
    { 0x300e0u, 0u, 3u }, { 0x30000u, 0u, 0u }, { 0x30010u, 0u, 0u },
    { 0x30060u, 0u, 0u }, { 0x30090u, 0u, 0u }, { 0x30020u, 0u, 0u },
    { 0x30050u, 0u, 0u }, { 0x300a0u, 0u, 3u }, { 0x300d0u, 0u, 0u },
    // SN3 SN4 LP0 CE0 QUP0-3 ACV CN1 MM1 CO0: RPMh keeps the last vote of the boot chain, which nothing can read back, and
    // the memory only goes to self-refresh once every bus vote of the CPUs is 0. Awake, the ones in use get a low vote.
    { 0x5001cu, 0x40000000u, 0x613c44f0u }, { 0x50020u, 0x40000000u, 0x613c44f0u },
    { 0x50050u, 0x40000000u, 0x60000001u }, { 0x50038u, 0x40000000u, 0x60000001u },
    { 0x50040u, 0x40000000u, 0x60000001u }, { 0x50044u, 0x40000000u, 0x60000001u },
    { 0x50048u, 0x40000000u, 0x60000001u }, { 0x50060u, 0x40000000u, 0x60000001u },
    { 0x50068u, 0x40000000u, 0x60000001u }, { 0x50034u, 0x40000000u, 0u },
    { 0x5002cu, 0x40000000u, 0u }, { 0x5004cu, 0x40000000u, 0u },
};

// ---- The votes of a deep sleep, in which CX goes off (Opd2515DeepSleep.cpp) ----
// SN1, SN5 and IP0: addresses from the command database, by name. The clock buffers are not touched: C1A_E0 (rfclka1) is the reference
// clock of the Bluetooth and Wi-Fi chip.
constexpr const char *kDeepBusNames[] = { "SN1", "SN5", "IP0" };
constexpr uint32_t kDeepBuses = sizeof(kDeepBusNames) / sizeof(kDeepBusNames[0]);
constexpr uint32_t kRpmhCx = 0x30000u, kRpmhMx = 0x30010u, kRpmhNsp2 = 0x300c0u;
constexpr uint32_t kMmcxWake = 8u;     // level index voted on the way back, before anything of the display gets a clock
// mss, nsp and gmxc: no user in this system, and their votes are 0 awake as well. Voted 0 once, they need no place in the sleep sets,
// which hold kRailSetMax votes.
constexpr uint32_t kDeepLeave[] = { 0x30060u, 0x30090u, 0x300d0u };

struct RailDeep {
    bool on;                       // this sleep is a deep one
    bool buses, nsp2, mmcx;        // what it withdraws
    // RPMh keeps the last vote of every address and nothing can read back what stood before. A wake set that carried the buses leaves
    // votes that hold up self-refresh and the crystal, so every later sleep withdraws them again, until the tablet restarts.
    bool kept;
    uint32_t addr[kDeepBuses];
    uint32_t cx, mx;               // level indexes voted on the way back
};

inline uint32_t railDeepWake(const RailVote &v, const RailDeep &d) {
    if (v.addr == kRpmhCx) return d.cx;
    if (v.addr == kRpmhMx) return d.mx;
    if ((v.addr >> 16) != 5u || v.addr == 0x50000u || v.addr == 0x50004u) return v.wake; // MC0 and SH0 have an owner that restores them
    return v.wake == kRailWakeStanding || v.wake == 0u ? kRailWakeOrLow : v.wake;
}

// The set of one system sleep. out holds kRailSetMax votes. mmcx is the last one, so that a freeze can leave it out.
inline uint32_t railSystemSet(RailVote *out, const RailDeep &d) {
    uint32_t n = 0u;
    for (const RailVote &v : kRailSystemSleep) {
        bool leave = false;
        for (uint32_t a : kDeepLeave) leave = leave || ((d.on || d.kept) && a == v.addr);
        if (leave) continue;
        out[n] = v;
        if (d.on) out[n].wake = railDeepWake(v, d);
        ++n;
    }
    for (uint32_t i = 0; i < kDeepBuses && ((d.on && d.buses) || d.kept); ++i) out[n++] = { d.addr[i], kBusNone, kRailWakeOrLow };
    if (d.on && d.nsp2) out[n++] = { kRpmhNsp2, 0u, 0u };
    if (d.on && d.mmcx) out[n++] = { kRpmhMmcx, 0u, kMmcxWake };
    return n;
}

// The vote that the wake set sends; addrs and vals are the standing votes.
inline uint32_t railWakeVote(const RailVote &r, const uint32_t *addrs, const uint32_t *vals, unsigned votes) {
    if (r.wake != kRailWakeStanding && r.wake != kRailWakeOrLow) return r.wake;
    for (unsigned i = 0; i < votes; ++i) {
        if (addrs[i] == r.addr && (r.wake == kRailWakeStanding || (vals[i] & kBusValid) != 0u)) return vals[i];
    }
    return r.wake == kRailWakeOrLow ? kBusLow : r.sleep;
}

// displayCold: the display was switched off in order and is still off. In any other case its rail stays out of the sleep votes.
static inline bool railAllowed(const RailVote *v, uint32_t n, bool ufsAsleep, bool displayCold) {
    for (uint32_t i = 0; i < n; ++i) {
        if (v[i].addr == kRpmhMmcx && (!displayCold || v[i].wake == 0u)) return false;
        if (!ufsAsleep && (n > 1u || v[i].addr == 0x50000u || v[i].addr == 0x50004u || (v[i].addr >> 16) == 3u)) return false;
    }
    return true;
}

static inline uint32_t tcsCmdOffset(uint32_t tcs, uint32_t cmd, uint32_t reg) {
    return kTcsBase + kTcsStride * tcs + kTcsCmdStride * cmd + reg;
}

// Io: uint32_t rd(offset), void wr(offset, value), from the start of the RSC.
// waited: the sets were written with `wait`; its register goes back to 0 as well.
template <class Io>
inline void railSetsOff(Io &io, bool waited) {
    for (uint32_t t = kTcsSleepFirst; t < kTcsWakeFirst + 2u; ++t) io.wr(tcsCmdOffset(t, 0u, kTcsCmdEnable), 0u);
    for (uint32_t t = kTcsSleepFirst; waited && t < kTcsWakeFirst + 2u; ++t) io.wr(tcsCmdOffset(t, 0u, kTcsWaitForCmpl), 0u);
}

// Writes n votes into the sleep and wake sets; wakeOf(vote) is what the wake set sends. With `wait`, a wake command completes
// before the next one starts. The enables come last, so that no half-written set is ever sent.
template <class Io, class WakeOf>
inline void railSetsWrite(Io &io, const RailVote *v, uint32_t n, bool wait, WakeOf wakeOf) {
    railSetsOff(io, wait);
    uint32_t enable[2] = {};
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t set = i / kTcsCmds, c = i % kTcsCmds;
        enable[set] |= 1u << c;
        const uint32_t sleep = kTcsSleepFirst + set, wake = kTcsWakeFirst + set;
        io.wr(tcsCmdOffset(sleep, c, kTcsCmdMsgid), kTcsMsgWrite);
        io.wr(tcsCmdOffset(sleep, c, kTcsCmdAddr), v[i].addr);
        io.wr(tcsCmdOffset(sleep, c, kTcsCmdData), v[i].sleep);
        io.wr(tcsCmdOffset(wake, c, kTcsCmdMsgid), kTcsMsgWrite | kTcsMsgResponse);
        io.wr(tcsCmdOffset(wake, c, kTcsCmdAddr), v[i].addr);
        io.wr(tcsCmdOffset(wake, c, kTcsCmdData), wakeOf(v[i]));
    }
    for (uint32_t s = 0; wait && s < 2u; ++s) io.wr(tcsCmdOffset(kTcsWakeFirst + s, 0u, kTcsWaitForCmpl), enable[s]);
    for (uint32_t s = 0; s < 2u; ++s) {
        io.wr(tcsCmdOffset(kTcsSleepFirst + s, 0u, kTcsCmdEnable), enable[s]);
        io.wr(tcsCmdOffset(kTcsWakeFirst + s, 0u, kTcsCmdEnable), enable[s]);
    }
}

// One bit per vote: the sleep commands that were sent, the wake commands that completed.
template <class Io>
inline void railSetsSeen(Io &io, uint32_t n, uint32_t *sleepSent, uint32_t *wakeDone) {
    *sleepSent = *wakeDone = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t set = i / kTcsCmds, c = i % kTcsCmds;
        *sleepSent |= ((io.rd(tcsCmdOffset(kTcsSleepFirst + set, c, kTcsCmdStatus)) >> 8) & 1u) << i;
        *wakeDone |= ((io.rd(tcsCmdOffset(kTcsWakeFirst + set, c, kTcsCmdStatus)) >> 16) & 1u) << i;
    }
}

// Average battery power from the fuel gauge's remaining charge: uAh * mV * 3.6 / ms = mW. 0 when charging.
static inline uint32_t avgPowerMw(int32_t uahBefore, int32_t uahAfter, int32_t mv, uint64_t ms) {
    if (uahBefore <= uahAfter || mv <= 0 || ms == 0ULL) return 0u;
    const uint64_t uah = static_cast<uint64_t>(static_cast<int64_t>(uahBefore) - uahAfter);
    return static_cast<uint32_t>(uah * static_cast<uint64_t>(mv) * 36ULL / (ms * 10ULL));
}

// ---------------------------------------------------------------------------
// One wakeup grid for the drivers' pollers while nothing goes on (kern.opd2515.poll_grid)
// ---------------------------------------------------------------------------
// Pollers with periods of 4, 5, 8, 12, 15, 16, 20 and 25 ms wake the CPUs at different times, so no cluster ever idles for the
// 9.1 ms that CL5 needs. On the grid they all sleep until the same points of the absolute time. The touch thread takes no part.
constexpr uint32_t kGridOnMs     = 16u;    // screen on
constexpr uint32_t kGridOffMs    = 30u;    // screen off: a tap on the power key lasts 50 to 120 ms
constexpr uint32_t kGridMinMs    = 2u;     // closer than this, take the next point
constexpr uint32_t kQuietAfterMs = 1000u;  // after the last input or animation
constexpr uint32_t kQuietLoadMs  = 300u;   // after the last load
constexpr uint32_t kQuietAvgPm   = 250u;   // busiest core, averaged over about 16 ticks: single short jobs do not count
constexpr uint32_t kQuietFullPm  = 900u;   // a core busy for a whole tick is load at once
constexpr uint32_t kQuietStaleMs = 200u;   // the governor has not looked for this long: no grid

static inline uint32_t gridDelayMs(uint64_t nowMs, uint32_t gridMs) {
    const uint32_t d = gridMs - static_cast<uint32_t>(nowMs % gridMs);
    return d < kGridMinMs ? d + gridMs : d;
}

struct QuietState {
    uint64_t uiMs;   // last moment with input or animation
    uint64_t loadMs; // last moment with load
    uint32_t avgPm;
    bool     off;
    bool     init;
};

// The grid to use from now on, 0 for none. mode: 0 = never, 1 = with the screen on, 2 = with the screen off as well.
// off: the screen has been off for a while. Turning it on or off counts as input.
static inline uint32_t quietStep(QuietState &st, uint64_t nowMs, uint32_t mode, uint32_t busiestPm, bool uiBusy, bool off) {
    st.avgPm = (st.avgPm * 15u + (busiestPm > 1000u ? 1000u : busiestPm) + 8u) / 16u;
    if (!st.init || uiBusy || off != st.off) st.uiMs = nowMs;
    if (!st.init || st.avgPm >= kQuietAvgPm || busiestPm >= kQuietFullPm) st.loadMs = nowMs;
    st.init = true;
    st.off  = off;
    if (nowMs - st.uiMs < kQuietAfterMs || nowMs - st.loadMs < kQuietLoadMs) return 0u;
    return off ? (mode >= 2u ? kGridOffMs : 0u) : (mode >= 1u ? kGridOnMs : 0u);
}

} // namespace opd2515_lpm

#endif // OPD2515_LPM_PROTO_H
