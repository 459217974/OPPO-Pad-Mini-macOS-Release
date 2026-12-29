// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency protocol & state-machine core for OPD2515 Workstream 2:
//   - A7:   PMK8550 Hardware RTC (PPID 0x061) + SDAM@7100 offset cell guard
//   - A3.3: 80% Charge Limit hysteresis controller (SOCCP OUTPUT_SUSPEND prop=70)
//   - A3.4: End of charge, automatic recharge and over-voltage stop (same prop=70, and prop=104)
//   - A2.3: Under-OLED tcs3720 readings for macOS without the panel's own light, and when each goes out
//   - A2.4: bu52053nvx Hall magnetic cover open/close state machine
//
// Shared directly between kernel drivers and tests/aux_host_test.cpp (Gate C).

#ifndef OPD2515_AUX_PROTO_H
#define OPD2515_AUX_PROTO_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_aux {

// ---- A7: PMK8550 Hardware RTC (PPID 0x061) & SDAM@7100@0xbc Cell Guard ----
constexpr uint32_t kRtcPpid         = 0x061u;
constexpr uint32_t kSdamPpid        = 0x071u;
constexpr uint8_t  kRtcRegCtrl      = 0x46u;
constexpr uint8_t  kRtcCtrlEnable   = 0x80u;
constexpr uint8_t  kRtcRegReadData  = 0x48u; // 4B LE seconds
constexpr uint8_t  kSdamRtcOffCell  = 0xbcu; // 4B LE offset (unclaimed in OPD2515 live.dts)
constexpr uint64_t kRtcMinValidUnix = 1704067200ULL; // 2024-01-01T00:00:00Z
constexpr uint64_t kRtcMaxValidUnix = 2524608000ULL; // 2050-01-01T00:00:00Z

enum RtcCellState : uint8_t {
    kRtcCellEmpty   = 0,
    kRtcCellValid   = 1,
    kRtcCellForeign = 2,
};

static inline bool rtcDualReadStable(uint32_t prevSec, uint32_t nextSec) {
    return (nextSec - prevSec) <= 1u;
}

static inline RtcCellState rtcClassifyCell(uint32_t cellVal, uint32_t rtcSec,
                                           uint64_t minUnix = kRtcMinValidUnix,
                                           uint64_t maxUnix = kRtcMaxValidUnix) {
    if (cellVal == 0u) return kRtcCellEmpty;
    const uint64_t unixSec = static_cast<uint64_t>(rtcSec) + static_cast<uint64_t>(cellVal);
    if (unixSec >= minUnix && unixSec <= maxUnix) return kRtcCellValid;
    return kRtcCellForeign;
}

static inline bool rtcComputeWallSeconds(uint32_t rtcSec, uint32_t cellVal, uint64_t *outUnix) {
    if (!outUnix) return false;
    if (rtcClassifyCell(cellVal, rtcSec) != kRtcCellValid) return false;
    *outUnix = static_cast<uint64_t>(rtcSec) + static_cast<uint64_t>(cellVal);
    return true;
}

static inline bool rtcComputeNewCell(uint32_t rtcSec, uint64_t targetUnix,
                                     uint32_t existingCell, uint32_t *outCell) {
    if (!outCell) return false;
    if (targetUnix < kRtcMinValidUnix || targetUnix > kRtcMaxValidUnix) return false;
    if (targetUnix <= static_cast<uint64_t>(rtcSec)) return false;
    const uint64_t diff = targetUnix - static_cast<uint64_t>(rtcSec);
    if (diff == 0ULL || diff > 0xffffffffULL) return false;
    // Never overwrite a foreign/unrecognized non-zero cell in SDAM!
    const RtcCellState st = rtcClassifyCell(existingCell, rtcSec);
    if (st == kRtcCellForeign) return false;
    *outCell = static_cast<uint32_t>(diff);
    return true;
}

// Calendar floor from __DATE__ ("Mmm dd yyyy", English month names in every host locale),
// less one day because the date is local to the build host.
static constexpr uint64_t rtcParseCompileDateFloor(const char *d) {
    if (!d) return kRtcMinValidUnix;
    for (unsigned i = 0u; i < 11u; ++i) {
        if (d[i] == '\0') return kRtcMinValidUnix;
    }
    if (d[11] != '\0' || d[3] != ' ' || d[6] != ' ') return kRtcMinValidUnix;
    const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    unsigned month = 12u;
    for (unsigned i = 0u; i < 12u; ++i) {
        if (d[0] == months[3u * i] && d[1] == months[3u * i + 1u] && d[2] == months[3u * i + 2u]) month = i;
    }
    const unsigned tens = (d[4] == ' ') ? 0u : static_cast<unsigned>(d[4] - '0');
    const unsigned ones = static_cast<unsigned>(d[5] - '0');
    unsigned year = 0u;
    for (unsigned i = 7u; i < 11u; ++i) {
        const unsigned v = static_cast<unsigned>(d[i] - '0');
        if (v > 9u) return kRtcMinValidUnix;
        year = year * 10u + v;
    }
    // The year bound also stops SOURCE_DATE_EPOCH=0 from underflowing below.
    if (month > 11u || tens > 3u || ones > 9u || year < 2024u || year > 2049u) return kRtcMinValidUnix;
    const unsigned day = tens * 10u + ones;
    if (day < 1u || day > 31u) return kRtcMinValidUnix;
    const uint64_t y = (month < 2u) ? year - 1u : year;
    const uint64_t m = (month < 2u) ? month + 10u : month - 2u;
    const uint64_t days = 365u * y + y / 4u - y / 100u + y / 400u + (153u * m + 2u) / 5u + day - 1u - 719468u;
    const uint64_t floorSec = (days - 1u) * 86400u;
    return (floorSec < kRtcMinValidUnix) ? kRtcMinValidUnix : floorSec;
}

enum RtcWallSource : uint8_t {
    kRtcWallHardware      = 0,
    kRtcWallFloorReadFail = 1, // probe or SPMI read failed
    kRtcWallFloorBadCell  = 2, // SDAM cell empty or foreign
    kRtcWallFloorStale    = 3, // valid cell, but earlier than this build
};

static inline RtcWallSource rtcResolveWallSeconds(bool hwReadOk, uint32_t rtcSec, uint32_t cellVal,
                                                  uint64_t floorSec, uint64_t &outWall) {
    outWall = floorSec;
    if (!hwReadOk) return kRtcWallFloorReadFail;
    uint64_t wall = 0ULL;
    if (!rtcComputeWallSeconds(rtcSec, cellVal, &wall)) return kRtcWallFloorBadCell;
    if (wall < floorSec) return kRtcWallFloorStale;
    outWall = wall;
    return kRtcWallHardware;
}

// ---- A3.3: 80% Charge Limit Hysteresis (SOCCP OUTPUT_SUSPEND prop=70) ----
constexpr uint32_t kSoccpPropOutputSuspend = 70u; // 0x46: val=0 pause charge, val=1 resume charge
constexpr uint32_t kChgLimitMinPct         = 60u;
constexpr uint32_t kChgLimitMaxPct         = 100u;
constexpr uint32_t kChgLimitHystPct        = 5u;
constexpr uint32_t kChgLimitGapMinPct      = 2u;  // kern.opd2515.charge_limit_gap: 0 = kChgLimitHystPct, else this..kChgLimitGapMaxPct
constexpr uint32_t kChgLimitGapMaxPct      = 30u;
static inline bool chargeLimitGapValid(int32_t v) {
    return v == 0 || (v >= static_cast<int32_t>(kChgLimitGapMinPct) && v <= static_cast<int32_t>(kChgLimitGapMaxPct));
}

struct ChargeLimitState {
    bool     enabled;
    uint8_t  limitPct;      // e.g. 80
    uint8_t  gapPct;        // charging starts again so far below the limit; 0 = kChgLimitHystPct
    bool     paused;        // true => prop=70 set to 0 (charging paused, USB still powers system)
    uint32_t pauseCount;
    uint32_t resumeCount;
};

enum ChargeLimitAction : uint8_t {
    kChgActionNone   = 0,
    kChgActionPause  = 1, // send op=0x300 prop=70 val=0
    kChgActionResume = 2, // send op=0x300 prop=70 val=1
};

static inline void chargeLimitInit(ChargeLimitState &st, bool enabled = false, uint8_t limitPct = 80u) {
    st.enabled = enabled;
    st.limitPct = (limitPct < kChgLimitMinPct) ? kChgLimitMinPct
                : (limitPct > kChgLimitMaxPct) ? kChgLimitMaxPct : limitPct;
    st.paused = false;
    st.pauseCount = 0u;
    st.resumeCount = 0u;
}

static inline ChargeLimitAction chargeLimitEval(ChargeLimitState &st,
                                                bool telemetryValid,
                                                bool usbOnline,
                                                uint32_t socPct,
                                                bool inputSuspActive) {
    // Safety: if disabled, invalid telemetry, unplugged, or input_suspend active -> ensure resumed.
    if (!st.enabled || !telemetryValid || !usbOnline || inputSuspActive || st.limitPct >= 100u) {
        if (st.paused) {
            st.paused = false;
            st.resumeCount++;
            return kChgActionResume;
        }
        return kChgActionNone;
    }
    if (socPct < 20u) {
        if (st.paused) {
            st.paused = false;
            st.resumeCount++;
            return kChgActionResume;
        }
        return kChgActionNone;
    }
    const uint32_t gap = st.gapPct != 0u ? st.gapPct : kChgLimitHystPct;
    const uint32_t resumeFloor = (st.limitPct > gap) ? (st.limitPct - gap) : 50u;
    if (!st.paused && socPct >= st.limitPct) {
        st.paused = true;
        st.pauseCount++;
        return kChgActionPause;
    }
    if (st.paused && socPct <= resumeFloor) {
        st.paused = false;
        st.resumeCount++;
        return kChgActionResume;
    }
    return kChgActionNone;
}

// ---- A3.4: Owner of prop=70 (charging on/off): charge limit, end of charge, recharge and temperature stop ----
// The firmware reads back 0 while charging is off, keeps that across a restart, and does not turn it on again by itself.
constexpr uint32_t kSwitchLowMs        = 30000u;  // not charging and below the recharge voltage for this long
constexpr uint32_t kSwitchRetryMs      = 5000u;
constexpr uint32_t kSwitchReplyMs      = 3000u;
constexpr uint32_t kSwitchTries        = 5u;      // writes 5 s apart, then a pause
constexpr uint32_t kSwitchOffPauseMs   = 60000u;
constexpr uint32_t kSwitchPauseMs      = 600000u; // between two reads or resumes, and after failed writes of 1
constexpr uint32_t kSwitchReadTries    = 3u;
constexpr uint32_t kSwitchMaxResumes   = 3u;      // per plug, without charging seen in between
constexpr uint32_t kSwitchSoonMs       = 25000u;  // asleep the firmware reports about every 30 s
constexpr int32_t  kSwitchChargingMa   = 50;
constexpr uint32_t kSwitchSampleGapMs  = 4000u;   // samples closer together count once; asleep kSwitchSoonMs
constexpr uint32_t kSwitchChargeCheckMs = 180000u; // asleep, between two looks at the battery while it charges
constexpr uint32_t kSwitchTempLostMs   = 60000u;  // charging stops after this long without a temperature
constexpr int32_t  kSwitchHotCentiC    = 5300;
constexpr int32_t  kSwitchHotSleepCentiC = 4500;  // asleep nothing lowers the current by temperature
constexpr int32_t  kSwitchTempHystCentiC = 200;
// Charging off was confirmed, and the battery still takes more than kSwitchOddMa on kSwitchOddReads looks at least kSwitchSampleGapMs apart,
// the first kSwitchOddAfterMs after the write: the firmware has lost the setting, and it is written again.
constexpr int32_t  kSwitchOddMa        = 100;
constexpr uint32_t kSwitchOddAfterMs   = 5000u;
constexpr uint8_t  kSwitchOddReads     = 3u;

// live.dts oplus,comm: wired-vbatdet-mv (recharge) and sw-fv-mv (full) by batt-them-thr. 0 = do not turn charging on.
static inline int32_t rechargeMv(int32_t centiC) {
    if (centiC < 0 || centiC >= 5300) return 0;
    return centiC < 500 ? 4290 : centiC < 3500 ? 4390 : centiC < 4500 ? 4370 : 4030;
}
static inline int32_t fullMv(int32_t centiC) {
    if (centiC < 0 || centiC >= 5300) return 0;
    return centiC < 3500 ? 4440 : centiC < 4500 ? 4420 : 4080;
}
// fv-mv
static inline int32_t chargeMv(int32_t centiC) {
    return centiC < 3500 ? 4490 : centiC < 4500 ? 4470 : 4130;
}
// sw-over-fv-mv
static inline int32_t overMv(int32_t centiC) {
    return centiC < 3500 ? 4500 : centiC < 4500 ? 4480 : 4140;
}
// The temperature that selects the voltages above for the end of charge: a warmer band is left 2 C below its lower end.
static inline int32_t switchBandTemp(int32_t last, int32_t centiC) {
    if (last >= 4500 && centiC < 4500 && centiC >= 4500 - kSwitchTempHystCentiC) return 4500;
    if (last >= 3500 && centiC < 3500 && centiC >= 3500 - kSwitchTempHystCentiC) return 3500;
    return centiC;
}

// End of charge. The firmware neither stops by itself nor keeps the gauge voltage at the limit it was given (prop 104), so the
// limit is lowered step by step while the voltage is too high, and charging stops at a small current. The counts are samples in a
// row; asleep a sample comes about every 30 s and fewer are needed.
constexpr uint32_t kSoccpPropFvMv      = 104u;    // mV, write only: reads 0
constexpr int32_t  kFvTrimStepMv       = 8;       // sw-over-fv-dec-mv
constexpr int32_t  kFvTrimMaxMv        = 48;      // chargeMv() less this is still above fullMv(): a full battery is found out
constexpr uint8_t  kFvRefusedSamples   = 30u;     // too high for this long while the firmware does not take the limit
constexpr int32_t  kFvHardMv           = 18;      // hw-fv-inc-mv
constexpr int32_t  kFullMa             = 401;     // iterm-ma
constexpr uint32_t kFvRefusedMs        = 60000u;
constexpr int32_t  kInputLimitMinMa    = 500;     // assumed while the input limit is not known
constexpr int32_t  kInputRoomPct       = 65;      // from here on the load may be what keeps the battery current small; a
                                                  // loaded adapter stays at 79 % of a 2 A limit

struct ChargeCounts { uint8_t over, hard, full, idle; };
static inline ChargeCounts chargeCountsNeeded(bool asleep) {
    return asleep ? ChargeCounts{ 2u, 2u, 2u, 3u } : ChargeCounts{ 3u, 5u, 6u, 11u };
}

enum ChargeStop : uint8_t {
    kStopNone = 0,
    kStopFull = 1, // high voltage and a small current
    kStopOver = 2, // voltage above every limit
};

struct ChargeSwitchInput {
    bool     onlineValid;
    bool     online;
    bool     valid;          // status, soc, vbat, ibat and temperature are all known
    int32_t  status;         // 1 = charging, 4 = full
    uint32_t socPct;
    int32_t  vbatMv;
    int32_t  ibatMa;         // positive = charging
    int32_t  tempCentiC;
    bool     inputValid;
    int32_t  inputMa;
    int32_t  inputLimitMa;   // 0 = not known
    int32_t  port;           // type the firmware reports, 0 = not known
    bool     tempValid;
    bool     asleep;
    bool     limitPaused;
    bool     inputSuspended;
    bool     fastCharging;   // a charge pump session; it has its own voltage limits
};

enum ChargeSwitchAction : uint8_t {
    kSwitchNone = 0,
    kSwitchRead = 1, // op=0x301 prop=70
    kSwitchOff  = 2, // op=0x300 prop=70 val=0
    kSwitchOn   = 3, // op=0x300 prop=70 val=1
};

struct ChargeSwitchState {
    bool     plugged;
    bool     plugChecked;    // the read that follows a plug-in is done
    ChargeStop stop;         // charging stays off until the voltage has been low for a while, or until unplugged
    bool     stopLow;
    bool     high;           // at the last look: above fullMv()
    bool     tempStop;       // too hot, too cold, or no temperature
    bool     tempLost;
    bool     charging;       // at the last look
    bool     hold;           // charge limit, end of charge or temperature wants charging off
    bool     wroteOff;       // a 0 was sent and no 1 has been confirmed since
    bool     askOn;
    bool     reading;
    bool     writing;
    bool     target;         // value of the last write
    bool     confirmed;      // the firmware accepted it
    bool     low;
    uint8_t  overCount;
    uint8_t  hardCount;
    uint8_t  fullCount;
    uint8_t  sendTries;
    uint8_t  readTries;
    uint8_t  resumes;
    uint8_t  oddCount;       // looks in a row at a battery that charges although charging off was confirmed
    uint8_t  oddResends;     // times charging off was written again for that
    int32_t  bandCentiC;     // switchBandTemp() of the last known temperature
    int32_t  port;
    int32_t  fvBaseMv;       // last voltage limit asked for by the fast charging driver, 0 = none
    int32_t  fvTrimMv;       // taken off that limit, or off chargeMv()
    int32_t  fvSentMv;       // 0 = not known to the firmware
    uint64_t fvNextMs;
    uint64_t sampleMs;
    uint64_t stopLowSinceMs;
    uint64_t tempLostMs;
    uint64_t lowSinceMs;
    uint64_t nextReadMs;
    uint64_t readMs;
    uint64_t writeMs;
    uint64_t nextWriteMs;
    uint64_t evalMs;
    uint64_t oddMs;
};

static inline bool chargeSwitchWritePending(const ChargeSwitchState &st) {
    return st.hold ? !(st.confirmed && !st.target) : (st.wroteOff || st.askOn);
}

// The next write, if one is due. One write at a time, so that a reply belongs to it.
static inline ChargeSwitchAction chargeSwitchNext(ChargeSwitchState &st, uint64_t nowMs) {
    if (!chargeSwitchWritePending(st)) return kSwitchNone;
    if (st.writing && nowMs - st.writeMs < kSwitchReplyMs) return kSwitchNone;
    const bool on = !st.hold;
    if (on != st.target) {
        st.sendTries = 0u;
        st.nextWriteMs = 0u;
    }
    if (nowMs < st.nextWriteMs) return kSwitchNone;
    if (++st.sendTries >= kSwitchTries) {
        st.sendTries = 0u;
        st.nextWriteMs = nowMs + (on ? kSwitchPauseMs : kSwitchOffPauseMs);
    } else {
        st.nextWriteMs = nowMs + kSwitchRetryMs;
    }
    st.target = on;
    st.confirmed = false;
    st.writing = true;
    st.writeMs = nowMs;
    if (!on) st.wroteOff = true;
    return on ? kSwitchOn : kSwitchOff;
}

static inline void chargeSwitchSendFailed(ChargeSwitchState &st) {
    st.reading = false;
    st.writing = false;
}

static inline void chargeSwitchChannelDown(ChargeSwitchState &st) {
    chargeSwitchSendFailed(st);
    st.confirmed = false;
    st.plugChecked = false;
    st.fvSentMv = 0;
    st.sendTries = st.readTries = 0u;
    st.nextWriteMs = 0u;
}

static inline ChargeSwitchAction chargeSwitchOnWriteReply(ChargeSwitchState &st, int32_t res, uint64_t nowMs) {
    if (!st.writing) return kSwitchNone;
    st.writing = false;
    if (res == 0) {
        st.confirmed = true;
        st.sendTries = 0u;
        st.nextWriteMs = 0u;
        if (st.target) {
            st.wroteOff = st.askOn = false;
            st.charging = true;
        }
    }
    return chargeSwitchNext(st, nowMs);
}

// Charging on was asked for. The charge limit, the end of charge and the temperature stop come first.
static inline ChargeSwitchAction chargeSwitchRequestOn(ChargeSwitchState &st, uint64_t nowMs) {
    if (st.hold) return kSwitchNone;
    st.askOn = true;
    return chargeSwitchNext(st, nowMs);
}

// 1 means that the load is large or that the firmware has its own reason not to charge: leave it alone.
static inline ChargeSwitchAction chargeSwitchOnReadReply(ChargeSwitchState &st, int32_t val, int32_t res, uint64_t nowMs) {
    if (!st.reading) return kSwitchNone;
    st.reading = false;
    if (res != 0) return kSwitchNone;
    const bool plug = !st.plugChecked;
    st.readTries = 0u;
    st.plugChecked = true;
    if (val != 0) {
        if (!plug) st.nextReadMs = nowMs + kSwitchPauseMs;
        return kSwitchNone;
    }
    if (st.hold) return kSwitchNone;
    st.nextReadMs = nowMs + kSwitchPauseMs;
    st.resumes++;
    return chargeSwitchRequestOn(st, nowMs);
}

// Whether the temperature keeps charging off. A stop ends 2 C inside the limit, and never without a temperature. A charge
// pump session shifts the reading down by several degrees and has its own lower limit.
static inline bool chargeSwitchTempStop(const ChargeSwitchState &st, const ChargeSwitchInput &in, uint64_t nowMs) {
    if (!st.plugged) return false;
    if (!in.tempValid) return st.tempStop || (!in.fastCharging && nowMs - st.tempLostMs >= kSwitchTempLostMs);
    const int32_t hot = in.asleep ? kSwitchHotSleepCentiC : kSwitchHotCentiC;
    if (in.tempCentiC >= hot || (in.tempCentiC < 0 && !in.fastCharging)) return true;
    return st.tempStop && (in.tempCentiC >= hot - kSwitchTempHystCentiC || in.tempCentiC < kSwitchTempHystCentiC);
}

static inline int32_t chargeSwitchFvMv(const ChargeSwitchState &st) {
    const int32_t mv = chargeMv(st.bandCentiC);
    return (st.fvBaseMv > 0 && st.fvBaseMv < mv ? st.fvBaseMv : mv) - st.fvTrimMv;
}

// Whether the firmware has another voltage limit than the one wanted. Without a wish it keeps its own.
static inline bool chargeSwitchFvPending(const ChargeSwitchState &st) {
    return chargeSwitchFvMv(st) != st.fvSentMv && (st.fvBaseMv != 0 || st.fvTrimMv != 0 || st.fvSentMv != 0);
}

// Whether the voltage limit has to be written. A short reply does not name its property, so it waits for the one to prop 70.
static inline bool chargeSwitchFvDue(const ChargeSwitchState &st, bool fastCharging, uint64_t nowMs) {
    return !fastCharging && !st.writing && nowMs >= st.fvNextMs && chargeSwitchFvPending(st);
}

static inline void chargeSwitchFvRefused(ChargeSwitchState &st, uint64_t nowMs) {
    st.fvSentMv = 0;
    st.fvNextMs = nowMs + kFvRefusedMs;
}

// A small battery current means a full battery only while the charger could give more. An unknown limit counts as the smallest one.
static inline bool chargeInputHasRoom(const ChargeSwitchInput &in) {
    const int32_t limit = in.inputLimitMa > 0 ? in.inputLimitMa : kInputLimitMinMa;
    return in.inputValid && in.inputMa * 100 < limit * kInputRoomPct;
}

static inline void chargeSwitchEnd(ChargeSwitchState &st, const ChargeSwitchInput &in, uint64_t nowMs) {
    if (!st.plugged || st.stop != kStopNone || in.limitPaused || st.tempStop || in.inputSuspended || in.fastCharging) {
        st.overCount = st.hardCount = st.fullCount = 0u;
        st.high = false;
        return;
    }
    if (!in.valid) return;
    const bool over = st.charging && in.vbatMv > overMv(st.bandCentiC);
    const bool hard = in.vbatMv > chargeMv(st.bandCentiC) + kFvHardMv;
    st.high = in.vbatMv > fullMv(st.bandCentiC);
    const bool full = st.high && in.ibatMa > -kSwitchChargingMa && in.ibatMa <= kFullMa && chargeInputHasRoom(in);
    if (!over) st.overCount = 0u;
    if (!hard) st.hardCount = 0u;
    if (!full) st.fullCount = 0u;
    if (st.sampleMs != 0u && nowMs - st.sampleMs < (in.asleep ? kSwitchSoonMs : kSwitchSampleGapMs)) return;
    st.sampleMs = nowMs;
    if (over) ++st.overCount;
    if (hard) ++st.hardCount;
    if (full) ++st.fullCount;
    const ChargeCounts need = chargeCountsNeeded(in.asleep);
    if (hard && st.hardCount >= need.hard) {
        st.stop = kStopOver;
    } else if (full && st.fullCount >= (in.ibatMa > 0 ? need.full : need.idle)) {
        st.stop = kStopFull;
    } else if (over && chargeSwitchFvPending(st)) {
        // A step that is not in effect yet must not be followed by the next one.
        if (st.overCount >= kFvRefusedSamples) st.stop = kStopOver;
    } else if (over && st.overCount >= need.over) {
        st.overCount = 0u;
        if (st.fvTrimMv < kFvTrimMaxMv) st.fvTrimMv += kFvTrimStepMv;
        else st.stop = kStopOver;
    }
}

static inline ChargeSwitchAction chargeSwitchEval(ChargeSwitchState &st, const ChargeSwitchInput &in, uint64_t nowMs) {
    st.evalMs = nowMs;
    if (in.online) {
        st.plugged = true;
    } else if (in.onlineValid) {
        st.plugged = st.plugChecked = st.stopLow = st.askOn = st.reading = st.low = false;
        st.stop = kStopNone;
        st.readTries = st.resumes = 0u;
        st.nextReadMs = 0u;
        st.fvTrimMv = st.port = 0;
    }
    const int32_t tableMv = chargeMv(st.bandCentiC);
    if (in.tempValid) st.bandCentiC = switchBandTemp(st.bandCentiC, in.tempCentiC);
    else if (!st.tempLost) st.tempLostMs = nowMs;
    st.tempLost = !in.tempValid;
    st.tempStop = chargeSwitchTempStop(st, in, nowMs);
    if (!st.plugged) st.charging = false;
    else if (in.valid) st.charging = in.status == 1 || in.ibatMa >= kSwitchChargingMa;
    if (st.stop != kStopNone) {
        const bool low = in.valid && in.vbatMv <= rechargeMv(st.bandCentiC);
        if (low && !st.stopLow) st.stopLowSinceMs = nowMs;
        st.stopLow = low && nowMs - st.stopLowSinceMs < kSwitchLowMs;
        if (low && !st.stopLow) st.stop = kStopNone;
    }
    // Within one temperature range the limit goes up again only once charging is off.
    if (in.fastCharging || chargeMv(st.bandCentiC) != tableMv || (st.port != 0 && in.port != 0 && in.port != st.port) ||
        (st.stop != kStopNone && st.confirmed && !st.target)) st.fvTrimMv = 0;
    if (st.plugged && in.port != 0) st.port = in.port;
    chargeSwitchEnd(st, in, nowMs);
    st.hold = in.limitPaused || st.stop != kStopNone || st.tempStop;
    if (st.hold && st.confirmed && !st.target && !st.writing && st.plugged && in.valid && !in.fastCharging && !in.inputSuspended &&
        in.ibatMa > kSwitchOddMa && nowMs - st.writeMs >= kSwitchOddAfterMs) {
        if (st.oddCount == 0u || nowMs - st.oddMs >= kSwitchSampleGapMs) {
            st.oddMs = nowMs;
            if (++st.oddCount >= kSwitchOddReads) {
                st.oddCount = 0u;
                st.confirmed = false;   // chargeSwitchWritePending(): charging off is written again
                if (st.oddResends < 255u) st.oddResends++;
            }
        }
    } else {
        st.oddCount = 0u;
    }
    if (st.hold || chargeSwitchWritePending(st)) {
        st.low = false;
        return chargeSwitchNext(st, nowMs);
    }
    if (!st.plugged || !in.valid || in.inputSuspended || in.fastCharging) {
        st.low = false;
        return kSwitchNone;
    }
    if (in.status == 1 || in.ibatMa >= kSwitchChargingMa) {
        st.low = false;
        st.plugChecked = true;
        st.resumes = 0u;
        return kSwitchNone;
    }
    const int32_t full = fullMv(in.tempCentiC);
    if (!st.plugChecked && full != 0 && (in.status == 4 || in.socPct >= 100u || in.vbatMv >= full)) st.plugChecked = true;
    const bool low = in.vbatMv <= rechargeMv(in.tempCentiC);
    if (low && !st.low) st.lowSinceMs = nowMs;
    st.low = low;
    const bool plugRead = !st.plugChecked && full != 0;
    const bool lowRead = low && nowMs - st.lowSinceMs >= kSwitchLowMs && nowMs >= st.nextReadMs &&
                         st.resumes < kSwitchMaxResumes;
    if ((!plugRead && !lowRead) || (st.reading && nowMs - st.readMs < kSwitchReplyMs)) return kSwitchNone;
    if (st.readTries >= kSwitchReadTries) {
        st.reading = false;
        st.readTries = 0u;
        st.plugChecked = true;
        st.nextReadMs = nowMs + kSwitchPauseMs;
        return kSwitchNone;
    }
    st.readTries++;
    st.reading = true;
    st.readMs = nowMs;
    return kSwitchRead;
}

// Asleep: whether the next report of the firmware should be used to look at the battery as well.
static inline bool chargeSwitchSleepDue(const ChargeSwitchState &st, uint64_t nowMs) {
    const bool soon = (chargeSwitchWritePending(st) && nowMs >= st.nextWriteMs) ||
                      (st.low && nowMs >= st.nextReadMs && st.resumes < kSwitchMaxResumes) ||
                      (st.high && st.charging) || (st.overCount | st.hardCount | st.fullCount) != 0u || st.stopLow ||
                      (st.plugged && !st.tempStop && (st.tempLost || (st.charging && st.bandCentiC >= kSwitchHotSleepCentiC)));
    return nowMs - st.evalMs >= (soon ? kSwitchSoonMs : st.charging ? kSwitchChargeCheckMs : kSwitchPauseMs);
}

// The battery percentage for macOS: the gauge, but 100 from the end of charge at 97% or more until the charger goes. The gauge falls
// by a few percent before charging starts again, and a load the charger cannot carry may take it further down.
constexpr uint32_t kShownFullPct     = 97u;
constexpr uint32_t kShownFullKeepPct = 90u;
constexpr uint32_t kShownUpMs        = 10000u; // up to 100 by 1% at a time
constexpr uint32_t kShownDownMs      = 30000u; // back to the gauge by 1% at a time

struct ShownSoc {
    bool     full;
    bool     moving;
    uint32_t pct;            // 0 = nothing shown yet
    uint64_t stepMs;
};

static inline uint32_t shownSocEval(ShownSoc &s, bool powered, bool stopped, uint32_t gaugePct, uint64_t nowMs) {
    const bool was = s.full;
    if (!powered || gaugePct < kShownFullKeepPct) s.full = false;
    else if (stopped && gaugePct >= kShownFullPct) s.full = true;
    if (s.full != was) {
        s.moving = s.pct != 0u;
        s.stepMs = nowMs;
    }
    if (s.moving) {
        const uint32_t stepMs = s.full ? kShownUpMs : kShownDownMs;
        const uint64_t steps = (nowMs - s.stepMs) / stepMs;
        s.stepMs += steps * stepMs;
        s.moving = s.full ? s.pct + steps < 100u : s.pct > gaugePct + steps;
        if (s.moving) return s.pct = static_cast<uint32_t>(s.full ? s.pct + steps : s.pct - steps);
    }
    return s.pct = s.full ? 100u : gaugePct;
}

// ---- A2.3: Under-OLED tcs3720 ambient light for macOS ----
// macOS sets the brightness from the lux the sensor service reports. The sensor sits under the OLED and also sees the
// panel's own light, so the driver takes that light out of each reading before it reports.

// Panel light reaching the sensor. The brightness percentage is linear in DBV and panel light grows with its 2.2 power:
// 129 lux * (pct / 100)^2.2. The 129 lux at 100% fits readings on OPD2515 in one room of about 22 lux at 5/20/40/60/80%
// (22.5/26.8/40.5/64.1/101.5 lux, so 5/18/42/79 lux of panel light at 20..80%). It varies with what the screen shows.
// Interpolate in the input units to avoid whole-percent steps in the estimate.
static inline int32_t oledLeakMilliLux(uint32_t level, uint32_t fullScale = 100u) {
    static const int32_t kLeak[11] = { 0, 813, 3740, 9120, 17160, 28070, 41930, 58860, 78950, 102300, 129000 };
    if (!fullScale) return 0;
    if (level >= fullScale) return kLeak[10];
    const int64_t scaled = static_cast<int64_t>(level) * 10;
    const uint32_t i = static_cast<uint32_t>(scaled / fullScale);
    return kLeak[i] + static_cast<int32_t>((kLeak[i + 1u] - kLeak[i]) * (scaled % fullScale) / fullScale);
}
static inline int32_t compensateUnderOledLux(int32_t rawMilliLux, uint32_t level, uint32_t fullScale = 100u) {
    if (rawMilliLux <= 0) return 0;
    const int32_t comp = rawMilliLux - oledLeakMilliLux(level, fullScale);
    return comp > 0 ? comp : 0;
}

// The first readings after the stream starts are zero until the sensor has integrated once; macOS would take them for a
// dark room. A dark room keeps reading zero, so only this many are left out, and for at most kAlsStartZeroMs after the
// first of them: the stream sends a reading only when it changes, and CoreBrightness needs a first sample.
constexpr uint32_t kAlsStartZeros = 2u;
constexpr uint32_t kAlsStartZeroMs = 1000u;

struct AmbientLightReport {
    uint32_t startZeros;      // zero readings left out since the stream started
    bool     started;         // a reading went to macOS since the stream started
    uint64_t firstZeroMs;     // when the first of them came
    int32_t  lastRawMilliLux;
    int32_t  compMilliLux;    // last reading without panel light
    uint32_t lux;             // last lux reported
    uint32_t reports;
    uint32_t skipped;
};

static inline void ambientLightRestart(AmbientLightReport &st) {
    st.startZeros = 0u;
    st.started = false;
    st.firstZeroMs = 0u;
}

static inline uint32_t ambientLightSend(AmbientLightReport &st, int32_t compMilliLux) {
    st.started = true;
    st.compMilliLux = compMilliLux;
    st.lux = static_cast<uint32_t>((static_cast<int64_t>(compMilliLux) + 500) / 1000);
    st.reports++;
    return st.lux;
}

// One reading at a panel level in units of fullScale. Returns whether it goes to macOS, as *outLux.
static inline bool ambientLightReading(AmbientLightReport &st, int32_t rawMilliLux, uint32_t level, uint64_t nowMs,
                                       uint32_t *outLux, uint32_t fullScale = 100u) {
    st.lastRawMilliLux = rawMilliLux;
    if (!st.started && rawMilliLux <= 0 && st.startZeros < kAlsStartZeros &&
        (st.startZeros == 0u || nowMs - st.firstZeroMs < kAlsStartZeroMs)) {
        if (st.startZeros++ == 0u) st.firstZeroMs = nowMs;
        st.skipped++;
        return false;
    }
    const uint32_t lux = ambientLightSend(st, compensateUnderOledLux(rawMilliLux, level, fullScale));
    if (outLux) *outLux = lux;
    return true;
}

// The light stream runs while the sensor service has a ReportInterval that is not 0, the system is awake and the screen is
// on: a system wake can leave the screen off.
constexpr bool ambientLightStreamWanted(uint32_t reportIntervalUs, bool systemAsleep, bool screenOff) {
    return reportIntervalUs != 0u && !systemAsleep && !screenOff;
}

// The period of the service's timer for a ReportInterval: none for 0, otherwise the interval within 100 ms .. 1 s, so the
// zero at the start goes out about kAlsStartZeroMs late at most.
constexpr uint32_t ambientLightTickUs(uint32_t reportIntervalUs) {
    return reportIntervalUs == 0u ? 0u : reportIntervalUs < 100000u ? 100000u : reportIntervalUs > 1000000u ? 1000000u
                                                                                                           : reportIntervalUs;
}

// macOS gets a sample every report interval, as from a Mac's own sensor: the last one sent, or a dark room once the
// zeros at the start have been left out for kAlsStartZeroMs and nothing else came. Returns whether one is due, as *outLux.
static inline bool ambientLightTick(AmbientLightReport &st, uint64_t nowMs, uint32_t *outLux) {
    if (!st.started) {
        if (st.startZeros == 0u || nowMs - st.firstZeroMs < kAlsStartZeroMs) return false;
        (void)ambientLightSend(st, 0);
    }
    if (outLux) *outLux = st.lux;
    return true;
}

// ---- A2.4: bu52053nvx Hall Magnetic Cover State Machine ----
// Verified polarity on OPD2515: data[0] >= 500 milli => FAR/OPEN, < 500 milli => NEAR/CLOSED.
enum HallAction : uint8_t {
    kHallActionNone       = 0,
    kHallActionCloseSleep = 1,
    kHallActionOpenWake   = 2,
};

struct HallCoverState {
    bool     enabled;
    bool     initialized;
    bool     closed;       // debounced cover state
    uint64_t lastEdgeMs;
    uint32_t closeCount;
    uint32_t openCount;
};

static inline void hallCoverInit(HallCoverState &st, bool enabled = true) {
    st.enabled = enabled;
    st.initialized = false;
    st.closed = false;
    st.lastEdgeMs = 0u;
    st.closeCount = 0u;
    st.openCount = 0u;
}

static inline HallAction hallCoverUpdate(HallCoverState &st, int32_t rawMilli, uint64_t nowMs) {
    const bool isClosed = (rawMilli < 500);
    if (!st.initialized) {
        st.initialized = true;
        st.closed = isClosed;
        st.lastEdgeMs = nowMs;
        return kHallActionNone; // Never trigger sleep/wake on initial state report
    }
    if (isClosed == st.closed) return kHallActionNone;
    // 150 ms edge debounce
    if (nowMs >= st.lastEdgeMs && (nowMs - st.lastEdgeMs) < 150ULL) {
        return kHallActionNone;
    }
    st.closed = isClosed;
    st.lastEdgeMs = nowMs;
    if (!st.enabled) return kHallActionNone;
    if (isClosed) {
        st.closeCount++;
        return kHallActionCloseSleep;
    }
    st.openCount++;
    return kHallActionOpenWake;
}

} // namespace opd2515_aux

#endif // OPD2515_AUX_PROTO_H
