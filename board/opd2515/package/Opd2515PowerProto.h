// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "Opd2515BatteryWatch.h"

// Zero-kernel-dependency Stage 7A/7B.1/P2 protocol & telemetry codecs shared by:
//   - board/opd2515/package/Opd2515ThermalPower.cpp (TSENS-v2 RO, SCMI 0x13 RO, sys snap)
//   - board/opd2515/package/LegacyDisplayProbe.cpp  (fb perf O(1) histogram)
//   - board/opd2515/package/Opd2515Battery.cpp / Opd2515DpuProbe.cpp / Opd2515GpuProbe.cpp
//   - tests/power_host_test.cpp (Gate C Mac host ASan+UBSan real-source tests)

struct Opd2515BatteryTelemetry {
    uint8_t  up;
    uint8_t  valid;
    uint8_t  socPct;       // 0..100
    uint8_t  dischg;       // 1 if battery is actively discharging (raw Ibat > 0 -> ibatMa < 0)
    uint8_t  usbOnline;    // 1 if USB VBUS present
    uint8_t  chgSusp;      // 1 if INPUT_SUSPEND active (Stage 7D)
    uint8_t  tempValid;    // 1 if kPropTemp reading is valid (avoids treating 0 as 0.00 C)
    uint8_t  usbType;      // raw USB PSY type (op=0x32 prop=6: 1=SDP, 2=DCP, 3=CDP, 6..8=PD)
    int32_t  vbatMv;       // mV (e.g. 4003)
    int32_t  ibatMa;       // signed macOS convention: <0 discharging, >0 charging
    int32_t  powerMw;      // discharge power in mW (0 when charging / not discharging)
    int32_t  batCentiC;    // 0.01 C (e.g. 3300 = 33.00 C)
    int32_t  vbusMv;       // USB VBUS mV
    int32_t  ibusMa;       // USB IBUS mA
    uint64_t vbusAtMs;     // when vbusMv was read, 0 = never
    opd2515_watch::BatterySample watch;   // for everything that charges: the last good values with their age
};

struct Opd2515DpuTelemetry {
    uint8_t  directLive;
    uint8_t  blPct;        // 0..100
    uint16_t blLevel;      // 0..3515
    uint32_t intfFrame;    // INTF1_FRAME_COUNT hardware TE/refresh counter
    uint32_t cb3Fsr;       // CB3 SMMU FSR (0 = clean)
    uint32_t flips;
    uint32_t faults;
};

struct Opd2515GpuTelemetry {
    uint8_t  up;
    uint8_t  gxOn;
    uint8_t  busy;
    uint8_t  oppIdx;       // 1..17
    uint8_t  dcvsOn;       // 1 if GPU DCVS is active
    uint8_t  busyPct;      // 0..100 measured from XOCLK_0 power counter
    uint8_t  ifpcOn;       // 1 if GMU IFPC (inter-frame GX collapse) is active
    uint8_t  ifpcPct;      // 0..100 GX power-collapsed residency percentage
    uint32_t gpuMhz;       // voted frequency in MHz (0 if GX off)
    uint32_t bwKbps;
    uint32_t pending;      // issued - retired fences
    uint32_t cb0Fsr;       // GPU SMMU CB0 FSR (0 = clean)
};

namespace opd2515_power {

// ============================================================================
// 1. TSENS-v2 (SM8845P / OPD2515 live.dts verified: 7 controllers, 49 sensors)
// ============================================================================
constexpr uint32_t kTsensCtrlCount   = 7u;
constexpr uint32_t kTsensMaxSensors  = 12u;
constexpr uint32_t kTsensTotalSensors = 49u;
constexpr uint32_t kTsensTmStatusOff = 0xa0u;
constexpr uint32_t kTsensTrdyBit     = (1u << 21);
constexpr int32_t  kTsensInvalidDeciC = -1000;

struct TsensCtrlSpec {
    uint64_t    tmPhys;
    uint8_t     numSensors;
    const char *name;
};

// Verified against capture/live.dts:24885-24953 & capture/groundtruth/thermal_power/thermal_cpu_gpu_power.txt:
//   tsens0 (5):  cpullc-0-0..1, qmx-0-0..2
//   tsens1 (12): cpu-0-0-0..cpu-0-5-1 (6x Perf)
//   tsens2 (7):  cpullc-1-0..1, qmx-1-0..4
//   tsens3 (4):  cpu-1-0-0..cpu-1-1-1 (2x Prime)
//   tsens4 (5):  nsphvx-0..2, nsphmx-0..1
//   tsens5 (8):  gpuss-0..7
//   tsens6 (8):  [0]=ddr (NOTE: moved from tsens5[11] on Iceland!), [1..4]=mdmss-0..3, [5..6]=camera-0..1, [7]=video
static constexpr TsensCtrlSpec kTsensCtrls[kTsensCtrlCount] = {
    { 0x0c229000ULL,  5u, "tsens0(perf-llc)" },
    { 0x0c22a000ULL, 12u, "tsens1(perf-cpu)" },
    { 0x0c22b000ULL,  7u, "tsens2(prime-llc)" },
    { 0x0c22c000ULL,  4u, "tsens3(prime-cpu)" },
    { 0x0c22d000ULL,  5u, "tsens4(nsp)" },
    { 0x0c22e000ULL,  8u, "tsens5(gpu)" },
    { 0x0c22f000ULL,  8u, "tsens6(ddr-mdm)" },
};

// Decode 12-bit signed two's-complement decidegrees C (0.1 C units) from TM_STATUS[11:0]
inline int32_t tsensDecodeDeciC(uint32_t regVal) {
    return static_cast<int32_t>((regVal & 0xfffu) << 20) >> 20;
}

// Resolve up to 3 consecutive TM_STATUS reads matching Linux tsens-v2 MAX_READ_RETRY=3 consensus
inline int32_t tsensResolveReads(uint32_t r0, uint32_t r1, uint32_t r2, bool *outValid = nullptr) {
    int32_t deci = kTsensInvalidDeciC;
    bool ok = false;
    if (r0 & kTsensTrdyBit) {
        deci = tsensDecodeDeciC(r0);
        ok = true;
    } else if (r1 & kTsensTrdyBit) {
        deci = tsensDecodeDeciC(r1);
        ok = true;
    } else if ((r0 & 0xfffu) == (r1 & 0xfffu)) {
        deci = tsensDecodeDeciC(r1);
        ok = true;
    } else if ((r2 & kTsensTrdyBit) || ((r1 & 0xfffu) == (r2 & 0xfffu))) {
        deci = tsensDecodeDeciC(r2);
        ok = true;
    }
    // Sanity bounds: -40.0 C .. +150.0 C
    if (ok && (deci < -400 || deci > 1500)) {
        ok = false;
        deci = kTsensInvalidDeciC;
    }
    if (outValid) *outValid = ok;
    return deci;
}

struct TsensSummary {
    int32_t perfMaxDeciC;
    int32_t primeMaxDeciC;
    int32_t gpuMaxDeciC;
    int32_t ddrDeciC;
    int32_t nspMaxDeciC;
    int32_t mdmMaxDeciC;
    int32_t overallMaxDeciC;
    uint8_t validCount;
    uint8_t emptyCount;   // of these, readings of exactly 0.0 or -0.1 C: the register is all zeros or all ones
    uint8_t hotCtrl;
    uint8_t hotSensor;
};

inline void tsensSummarize(const int32_t deciC[kTsensCtrlCount][kTsensMaxSensors], TsensSummary *out) {
    TsensSummary s = {};
    s.perfMaxDeciC    = kTsensInvalidDeciC;
    s.primeMaxDeciC   = kTsensInvalidDeciC;
    s.gpuMaxDeciC     = kTsensInvalidDeciC;
    s.ddrDeciC        = kTsensInvalidDeciC;
    s.nspMaxDeciC     = kTsensInvalidDeciC;
    s.mdmMaxDeciC     = kTsensInvalidDeciC;
    s.overallMaxDeciC = kTsensInvalidDeciC;

    auto updMax = [](int32_t &dst, int32_t v) {
        if (v > dst) dst = v;
    };

    for (uint32_t c = 0; c < kTsensCtrlCount; ++c) {
        const uint32_t n = kTsensCtrls[c].numSensors;
        for (uint32_t i = 0; i < n; ++i) {
            int32_t v = deciC[c][i];
            if (v <= kTsensInvalidDeciC) continue;
            s.validCount++;
            if (v == 0 || v == -1) s.emptyCount++;
            if (v > s.overallMaxDeciC) {
                s.overallMaxDeciC = v;
                s.hotCtrl = static_cast<uint8_t>(c);
                s.hotSensor = static_cast<uint8_t>(i);
            }
            if (c == 0u || c == 1u) updMax(s.perfMaxDeciC, v);
            else if (c == 2u || c == 3u) updMax(s.primeMaxDeciC, v);
            else if (c == 4u) updMax(s.nspMaxDeciC, v);
            else if (c == 5u) updMax(s.gpuMaxDeciC, v);
            else if (c == 6u) {
                if (i == 0u) s.ddrDeciC = v;
                else         updMax(s.mdmMaxDeciC, v);
            }
        }
    }
    if (out) *out = s;
}

// ============================================================================
// 2. SCMI 0x13 Performance Protocol (SM8845P PDP0/PDP1 Read-Only Level 1)
// ============================================================================
constexpr uint64_t kPdp0TxPhys         = 0x19980000ULL;
constexpr uint64_t kPdp1TxPhys         = 0x1a980000ULL;
constexpr uint32_t kPdpTxDoorbellOff   = 0x104u;
constexpr uint64_t kPdpShmemPagePhys   = 0x81f08000ULL;
constexpr uint32_t kPdpShmemTxOff      = 0x100u; // pdp_tx = 0x81f08100 (0x80 B)
constexpr uint32_t kPdpShmemSize       = 0x80u;
constexpr uint32_t kScmiMaxPayloadWords = (kPdpShmemSize - 0x1cu) / 4u; // 25 words

constexpr uint8_t  kScmiProtoBase      = 0x10u;
constexpr uint8_t  kScmiProtoPerf      = 0x13u;

constexpr uint8_t  kScmiMsgProtoVer    = 0x00u;
constexpr uint8_t  kScmiMsgProtoAttr   = 0x01u;
constexpr uint8_t  kScmiMsgDomAttr     = 0x03u;
constexpr uint8_t  kScmiMsgDescLevels  = 0x04u;
constexpr uint8_t  kScmiMsgLimitsGet   = 0x06u;
constexpr uint8_t  kScmiMsgLevelSet    = 0x07u;
constexpr uint8_t  kScmiMsgLevelGet    = 0x08u;
constexpr uint8_t  kScmiMsgDescFastCh  = 0x0bu;

constexpr uint32_t kScmiMaxDomains     = 2u;
constexpr uint32_t kScmiMaxLevels      = 32u;

inline uint32_t scmiBuildHeader(uint8_t protoId, uint8_t msgId, uint16_t token) {
    return (static_cast<uint32_t>(msgId) & 0xffu) |
           ((static_cast<uint32_t>(protoId) & 0xffu) << 10) |
           ((static_cast<uint32_t>(token) & 0x3ffu) << 18);
}

inline uint16_t scmiHeaderToken(uint32_t hdr) {
    return static_cast<uint16_t>((hdr >> 18) & 0x3ffu);
}

inline uint32_t scmiReplyWordCount(uint32_t shmemLenBytes) {
    if (shmemLenBytes < 4u) return 0u;
    uint32_t words = (shmemLenBytes - 4u) / 4u;
    return (words > kScmiMaxPayloadWords) ? kScmiMaxPayloadWords : words;
}

struct ScmiPerfDomainAttr {
    uint8_t  indexingMode;   // bit 25 of attributes
    uint32_t sustainedKhz;
    uint32_t sustainedLevel;
    char     name[17];
};

inline bool scmiParseDomainAttr(const uint32_t *out, uint32_t nwords, ScmiPerfDomainAttr *dst) {
    if (!out || !dst || nwords < 5u || static_cast<int32_t>(out[0]) != 0) return false;
    memset(dst, 0, sizeof(*dst));
    dst->indexingMode   = static_cast<uint8_t>((out[1] >> 25) & 1u);
    dst->sustainedKhz   = out[3];
    dst->sustainedLevel = out[4];
    if (nwords >= 9u) {
        memcpy(dst->name, &out[5], 16u);
        dst->name[16] = '\0';
    }
    return true;
}

struct ScmiPerfLevel {
    uint32_t level;
    uint32_t khz;
};

struct ScmiDescribeLevelsBatch {
    uint16_t numReturned;
    uint16_t numRemaining;
    uint16_t parsed;
};

// Parse DESCRIBE_LEVELS reply (v4 uses 5 words/entry; v3 uses 3 words/entry)
inline bool scmiParseDescribeLevels(const uint32_t *out, uint32_t nwords,
                                    uint32_t protoVer, uint8_t indexingMode,
                                    ScmiPerfLevel *levels, uint32_t *inOutCount, uint32_t maxLevels,
                                    ScmiDescribeLevelsBatch *batchOut) {
    if (!out || !levels || !inOutCount || nwords < 2u || static_cast<int32_t>(out[0]) != 0) return false;
    uint16_t got  = static_cast<uint16_t>(out[1] & 0xfffu);
    uint16_t left = static_cast<uint16_t>((out[1] >> 16) & 0xffffu);
    uint32_t stride = (protoVer >= 0x40000u) ? 5u : 3u;
    uint16_t parsed = 0u;
    for (uint16_t i = 0; i < got; ++i) {
        uint32_t off = 2u + static_cast<uint32_t>(i) * stride;
        if (off + stride > nwords) break;
        if (*inOutCount < maxLevels) {
            uint32_t lvl = (stride == 5u && indexingMode) ? out[off + 4u] : out[off + 0u];
            uint32_t khz = (stride == 5u) ? out[off + 3u] : out[off + 0u];
            levels[*inOutCount].level = lvl;
            levels[*inOutCount].khz   = khz;
            (*inOutCount)++;
            parsed++;
        }
    }
    if (batchOut) {
        batchOut->numReturned  = got;
        batchOut->numRemaining = left;
        batchOut->parsed       = parsed;
    }
    return true;
}

inline uint32_t scmiLookupLevelKhz(const ScmiPerfLevel *levels, uint32_t count, uint32_t level) {
    for (uint32_t i = 0; i < count; ++i) {
        if (levels[i].level == level) return levels[i].khz;
    }
    return 0u;
}

struct ScmiFastChannelInfo {
    uint32_t attrs;
    uint32_t rateLimit;
    uint64_t chanAddr;
    uint32_t chanSize;
    uint64_t dbAddr;
    uint64_t dbSet;
    uint64_t dbPreserve;
};

inline bool scmiParseFastChannel(const uint32_t *out, uint32_t nwords, ScmiFastChannelInfo *dst) {
    if (!out || !dst || nwords < 6u || static_cast<int32_t>(out[0]) != 0) return false;
    memset(dst, 0, sizeof(*dst));
    dst->attrs     = out[1];
    dst->rateLimit = out[2];
    dst->chanAddr  = static_cast<uint64_t>(out[3]) | (static_cast<uint64_t>(out[4]) << 32);
    dst->chanSize  = out[5];
    if (nwords >= 8u) {
        dst->dbAddr = static_cast<uint64_t>(out[6]) | (static_cast<uint64_t>(out[7]) << 32);
    }
    if (nwords >= 10u) {
        dst->dbSet = static_cast<uint64_t>(out[8]) | (static_cast<uint64_t>(out[9]) << 32);
    }
    if (nwords >= 12u) {
        dst->dbPreserve = static_cast<uint64_t>(out[10]) | (static_cast<uint64_t>(out[11]) << 32);
    }
    return true;
}

// ============================================================================
// 3. Battery Discharge-Only Power Calculation
// ============================================================================
// Convert raw PMIC-GLINK uA (positive = discharging) to macOS signed mA
// (positive = charging) without signed overflow on INT32_MIN.
inline int32_t batteryRawUaToSignedMa(int32_t rawIbatUa) {
    return static_cast<int32_t>(-static_cast<int64_t>(rawIbatUa) / 1000LL);
}

inline void computeBatteryPower(int32_t vbatUv, int32_t rawIbatUa, Opd2515BatteryTelemetry *dst) {
    if (!dst) return;
    const int32_t mv = vbatUv / 1000;
    // Raw PMIC-GLINK sign: positive = discharging, negative = charging.
    // macOS / sys snap convention: negative = discharging, positive = charging.
    const int32_t ma = batteryRawUaToSignedMa(rawIbatUa);
    dst->vbatMv = mv;
    dst->ibatMa = ma;
    dst->dischg = (rawIbatUa > 0) ? 1u : 0u;
    if (ma < 0 && mv > 0) {
        int64_t mw = (static_cast<int64_t>(mv) * static_cast<int64_t>(-ma)) / 1000LL;
        dst->powerMw = (mw > 0 && mw < 200000LL) ? static_cast<int32_t>(mw) : 0;
    } else {
        dst->powerMw = 0; // Never report charging power as discharge power
    }
}

// ============================================================================
// 4. Display `fb perf` O(1) Segmented Histogram Math (docs/13 P2 + V2 Long-Tail)
// ============================================================================
// Segmented 3-tier frame-time histogram (total 228 bins = 912 B static BSS, O(1)):
//   - Tier 0 (bins   0..127): [  0,  32 ms) @ 250 us  (128 bins; exact 120Hz/60Hz precision)
//   - Tier 1 (bins 128..195): [ 32, 100 ms) @   1 ms  ( 68 bins; catches dropped frames / hitches)
//   - Tier 2 (bins 196..227): [100, 260 ms) @   5 ms  ( 32 bins; catches severe stutters / UI stalls)
constexpr uint32_t kFbDtTier0Bins    = 128u;
constexpr uint32_t kFbDtTier1Bins    = 68u;
constexpr uint32_t kFbDtTier2Bins    = 32u;
constexpr uint32_t kFbDtBins         = kFbDtTier0Bins + kFbDtTier1Bins + kFbDtTier2Bins; // 228
constexpr uint32_t kFbDtBucketUs     = 250u;
constexpr uint32_t kFbDtTier0EndUs   = 32000u;
constexpr uint32_t kFbDtTier1EndUs   = 100000u;
constexpr uint32_t kFbDtTier1StepUs  = 1000u;
constexpr uint32_t kFbDtTier2StepUs  = 5000u;
constexpr uint32_t kFbIdleGapUs      = 260000u; // >260 ms = idle pause (keeps 100-260 ms real stutters in hist!)
constexpr uint32_t kFbIn2pBins       = 256u;    // 0..255 ms in 1 ms steps (captures touch-to-first-flip tail)
constexpr uint32_t kFbIn2pMaxUs      = 256000u;

inline uint32_t fbDtToBin(uint32_t dtUs) {
    if (dtUs < kFbDtTier0EndUs) {
        return dtUs / kFbDtBucketUs;
    }
    if (dtUs < kFbDtTier1EndUs) {
        return kFbDtTier0Bins + (dtUs - kFbDtTier0EndUs) / kFbDtTier1StepUs;
    }
    uint32_t b = (kFbDtTier0Bins + kFbDtTier1Bins) + (dtUs - kFbDtTier1EndUs) / kFbDtTier2StepUs;
    return (b >= kFbDtBins) ? (kFbDtBins - 1u) : b;
}

inline uint32_t fbDtBinMidUs(uint32_t bin) {
    if (bin < kFbDtTier0Bins) {
        return bin * kFbDtBucketUs + (kFbDtBucketUs / 2u);
    }
    if (bin < kFbDtTier0Bins + kFbDtTier1Bins) {
        return kFbDtTier0EndUs + (bin - kFbDtTier0Bins) * kFbDtTier1StepUs + (kFbDtTier1StepUs / 2u);
    }
    uint32_t b2 = (bin >= kFbDtBins) ? (kFbDtBins - 1u) : bin;
    return kFbDtTier1EndUs + (b2 - (kFbDtTier0Bins + kFbDtTier1Bins)) * kFbDtTier2StepUs + (kFbDtTier2StepUs / 2u);
}

inline uint32_t fbIn2pToBin(uint32_t deltaUs) {
    uint32_t b = deltaUs / 1000u;
    return (b >= kFbIn2pBins) ? (kFbIn2pBins - 1u) : b;
}

// Compute percentile (e.g. pct=50, 95, 99) in microseconds directly over a linear histogram without stack copy
inline uint32_t fbHistPercentileUs(const uint32_t *bins, uint32_t numBins, uint32_t bucketUs, uint32_t pct) {
    uint64_t total = 0;
    for (uint32_t i = 0; i < numBins; ++i) total += bins[i];
    if (total == 0) return 0u;
    uint64_t target = (total * pct + 99u) / 100u;
    if (target == 0) target = 1u;
    uint64_t acc = 0;
    for (uint32_t i = 0; i < numBins; ++i) {
        acc += bins[i];
        if (acc >= target) {
            return i * bucketUs + (bucketUs / 2u);
        }
    }
    return (numBins - 1u) * bucketUs;
}

// Compute percentile in microseconds over the 3-tier segmented dtHist (O(1), zero stack copy)
inline uint32_t fbDtHistPercentileUs(const uint32_t *bins, uint32_t pct) {
    uint64_t total = 0;
    for (uint32_t i = 0; i < kFbDtBins; ++i) total += bins[i];
    if (total == 0) return 0u;
    uint64_t target = (total * pct + 99u) / 100u;
    if (target == 0) target = 1u;
    uint64_t acc = 0;
    for (uint32_t i = 0; i < kFbDtBins; ++i) {
        acc += bins[i];
        if (acc >= target) {
            return fbDtBinMidUs(i);
        }
    }
    return fbDtBinMidUs(kFbDtBins - 1u);
}

// Compute tenths of FPS (e.g. 1200 = 120.0 fps) from count and window duration in ms
inline uint32_t fbFpsTenths(uint32_t count, uint64_t winMs) {
    if (winMs == 0) return 0u;
    return static_cast<uint32_t>((static_cast<uint64_t>(count) * 10000ULL + winMs / 2ULL) / winMs);
}

// ============================================================================
// 5. Stage 7A.3 Thermal Safety, Predictive Ceiling & 8.8" Shell Gears
// ============================================================================
constexpr uint32_t kThermalCeilTicks      = 8u;    // 8 x 12 ms = 96 ms (~100 ms) look-ahead window
constexpr int32_t  kThermalSoftDeciC      = 750;   // 75.0 C predictive ceiling starts
constexpr int32_t  kThermalCoolDeciC      = 850;   // 85.0 C cap recovery threshold
constexpr int32_t  kThermalHotDeciC       = 900;   // 90.0 C active step-down threshold
constexpr int32_t  kThermalAlertDeciC     = 1050;  // 105.0 C Linux CPU passive alert0
constexpr int32_t  kThermalHeavyTripDeciC = 1120;  // 112.0 C state-14 trip
constexpr int32_t  kThermalFloorTripDeciC = 1140;  // 114.0 C lowest-clock trip
constexpr int32_t  kThermalShutdownDie    = 1200;  // 120.0 C die hard shutdown (8 consecutive 12 ms ticks = 96 ms)
constexpr int32_t  kThermalShutdownBatC   = 7000;  // 70.00 C battery hard shutdown (2 consecutive readings, OPPO 25928.xml)
constexpr int32_t  kThermalRiseGuardDeciC = 800;   // 80.0 C slew-rate cap (+2 levels / 12 ms tick)
constexpr uint32_t kThermalRiseMaxStep    = 2u;
// The user may move the die's shutdown. Below it the limiter in hardware (105 C at most) must have room to work, above it the sensors cut the power
// at 130 C without a word; 125 leaves time to go down in order. The battery's shutdown is not for moving.
constexpr uint32_t kDieOffMinC = 110u, kDieOffMaxC = 125u;
inline int32_t dieOffDeciC(uint32_t c) { return c >= kDieOffMinC && c <= kDieOffMaxC ? static_cast<int32_t>(c) * 10 : kThermalShutdownDie; }
constexpr uint32_t kThermalShutdownTicks  = 8u;
constexpr uint32_t kThermalShutdownBatN   = 2u;
constexpr uint32_t kThermalCeilFloorKhz   = 1996800u;

// OPD2515 8.8-inch tablet shell-temperature gears (hysteresis 2.0 C, battery + 2.0 C bias fallback):
// Calibrated to OPPO sys_high_temp_protect_25928.xml (48/51/70 C) and compact 8.8" chassis thermal budget.
constexpr uint32_t kShellGearCount = 16u;
static constexpr int16_t kShellEnterDeciC[kShellGearCount] = {
    270, 290, 310, 330, 350, 370, 390, 400, 410, 430, 450, 470, 490, 510, 530, 550
};
static constexpr int16_t kShellLeaveDeciC[kShellGearCount] = {
    250, 270, 290, 310, 330, 350, 370, 390, 400, 410, 430, 450, 470, 490, 510, 530
};
// Caps in 100 kHz units (0 = uncapped): [0]=Perf (dom0), [1]=Prime (dom1)
// Calibrated from Boot #100 + OPPO sys_high_temp_protect_25928.xml (ToleranceStart=43C, FirstStep=48C, Threshold=51C):
// Ambient battery 30-36 C (shell 32-38 C, gears 0..5) stays UNCAPPED so Prime 3.80 GHz short-burst boost unlocks freely;
// gentle sustained caps begin at shell >= 39 C (gear 6), Moderate at >= 41 C (gear 8), Heavy >= 45 C (gear 10), Trapping >= 51 C (gear 13).
static constexpr uint16_t kShellCpuCap100Khz[kScmiMaxDomains][kShellGearCount] = {
    { 0, 0, 0, 0, 0, 0, 28032, 23616, 19968, 17856, 15552, 13248, 13248, 11136,  9984,  9984 },
    { 0, 0, 0, 0, 0, 0, 28416, 22464, 18624, 16320, 14976, 12672, 12672, 10176,  8832,  8832 },
};

inline int32_t shellGearStep(int32_t curGear, int32_t shellDeciC) {
    if (shellDeciC <= kTsensInvalidDeciC) return curGear;
    while (curGear + 1 < static_cast<int32_t>(kShellGearCount) &&
           shellDeciC >= static_cast<int32_t>(kShellEnterDeciC[curGear + 1])) {
        curGear++;
    }
    while (curGear >= 0 && shellDeciC < static_cast<int32_t>(kShellLeaveDeciC[curGear])) {
        curGear--;
    }
    return curGear;
}

inline uint8_t shellGearPressure(int32_t gear) {
    if (gear >= 13) return 3u; // >= 51 C (Trapping)
    if (gear >= 10) return 2u; // >= 45 C (Heavy)
    if (gear >= 8)  return 1u; // >= 41 C (Moderate)
    return 0u;                 // Nominal
}

// Generic hysteresis pressure step (0..3) for die temperature (legacy 75/88/98 C, 5 C hyst)
inline uint8_t diePressureStep(int32_t dieDeciC, uint8_t curLevel) {
    static constexpr int32_t kTrip[3] = { 750, 880, 980 };
    static constexpr int32_t kHyst[3] = {  50,  50,  50 };
    if (dieDeciC <= kTsensInvalidDeciC) return curLevel;
    uint8_t crossed = 0u;
    for (uint8_t t = 0u; t < 3u; ++t) {
        const int32_t thr = (curLevel > t) ? (kTrip[t] - kHyst[t]) : kTrip[t];
        if (dieDeciC < thr) break;
        crossed = static_cast<uint8_t>(t + 1u);
    }
    return crossed;
}

// ============================================================================
// 5b. Wave 1 (docs/34 T1.1) Two-Stage Thermal Profiles (Balanced / Perf / Legacy)
//     Decouples Stage 1 silicon Die protection (up to stock 96-105 C smooth 1-OPP
//     control, eliminating the 75 C / 795 MHz 30-cycle GPU sawtooth) from Stage 2
//     chassis shell thermal equilibrium (Balanced ~7.5-8.5 W vs Perf ~10 W).
// ============================================================================
enum ThermalProfile : uint8_t {
    kThermalProfileBalanced = 0u,
    kThermalProfilePerf     = 1u,
    kThermalProfileLegacy   = 2u,
    kThermalProfileFree     = 3u,   // power mode "free": only the protections are left
};

struct ThermalPolicyParams {
    int32_t  dieSoftDeciC;        // CPU predictive ceiling start (deci-C)
    int32_t  dieCoolDeciC;        // CPU hard-cap recovery threshold (deci-C)
    int32_t  dieHotDeciC;         // CPU active step-down threshold (deci-C)
    int32_t  dieTripDeciC[3];     // Die pressure levels 1..3 (deci-C, 5 C hyst)
    int32_t  boostMaxTempDeciC;   // Prime 3.80 GHz boost max die temp (deci-C)
    uint32_t mcHotCapKhz[2];      // Default all-core hot cap (0 = disabled)
    int32_t  shellOffsetDeciC;    // Offset added to shell temp before gear lookup (-20 = +2.0 C headroom)
    bool     gpuDecoupleDie;      // true: GPU ignores diePressure (uses smooth thermalCapOpp + shellPressure only)
    int32_t  gpuPassiveDeciC;     // GPU 1-OPP step-down threshold (deci-C)
    int32_t  gpuCoolDeciC;        // GPU +1-OPP/s recovery threshold (deci-C)
    uint32_t gpuShellCapMhz[4];   // GPU MHz ceiling for pressure 0..3 (0 = uncapped)
};

inline const ThermalPolicyParams &thermalPolicyParams(uint8_t profile) {
    // Calibrated from real OPD2515 Wave 1 runs:
    // - GPU smooth 1-OPP thermalCapOpp settles with 0 sawtooth: Balanced 86/81 C (~7.89 W,
    //   975 MHz flat, 1951.7 GFLOPS) vs Perf 98/93 C (~9.06 W, 1053 MHz avg, 2104.7 GFLOPS).
    // - CPU two-stage soft/hot caps align with Stock Android .310 (95 C HW dyntj wall,
    //   105/112/114 C DT trips): Balanced 86/90/94 C (mcap 2800/2500 MHz), Perf 88/92/95 C,
    //   Free 90/93/96 C, while keeping 105/112/114 C safety floors and charging limits intact.
    static constexpr ThermalPolicyParams kBalanced = {
        860, 900, 940,
        { 940, 1000, 1060 },
        900,
        { 2800000u, 2500000u },
        0,
        true, 860, 810,
        { 0u, 826u, 646u, 403u },
    };
    static constexpr ThermalPolicyParams kPerf = {
        880, 920, 950,
        { 960, 1020, 1080 },
        920,
        { 0u, 0u },
        -20,
        true, 980, 930,
        { 0u, 891u, 732u, 403u },
    };
    static constexpr ThermalPolicyParams kLegacy = {
        kThermalSoftDeciC, kThermalCoolDeciC, kThermalHotDeciC,
        { 750, 880, 980 },
        750,
        { 2500000u, 2400000u },
        0,
        false, 1050, 1000,
        { 0u, 795u, 646u, 403u },
    };
    // The die may work up to where the firmware's own limit begins (95 C), the case caps start at 45 C, where the stock system's high
    // temperature protection takes its first step (43..48 C). Emergency shutdown is the same in every profile.
    static constexpr ThermalPolicyParams kFree = {
        900, 930, 960,
        { 980, 1040, 1080 },
        940,
        { 0u, 0u },
        -60,
        true, 980, 930,
        { 0u, 0u, 732u, 403u },
    };
    if (profile == kThermalProfileFree)   return kFree;
    if (profile == kThermalProfilePerf)   return kPerf;
    if (profile == kThermalProfileLegacy) return kLegacy;
    return kBalanced;
}

inline uint8_t diePressureStepProfile(int32_t dieDeciC, uint8_t curLevel, const ThermalPolicyParams &pol) {
    static constexpr int32_t kHyst = 50;
    if (dieDeciC <= kTsensInvalidDeciC) return curLevel;
    uint8_t crossed = 0u;
    for (uint8_t t = 0u; t < 3u; ++t) {
        const int32_t thr = (curLevel > t) ? (pol.dieTripDeciC[t] - kHyst) : pol.dieTripDeciC[t];
        if (dieDeciC < thr) break;
        crossed = static_cast<uint8_t>(t + 1u);
    }
    return crossed;
}

inline uint32_t scmiLevelAtLeastKhz(const ScmiPerfLevel *levels, uint32_t count, uint32_t khz) {
    if (count == 0u) return 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        if (levels[i].khz >= khz) return i;
    }
    return count - 1u;
}

inline uint32_t scmiLevelAtMostKhz(const ScmiPerfLevel *levels, uint32_t count, uint32_t khz) {
    uint32_t best = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        if (levels[i].khz <= khz) best = i;
    }
    return best;
}

// How warm the tablet is for charging, 0..3. A profile for the processor can make charging more careful, never less: the die counts by fixed
// conservative limits (88/96/106 C) or by the profile's own, whichever is stricter, and the case as it is. (With the legacy profile the governor
// does not read the sensors at the case; it takes the battery's temperature plus 2 C, here too.)
struct ChargeHeat {
    int32_t gear;            // of the case, -1 = none
    uint8_t die, dieOwn;     // by the fixed charging floor, by those of the profile in force
    void init() { gear = -1; die = dieOwn = 0u; }
    void stepDie(int32_t hottestDeciC, bool unseen, uint8_t profile) {
        static constexpr ThermalPolicyParams kChargeDieFloor = {
            800, 860, 920, { 880, 960, 1060 }, 860, { 0u, 0u }, 0, true, 860, 810, { 0u, 0u, 0u, 0u },
        };
        die    = unseen ? 3u : diePressureStepProfile(hottestDeciC, die, kChargeDieFloor);
        dieOwn = unseen ? 3u : diePressureStepProfile(hottestDeciC, dieOwn, thermalPolicyParams(profile));
    }
    void stepCase(int32_t caseDeciC) { gear = shellGearStep(gear, caseDeciC); }
    uint8_t pressure() const {
        const uint8_t c = shellGearPressure(gear), d = die > dieOwn ? die : dieOwn;
        return d > c ? d : c;
    }
};

struct ThermalShutdownTracker {
    uint8_t  dieHotTicks;
    uint8_t  batHotReads;
    uint8_t  latchedReason; // 0=none, 1=die>=120C x8 (96 ms), 2=bat>=70C x2
    int32_t  dieThresholdDeciC;
    int32_t  batThresholdCentiC;

    // At every start of the governor. The die's threshold is the user's choice and stays.
    void init() {
        dieHotTicks = 0u;
        batHotReads = 0u;
        latchedReason = 0u;
        if (dieThresholdDeciC < static_cast<int32_t>(kDieOffMinC) * 10) dieThresholdDeciC = kThermalShutdownDie;
        batThresholdCentiC = kThermalShutdownBatC;
    }

    uint8_t stepDie(int32_t hottestDieDeciC) {
        if (latchedReason != 0u) return latchedReason;
        if (hottestDieDeciC > kTsensInvalidDeciC && hottestDieDeciC >= dieThresholdDeciC) {
            if (++dieHotTicks >= kThermalShutdownTicks) latchedReason = 1u;
        } else {
            dieHotTicks = 0u;
        }
        return latchedReason;
    }

    uint8_t stepBattery(int32_t batCentiC, bool batValid) {
        if (latchedReason != 0u) return latchedReason;
        if (batValid && batCentiC >= batThresholdCentiC) {
            if (++batHotReads >= kThermalShutdownBatN) latchedReason = 2u;
        } else {
            batHotReads = 0u;
        }
        return latchedReason;
    }
};

// Not one of the die's sensors answers. Then there is no throttling and no power-off by temperature, only the limiter in hardware and the sensors'
// own cut-off at 130 C, if those still see anything. After a second the lowest clocks: the chip makes well below a watt there and cools. A minute
// of that is more than any restart of the sensors needs, and what is still blind then stays so: switch off.
// Sensors without power or clock do answer: every register reads all zeros or all ones, 0.0 or -0.1 C. In real frost the 49 sensors of a chip at
// work differ, they do not all stand at exactly these two values.
constexpr uint32_t kBlindSlowMs = 1000u, kBlindOffMs = 60000u;
constexpr uint32_t kBlindGpuMhz[4] = { 195u, 195u, 195u, 195u };   // the GPU's lowest step at every pressure
inline bool dieUnseen(const TsensSummary &s) { return s.emptyCount == s.validCount; }   // also: none valid
struct ThermalBlind {
    uint32_t ms;
    enum : uint8_t { kSees = 0u, kSlow = 1u, kOff = 2u };
    uint8_t step(bool unseen, uint32_t dtMs) {
        if (!unseen) { ms = 0u; return kSees; }
        ms += dtMs < 200u ? dtMs : 200u;   // a sleep in between is not counted
        return ms >= kBlindOffMs ? kOff : ms >= kBlindSlowMs ? kSlow : kSees;
    }
};
// The hottest sensor stands in for a group (middle cores, prime cores, GPU) whose own do not answer, or say nothing above zero.
inline int32_t groupTempDeciC(int32_t group, int32_t overall) { return group > 0 ? group : overall; }
// Whether a group of cores has a reading of its own: a sensor is mapped (above kTsensInvalidDeciC) and it is not 0.0 or -0.1 C, what
// a sensor without power or clock reads (the same values dieUnseen counts as empty).
inline bool groupTempKnown(int32_t group) { return group > kTsensInvalidDeciC && group != 0 && group != -1; }
inline int32_t groupOwnDeciC(const TsensSummary &s, uint32_t domain) { return domain == 0u ? s.perfMaxDeciC : s.primeMaxDeciC; }

struct ThermalDomainCap {
    uint32_t topSustainedIdx;
    uint32_t ceilFloorIdx;
    uint32_t capIdx;       // hard thermal cap (step trips + 90/85 hysteresis)
    uint32_t pceilIdx;     // predictive 100 ms look-ahead ceiling
    int32_t  prevTempDeciC;
    int32_t  hist[kThermalCeilTicks];
    uint8_t  histCount;
    uint8_t  histAt;
    uint64_t lastCapRiseMs;
    uint64_t lastCeilRiseMs;
    uint64_t lastCeilDropMs;

    void init(uint32_t topSust, uint32_t ceilFloor) {
        topSustainedIdx = topSust;
        ceilFloorIdx    = (ceilFloor > topSust) ? topSust : ceilFloor;
        capIdx          = topSust;
        pceilIdx        = topSust;
        prevTempDeciC   = kTsensInvalidDeciC;
        histCount       = 0u;
        histAt          = 0u;
        lastCapRiseMs   = 0u;
        lastCeilRiseMs  = 0u;
        lastCeilDropMs  = 0u;
        for (uint32_t i = 0u; i < kThermalCeilTicks; ++i) hist[i] = kTsensInvalidDeciC;
    }

    // Called every 12 ms governor tick; isBase100ms is true every 8th tick (96 ms)
    void step20ms(int32_t tempDeciC, bool isBase100ms, uint64_t nowMs,
                  int32_t softDeciC = kThermalSoftDeciC,
                  int32_t coolDeciC = kThermalCoolDeciC,
                  int32_t hotDeciC  = kThermalHotDeciC, bool averaged = false) {
        if (tempDeciC <= kTsensInvalidDeciC) return;

        // Update rolling 96 ms history first so both Part 1 (when averaged=true) and Part 2
        // share the same current 48 ms moving average without single-tick 5..11 C jitter ratcheting.
        const int32_t t100 = (histCount >= kThermalCeilTicks) ? hist[histAt] : tempDeciC;
        hist[histAt] = tempDeciC;
        histAt = static_cast<uint8_t>((histAt + 1u) % kThermalCeilTicks);
        if (histCount < kThermalCeilTicks) histCount++;

        int32_t mean48 = tempDeciC;
        if (histCount >= kThermalCeilTicks) {   // histAt is the oldest reading
            mean48 = 0;
            for (uint32_t k = kThermalCeilTicks / 2u; k < kThermalCeilTicks; ++k) {
                mean48 += hist[(histAt + k) % kThermalCeilTicks];
            }
            mean48 /= static_cast<int32_t>(kThermalCeilTicks / 2u);
        }

        // 1. Hard step-trip cap (matches OPD2515 DT 105/112/114 C instantaneously + profile hot/cool hysteresis)
        if (tempDeciC >= kThermalFloorTripDeciC) {
            capIdx = 0u;
        } else if (tempDeciC >= kThermalAlertDeciC) {
            capIdx = (capIdx > 2u) ? (capIdx - 2u) : 0u;
        } else if (averaged) {
            // Below 105 C, filter single-tick TSENS spikes using the 48 ms moving average so
            // transient 5..11 C hot-spot noise cannot ratchet capIdx down to 384..1267 MHz, while
            // genuine sustained overheat (mean48 > hotDeciC) still retains full authority to 0.
            if (isBase100ms && mean48 > hotDeciC) {
                capIdx = (capIdx > 1u) ? (capIdx - 1u) : 0u;
            } else if (mean48 < coolDeciC && capIdx < topSustainedIdx &&
                       (nowMs >= lastCapRiseMs + 250ULL)) {
                capIdx++;
                lastCapRiseMs = nowMs;
            }
        } else if (isBase100ms) {
            if (tempDeciC > hotDeciC) {
                capIdx = (capIdx > 2u) ? (capIdx - 2u) : 0u;
            } else if (tempDeciC < coolDeciC && capIdx < topSustainedIdx &&
                       (nowMs >= lastCapRiseMs + 1000ULL)) {
                capIdx++;
                lastCapRiseMs = nowMs;
            }
        } else if (tempDeciC > hotDeciC && prevTempDeciC > kTsensInvalidDeciC &&
                   tempDeciC > prevTempDeciC) {
            uint32_t rise = static_cast<uint32_t>(tempDeciC - prevTempDeciC);
            uint32_t step = 1u + (rise / 20u > 3u ? 3u : rise / 20u);
            capIdx = (capIdx > step) ? (capIdx - step) : 0u;
        }

        if (tempDeciC >= kThermalHeavyTripDeciC && topSustainedIdx >= 14u) {
            uint32_t maxHeavy = topSustainedIdx - 14u;
            if (capIdx > maxHeavy) capIdx = maxHeavy;
        }
        prevTempDeciC = tempDeciC;

        // 2. 100 ms predictive slope ceiling (softDeciC -> hotDeciC linearly to ceilFloorIdx)
        const int32_t slope = (t100 > kTsensInvalidDeciC && tempDeciC > t100) ? (tempDeciC - t100) : 0;
        if (averaged) {
            stepAveraged(tempDeciC, mean48, slope, nowMs, softDeciC, hotDeciC);
            return;
        }
        const int32_t pred  = tempDeciC + slope;
        uint32_t want = topSustainedIdx;
        if (pred <= softDeciC) {
            want = topSustainedIdx;
        } else if (pred >= hotDeciC || hotDeciC <= softDeciC) {
            want = ceilFloorIdx;
        } else {
            const uint32_t span = static_cast<uint32_t>(hotDeciC - softDeciC);
            const uint32_t over = static_cast<uint32_t>(pred - softDeciC);
            const uint32_t drop = (over * (topSustainedIdx - ceilFloorIdx) + span - 1u) / span;
            want = (drop < topSustainedIdx - ceilFloorIdx) ? (topSustainedIdx - drop) : ceilFloorIdx;
        }
        if (want < pceilIdx) {
            pceilIdx = want; // Immediate drop
        } else if (want > pceilIdx && (nowMs >= lastCeilRiseMs + 100ULL)) {
            pceilIdx++;      // Smooth climb +1 level / 100 ms
            lastCeilRiseMs = nowMs;
        }
    }

    // Part 2 for lasting loads. One reading of the hottest core jumps by 5..11 C from tick to tick. The rule above takes the difference of two single
    // readings for a trend and goes to the matching level at once: with one thread at work (72..87 C, limits from 90 on) the clock fell from 3.4 to
    // 2.0 GHz every 1.4 s and crept back, 2.7 GHz on average (traced 2026-12-24). Here the ceiling moves in single levels until the mean of the last
    // 48 ms lies just below the soft limit, and stays there. Three levels per tick when one reading is at the hot limit or on its way there, as far as
    // that is more than such a jump.
    static constexpr int32_t kAheadBelow = 20, kAheadFar = 30, kAheadJump = 120;   // deci-C
    void stepAveraged(int32_t tempDeciC, int32_t mean, int32_t slope, uint64_t nowMs, int32_t softDeciC, int32_t hotDeciC) {
        const int32_t goal = softDeciC - kAheadBelow, single = tempDeciC + (slope > kAheadJump ? slope - kAheadJump : 0);
        uint32_t by = 0u;
        if (single >= hotDeciC)              by = 3u;
        else if (mean >= goal + kAheadFar)   by = nowMs >= lastCeilDropMs + 24ULL ? 1u : 0u;
        else if (mean >= goal)               by = nowMs >= lastCeilDropMs + 60ULL ? 1u : 0u;
        if (by != 0u) {
            pceilIdx = pceilIdx > ceilFloorIdx + by ? pceilIdx - by : ceilFloorIdx;
            lastCeilDropMs = nowMs;
        } else if (pceilIdx < topSustainedIdx && mean + 10 < goal && nowMs >= lastCeilDropMs + 60ULL &&
                   nowMs >= lastCeilRiseMs + (mean + 50 < goal ? 36ULL : 100ULL)) {
            pceilIdx++;
            lastCeilRiseMs = nowMs;
        }
    }

    uint32_t effectiveCeiling() const {
        return (pceilIdx < capIdx) ? pceilIdx : capIdx;
    }
};

// ---- The processor's thermal wall ----
// Below the governor each cluster has a limiter in hardware that takes the clock down at 95 C. Its threshold can be moved, not removed: the stock
// kernel's qti_dynamic_hw_trip.c does it through the vendor protocol 0x80 of the CPU control processor, algorithm "dyntj", parameter 1.
constexpr uint8_t  kScmiVendorProto = 0x80u, kScmiVendorSet = 0x10u, kScmiVendorGet = 0x11u;
constexpr uint64_t kCpucpShmemPhys = 0x1d838000ULL, kCpucpTxPhys = 0x18830000ULL;   // device tree: cpucp-sram, qcom,cpucp
constexpr uint32_t kWallStockC = 95u, kWallMinC = 80u, kWallMaxC = 105u;   // 105 is where the firmware starts and the most it takes
// Fills the message, returns its words; 0 = not a request this driver makes. wallC 0 = only ask.
inline uint32_t buildWallMsg(uint32_t (&out)[6], uint32_t cluster, uint32_t wallC) {
    if (cluster > 1u || (wallC != 0u && (wallC < kWallMinC || wallC > kWallMaxC))) return 0u;
    out[0] = 0u; out[1] = 0x746e7964u; out[2] = 0x6au; out[3] = 1u; out[4] = cluster; out[5] = wallC * 1000u;
    return wallC == 0u ? 5u : 6u;
}

// After a try: has the firmware taken the value? It is asked for it each time. While its own limiter of a long load is active it refuses, seen
// for up to half a minute.
constexpr uint32_t kWallTries = 60u, kWallAgainMs = 5000u;
enum WallNext : uint8_t { kWallDone, kWallAgain, kWallGiveUp };
inline WallNext wallNext(const uint32_t milliC[2], uint32_t wallC, uint32_t tries) {
    if (milliC[0] == wallC * 1000u && milliC[1] == wallC * 1000u) return kWallDone;
    return tries < kWallTries ? kWallAgain : kWallGiveUp;
}

// ============================================================================
// 6. Stage 7B.2 CPU Dynamic Governor (12 ms tick + UI Floor + 3.80 GHz Boost)
// ============================================================================
constexpr uint32_t kCpuGovQuietTicks = 7u; // 7 x 12 ms = 84 ms (>= 80 ms quiet hold before downshift)
struct CpuGovConfig {
    uint32_t headroomPct;         // default 125 (%) [active/touch 145%]
    uint32_t uiFloorIdx;          // UI touch/swap floor level index
    uint32_t yieldFloorIdx;       // max UI floor at pressure == 1 (~1996 MHz)
    uint32_t topSustainedIdx;     // highest non-boost level index
    uint32_t maxBoostIdx;         // highest level index (numLevels - 1)
    bool     allowBoost;          // true for Prime (dom1) turbo up to 3.80 GHz
    int32_t  boostMaxTempDeciC;   // max die temp for Prime boost (750 = 75.0 C)
    bool     nonTouchSmooth;      // Phase 4 T-4.3: gentle non-touch ramp (default false; touch uiActive unchanged)
    uint32_t nonTouchHeadroomPct; // non-touch headroom when nonTouchSmooth=true (default 125%)
    uint32_t nonTouchMaxUpStep;   // max non-touch upward OPP step/tick when nonTouchSmooth=true (default 2)
};

// A locked display must not boost for compositor swaps. Keep enough headroom
// for audio, networking and wake, and respect lower thermal ceilings.
// With the screen dark: 1.2 GHz. With `s6 tune cpu.dark 1` work that goes on (an export, a download being unpacked) gets the clocks Android's urcc
// service allows with the screen off: 2016 MHz on the middle cores, 2476.8 MHz on the big ones. busyMs stays 0 without that setting.
constexpr uint32_t kDarkBusyMs = 300u;
inline uint32_t screenOffCeiling(const ScmiPerfLevel *levels, uint32_t count,
                                 uint32_t ceiling, bool off, uint32_t domain = 0u, uint32_t busyMs = 0u) {
    if (!off) return ceiling;
    const uint32_t khz = busyMs < kDarkBusyMs ? 1200000u : domain == 0u ? 2016000u : 2476800u;
    const uint32_t cap = scmiLevelAtMostKhz(levels, count, khz);
    return cap < ceiling ? cap : ceiling;
}

// The screen-off clocks for work in the dark (cpu.dark) need the group's own temperature: a sensor without power looks like a cool cluster.
inline bool darkBusyAllowed(const TsensSummary &s, uint32_t domain, bool dark, bool enabled) {
    return dark && enabled && groupTempKnown(groupOwnDeciC(s, domain));
}

// How far the processor may go, the user's choice (kern.opd2515.power_mode). None: nobody has chosen, only the governor's own limits.
enum PowerMode : uint32_t { kPowerStock = 0u, kPowerSaver = 1u, kPowerFree = 2u, kPowerNone = 3u };
constexpr uint32_t kPowerAtStart = kPowerNone;
constexpr uint32_t kStockHoldKhz[kScmiMaxDomains] = { 2361600u, 2227200u };   // where the stock system holds a lasting load
constexpr uint32_t kSaverCapKhz[kScmiMaxDomains]  = { 1900800u, 1862400u };   // 57 % of the top clock for about a quarter of its current (OPPO's power table)
constexpr uint32_t kSaverGpuMhz[4] = { 826u, 826u, 646u, 403u };              // by thermal pressure, as ThermalPolicyParams::gpuShellCapMhz
// Soft predictive ceiling floor per profile/domain: Balanced/Perf/Free hold Stock Android's steady floor
// (2361.6 / 2227.2 MHz); Legacy keeps 1996.8 MHz. Hard capIdx (> dieHot, >= 105/112/114 C) & shell caps still step down to 384 MHz.
inline uint32_t thermalCeilFloorKhz(uint8_t profile, uint32_t domain) {
    if (profile == kThermalProfileLegacy || domain >= kScmiMaxDomains) return kThermalCeilFloorKhz;
    return kStockHoldKhz[domain];
}
// own: the profile chosen by hand (kern.opd2515.thermal_profile). It is in force without a mode, also after one.
inline uint8_t powerModeProfile(uint32_t mode, uint8_t own) {
    return mode == kPowerNone ? own : mode == kPowerFree ? kThermalProfileFree : kThermalProfileBalanced;
}
inline bool powerModeBusyToPrime(uint32_t mode) { return mode != kPowerSaver; }   // XNU patch 0060

// Storage at work (an app starts, a file is copied): between two requests the processor waits and looks idle. It gets a low clock and goes into the
// deep idle state (C4), and then every request takes longer to prepare. Linux raises the clock for a task that waits for storage (iowait boost of
// schedutil); this does it from the storage's own counter, and with the screen on the cores rest only lightly (WFI) meanwhile. At least 250 requests
// a second start it, the longer they go on the higher the clock gets, and it ends 60 ms after the last ones.
constexpr uint32_t kDiskFloorMhz = 1700u, kDiskFloorOff = 1u, kDiskHoldMs = 60u;
struct DiskFloor {
    uint32_t last, run, idleMs;   // the counter at the last look, looks with work, ms since the last of them
    bool     seen, on;
    // requests: the counter; dtMs: since the last look; mhz: 0 = the default, kDiskFloorOff = none. The lowest clock in kHz, 0 = any.
    uint32_t step(uint32_t requests, uint32_t dtMs, uint32_t mhz) {
        const uint32_t n = seen ? requests - last : 0u;
        last = requests;
        seen = true;
        if (n >= 3u && n * 4u >= dtMs) {
            on = true;
            idleMs = 0u;
            if (run < 100u) run++;
        } else {
            if (run != 0u) run--;
            idleMs += dtMs;
            if (idleMs >= kDiskHoldMs) on = false;
        }
        if (!on || mhz == kDiskFloorOff) return 0u;
        return ((mhz != 0u ? mhz : kDiskFloorMhz) + (run < 4u ? 0u : run < 12u ? 500u : 1000u)) * 1000u;
    }
};
// For how many ms from now no core goes into the deep idle state; khz: what DiskFloor said. Longer than two looks of the governor (12 ms).
inline uint32_t diskAwakeMs(uint32_t khz, bool dark, uint8_t pressure, bool lowest) { return khz != 0u && !dark && pressure < 2u && !lowest ? 30u : 0u; }

// The stock kernel's cpufreq_bouncing with this tablet's parameters: a clock at or above the limit for 50 ms brings the ceiling down one step
// every 50 ms, not below the limit; rest lets it rise again at the same pace. Time decides, not temperature. The stock scheduler lifts it while
// an app starts; here a touch or a key within the last 0.4 s does ("lifted").
struct CpuBounce {
    uint32_t accMs, sinceMs, down;   // down: steps below the highest level
};
inline uint32_t cpuBounceStep(CpuBounce &st, uint32_t maxIdx, uint32_t limitIdx, uint32_t curIdx, uint32_t dtMs, bool lifted) {
    if (lifted || limitIdx >= maxIdx) { st = {}; return maxIdx; }
    st.accMs = curIdx >= limitIdx ? (st.accMs + dtMs < 1000u ? st.accMs + dtMs : 1000u) : st.accMs * 80u / 100u;
    st.sinceMs = st.sinceMs + dtMs < 1000u ? st.sinceMs + dtMs : 1000u;
    if (st.sinceMs >= 50u) {
        if (st.accMs >= 50u) { if (st.down < maxIdx - limitIdx) { st.down++; st.sinceMs = 0u; } }
        else if (st.down != 0u) { st.down--; st.sinceMs = 0u; }
    }
    return maxIdx - st.down;
}

// The highest level that the mode allows a cluster now. holdKhz: where the stock mode holds a lasting load.
inline uint32_t powerModeTopIdx(uint32_t mode, const ScmiPerfLevel *levels, uint32_t count, uint32_t domain, uint32_t holdKhz,
                                CpuBounce &st, uint32_t curIdx, uint32_t dtMs, bool lifted) {
    if (count == 0u) return 0u;
    if (mode == kPowerSaver) return scmiLevelAtMostKhz(levels, count, kSaverCapKhz[domain]);
    if (mode == kPowerStock) return cpuBounceStep(st, count - 1u, scmiLevelAtMostKhz(levels, count, holdKhz), curIdx, dtMs, lifted);
    return count - 1u;
}

// "Stay at full speed for so long": true while the lasting load is younger than delayMs. Rest is forgotten at half the pace.
inline bool cpuHoldLater(uint32_t &loadMs, uint32_t delayMs, bool loaded, uint32_t dtMs) {
    if (loaded) loadMs = loadMs + dtMs < delayMs + 1000u ? loadMs + dtMs : delayMs + 1000u;
    else loadMs = loadMs > dtMs / 2u ? loadMs - dtMs / 2u : 0u;
    return loadMs < delayMs;
}

// The number of `s6 tune <name> <number>`: 0 = what the mode says, anything else must be in the range. Only digits.
inline bool tuneNumber(const char *text, uint32_t lo, uint32_t hi, uint32_t &out) {
    uint32_t v = 0u;
    if (*text == '\0') return false;
    for (; *text != '\0'; ++text) {
        if (*text < '0' || *text > '9' || v > 9999999u) return false;
        v = v * 10u + static_cast<uint32_t>(*text - '0');
    }
    if (v != 0u && (v < lo || v > hi)) return false;
    out = v;
    return true;
}

// The user's own limits on top of a profile (0 = the profile's). dieC: where the processor steps down; gpuC: where the GPU does. The case
// limits and the emergency shutdown stay as they are, and no limit is higher than that of the freest profile, unless the user
// has moved the processor's own limiter up as well (wallC, stock 95): then the last step down still comes 1 C before it. A limiter set to 90 C
// or less may act before the governor takes its first step (86 C in the balanced profile, up to 90 C elsewhere).
// The case: how many degrees later its steps begin than the profile says, at most 5. The freest profile then begins at about 50 C, 11 C later than
// the balanced one, too hot to hold.
constexpr uint32_t kCaseMoreMaxC = 5u;
inline int32_t caseOffsetDeciC(const ThermalPolicyParams &p, uint32_t moreC) {
    return p.shellOffsetDeciC - static_cast<int32_t>(moreC <= kCaseMoreMaxC ? moreC : 0u) * 10;
}
inline uint32_t dieLimitMaxC(uint32_t wallC) { return wallC >= 97u && wallC <= kWallMaxC ? wallC - 4u : 93u; }
inline ThermalPolicyParams thermalPolicyTuned(const ThermalPolicyParams &base, uint32_t dieC, uint32_t gpuC, uint32_t wallC = 0u) {
    ThermalPolicyParams p = base;
    if (dieC >= 60u && dieC <= dieLimitMaxC(wallC)) {
        const int32_t t = static_cast<int32_t>(dieC) * 10;
        p.dieSoftDeciC = t - 40; p.dieCoolDeciC = t; p.dieHotDeciC = t + 30;
        p.boostMaxTempDeciC = t + 10;
        // The pressure levels brake much harder: they must not begin before the last step down.
        for (int32_t k = 0; k < 3; ++k) {
            if (p.dieTripDeciC[k] < p.dieHotDeciC + 15 + 20 * k) p.dieTripDeciC[k] = p.dieHotDeciC + 15 + 20 * k;
        }
    }
    if (gpuC >= 60u && gpuC <= 98u) { p.gpuPassiveDeciC = static_cast<int32_t>(gpuC) * 10; p.gpuCoolDeciC = p.gpuPassiveDeciC - 50; }
    return p;
}

struct CpuGovDomainState {
    uint32_t curIdx;
    uint32_t lastLimIdx;
    uint8_t  quietTicks;
    uint32_t changes;
    uint32_t boostTicks;
    uint32_t uiFloorTicks;
};

// Reconcile governor software OPP index with hardware after pm-sleep / manual freq changes.
// Prevents the pm-sleep wake trap where curIdx stays stale while silicon sits at 384 MHz (idx 0),
// causing `next != prev` to skip scmiFastSet() indefinitely.
inline void cpuGovSyncDomainIdx(CpuGovDomainState &st, uint32_t hwIdx) {
    st.curIdx     = hwIdx;
    st.quietTicks = 0u;
}

inline bool cpuGovShouldWriteScmi(uint32_t prevIdx, uint32_t nextIdx,
                                  uint32_t wantLevel, uint32_t hwCurLevel,
                                  bool forceSync) {
    return forceSync || (nextIdx != prevIdx) || (wantLevel != hwCurLevel);
}

// Fast-loop elastic burst tracker (Phase 2 M2-A, aligned with Stock Android .310 3.13-3.80 GHz):
// Grants up to 2.0s bounded burst window when die < policy limit (default 95.0 C) && shell < 41.0 C
// during touch, app-switch, or heavy redraw bursts. Leaky-bucket budget refills at 2/3x when not
// bursting (including during screenOff so the first touch after wake has fresh budget) and requires
// >= 600 ms recovery after exhaustion (~40% max sustained duty cycle under continuous triggering).
// Strictly off at lit idle.
struct InteractiveBurstConfig {
    uint32_t maxBurstMs     = 2000u;
    uint32_t rearmMs        = 600u;
    uint32_t triggerHoldMs  = 500u;
    int32_t  maxDieDeciC    = 950;   // < 95.0 C (below SM8845P HW dyntj wall)
    int32_t  maxShellDeciC  = 410;   // < 41.0 C (shellGear < 8, shellPressure == 0)
};

inline int32_t interactiveBurstMaxDieDeciC(const ThermalPolicyParams &pol, uint32_t tuneDieC) {
    int32_t lim = 950;
    if (tuneDieC != 0u && pol.boostMaxTempDeciC > kTsensInvalidDeciC && pol.boostMaxTempDeciC < lim) {
        lim = pol.boostMaxTempDeciC;
    } else if (pol.dieHotDeciC > kTsensInvalidDeciC && pol.dieHotDeciC + 30 < lim) {
        lim = pol.dieHotDeciC + 30;
    }
    return lim;
}

struct InteractiveBurstState {
    uint32_t budgetMs;
    uint32_t holdRemainMs;
    bool     active;
    bool     coolingDown;
    uint32_t burstTicks;
    uint32_t activations;

    void init(uint32_t maxMs = 2000u) {
        budgetMs     = maxMs;
        holdRemainMs = 0u;
        active       = false;
        coolingDown  = false;
        burstTicks   = 0u;
        activations  = 0u;
    }
};

inline bool interactiveBurstStep(const InteractiveBurstConfig &cfg,
                                 InteractiveBurstState &st,
                                 uint32_t dtMs,
                                 bool enabled,
                                 bool screenOff,
                                 bool shutdownLatched,
                                 int32_t dieDeciC,
                                 int32_t shellDeciC,
                                 bool hardCapTripped,
                                 bool triggerEvent,
                                 bool demandActive,
                                 bool thermalPressureActive = false) {
    if (!enabled || shutdownLatched || hardCapTripped) {
        st.active = false;
        st.holdRemainMs = 0u;
        return false;
    }
    if (screenOff) {
        st.active = false;
        st.holdRemainMs = 0u;
        const uint32_t add = (dtMs * 2u) / 3u;
        st.budgetMs = (st.budgetMs + add < cfg.maxBurstMs) ? (st.budgetMs + add) : cfg.maxBurstMs;
        if (st.coolingDown && st.budgetMs >= cfg.rearmMs) st.coolingDown = false;
        return false;
    }
    const bool thermalOk = !thermalPressureActive &&
                           (dieDeciC > kTsensInvalidDeciC && dieDeciC < cfg.maxDieDeciC) &&
                           (shellDeciC <= kTsensInvalidDeciC || shellDeciC < cfg.maxShellDeciC);
    if (!thermalOk) {
        st.active = false;
        st.holdRemainMs = 0u;
        const uint32_t add = (dtMs * 2u) / 3u;
        st.budgetMs = (st.budgetMs + add < cfg.maxBurstMs) ? (st.budgetMs + add) : cfg.maxBurstMs;
        if (st.coolingDown && st.budgetMs >= cfg.rearmMs) st.coolingDown = false;
        return false;
    }

    if (triggerEvent) {
        st.holdRemainMs = cfg.triggerHoldMs;
    } else if (st.holdRemainMs > dtMs) {
        st.holdRemainMs -= dtMs;
    } else {
        st.holdRemainMs = 0u;
    }

    const bool wantBurst = (st.holdRemainMs > 0u) && demandActive;
    if (wantBurst && !st.coolingDown && st.budgetMs >= dtMs) {
        if (!st.active) st.activations++;
        st.active = true;
        st.burstTicks++;
        st.budgetMs -= dtMs;
        if (st.budgetMs < dtMs) {
            st.budgetMs = 0u;
            st.coolingDown = true;
        }
    } else {
        st.active = false;
        const uint32_t add = (dtMs * 2u) / 3u;
        st.budgetMs = (st.budgetMs + add < cfg.maxBurstMs) ? (st.budgetMs + add) : cfg.maxBurstMs;
        if (st.coolingDown && st.budgetMs >= cfg.rearmMs) {
            st.coolingDown = false;
        }
    }
    return st.active;
}

// Debounced continuous-render Perf floor (Phase 2 M2-A, fixes G0 inter-frame dip to 1444 MHz):
// Requires >= 4 consecutive 12 ms ticks (48 ms) of continuous display flips so lit-idle &
// 1-frame cursor blinks NEVER trigger it (zero IFPC / idle power regression).
struct ActiveRenderFloorState {
    uint8_t  flipStreak;
    uint16_t holdMs;
    bool     active;
    uint32_t floorTicks;

    void init() { flipStreak = 0u; holdMs = 0u; active = false; floorTicks = 0u; }
};

inline uint32_t activeRenderFloorKhz(ActiveRenderFloorState &st,
                                     uint32_t dtMs,
                                     bool enabled,
                                     bool screenOff,
                                     uint8_t pressure,
                                     bool shutdownLatched,
                                     bool fastSwapActive,
                                     uint32_t floorKhz = 1996800u) {
    if (!enabled || screenOff || shutdownLatched || pressure >= 2u) {
        st.flipStreak = 0u;
        st.holdMs = 0u;
        st.active = false;
        return 0u;
    }
    if (fastSwapActive) {
        if (st.flipStreak < 4u) st.flipStreak++;
        if (st.flipStreak >= 4u) {
            st.active = true;
            st.holdMs = 150u;
        }
    } else {
        st.flipStreak = 0u;
        if (st.holdMs > dtMs) {
            st.holdMs = static_cast<uint16_t>(st.holdMs - dtMs);
        } else {
            st.holdMs = 0u;
            st.active = false;
        }
    }
    if (st.active) {
        st.floorTicks++;
        return floorKhz;
    }
    return 0u;
}

// Pure per-domain cap composition shared by Opd2515ThermalPower.cpp and Gate C host tests.
// Guarantees burst NEVER bypasses explicit user limits (gUserCpuCapKhz, freq mcap override, ownHold).
struct CpuDomainBurstCaps {
    uint32_t effShellCap;
    uint32_t maxBoostIdx;
    bool     allowBoost;
};

inline bool burstLiftsCpuBounce(bool inputActive, bool burstActive, bool ownHold) {
    return inputActive || (burstActive && !ownHold);
}

inline CpuDomainBurstCaps computeCpuDomainBurstCaps(const ScmiPerfLevel *levels,
                                                    uint32_t numLevels,
                                                    uint32_t domain,
                                                    uint32_t topSustainedIdx,
                                                    uint32_t shellCapIdx,
                                                    uint32_t userCapKhz,
                                                    uint32_t bgCapPerfKhz,
                                                    uint32_t modeIdx,
                                                    uint32_t mcHotCapKhz,
                                                    bool mcHotCapUserOverride,
                                                    bool allCoreHot,
                                                    bool ownHold,
                                                    bool burstActive,
                                                    bool turbo,
                                                    bool pacedOff,
                                                    int32_t ownDeciC) {   // groupOwnDeciC(): the boost needs the cluster's own reading
    uint32_t effShellCap = burstActive ? topSustainedIdx : shellCapIdx;
    const uint32_t uidx = (userCapKhz > 0u)
        ? scmiLevelAtMostKhz(levels, numLevels, userCapKhz)
        : numLevels;
    if (userCapKhz > 0u && uidx < effShellCap) {
        effShellCap = uidx;
    }
    if (domain == 0u && bgCapPerfKhz > 0u && !burstActive) {
        const uint32_t bidx = scmiLevelAtMostKhz(levels, numLevels, bgCapPerfKhz);
        if (bidx < effShellCap) effShellCap = bidx;
    }
    if (modeIdx < effShellCap) effShellCap = modeIdx;
    uint32_t maxBoostIdx = (modeIdx > topSustainedIdx) ? modeIdx : topSustainedIdx;
    if (userCapKhz > 0u && uidx < maxBoostIdx) {
        maxBoostIdx = uidx;
    }
    const bool applyMcCap = allCoreHot && !ownHold && (!burstActive || mcHotCapUserOverride) && (mcHotCapKhz > 0u);
    if (applyMcCap) {
        const uint32_t midx = scmiLevelAtMostKhz(levels, numLevels, mcHotCapKhz);
        if (midx < effShellCap) effShellCap = midx;
        if (midx < maxBoostIdx) maxBoostIdx = midx;
    }
    const bool allowBoost = !pacedOff && (domain == 1u) && turbo && groupTempKnown(ownDeciC) &&
                            ((burstActive && !mcHotCapUserOverride) || !(allCoreHot && mcHotCapKhz > 0u));
    return { effShellCap, maxBoostIdx, allowBoost };
}

inline uint32_t cpuGovStep(const ScmiPerfLevel *levels, uint32_t numLevels,
                           const CpuGovConfig &cfg, CpuGovDomainState &st,
                           uint32_t busyPm, int32_t domTempDeciC,
                           uint32_t thermalCeilIdx, uint32_t shellCapIdx,
                           uint8_t pressure, bool uiActive, bool shutdownLatched,
                           bool burstActive = false,
                           int32_t elasticMaxTempDeciC = 950) {
    if (numLevels == 0u) return 0u;
    const uint32_t maxIdx = numLevels - 1u;
    uint32_t lim = cfg.topSustainedIdx;
    if (lim > maxIdx) lim = maxIdx;
    if (thermalCeilIdx < lim) lim = thermalCeilIdx;
    if (shellCapIdx < lim)    lim = shellCapIdx;
    if (shutdownLatched)      lim = 0u;

    const bool smooth = cfg.nonTouchSmooth && !uiActive && !burstActive;

    // Prime 3.53-3.80 GHz Boost:
    // - Normal path: cool (< boostMaxTempDeciC), uncapped, pressure==0, busy > 82%.
    // - Elastic burst path (M2-A): bounded 2s fast-loop window with die < elasticMaxTempDeciC &&
    //   shell < 41 C, strictly honoring user/thermal/mode caps (lim == cfg.topSustainedIdx and
    //   maxBoostIdx <= user/mode cap).
    bool inBoost = false;
    const bool normalBoost = (pressure == 0u && lim == cfg.topSustainedIdx &&
                              busyPm > 820u && groupTempKnown(domTempDeciC) &&
                              domTempDeciC < cfg.boostMaxTempDeciC);
    const bool elasticBoost = (burstActive && pressure == 0u && lim == cfg.topSustainedIdx &&
                               ((uiActive && busyPm >= 500u) || busyPm >= 600u) &&
                               groupTempKnown(domTempDeciC) &&
                               domTempDeciC < elasticMaxTempDeciC);
    if (cfg.allowBoost && !smooth && !shutdownLatched &&
        cfg.maxBoostIdx > lim && (normalBoost || elasticBoost)) {
        lim = (cfg.maxBoostIdx <= maxIdx) ? cfg.maxBoostIdx : maxIdx;
        inBoost = true;
    }
    st.lastLimIdx = lim;

    const uint32_t curIdx = (st.curIdx <= maxIdx) ? st.curIdx : 0u;
    const uint64_t curKhz = levels[curIdx].khz;
    const uint32_t effHeadroom =
        (smooth && cfg.nonTouchHeadroomPct >= 105u && cfg.nonTouchHeadroomPct <= 160u)
            ? cfg.nonTouchHeadroomPct
            : cfg.headroomPct;
    uint64_t wantKhz = (curKhz * static_cast<uint64_t>(busyPm) * static_cast<uint64_t>(effHeadroom)) / 100000ULL;
    // Fast burst ramp: at >=75% busy (cold launch, dyld/cs-lazy, HEIC decode) or elastic burst,
    // jump at least 2x instead of creeping 1 OPP step per tick out of low clocks.
    if (!smooth && (busyPm >= 750u || (burstActive && busyPm >= 550u)) && wantKhz < curKhz * 2ULL) {
        wantKhz = curKhz * 2ULL;
    }

    uint32_t next = 0u;
    while (next < lim && levels[next].khz < wantKhz) {
        next++;
    }
    if (inBoost && (busyPm > 880u || (elasticBoost && busyPm >= 720u))) {
        next = lim; // full burst into 3.80 GHz boost tier
    }

    // UI Floor Boost (touch / display swap / HID key) OR heavy burst launch floor (>=75% busy),
    // yielding under thermal pressure. Eliminates the 384 MHz -> 2.19 GHz multi-tick cold-start lag.
    if ((uiActive || burstActive || (!smooth && busyPm >= 750u)) && cfg.uiFloorIdx > 0u && pressure < 2u && !shutdownLatched) {
        uint32_t f = (cfg.uiFloorIdx < lim) ? cfg.uiFloorIdx : lim;
        if (pressure == 1u && f > cfg.yieldFloorIdx) f = cfg.yieldFloorIdx;
        if (next < f) {
            next = f;
            if (uiActive) st.uiFloorTicks++;
        }
    }

    if (next > lim) next = lim;

    // Non-touch smooth upward slew cap (touch uiActive / elastic burst always bypass this).
    if (smooth && cfg.nonTouchMaxUpStep > 0u && next > curIdx + cfg.nonTouchMaxUpStep) {
        next = curIdx + cfg.nonTouchMaxUpStep;
    }

    // Slew-rate guard above 80 C: +2 levels/tick normal, +4 levels/tick during bounded elastic burst
    const uint32_t maxRiseStep = burstActive ? (kThermalRiseMaxStep * 2u) : kThermalRiseMaxStep;
    if (domTempDeciC > kThermalRiseGuardDeciC && next > curIdx + maxRiseStep) {
        next = curIdx + maxRiseStep;
    }

    // Immediate drop if ceiling fell below current level; otherwise require 7 quiet ticks (84 ms >= 80 ms)
    if (next < curIdx && curIdx > lim) {
        st.quietTicks = 0u;
    } else if (next < curIdx && ++st.quietTicks < kCpuGovQuietTicks) {
        next = curIdx;
    } else if (next >= curIdx) {
        st.quietTicks = 0u;
    }

    if (next > cfg.topSustainedIdx) st.boostTicks++;
    if (next != curIdx) {
        st.curIdx = next;
        st.changes++;
        st.quietTicks = 0u;
    }
    return st.curIdx;
}

// ============================================================================
// 7. Stage 7C.2 Adreno 829 GPU Dynamic DCVS Policy (16 ms tick)
// ============================================================================
struct GpuDcvsState {
    uint32_t curOpp;          // 1..maxOpp
    uint32_t maxOpp;          // 17 on Adreno 829
    uint32_t idleOpp;         // 1 (195 MHz)
    uint32_t uiFloorOpp;      // 5 (589 MHz)
    uint32_t thermalCapOpp;   // 1..maxOpp
    uint8_t  downStreak;
    uint8_t  holdTicks;
    uint8_t  lastBusyPct;
    bool     activeRender;
    uint8_t  activeRenderStreak;
    uint8_t  quietRenderStreak;
    uint32_t changes;
    uint64_t idleMs;
    uint64_t fullRunMs;
    uint64_t lastThermRiseMs;

    void init(uint32_t startOpp, uint32_t maxO = 17u, uint32_t uiFloor = 5u) {
        curOpp             = (startOpp >= 1u && startOpp <= maxO) ? startOpp : 1u;
        maxOpp             = maxO;
        idleOpp            = 1u;
        uiFloorOpp         = (uiFloor <= maxO) ? uiFloor : maxO;
        thermalCapOpp      = maxO;
        downStreak         = 0u;
        holdTicks          = 0u;
        lastBusyPct        = 0u;
        activeRender       = false;
        activeRenderStreak = 0u;
        quietRenderStreak  = 0u;
        changes            = 0u;
        idleMs             = 0u;
        fullRunMs          = 0u;
        lastThermRiseMs    = 0u;
    }
};

// oppMhz[1..maxOpp] maps 1-based OPP index to MHz (oppMhz[0] = 0).
inline uint32_t gpuOppForMhz(const uint32_t *oppMhz, uint32_t maxOpp, uint64_t targetMhz) {
    uint32_t l = 1u;
    while (l < maxOpp && oppMhz[l] < targetMhz) l++;
    return l;
}

inline bool gpuDcvsSyncProfileGen(GpuDcvsState &st, uint32_t &lastGen, uint32_t curGen) {
    if (curGen == lastGen) return false;
    lastGen = curGen;
    st.thermalCapOpp = st.maxOpp;
    st.lastThermRiseMs = 0ULL;
    return true;
}

// The thermal cap below is looked at in every sixth round. The rounds may only be further apart than 16 ms while the GPU is cooler
// than the point where that cap lets go again, and only with a reading.
inline bool gpuMayPause(int32_t gpuDeciC, int32_t gpuCoolDeciC) { return gpuDeciC > kTsensInvalidDeciC && gpuDeciC < gpuCoolDeciC; }

inline uint32_t gpuDcvsStep(const uint32_t *oppMhz, GpuDcvsState &st,
                            uint64_t busyNs, uint64_t spanNs, bool fenceMoved,
                            bool uiActive, int32_t gpuTempDeciC, bool checkThermal100ms,
                            uint8_t pressure, uint64_t nowMs, uint32_t targetUtilPct = 50u,
                            int32_t gpuPassiveDeciC = 1050, int32_t gpuCoolDeciC = 1000,
                            const uint32_t *pressureCapMhz = nullptr,
                            uint32_t externalCapOpp = 0u, uint32_t leastMhz = 0u) {
    if (spanNs == 0u || st.maxOpp < 1u) return st.curOpp;
    if (busyNs > spanNs) busyNs = spanNs;
    const uint64_t spanMs = (spanNs + 500000ULL) / 1000000ULL;
    const uint32_t busyPct = static_cast<uint32_t>((busyNs * 100ULL) / spanNs);
    st.lastBusyPct = static_cast<uint8_t>(busyPct > 100u ? 100u : busyPct);

    const bool active = (busyPct >= 1u) || fenceMoved;
    if (active) {
        st.idleMs = 0u;
    } else {
        st.idleMs += spanMs;
    }
    st.fullRunMs = (busyPct >= 95u) ? (st.fullRunMs + spanMs) : 0u;

    const uint64_t curMhz = oppMhz[st.curOpp];
    const uint64_t workMhz = (busyNs * curMhz) / spanNs; // clock-invariant GPU work rate (MHz-eq)
    // Clock-invariant active-render tier: lit-idle and light/CPU-bound work (< 280 MHz-eq) keep
    // targetUtilPct (default 85%, avoiding ACV perfmode trap and unnecessary GPU heat), while
    // sustained heavy non-touch rendering (>= 280 MHz-eq for >= 2 ticks) switches to Android-aligned
    // 55% utilization and exits with wide hysteresis (< 180 MHz-eq for >= 8 ticks or >= 80 ms idle)
    // so OPP changes cannot self-cancel into oscillation.
    if (st.idleMs >= 80ULL) {
        st.activeRender       = false;
        st.activeRenderStreak = 0u;
        st.quietRenderStreak  = 0u;
    } else if (workMhz >= 280ULL) {
        st.quietRenderStreak = 0u;
        if (!st.activeRender && ++st.activeRenderStreak >= 2u) {
            st.activeRender       = true;
            st.activeRenderStreak = 0u;
        }
    } else if (st.curOpp == 1u && fenceMoved && busyPct >= 46u) {
        // Low-OPP escape: at 195 MHz, busyPct >= 46% (~90 MHz-eq) traps >=50 Hz / 120 Hz Metal
        // post-wake rendering at 195 MHz because workMhz <= 195 < 280 never enters activeRender.
        st.quietRenderStreak = 0u;
        if (st.activeRenderStreak < 3u) ++st.activeRenderStreak;
    } else if (st.curOpp == 2u && st.activeRender && fenceMoved && workMhz >= 65ULL) {
        // Anti-ping-pong hysteresis at opp=2 (301 MHz): hold threshold (65 MHz-eq) is strictly
        // below the 195 MHz entry threshold (~90 MHz-eq) so 60..190 MHz-eq steady loads never oscillate.
        st.quietRenderStreak = 0u;
    } else if (workMhz < 180ULL) {
        st.activeRenderStreak = 0u;
        if (st.activeRender && ++st.quietRenderStreak >= 8u) {
            st.activeRender      = false;
            st.quietRenderStreak = 0u;
        }
    } else {
        st.activeRenderStreak = 0u;
        st.quietRenderStreak  = 0u;
    }
    const uint64_t baseUtil = (targetUtilPct >= 25u && targetUtilPct <= 95u) ? targetUtilPct : 50u;
    const uint64_t util = (st.activeRender && baseUtil > 55u) ? 55ULL : baseUtil;
    const uint64_t needMhz = (busyNs * curMhz * 100ULL) / (spanNs * util); // MHz for ~util% utilization
    const bool holdOpp2Floor = (st.curOpp == 2u && st.activeRender && fenceMoved && workMhz >= 65ULL);

    uint32_t want = st.curOpp;
    if (st.fullRunMs >= 50ULL || (uiActive && busyPct > 85u)) {
        want = st.maxOpp;
    } else if (gpuOppForMhz(oppMhz, st.maxOpp, (needMhz * 11ULL) / 10ULL) > st.curOpp) {
        uint32_t up = gpuOppForMhz(oppMhz, st.maxOpp, (needMhz * 11ULL) / 10ULL);
        // Non-touch anti-sawtooth: cap single-tick climb to +2 OPPs so 1-frame spikes don't jump to 1.22 GHz
        if (!uiActive && up > st.curOpp + 2u) up = st.curOpp + 2u;
        want = up;
    } else if (active) {
        if (!holdOpp2Floor && st.curOpp > 1u &&
            (needMhz * 10ULL) <= static_cast<uint64_t>(oppMhz[st.curOpp - 1u]) * 8ULL) {
            const uint8_t needStreak = uiActive ? static_cast<uint8_t>(4u + st.holdTicks) : 2u;
            if (++st.downStreak >= needStreak) {
                uint32_t step = (!uiActive && st.curOpp > 2u &&
                                 (needMhz * 10ULL) <= static_cast<uint64_t>(oppMhz[st.curOpp - 2u]) * 8ULL)
                                    ? 2u
                                    : 1u;
                want = st.curOpp - step;
            }
        } else {
            st.downStreak = 0u;
        }
    } else if (st.idleMs >= 80ULL) {
        want = st.idleOpp; // Drop to 195 MHz after 80 ms idle
    }

    // UI Floor Boost during touch/fast-swap (yields at pressure >= 2)
    if (uiActive && pressure < 2u && want < st.uiFloorOpp) {
        want = st.uiFloorOpp;
    }
    // Break 195 MHz (opp=1) 40-50 Hz starvation trap after >= 3 consecutive ticks (48 ms) of >=40% busy rendering
    // and arm activeRender so opp=2 (301 MHz) holds steady instead of ping-ponging back to 195 MHz in 32 ms.
    if (want == 1u && st.curOpp == 1u && st.activeRenderStreak >= 3u && pressure < 2u && st.maxOpp >= 2u) {
        want = 2u;
        st.activeRender = true;
        st.activeRenderStreak = 0u;
        st.quietRenderStreak = 0u;
    }
    // The owner's smallest clock (s6 tune gpu.min), while there is work and the case is cool. Every limit below still lowers it.
    if (leastMhz != 0u && pressure == 0u && st.idleMs < 200ULL) {
        const uint32_t least = gpuOppForMhz(oppMhz, st.maxOpp, leastMhz);
        if (want < least) want = least;
    }

    // GPU thermal cap (every ~100 ms): smooth 1-OPP step-down at gpuPassiveDeciC, 115 C floor, <gpuCoolDeciC +1/s
    if (checkThermal100ms && gpuTempDeciC > kTsensInvalidDeciC) {
        if (gpuTempDeciC >= 1150) {
            st.thermalCapOpp = 1u;
        } else if (gpuTempDeciC >= gpuPassiveDeciC) {
            if (st.thermalCapOpp > 1u) st.thermalCapOpp--;
        } else if (gpuTempDeciC < gpuCoolDeciC && st.thermalCapOpp < st.maxOpp &&
                   nowMs >= st.lastThermRiseMs + 1000ULL) {
            st.thermalCapOpp++;
            st.lastThermRiseMs = nowMs;
        }
    }
    if (want > st.thermalCapOpp) want = st.thermalCapOpp;
    if (externalCapOpp >= 1u && externalCapOpp < want) want = externalCapOpp;

    // Chassis / profile pressure cap (legacy default: p1<=795, p2<=646, p3<=403 MHz). A table may also have a limit for pressure 0.
    if (pressure >= 1u || pressureCapMhz != nullptr) {
        const uint8_t pidx = (pressure >= 3u) ? 3u : pressure;
        const uint32_t capMhz = pressureCapMhz
            ? pressureCapMhz[pidx]
            : ((pidx >= 3u) ? 403u : (pidx == 2u) ? 646u : 795u);
        if (capMhz > 0u) {
            uint32_t pcap = 1u;
            for (uint32_t k = 1u; k <= st.maxOpp; ++k) {
                if (oppMhz[k] <= capMhz) pcap = k;
            }
            if (want > pcap) want = pcap;
        }
    }

    if (want != st.curOpp) {
        st.holdTicks  = (want > st.curOpp) ? 1u : 0u;
        st.curOpp     = want;
        st.downStreak = 0u;
        st.changes++;
    }
    return st.curOpp;
}

// ============================================================================
// 8. Stage 7B.4 RPMh BCM DDR/LLCC Vote Encoding & P2 `sys trace` Ring Entry
// ============================================================================
// Compute BCM_TCS_CMD (bit30=commit, bit29=valid, bits[27:14]=AB, bits[13:0]=IB)
// from cmd-db unit & width (verified from OPD2515 cmd_db.txt:
//   MC0@0x50000: unit=4700000, width=16, buswidth=4
//   SH0@0x50004: unit=4800000, width=64, buswidth=16)
inline uint32_t rpmhBcmVoteWord(uint32_t kbps, uint32_t unit, uint32_t width,
                                uint32_t buswidth, bool abEqualIb) {
    if (kbps == 0u) return (1u << 30); // commit=1, valid=0 -> release vote
    if (unit == 0u || width == 0u || buswidth == 0u) return 0u;
    const uint64_t scaled = (static_cast<uint64_t>(kbps) * static_cast<uint64_t>(width) /
                             static_cast<uint64_t>(buswidth)) * 1000ULL / static_cast<uint64_t>(unit);
    const uint32_t v = (scaled < 1ULL) ? 1u : (scaled > 0x3fffULL ? 0x3fffu : static_cast<uint32_t>(scaled));
    const uint32_t ab = abEqualIb ? v : 0u;
    return (1u << 30) | (1u << 29) | ((ab & 0x3fffu) << 14) | (v & 0x3fffu);
}

// Compute one-hot bitmask BCM_TCS_CMD (e.g. ACV@0x50068, unit=1, width=0, vcd=0x0d):
// matches Linux qcom bcm_aggregate_mask (enable_mask in vote_y; release = commit|!valid).
inline uint32_t rpmhBcmMaskVoteWord(uint32_t mask, bool enable) {
    if (!enable || (mask & 0x3fffu) == 0u) return (1u << 30); // commit=1, valid=0 -> release
    return (1u << 30) | (1u << 29) | (mask & 0x3fffu);
}

struct SysTraceSample {
    uint32_t uptimeMs;
    uint16_t cpuPerfMhz;
    uint16_t cpuPrimeMhz;
    uint16_t gpuMhz;
    uint8_t  gpuBusyPct;
    uint8_t  pressure;
    int16_t  tsensMaxDeciC;
    int16_t  batMa;
    uint32_t ddrKbps;
    uint32_t flipsDelta;
};

// ============================================================================
// 9. Stage 7D / docs/13 P3 Plugged-In True Power Measurement Guardrails
//    (PMIC-GLINK SOCCP INPUT_SUSPEND: owner=0x800a, type=1, op=0x300, bat_id=0,
//     prop=5, val=0 [SUSPEND] / -1 [UNSUSPEND])
// ============================================================================
constexpr uint8_t  kChgSuspMinSocPct = 20u;
constexpr uint32_t kChgSuspMaxSec    = 120u;
constexpr uint32_t kSoccpPropInputSuspend = 5u;

// Returns: 0 = OK (clamped to 1..120s), -1 = telemetry invalid, -2 = SOC < 20% hard reject.
inline int chgSuspendValidate(uint8_t valid, uint8_t socPct, uint32_t reqSec, uint32_t *outClampedSec) {
    if (!valid) return -1;
    if (socPct < kChgSuspMinSocPct) return -2;
    uint32_t s = reqSec;
    if (s < 1u) s = 1u;
    if (s > kChgSuspMaxSec) s = kChgSuspMaxSec;
    if (outClampedSec) *outClampedSec = s;
    return 0;
}

inline void buildSoccpPropSetPkt(uint8_t out[24], uint32_t prop, int32_t val) {
    const uint32_t words[6] = {
        0x800au, // kBattmgrOwner
        1u,      // kTypeRequest
        0x300u,  // kOpSoccpSet (oplus_chg_v2.ko verified)
        0u,      // battery_id = 0
        prop,
        static_cast<uint32_t>(val),
    };
    for (unsigned i = 0; i < 6u; ++i) {
        out[i * 4u + 0u] = static_cast<uint8_t>(words[i]);
        out[i * 4u + 1u] = static_cast<uint8_t>(words[i] >> 8);
        out[i * 4u + 2u] = static_cast<uint8_t>(words[i] >> 16);
        out[i * 4u + 3u] = static_cast<uint8_t>(words[i] >> 24);
    }
}

// ============================================================================
// 10. Phase 4 Adreno 829 (gen80900) GMU HFI ACD & Quantized AB Helpers
//     Verified instruction-for-instruction against OPD2515 msm_kgsl.ko & gen80900_gmu.bin:
//       - HFI_FEATURE_ACD (0x0c): gen8_hfi_send_acd_feature_ctrl (0x5bfa4)
//       - HFI v5 4-word ACK: gen8_hfi_send_generic_req_v5 (0x5b3d8)
//       - GMU Quantized AB: adreno_gmu_bus_ab_quantize (0x3ad4), kgsl_bus_update (0x901f8)
// ============================================================================
constexpr uint32_t kHfiMsgIdAcd             = 7u;
constexpr uint32_t kHfiMsgIdFeatureCtrl     = 11u;
constexpr uint32_t kHfiMsgIdSetValue        = 13u;
constexpr uint32_t kHfiFeatureAcd           = 0x0cu;
constexpr uint32_t kHfiAcdSetValType        = 0x70u; // 112
constexpr uint32_t kHfiAcdSetValSubtype     = 0x2cu; // 44
constexpr uint32_t kHfiMsgAcdWords          = 69u;   // 5 header/meta + 64 data words = 276 B
constexpr uint32_t kAdrenoGen8MaxDdrIbKbps  = 18671875u; // live.dts:15959 qcom,bus-table-ddr max
constexpr uint32_t kAdrenoGen8DdrAbScale    = 4u;        // adreno_gpu_core_gen8_9_0 + 0x50

// Extract HFI ACK error code: v5 4-word ACKs (FEATURE_CTRL/SET_VALUE) place err_code in m[3]
// and ret_val in m[2]; 3-word ACKs (PERF_TABLE/BW_TABLE/ACD) place err_code in m[2].
inline uint32_t hfiAckErrorCode(uint32_t words, uint32_t m2, uint32_t m3) {
    return (words >= 4u) ? m3 : m2;
}

// Pack HFI_H2F_MSG_ACD (id=7, 69 dwords = 276 B) from ascending-frequency qcom,acd-level array.
// Matches gen8_gmu_probe (0x57b48): OPP index i (0..count-1) maps to GMU perf index i+1 -> BIT(i+1).
inline uint32_t buildAdrenoAcdTableMsg(uint32_t out[kHfiMsgAcdWords],
                                       const uint32_t *acdLevels, uint32_t count) {
    for (uint32_t i = 0u; i < kHfiMsgAcdWords; ++i) out[i] = 0u;
    if (!acdLevels || count == 0u) return 0u;
    if (count > 31u) count = 31u; // enable_by_level uses bits 1..31
    uint32_t mask = 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        if (acdLevels[i] != 0u) {
            mask |= (2u << i); // BIT(i + 1)
            out[5u + n] = acdLevels[i];
            n++;
        }
    }
    out[1] = 1u;   // version
    out[2] = mask; // enable_by_level (0x0003fffe for 17 OPPs)
    out[3] = 1u;   // stride
    out[4] = n;    // num_levels
    return n;
}

// Exact match for msm_kgsl.ko adreno_gmu_bus_ab_quantize (0x3ad4..0x3b5c).
// Returns bits[31:16]=quantized_ab | bit8(AB_VALID=0x100), or 0xffff0000 for NO_CHANGE.
inline uint32_t adrenoGmuBusAbQuantize(uint32_t abMbps,
                                       uint32_t maxDdrIbKbps = kAdrenoGen8MaxDdrIbKbps,
                                       uint32_t abScale = kAdrenoGen8DdrAbScale) {
    if (abMbps == 0xffffu || maxDdrIbKbps == 0u || abScale == 0u) {
        return 0xffff0000u;
    }
    const uint64_t maxAbKbps = static_cast<uint64_t>(abScale) * static_cast<uint64_t>(maxDdrIbKbps);
    const uint64_t maxAbMbps = maxAbKbps / 1000ULL;
    uint32_t q = 0u;
    if (abMbps >= maxAbMbps) {
        q = 0xfffeu;
    } else {
        q = static_cast<uint32_t>((static_cast<uint64_t>(abMbps) * 65536000ULL) / maxAbKbps) & 0xffffu;
    }
    if (q == 0u && abMbps != 0u) {
        q = 1u;
    }
    return (q << 16) | 0x100u;
}

// Build HFI_H2F_MSG_GX_BW_PERF_VOTE word[3].
// When abqEnable=true: active uses max(measuredAbMbps, ibKbps / 4000) matching stock
// kgsl_bus_update (0x901b0) + governor_gpubw_mon; minBw / bwIdx==0 votes explicit zero AB (0x00000100).
inline uint32_t adrenoGmuBwVoteWord(uint32_t bwIdx, uint32_t ibKbps, bool minBw, bool abqEnable,
                                    uint32_t maxDdrIbKbps = kAdrenoGen8MaxDdrIbKbps,
                                    uint32_t measuredAbMbps = 0u) {
    const uint32_t idx = minBw ? 0u : (bwIdx & 0xffu);
    if (!abqEnable) return idx;
    if (idx == 0u) return 0x00000100u; // explicit q=0, AB_VALID=1
    const uint32_t baseAb = ibKbps / 4000u;
    const uint32_t abMbps = (measuredAbMbps > baseAb) ? measuredAbMbps : baseAb;
    return idx | adrenoGmuBusAbQuantize(abMbps, maxDdrIbKbps);
}

// ============================================================================
// 11. Phase 4 T-4.2 Safe Lit-120Hz DDR/LLCC Auto-Scaling State Machine (12ms tick)
//     - Touch/UI (`uiActive`) immediately boosts to 16.5 GB/s AB=IB (0ms latency).
//     - Non-touch heavy load (`busiest >= 75%` or `gpuBusyPct >= 35%`) requires
//       `upStreakTicks` (8 * 12ms = 96ms) consecutive ticks so single-tick macOS
//       background daemons (`dasd`/`egressd`) do NOT pin DDR at 16.5 GB/s during idle.
//     - Downshift uses leaky-bucket cooldown (`downStreakTicks=40` = 480ms quiet;
//       brief <96ms non-UI spikes decay by 2 instead of resetting to 0) to guarantee
//       convergence to the safe 4.8 GB/s AB=IB floor (`SH0 >= 4,512,000` -> 0 APFS err).
// ============================================================================
struct DdrAutoConfig {
    uint16_t upBusyPermille  = 750u;
    uint8_t  upGpuBusyPct    = 35u;
    uint8_t  upStreakTicks   = 8u;
    uint8_t  downStreakTicks = 40u;
    uint32_t lowKbps         = 4800000u;
    uint32_t highKbps        = 16500000u;
};

struct DdrAutoState {
    int8_t   state      = -1; // -1=uninit, 0=low(4.8G), 1=high(16.5G)
    uint16_t upStreak   = 0u;
    uint16_t downStreak = 0u;
};

inline uint32_t ddrAutoStep(const DdrAutoConfig &cfg,
                            DdrAutoState &st,
                            bool uiActive,
                            uint32_t busiestPerf,
                            uint32_t busiestPrime,
                            uint32_t gpuBusyPct) {
    const bool heavy = (busiestPerf >= cfg.upBusyPermille) ||
                       (busiestPrime >= cfg.upBusyPermille) ||
                       (gpuBusyPct >= cfg.upGpuBusyPct);
    int8_t want = st.state;
    if (uiActive) {
        st.upStreak = cfg.upStreakTicks;
        st.downStreak = 0u;
        want = 1;
    } else if (heavy) {
        if (st.upStreak < cfg.upStreakTicks) ++st.upStreak;
        if (st.upStreak >= cfg.upStreakTicks) {
            st.downStreak = 0u;
            want = 1;
        } else {
            st.downStreak = (st.downStreak > 2u) ? static_cast<uint16_t>(st.downStreak - 2u) : 0u;
        }
    } else {
        st.upStreak = 0u;
        if (st.state < 0) {
            want = 0;
        } else if (st.state != 0) {
            if (++st.downStreak >= cfg.downStreakTicks) {
                st.downStreak = 0u;
                want = 0;
            }
        }
    }
    if (want >= 0 && want != st.state) {
        return (want == 1) ? cfg.highKbps : cfg.lowKbps;
    }
    return 0u;
}

// ============================================================================
// 12. Wave 1 (docs/34 T1.2) + Wave 4 (T4.2) CPU-Only Decoupled DDR/LLCC Auto-Scaling (12 ms tick)
//     Addresses docs/33 T-4.2 (+462.9 mW heavy-Metal regression when APPS coupled
//     DDR voting to uiActive / gpuBusyPct):
//     - Never upshifts on GPU busy or UI/touch activity (`uiActive`); in fact `uiActive`
//       explicitly blocks single-core upshifts so 120 Hz Metal / UI frames stay on GMU DDR.
//     - When GPU is active (`gpuBusyPct >= gpuDeferPct`), APPS defers DDR control to GMU
//       unless total CPU demand is genuinely multi-core saturated (`sumBusyPm >= 3200` x 5t).
//     - When GPU is quiet (`gpuBusyPct < gpuDeferPct`), splits into two tracks:
//       * Multi-core fast track: `sumBusyPm >= 1800` for 5 ticks (60 ms)
//       * Single-core debounced track: `!uiActive && max(perf, prime) >= 900` for 10 ticks (120 ms)
//       Upshifts MC0/SH0 to 16.5 GB/s AB=IB (E3-verified +37.4%..+44.0% CPU STREAM bandwidth).
//     - Starts lazily (`state=-1` emits NO unsolicited vote at idle -> identical to ddr=0);
//       after a high burst, leaky-bucket downshifts cleanly to safe lit floor 4.8 GB/s.
// ============================================================================
struct DdrCpuAutoConfig {
    uint16_t upBusyPermille          = 900u;  // Wave 4 T4.2: raised from 850 to filter idle jitter
    uint16_t upMultiCpuOnlyPermille  = 1800u; // >=2 cores heavy when !gpuActive (fast 5-tick = 60 ms)
    uint16_t upSumBusyPermille       = 3200u; // true CPU+GPU dual-burn threshold when gpuActive
    uint8_t  gpuDeferPct             = 25u;
    uint8_t  upStreakTicks           = 5u;    // 60 ms for multi-core / dual-burn
    uint8_t  upSingleCoreStreakTicks = 10u;   // 120 ms sustained single-core (filters 60-108ms idle daemons)
    uint8_t  downStreakTicks         = 40u;   // 480 ms cooldown
    uint32_t lowKbps                 = 4800000u;
    uint32_t highKbps                = 16500000u;
    uint32_t acvPerfMask             = 4u;    // ACV@0x50068 BIT(2) (0x60000004, signed-off in Opd2515GpuProbe.cpp)
};

inline void ddrAutoSyncState(const DdrCpuAutoConfig &cfg,
                             DdrAutoState &st,
                             uint32_t curKbps) {
    if (curKbps >= cfg.highKbps) {
        if (st.state != 1) {
            st.state = 1;
            st.upStreak = 0u;
            st.downStreak = 0u;
        }
    } else if (curKbps > cfg.lowKbps) {
        // Intermediate tier (9.6/12.8 GB/s left over after toggling multi-tier off):
        // mark state=2 so heavy/UFS load cleanly upshifts to highKbps and idle cools to lowKbps.
        if (st.state != 2) {
            st.state = 2;
            st.upStreak = 0u;
            st.downStreak = 0u;
        }
    } else if (curKbps > 0u && st.state != 0) {
        st.state = 0;
        st.upStreak = 0u;
        st.downStreak = 0u;
    }
}

inline uint32_t ddrAcvDesiredMask(int8_t ddrState, uint32_t acvAutoMask) {
    return (ddrState == 1) ? (acvAutoMask & 0xfu) : 0u;
}

// ============================================================================
// 12b. Phase 2 M2-B Multi-Tier Dynamic DDR/LLCC Scaling (4.8 -> 9.6 -> 12.8 -> 16.5 GB/s)
//      Aligned with Stock Android .310 (2536-3381 MHz steady, 4780 MHz peak only) to eliminate
//      16.5 GB/s + ACV pinning during medium/heavy multi-app workloads while strictly preserving
//      the UFS 4.0 Gear 5 >= 9.6 GB/s data-integrity floor.
// ============================================================================
struct DdrMultiTierConfig {
    uint32_t tierKbps[4]     = { 4800000u, 9600000u, 12800000u, 16500000u };
    uint16_t tier1SumBusy    = 1400u; // >=1.4 cores -> 9.6 GB/s (~2.5-2.7 GHz)
    uint16_t tier1SingleBusy = 850u;  // single saturated core (!gpuActive && !uiActive) -> 9.6 GB/s
    uint16_t tier2SumBusy    = 3200u; // >=3.2 cores -> 12.8 GB/s (~3.1-3.2 GHz)
    uint16_t tier3SumBusy    = 5600u; // >=5.6 cores extreme saturation -> 16.5 GB/s + ACV
    uint8_t  gpuDeferPct     = 25u;
    uint8_t  upStreakTicks   = 5u;    // 60 ms upshift debounce
    uint8_t  upSingleTicks   = 10u;   // 120 ms single-core debounce
    uint8_t  downStreakTicks = 40u;   // 480 ms step-down cooldown (1 tier at a time)
    uint32_t acvPerfMask     = 4u;
};

inline int8_t ddrMultiTierForKbps(const DdrMultiTierConfig &cfg, uint32_t curKbps) {
    if (curKbps == 0u) return -1;
    if (curKbps >= cfg.tierKbps[3]) return 3;
    if (curKbps >= cfg.tierKbps[2]) return 2;
    if (curKbps >= cfg.tierKbps[1]) return 1;
    return 0;
}

inline void ddrMultiTierSyncState(const DdrMultiTierConfig &cfg,
                                  DdrAutoState &st,
                                  uint32_t curKbps) {
    const int8_t t = ddrMultiTierForKbps(cfg, curKbps);
    if (t >= 0 && t != st.state) {
        st.state      = t;
        st.upStreak   = 0u;
        st.downStreak = 0u;
    }
}

inline uint32_t ddrMultiTierAcvMask(int8_t tier, uint32_t acvAutoMask) {
    return (tier >= 3) ? (acvAutoMask & 0xfu) : 0u;
}

inline bool ddrOffShouldRelease(uint32_t curKbps, uint32_t lowKbps = 4800000u) {
    return curKbps > lowKbps;
}

inline uint32_t ddrAutoStepMultiTier(const DdrMultiTierConfig &cfg,
                                     DdrAutoState &st,
                                     uint32_t busiestPerf,
                                     uint32_t busiestPrime,
                                     uint32_t sumBusyPm,
                                     uint32_t gpuBusyPct,
                                     bool uiActive = false,
                                     bool ufsActive = false,
                                     bool burstActive = false,
                                     bool forceHigh = false) {
    if (forceHigh) {
        st.upStreak   = 0u;
        st.downStreak = 0u;
        return (st.state < 3) ? cfg.tierKbps[3] : 0u;
    }
    const uint32_t maxBusy = (busiestPerf >= busiestPrime) ? busiestPerf : busiestPrime;
    const bool gpuActive   = (gpuBusyPct >= cfg.gpuDeferPct);

    int8_t wantTier = 0;
    bool singleOnly = false;
    if (sumBusyPm >= cfg.tier3SumBusy || (burstActive && ufsActive && sumBusyPm >= cfg.tier2SumBusy)) {
        wantTier = 3;
    } else if ((gpuActive ? (sumBusyPm >= cfg.tier2SumBusy + 600u) : (sumBusyPm >= cfg.tier2SumBusy)) ||
               (burstActive && sumBusyPm >= cfg.tier1SumBusy)) {
        wantTier = 2;
    } else if (ufsActive || sumBusyPm >= cfg.tier1SumBusy || (gpuActive && sumBusyPm >= 1000u)) {
        wantTier = 1;
    } else if (!gpuActive && !uiActive && maxBusy >= cfg.tier1SingleBusy) {
        wantTier = 1;
        singleOnly = true;
    }

    // UFS 4.0 Gear 5 P0 Data Integrity: immediately raise to >= 9.6 GB/s (Tier 1+) with 0 ticks lag,
    // and NEVER allow stepping below Tier 1 while ufsActive. When already ABOVE wantTier (>= Tier 1),
    // fall through so 16.5 -> 12.8 -> 9.6 GB/s step-down still proceeds cleanly even during periodic UFS I/O!
    if (ufsActive) {
        if (wantTier < 1) wantTier = 1;
        if (st.state < wantTier) {
            st.upStreak   = cfg.upSingleTicks;
            st.downStreak = 0u;
            return cfg.tierKbps[wantTier];
        }
    }

    const int8_t curTier = (st.state < 0) ? 0 : st.state;
    if (wantTier > curTier) {
        const uint8_t need = singleOnly ? cfg.upSingleTicks : cfg.upStreakTicks;
        if (st.upStreak < cfg.upSingleTicks) ++st.upStreak;
        if (st.upStreak >= need) {
            st.upStreak   = 0u;
            st.downStreak = 0u;
            return cfg.tierKbps[wantTier];
        }
        st.downStreak = (st.downStreak > 2u) ? static_cast<uint16_t>(st.downStreak - 2u) : 0u;
        return 0u;
    }

    st.upStreak = 0u;
    if (st.state > wantTier) {
        if ((burstActive || ufsActive) && st.state <= 1) {
            st.downStreak = 0u;
            return 0u;
        }
        if (++st.downStreak >= cfg.downStreakTicks) {
            st.downStreak = 0u;
            // Step down cleanly one tier at a time (e.g. 16.5 -> 12.8 -> 9.6 -> 4.8 GB/s)
            const int8_t nextTier = static_cast<int8_t>(st.state - 1);
            return cfg.tierKbps[nextTier >= 0 ? nextTier : 0];
        }
    } else {
        st.downStreak = 0u;
    }
    return 0u;
}

inline uint32_t ddrAutoStepCpuOnly(const DdrCpuAutoConfig &cfg,
                                   DdrAutoState &st,
                                   uint32_t busiestPerf,
                                   uint32_t busiestPrime,
                                   uint32_t sumBusyPm,
                                   uint32_t gpuBusyPct,
                                   bool uiActive = false,
                                   bool ufsActive = false,
                                   bool inputActive = false) {
    const uint32_t maxBusy   = (busiestPerf >= busiestPrime) ? busiestPerf : busiestPrime;
    const bool gpuActive     = (gpuBusyPct >= cfg.gpuDeferPct);
    const bool multiHeavy    = gpuActive
        ? (sumBusyPm >= cfg.upSumBusyPermille)
        : (sumBusyPm >= cfg.upMultiCpuOnlyPermille);
    const bool singleHeavy   = (!gpuActive && !uiActive && maxBusy >= cfg.upBusyPermille);
    const bool heavyCpu      = multiHeavy || singleHeavy;
    const uint8_t needStreak = multiHeavy ? cfg.upStreakTicks : cfg.upSingleCoreStreakTicks;
    const uint8_t streakCap  = (cfg.upSingleCoreStreakTicks > cfg.upStreakTicks)
        ? cfg.upSingleCoreStreakTicks
        : cfg.upStreakTicks;

    // Wave 4B (P0 Data Integrity): UFS 4.0 Gear 5 DMA reads require LPDDR5X/NoC >= 9.6 GB/s
    // (stock Android `ufshc@1d84000` "ufs-ddr" interconnect vote) regardless of GPU/UI/CPU load.
    if (ufsActive) {
        st.upStreak = streakCap;
        st.downStreak = 0u;
        return (st.state != 1) ? cfg.highKbps : 0u;
    }

    if (heavyCpu) {
        if (st.upStreak < streakCap) ++st.upStreak;
        if (st.upStreak >= needStreak) {
            st.downStreak = 0u;
            if (st.state != 1) {
                return cfg.highKbps;
            }
        } else {
            st.downStreak = (st.downStreak > 2u) ? static_cast<uint16_t>(st.downStreak - 2u) : 0u;
        }
    } else {
        st.upStreak = 0u;
        if (st.state == 1 || st.state == 2) {
            // K4.2 (docs/36): During active real touch/keyboard input bursts (`inputActive`),
            // hold DDR at 16.5 GB/s rather than thrashing 16.5 <-> 4.8 GB/s mid-burst.
            // Never triggers unsolicited upshift from state!=1 and leaves idle 100% unchanged!
            if (inputActive && st.state == 1) {
                st.downStreak = 0u;
            } else if (++st.downStreak >= cfg.downStreakTicks) {
                st.downStreak = 0u;
                return cfg.lowKbps;
            }
        }
    }
    return 0u;
}

// ============================================================================
// 13. Wave 3A (docs/34 T3.1) Pure Read-Only SPMI v8 ADC5-Gen3 & PMIC Temp-Alarm
//     Decoders (Iron Law #1 Read-Only First: zero bus writes).
//     Verified against capture/live.dts:13094-15290:
//       - vadc@9000 (qcom,spmi-adc5-gen3): PPID 0x090 (adc-sdam0), 0x091 (adc-sdam1)
//       - PMIC temp-alarm@a00: PPID 0x10a (pm8550), 0x30a/0x50a/0x60a/0x80a (pm8550ve),
//                              0x70a (pm7550ba)
// ============================================================================
constexpr uint16_t kSpmiPpidAdcSdam0       = 0x090u;
constexpr uint16_t kSpmiPpidAdcSdam1       = 0x091u;
constexpr uint16_t kSpmiPpidPm8550Alarm    = 0x10au;
constexpr uint16_t kSpmiPpidPm8550veDAlarm = 0x30au;
constexpr uint16_t kSpmiPpidPm8550veFAlarm = 0x50au;
constexpr uint16_t kSpmiPpidPm8550veGAlarm = 0x60au;
constexpr uint16_t kSpmiPpidPm7550baAlarm  = 0x70au;
constexpr uint16_t kSpmiPpidPm8550veIAlarm = 0x80au;

inline bool isAllowedThermalNtcPpid(uint16_t ppid) {
    switch (ppid) {
    case kSpmiPpidAdcSdam0:
    case kSpmiPpidAdcSdam1:
    case kSpmiPpidPm8550Alarm:
    case kSpmiPpidPm8550veDAlarm:
    case kSpmiPpidPm8550veFAlarm:
    case kSpmiPpidPm8550veGAlarm:
    case kSpmiPpidPm7550baAlarm:
    case kSpmiPpidPm8550veIAlarm:
        return true;
    default:
        return false;
    }
}

struct Adc5Gen3SdamSnapshot {
    uint8_t  perphType;
    uint8_t  perphSubtype;
    uint16_t sdamSizeBytes;
    uint8_t  hs;
    uint8_t  status1;
    uint8_t  sid;
    uint8_t  perphCh;
    uint8_t  timerSel;
    uint8_t  digParam;
    uint8_t  fastAvg;
    uint8_t  chSel;
    uint8_t  delayCtl;
    uint8_t  convReq;
    uint16_t chData[8];
    uint16_t nonZeroPayloadBytes;
};

inline void decodeAdc5Gen3SdamRo(const uint8_t sdam[256], Adc5Gen3SdamSnapshot &out) {
    out.perphType     = sdam[0x04];
    out.perphSubtype  = sdam[0x05];
    out.sdamSizeBytes = static_cast<uint16_t>(sdam[0x44]) * 32u;
    out.hs            = sdam[0x45];
    out.status1       = sdam[0x46];
    out.sid           = sdam[0x4f];
    out.perphCh       = sdam[0x50];
    out.timerSel      = sdam[0x51];
    out.digParam      = sdam[0x52];
    out.fastAvg       = sdam[0x53];
    out.chSel         = sdam[0x54];
    out.delayCtl      = sdam[0x55];
    out.convReq       = sdam[0xe5];
    for (unsigned i = 0u; i < 8u; ++i) {
        const unsigned off = 0x5cu + i * 2u;
        out.chData[i] = static_cast<uint16_t>(sdam[off]) |
                        (static_cast<uint16_t>(sdam[off + 1u]) << 8);
    }
    uint16_t nz = 0u;
    for (unsigned off = 0x40u; off < 0x100u; ++off) {
        if (sdam[off] != 0u) ++nz;
    }
    out.nonZeroPayloadBytes = nz;
}

inline uint8_t decodePmicTempAlarmStage(uint8_t status1) {
    return static_cast<uint8_t>(status1 & 0x03u);
}

// ============================================================================
// 13b. Wave 3B (docs/34 T3.1) SPMI v8 ADC5-Gen3 (adc-sdam0 PPID=0x090, EE=0)
//      Immediate PBS Conversion & adcmap7_100k (-40..+127 C) Thermistor Scaling
//      Verified byte-for-byte against OPD2515 qcom-spmi-adc5-gen3.ko & qcom-vadc-common.ko.
// ============================================================================
constexpr uint16_t kAdc5ChSysTherm0   = 0x044u; // PMK8550 AMUX1_THM_100K_PU
constexpr uint16_t kAdc5ChWlanNtc     = 0x045u; // PMK8550 AMUX2_THM_100K_PU (wlan_ntc_usr)
constexpr uint16_t kAdc5ChSysTherm3   = 0x144u; // PM8550  AMUX1_THM_100K_PU (SoC/PMIC board)
constexpr uint16_t kAdc5ChOledNtc     = 0x146u; // PM8550  AMUX3_THM_100K_PU (oled_ntc_usr)
constexpr uint16_t kAdc5ChBoardNtc    = 0x148u; // PM8550  AMUX5_THM_100K_PU (board_ntc_usr)
constexpr uint16_t kAdc5ChSysTherm8   = 0x747u; // PM7550BA AMUX4_THM_100K_PU (usb_therm): the USB board's connector inside ("usb_con_therm_adc", live.dts:14576)
constexpr uint16_t kAdc5ChBattCon     = 0x149u; // PM8550  AMUX6_THM_100K_PU, GPIO 2: the battery's connector ("batt_con_therm_adc", live.dts:14559)
// The two contacts of the USB socket ("usb_temp_adc_l", "usb_temp_adc_r" in live.dts:14535-14549), with the same
// 100 kOhm pull-up, settling time and thermistor as the others. The stock kernel reads them as a voltage and looks it up; as a ratio to
// the supply of the pull-up it is the same temperature (tests/plug_temp_host_test.cpp).
constexpr uint16_t kAdc5ChPlugL       = 0x74bu; // PM7550BA GPIO 6
constexpr uint16_t kAdc5ChPlugR       = 0x749u; // PM7550BA AMUX6_THM_100K_PU, a pin of its own
// Two of these channels come in over a GPIO of their PMIC. The stock system has both pins without a pull and with a high impedance
// (live.dts:15347-15353, 14669-14675): a pull would bend the voltage that is measured. For the right contact live.dts:15355 names a "gpio18",
// but this PMIC has eight (pinctrl-spmi-gpio.c:1208): at that address everything reads 0 and nothing that is written stays, and Android's own
// list of pins does not know it. Registers and values as in Linux 6.12, drivers/pinctrl/qcom/pinctrl-spmi-gpio.c:49-110.
struct AdcPin { uint16_t ch, ppid; const char *name; };   // PMIC, then (0x8800 + 0x100 for every pin after the first) >> 8
constexpr AdcPin kAdcPins[] = {
    { kAdc5ChPlugL,   0x78du, "usb plug left, gpio6" },
    { kAdc5ChBattCon, 0x189u, "battery connector, gpio2" },
};
constexpr unsigned kAdcPinCount = sizeof(kAdcPins) / sizeof(kAdcPins[0]);
constexpr unsigned adcPinOf(uint16_t ch) {                 // kAdcPinCount: none
    unsigned i = 0u;
    while (i < kAdcPinCount && kAdcPins[i].ch != ch) i++;
    return i;
}
constexpr uint8_t  kPinRegMode = 0x40u, kPinRegVin = 0x41u, kPinRegPull = 0x42u, kPinRegEn = 0x46u;
constexpr uint8_t  kPinPullMask = 7u, kPinPullNone = 5u;   // 0-3 up with 30, 1.5, 31.5 or 1.5+30 uA, 4 down
constexpr uint8_t  kPinEnable = 0x80u;                     // 0 = high impedance
inline bool plugPinAsStock(uint8_t pull, uint8_t en) { return (pull & kPinPullMask) == kPinPullNone && (en & kPinEnable) == 0u; }

struct PlugPin {
    bool    seen;                 // read at least once
    uint8_t foundPull, foundEn;   // as whoever started the tablet has left them
    uint8_t pull, en;             // now
    uint8_t tries;                // writes
};
constexpr uint8_t kPlugPinTries = 3u;

// Before every measurement. True: the pin is as the stock system has it, the voltage is the thermistor's. If it is not, it is set like that,
// in the stock driver's order (pmic_gpio_config_set: the pull first, the enable bit last), and the next look measures: the voltage needs a
// moment. Not ours to set, or it does not stay: nobody knows what would be measured.
template <typename Read, typename Write>
inline bool plugPinSettle(PlugPin &p, bool ours, Read rd, Write wr) {
    if (rd(kPinRegPull, &p.pull) != 0 || rd(kPinRegEn, &p.en) != 0) return false;
    if (!p.seen) {
        p.seen = true;
        p.foundPull = p.pull;
        p.foundEn = p.en;
    }
    if (plugPinAsStock(p.pull, p.en)) return true;
    if (!ours || p.tries >= kPlugPinTries) return false;
    p.tries++;
    if (wr(kPinRegPull, static_cast<uint8_t>((p.pull & ~kPinPullMask) | kPinPullNone)) == 0) {
        (void)wr(kPinRegEn, static_cast<uint8_t>(p.en & ~kPinEnable));
    }
    return false;
}

// Strictly whitelisted writable byte offsets on APPS-owned adc-sdam0 (PPID=0x090).
// NEVER permits writes to SDAM header (0x40..0x44) or periodic TM regs (0x4c..0x4d, 0x56..0x5b).
inline bool isAllowedAdc5Sdam0WriteOff(uint8_t off) {
    return (off == 0x4bu) || (off == 0x4eu) ||
           (off >= 0x4fu && off <= 0x55u) || (off == 0xe5u);
}

struct Adc5Gen3ImmediateCfg {
    uint8_t regs[7]; // bytes for SDAM offsets 0x4f..0x55
};

// Build exact 7-byte RMW payload (0x4f..0x55) matching qcom-spmi-adc5-gen3.ko adc5_gen3_do_conversion:
//   0x4f SID = sid & 0x1f (bus_id=0)
//   0x50 PERPH_CH = 0x80 (EN_CTL=1, slot=0)
//   0x51 TIMER_SEL = 0x01 (immediate)
//   0x52 DIG_PARAM = (cur & 0xc3) | 0x18 (cal_method=1 ratiometric, decimation=2 = 1360)
//   0x53 FAST_AVG  = (cur & 0x78) | 0x80 (FAST_AVG_EN=1, avg_samples=0 = 1 sample)
//   0x54 CH_SEL    = chSel (reg & 0xff)
//   0x55 DELAY_CTL = (cur & 0xf0) | 0x02 (hw_settle=2 = 200 us)
inline void buildAdc5Gen3ImmediateCfg(uint16_t channelSpec,
                                      const uint8_t curRegs[7],
                                      Adc5Gen3ImmediateCfg &out) {
    const uint8_t sid   = static_cast<uint8_t>((channelSpec >> 8) & 0x1fu);
    const uint8_t chSel = static_cast<uint8_t>(channelSpec & 0xffu);
    out.regs[0] = sid;
    out.regs[1] = 0x80u;
    out.regs[2] = 0x01u;
    out.regs[3] = static_cast<uint8_t>((curRegs[3] & 0xc3u) | 0x18u);
    out.regs[4] = static_cast<uint8_t>((curRegs[4] & 0x78u) | 0x80u);
    out.regs[5] = chSel;
    out.regs[6] = static_cast<uint8_t>((curRegs[6] & 0xf0u) | 0x02u);
}

// Exact 168-entry adcmap7_100k resistance LUT (ohms, -40..+127 C in 1 C steps)
// extracted verbatim from OPD2515 qcom-vadc-common.ko .rodata.
static constexpr uint32_t kAdcMap7_100k_Ohms[168] = {
    4250657u, 3962085u, 3694875u, 3447322u, 3217867u, 3005082u, 2807660u, 2624405u, // -40..-33 C
    2454218u, 2296094u, 2149108u, 2012414u, 1885232u, 1766846u, 1656598u, 1553884u, // -32..-25 C
    1458147u, 1368873u, 1285590u, 1207863u, 1135290u, 1067501u, 1004155u,  944935u, // -24..-17 C
     889550u,  837731u,  789229u,  743813u,  701271u,  661405u,  624032u,  588982u, // -16.. -9 C
     556100u,  525239u,  496264u,  469050u,  443480u,  419448u,  396851u,  375597u, //  -8.. -1 C
     355598u,  336775u,  319052u,  302359u,  286630u,  271806u,  257829u,  244646u, //  +0.. +7 C
     232209u,  220471u,  209390u,  198926u,  189040u,  179698u,  170868u,  162519u, //  +8..+15 C
     154622u,  147150u,  140079u,  133385u,  127046u,  121042u,  115352u,  109960u, // +16..+23 C
     104848u,  100000u,   95402u,   91038u,   86897u,   82965u,   79232u,   75686u, // +24..+31 C
      72316u,   69114u,   66070u,   63176u,   60423u,   57804u,   55312u,   52940u, // +32..+39 C
      50681u,   48531u,   46482u,   44530u,   42670u,   40897u,   39207u,   37595u, // +40..+47 C
      36057u,   34590u,   33190u,   31853u,   30577u,   29358u,   28194u,   27082u, // +48..+55 C
      26020u,   25004u,   24033u,   23104u,   22216u,   21367u,   20554u,   19776u, // +56..+63 C
      19031u,   18318u,   17636u,   16982u,   16355u,   15755u,   15180u,   14628u, // +64..+71 C
      14099u,   13592u,   13106u,   12640u,   12192u,   11762u,   11350u,   10954u, // +72..+79 C
      10574u,   10209u,    9858u,    9521u,    9197u,    8886u,    8587u,    8299u, // +80..+87 C
       8023u,    7757u,    7501u,    7254u,    7017u,    6789u,    6570u,    6358u, // +88..+95 C
       6155u,    5959u,    5770u,    5588u,    5412u,    5243u,    5080u,    4923u, // +96..+103 C
       4771u,    4625u,    4484u,    4348u,    4217u,    4090u,    3968u,    3850u, // +104..+111 C
       3736u,    3626u,    3519u,    3417u,    3317u,    3221u,    3129u,    3039u, // +112..+119 C
       2952u,    2868u,    2787u,    2709u,    2633u,    2560u,    2489u,    2420u, // +120..+127 C
};

// Piecewise linear interpolation matching qcom-vadc-common.ko qcom_vadc_map_voltage_temp.
// scalePerDeg = 1024 produces Android thermal_zone Q10 units; scalePerDeg = 1000 produces true milli-C.
inline bool scaleVadc7ThermGeneric(uint16_t rawCode, int32_t scalePerDeg, int32_t &outVal) {
    if (rawCode == 0x8000u || rawCode >= 0x4000u) return false;
    const uint64_t rOhm = (static_cast<uint64_t>(rawCode) * 100000ULL) /
                          static_cast<uint64_t>(0x4000u - rawCode);
    if (rOhm >= kAdcMap7_100k_Ohms[0]) {
        outVal = -40 * scalePerDeg;
        return true;
    }
    if (rOhm <= kAdcMap7_100k_Ohms[167]) {
        outVal = 127 * scalePerDeg;
        return true;
    }
    unsigned lo = 0u, hi = 167u;
    while (lo + 1u < hi) {
        const unsigned mid = (lo + hi) >> 1;
        if (kAdcMap7_100k_Ohms[mid] >= rOhm) lo = mid;
        else hi = mid;
    }
    const uint64_t r0 = kAdcMap7_100k_Ohms[lo];
    const uint64_t r1 = kAdcMap7_100k_Ohms[hi];
    const int64_t y0 = static_cast<int64_t>(static_cast<int32_t>(lo) - 40) * scalePerDeg;
    if (r0 <= r1) {
        outVal = static_cast<int32_t>(y0);
        return true;
    }
    // Truncate-toward-zero division matching Linux div64_s64 in qcom_vadc_map_voltage_temp
    const int64_t delta = (static_cast<int64_t>(r0 - rOhm) * scalePerDeg) / static_cast<int64_t>(r0 - r1);
    outVal = static_cast<int32_t>(y0 + delta);
    return true;
}

inline bool scaleVadc7ThermQ10(uint16_t rawCode, int32_t &outQ10) {
    return scaleVadc7ThermGeneric(rawCode, 1024, outQ10);
}

inline bool scaleVadc7ThermMilliC(uint16_t rawCode, int32_t &outMilliC) {
    return scaleVadc7ThermGeneric(rawCode, 1000, outMilliC);
}

inline bool scaleVadc7ThermDeciC(uint16_t rawCode, int32_t &outDeciC) {
    int32_t mc = 0;
    if (!scaleVadc7ThermMilliC(rawCode, mc)) return false;
    outDeciC = (mc >= 0) ? ((mc + 50) / 100) : ((mc - 50) / 100);
    return true;
}

// Select Stage 2 chassis shell temperature (deci-C) from physical board/OLED NTCs
// with automatic fallback to battery + 2.0 C proxy when NTCs are disabled/invalid.
//
// Calibrated against Stock Android .310 virtual shell model (thermal_zones_trips.txt):
//   oled_ntc=34.69C, board_ntc=37.11C -> shell_front=36.37C, shell_frame=36.13C, shell_back=35.90C.
// Under sustained load internal PCB board_ntc leads outer OLED chassis by +6..+7 C (42.4 vs 35.8C):
//   - board <= oled: return oled (outer skin leads)
//   - board <= 47.0 C: 60% OLED + 40% board blend (tracks Android shell_frame/back, avoids false gear 8)
//   - 47.0..48.0 C: linear smooth ramp from blended to full board_ntc
//   - board >= 48.0 C: full board_ntc safety takeover (PCB thermal guard intact)
inline int32_t selectChassisShellTempDeciC(bool ntcEnabled,
                                           bool boardValid, int32_t boardDeciC,
                                           bool oledValid, int32_t oledDeciC,
                                           bool batValid, int32_t batCentiC,
                                           bool *outUsedNtc = nullptr) {
    const auto plausible = [](int32_t d) -> bool { return d >= 50 && d <= 950; }; // 5.0..95.0 C
    if (ntcEnabled) {
        const bool bOk = boardValid && plausible(boardDeciC);
        const bool oOk = oledValid  && plausible(oledDeciC);
        if (bOk || oOk) {
            if (outUsedNtc) *outUsedNtc = true;
            if (bOk && oOk) {
                if (boardDeciC <= oledDeciC) return oledDeciC;
                if (boardDeciC >= 480) return boardDeciC;
                const int32_t blended = (oledDeciC * 6 + boardDeciC * 4 + 5) / 10;
                if (boardDeciC <= 470) return blended;
                const int32_t t = boardDeciC - 470; // 1..9 deci-C linear ramp
                return blended + ((boardDeciC - blended) * t + 5) / 10;
            }
            return bOk ? boardDeciC : oledDeciC;
        }
    }
    if (outUsedNtc) *outUsedNtc = false;
    if (batValid) return (batCentiC / 10) + 20;
    return kTsensInvalidDeciC;
}

// Conservative shell temperature for charging thermal protection (always max(board, oled),
// never relaxed by the 60/40 CPU/GPU shell blend).
inline int32_t selectChargeShellTempDeciC(bool ntcEnabled,
                                          bool boardValid, int32_t boardDeciC,
                                          bool oledValid, int32_t oledDeciC,
                                          bool batValid, int32_t batCentiC) {
    const auto plausible = [](int32_t d) -> bool { return d >= 50 && d <= 950; };
    if (ntcEnabled) {
        const bool bOk = boardValid && plausible(boardDeciC);
        const bool oOk = oledValid  && plausible(oledDeciC);
        if (bOk && oOk) return (boardDeciC >= oledDeciC) ? boardDeciC : oledDeciC;
        if (bOk) return boardDeciC;
        if (oOk) return oledDeciC;
    }
    if (batValid) return (batCentiC / 10) + 20;
    return kTsensInvalidDeciC;
}

inline uint32_t computePrimeUiHint(bool screenOff,
                                   bool renderFloorActive,
                                   bool burstActive,
                                   bool inputActive) {
    if (screenOff) return 0u;
    return (renderFloorActive || burstActive || inputActive) ? 1u : 0u;
}

// ============================================================================
// 14. Wave 3B/4 (docs/34 T2.2 + T4.1) Alor (SM8845P) LLCC v6 & Gen8 6-bit SCID Helpers
//     Verified byte-for-byte against OPD2515 llcc-qcom.ko (alor_data + llcc_v6_reg_offset)
//     and msm_kgsl.ko (gen8_start):
//       - 0x41000 + scid*0x40 = TRP_ATTR0 (res_ways = 0)
//       - 0x41008 + scid*0x40 = TRP_ATTR2 (bonus_ways = 0x00ffffff, 24 ways = 6 MiB)
//       - 0x41010 + scid*0x40 = TRP_ATTR1 (mode | probe<<4 | fixed<<8 | prio<<12)
//       - 0x41014 + scid*0x40 = TRP_ATTR3 (((max_cap_kb << 10) / banks) >> 6)
// ============================================================================
constexpr uint32_t kAlorLlccCpussScid     = 1u;  // UID 1,  4608 KiB, fixed=0, wrEn=1, stl=1, activate_on_init=1
constexpr uint32_t kAlorLlccGpuScid       = 9u;  // UID 12, 4608 KiB, fixed=1, wrC=1
constexpr uint32_t kAlorLlccGpuHtwScid    = 11u; // UID 11,  256 KiB, fixed=1, wrC=0
constexpr uint32_t kAlorLlccCpussMaxCapKb = 4608u;
constexpr uint32_t kAlorLlccGpuMaxCapKb   = 4608u;
constexpr uint32_t kAlorLlccHtwMaxCapKb   = 256u;
constexpr uint32_t kAlorLlccResWaysNone   = 0u;
constexpr uint32_t kAlorLlccBonusAllWays  = 0x00ffffffu; // 24 ways (6 MiB total across 4 banks)

inline constexpr uint32_t llccV6Attr1(uint8_t priority,
                                      bool fixedSize,
                                      uint8_t cacheMode = 0u,
                                      uint8_t probeTargetWays = 0u) {
    return static_cast<uint32_t>(cacheMode & 0xfu) |
           (static_cast<uint32_t>(probeTargetWays & 0xfu) << 4) |
           (fixedSize ? (1u << 8) : 0u) |
           (static_cast<uint32_t>(priority & 0xfu) << 12);
}

constexpr uint32_t kAlorLlccAttr1Cpuss    = llccV6Attr1(1u, false); // 0x00001000 (alor_data[0]: fixed_size=0)
constexpr uint32_t kAlorLlccAttr1Default  = llccV6Attr1(1u, true);  // 0x00001100 (alor_data[5,6]: fixed_size=1)

struct LlccV6SliceSpec {
    uint32_t scid;
    uint32_t maxCapKb;
    uint32_t resWays;
    uint32_t bonusWays;
    uint32_t attr1;
    bool     writeScidEn;
    bool     writeScidCacheableEn;
    bool     staleEn;
    bool     mruUncapEn;
    bool     victPrio;
};

constexpr LlccV6SliceSpec kAlorLlccCpussSpec = {
    kAlorLlccCpussScid, kAlorLlccCpussMaxCapKb, kAlorLlccResWaysNone, kAlorLlccBonusAllWays,
    kAlorLlccAttr1Cpuss, true, false, true, true, true
};
constexpr LlccV6SliceSpec kAlorLlccGpuSpec = {
    kAlorLlccGpuScid, kAlorLlccGpuMaxCapKb, kAlorLlccResWaysNone, kAlorLlccBonusAllWays,
    kAlorLlccAttr1Default, false, true, false, true, true
};
constexpr LlccV6SliceSpec kAlorLlccHtwSpec = {
    kAlorLlccGpuHtwScid, kAlorLlccHtwMaxCapKb, kAlorLlccResWaysNone, kAlorLlccBonusAllWays,
    kAlorLlccAttr1Default, false, false, false, true, true
};

// Gen8 uses 6-bit SCID fields (scid & 0x3f) across CNTL1 (5 slots) and CNTL0 (EN=BIT(8) + 3 slots).
inline uint32_t gen8GbifScacheCntl1(uint32_t scid) {
    const uint32_t s = scid & 0x3fu;
    return s | (s << 6) | (s << 12) | (s << 18) | (s << 24);
}

inline uint32_t gen8GbifScacheCntl0(uint32_t scid) {
    const uint32_t s = scid & 0x3fu;
    return (1u << 8) | (s << 10) | (s << 16) | (s << 22);
}

// LLCC v6 TRP_ATTR3_CFG: ((max_cap_kb << 10) / num_banks) >> 6 == (max_cap_kb * 16) / num_banks
inline uint32_t llccV6Attr3Cap(uint32_t maxCapKb, uint32_t numBanks) {
    if (numBanks == 0u) return 0u;
    return (maxCapKb * 16u) / numBanks;
}

// ============================================================================
// 15. Wave 3B (docs/34 T1.3) Gen8 Bandwidth-Aware Decoupled GPU DCVS
//     Verified against OPD2515 msm_kgsl.ko & governor_gpubw_mon.ko.
//     - Exact 11-level DT qcom,bus-table-ddr (live.dts:15959)
//     - CX-domain GBIF 32B-beat bandwidth & gpubw_mon cur_ab (rounded up to 50 MB/s)
//     - Decoupled (gx_perf_idx, bw_idx, ab_mbps) voting + closed-loop BW regression guard
// ============================================================================
constexpr uint32_t kAlorBusTableDdrCount = 11u;
static constexpr uint32_t kAlorBusTableDdr[kAlorBusTableDdrCount] = {
    0u, 2136718u, 5285156u, 6074218u, 6671875u, 8171875u,
    10687500u, 12449218u, 14398437u, 16500000u, 18671875u
};

// Exact physical GBIF bandwidth in decimal MB/s (1 beat = 32 bytes; adreno_gpu_core_gen8_9_0.bus_width=0x20)
inline uint32_t adrenoGbifBwMbps(uint64_t ramBeats, uint64_t spanNs) {
    if (spanNs == 0ULL || ramBeats == 0ULL) return 0u;
    const uint64_t mbps = (ramBeats * 32ULL * 1000ULL) / spanNs;
    return (mbps > 0xffffffffULL) ? 0xffffffffu : static_cast<uint32_t>(mbps);
}

// Exact governor_gpubw_mon cur_ab formula (MiB/s rounded UP to 50 MB/s multiple):
//   ab = ((ram_beats / span_us) * 32 * 1,000,000) >> 20, rounded up to 50.
inline uint32_t adrenoGbifCurAbMbps(uint64_t ramBeats, uint64_t spanNs) {
    if (spanNs < 1000ULL || ramBeats == 0ULL) return 0u;
    const uint64_t spanUs = spanNs / 1000ULL;
    const uint64_t beatsPerUs = ramBeats / spanUs;
    uint64_t ab = (beatsPerUs * 32ULL * 1000000ULL) >> 20;
    if (ab > 0u) {
        ab += 49ULL;
        ab -= (ab % 50ULL);
    }
    return (ab > 0xffffffffULL) ? 0xffffffffu : static_cast<uint32_t>(ab);
}

// Which memory step goes with a GPU step: what the device tree says, or up to two steps less. gpuBwDcvsStep still raises it when the measured
// traffic asks for more. Measured 2026-12-24 at 1225 MHz, there and back: a load that only computes takes 0.5-0.9 W less of 9.7-10.2 and
// loses 1 % speed; copying memory stays the same.
enum : uint32_t { kGpuMemFollow = 0u, kGpuMemLess = 1u, kGpuMemStock = 2u };   // follow: less in the saver mode
inline uint32_t gpuBwPreferred(uint32_t stockIdx, uint32_t preference, bool saverMode) {
    const bool less = preference == kGpuMemLess || (preference == kGpuMemFollow && saverMode);
    if (!less || stockIdx <= 1u) return stockIdx;   // no vote stays no vote
    return stockIdx > 3u ? stockIdx - 2u : stockIdx - 1u;
}

// The owner's largest GPU clock as a step of the table (step 0 is off).
inline uint32_t gpuOppAtMost(const uint32_t *mhz, uint32_t count, uint32_t cap) {
    uint32_t o = count - 1u;
    while (o > 1u && mhz[o] > cap) --o;
    return o;
}

struct GpuBwDcvsState {
    uint32_t curBwIdx;
    uint32_t gxCapOpp;       // memory-bound GX ceiling (0 = uncapped)
    uint32_t refBwMbps;      // latched BW upon entering memory-bound cap
    uint16_t bwHoldTicks;     // down-hysteresis counter for elevated bwIdx
    uint16_t memBoundTicks;   // entry streak counter for memory-bound GX cap
    uint16_t bwDropStreak;    // consecutive ticks with >8% BW drop below entry refBwMbps
    uint16_t stableHighTicks; // sustained high-BW ticks while gxCapOpp > floor -> step back down
    uint16_t recoverTicks;    // cooldown before re-capping after BW regression abort
    uint32_t lastBwMbps;
    uint32_t lastWaitPct;
    uint32_t lastAbMbps;
    uint32_t capEntries;
    uint32_t bwGuardAborts;

    void init() {
        curBwIdx      = 0u;
        gxCapOpp      = 0u;
        refBwMbps     = 0u;
        bwHoldTicks     = 0u;
        memBoundTicks   = 0u;
        bwDropStreak    = 0u;
        stableHighTicks = 0u;
        recoverTicks    = 0u;
        lastBwMbps    = 0u;
        lastWaitPct   = 0u;
        lastAbMbps    = 0u;
        capEntries    = 0u;
        bwGuardAborts = 0u;
    }
};

// Decoupled Gen8 BW-DCVS step (~16 ms tick):
// - Computes independent bus level (outBwIdx) & quantized AB (outAbMbps) from live GBIF beats.
// - When bwDcvsEnable && !uiActive and workload is sustained memory-bound (busy>=85%, bw>=32 GB/s),
//   caps GX down toward bwGxFloorOpp (default 10 = 826 MHz) while keeping bwIdx=10 (18.67 GB/s + ACV).
// - Closed-loop BW guard: if measured bwMbps drops >8% below latched refBwMbps for 3 consecutive
//   ticks while still busy, steps GX cap back UP +1 OPP so mixed compute+BW kernels never lose
//   throughput; if high BW stabilizes for ~2.0s (125 ticks) without drops, steps GX cap back down
//   toward bwGxFloorOpp so transient startup/background dips cannot pin GX high forever.
inline void gpuBwDcvsStep(GpuBwDcvsState &st,
                          uint32_t baseBwIdx,
                          uint32_t maxBwIdx,
                          uint32_t maxOpp,
                          uint32_t busyPct,
                          uint32_t bwMbps,
                          uint32_t waitPct,
                          uint32_t measuredAbMbps,
                          bool uiActive,
                          bool minBw,
                          bool bwDcvsEnable,
                          uint32_t bwGxFloorOpp,
                          uint32_t &outGxCapOpp,
                          uint32_t &outBwIdx,
                          uint32_t &outAbMbps) {
    st.lastBwMbps  = bwMbps;
    st.lastWaitPct = waitPct;

    if (minBw) {
        st.curBwIdx        = 0u;
        st.bwHoldTicks     = 0u;
        st.memBoundTicks   = 0u;
        st.bwDropStreak    = 0u;
        st.stableHighTicks = 0u;
        st.gxCapOpp        = 0u;
        st.refBwMbps       = 0u;
        st.lastAbMbps      = 0u;
        outGxCapOpp        = maxOpp;
        outBwIdx           = 0u;
        outAbMbps          = 0u;
        return;
    }

    if (!bwDcvsEnable) {
        st.memBoundTicks   = 0u;
        st.bwDropStreak    = 0u;
        st.stableHighTicks = 0u;
        st.gxCapOpp        = 0u;
        st.refBwMbps       = 0u;
        st.bwHoldTicks     = 0u;
        st.curBwIdx        = (baseBwIdx <= maxBwIdx) ? baseBwIdx : maxBwIdx;
        st.lastAbMbps      = 0u;
        outGxCapOpp        = maxOpp;
        outBwIdx           = st.curBwIdx;
        outAbMbps          = 0u;
        return;
    }

    // 1. Independent memory-bound GX cap (NEVER active during uiActive / 120 Hz touch/swap)
    const uint32_t floorOpp = (bwGxFloorOpp >= 1u && bwGxFloorOpp < maxOpp) ? bwGxFloorOpp : maxOpp;
    if (uiActive || busyPct < 70u || bwMbps < 20000u) {
        st.memBoundTicks   = 0u;
        st.bwDropStreak    = 0u;
        st.stableHighTicks = 0u;
        st.gxCapOpp        = 0u;
        st.refBwMbps       = 0u;
        if (st.recoverTicks > 0u) --st.recoverTicks;
    } else if (st.gxCapOpp == 0u) {
        if (st.recoverTicks > 0u) {
            --st.recoverTicks;
        } else if (busyPct >= 85u && bwMbps >= 32000u) {
            if (++st.memBoundTicks >= 6u) { // ~96 ms sustained memory-bound confirmation
                st.gxCapOpp        = floorOpp;
                st.refBwMbps       = bwMbps;
                st.memBoundTicks   = 0u;
                st.bwDropStreak    = 0u;
                st.stableHighTicks = 0u;
                st.capEntries++;
            }
        } else {
            st.memBoundTicks = 0u;
        }
    } else {
        // Already capped: closed-loop BW regression guard (3 consecutive ticks >8% drop -> step GX cap UP!).
        // Never ratchets refBwMbps upward on single-tick dispatch jitter; if bumped above floorOpp by a
        // transient dip, 125 consecutive stable high-BW ticks (~2.0 s) re-probe downward toward floorOpp.
        if (busyPct >= 85u && st.refBwMbps > 0u &&
            static_cast<uint64_t>(bwMbps) * 100ULL < static_cast<uint64_t>(st.refBwMbps) * 92ULL) {
            st.stableHighTicks = 0u;
            if (++st.bwDropStreak >= 3u) {
                st.bwDropStreak = 0u;
                if (st.gxCapOpp < maxOpp) {
                    st.gxCapOpp++;
                    st.bwGuardAborts++;
                    if (st.gxCapOpp >= maxOpp) {
                        st.gxCapOpp     = 0u;
                        st.refBwMbps    = 0u;
                        st.recoverTicks = 30u; // ~480 ms cooldown before trying again
                    }
                }
            }
        } else {
            st.bwDropStreak = 0u;
            if (st.gxCapOpp > floorOpp && busyPct >= 85u && bwMbps >= 32000u) {
                if (++st.stableHighTicks >= 125u) { // ~2.0 s stable -> step GX back down toward floorOpp
                    st.stableHighTicks = 0u;
                    st.gxCapOpp--;
                    st.refBwMbps = bwMbps;
                }
            } else {
                st.stableHighTicks = 0u;
            }
        }
    }

    outGxCapOpp = (st.gxCapOpp >= 1u && st.gxCapOpp < maxOpp) ? st.gxCapOpp : maxOpp;

    // 2. Decoupled DDR/LLCC bus level selection (can exceed OPP's default baseBwIdx)
    uint32_t wantBw = (baseBwIdx <= maxBwIdx) ? baseBwIdx : maxBwIdx;
    if (st.gxCapOpp != 0u || bwMbps >= 45000u || (bwMbps >= 25000u && waitPct >= 20u)) {
        wantBw = maxBwIdx; // 18.67 GB/s + ACV BIT(2)
    } else if (bwMbps >= 15000u) {
        const uint32_t midBw = (maxBwIdx >= 2u) ? (maxBwIdx - 2u) : maxBwIdx; // 14.40 GB/s
        if (wantBw < midBw) wantBw = midBw;
    }

    if (wantBw >= st.curBwIdx) {
        st.curBwIdx    = wantBw;
        st.bwHoldTicks = 4u; // ~64 ms hold before stepping bus down
    } else if (st.bwHoldTicks > 0u) {
        --st.bwHoldTicks;
    } else {
        st.curBwIdx = wantBw;
    }

    outBwIdx = st.curBwIdx;
    outAbMbps = measuredAbMbps;
    st.lastAbMbps = outAbMbps;
}

// ============================================================================
// 16. Wave 4B (docs/34 T4.3) AMP Background-QoS Cluster Frequency Cap
//     Pairs with XNU sched_edge AMP stratification (0033 patch: DF/UT/BG -> E-cluster
//     cpu0..5 with E->P weighted_spill on FIXPRI..DF and no_spill on UT/BG; FG/IN &
//     user FIXPRI -> P-cluster cpu6..7) so pure QOS_CLASS_BACKGROUND work
//     on Perf cluster (d0) is capped to ~1.80 GHz (~48% of Prime 3.80 GHz UI QoS),
//     cutting BG power while lifting IMMEDIATELY (0-tick lag) on any FG/IN/DF/RT/UI
//     or touch/120Hz activity.
// ============================================================================
constexpr uint32_t kQosMaskBg = 0x01u; // PERFCONTROL_CLASS_BACKGROUND running on cluster
constexpr uint32_t kQosMaskUt = 0x02u; // PERFCONTROL_CLASS_UTILITY running on cluster
constexpr uint32_t kQosMaskFg = 0x04u; // non-IDLE/non-BG/non-UT running on another CPU or queued in FIXPRI..DF / RT

struct BgCapConfig {
    uint32_t capKhz         = 1805000u; // ~1.80 GHz on Perf cluster (~47.5% of Prime 3.80 GHz)
    uint8_t  enterTicks     = 2u;       // 24 ms consecutive pure-BG before capping
    uint8_t  idleExitTicks  = 2u;       // 24 ms idle decay to clear cap
    bool     includeUtility = false;    // default: cap pure BACKGROUND only; leave UTILITY uncapped
};

struct BgCapState {
    bool     active;
    uint8_t  enterStreak;
    uint8_t  idleStreak;
    uint32_t capTicks;

    void init() {
        active      = false;
        enterStreak = 0u;
        idleStreak  = 0u;
        capTicks    = 0u;
    }
};

// Returns capKhz (> 0) when Perf cluster should be capped for pure BG work, or 0 for uncapped.
inline uint32_t bgCapStep(const BgCapConfig &cfg, BgCapState &st,
                          uint32_t qosMask, bool enabled, bool uiActive) {
    if (!enabled || uiActive || cfg.capKhz == 0u) {
        st.active      = false;
        st.enterStreak = 0u;
        st.idleStreak  = 0u;
        return 0u;
    }
    const bool hasFg = (qosMask & kQosMaskFg) != 0u;
    const bool hasUt = (qosMask & kQosMaskUt) != 0u;
    const bool hasBg = (qosMask & kQosMaskBg) != 0u;
    // Instant 0-tick release whenever any FG/IN/DF/RT/KERNEL thread is running/queued,
    // or when UTILITY runs and includeUtility is false.
    if (hasFg || (hasUt && !cfg.includeUtility)) {
        st.active      = false;
        st.enterStreak = 0u;
        st.idleStreak  = 0u;
        return 0u;
    }
    const bool bgEligible = hasBg || (cfg.includeUtility && hasUt);
    if (bgEligible) {
        st.idleStreak = 0u;
        if (!st.active) {
            const uint8_t req = (cfg.enterTicks > 0u) ? cfg.enterTicks : 1u;
            if (++st.enterStreak >= req) {
                st.active = true;
                st.enterStreak = req;
            }
        }
    } else {
        // Cluster completely idle (qosMask == 0): decay cleanly after idleExitTicks
        st.enterStreak = 0u;
        if (st.active) {
            const uint8_t req = (cfg.idleExitTicks > 0u) ? cfg.idleExitTicks : 1u;
            if (++st.idleStreak >= req) {
                st.active     = false;
                st.idleStreak = 0u;
            }
        }
    }
    if (st.active) {
        st.capTicks++;
        return cfg.capKhz;
    }
    return 0u;
}

// What kern.opd2515.cmd passes on to the s6 console: only these words. The console can also switch the heat protections off and write registers;
// that stays with whoever sits at the USB cable. Returns what follows "s6 ", or nullptr.
inline const char *consoleWordAllowed(const char *line) {
    static constexpr const char *kWords[] = { "wall", "tune" };
    if (line[0] != 's' || line[1] != '6' || line[2] != ' ') return nullptr;
    const char *arg = line + 3;
    for (const char *w : kWords) {
        uint32_t n = 0u;
        while (w[n] != '\0' && arg[n] == w[n]) ++n;
        if (w[n] == '\0' && (arg[n] == '\0' || arg[n] == ' ')) return arg;
    }
    return nullptr;
}

// ============================================================================
// 17. Battery TimeRemaining / AvgTimeToEmpty / AvgTimeToFull / AtWarnLevel
//     Pure integer, zero kernel deps; matches powerd & AppleSmartBattery semantics:
//       - 65535 (0xffff) -> powerd kIOPSTimeRemainingUnknown (-1 / "(no estimate)")
//       - Valid non-empty estimates clamped to [1, 1200] min (powerd 20h cap)
//       - EMA smoothed current reset immediately on mode switch / channel reset
// ============================================================================
constexpr int32_t kBatteryTimeUnknown    = 65535;
constexpr int32_t kBatteryTimeMaxMin     = 1200;
constexpr int32_t kBatteryMinDischgEstMa = 20;
constexpr int32_t kBatteryMinChgEstMa    = 50;
constexpr int32_t kBatteryWarnPct        = 10;

struct BatteryTimeEstimate {
    int32_t timeRemaining;
    int32_t avgTimeToEmpty;
    int32_t avgTimeToFull;
    bool    atWarnLevel;
};

// Decode PMIC-GLINK kPropCapacity (0..10000 centi-percent -> 0..100%) with strict
// range validation; negative or > 10000 raw values are rejected instead of clamped.
inline bool batteryDecodeSocPct(bool hasRaw, int32_t rawCentiPct, int32_t &outPct) {
    if (!hasRaw || rawCentiPct < 0 || rawCentiPct > 10000) return false;
    outPct = static_cast<int32_t>((static_cast<int64_t>(rawCentiPct) + 50LL) / 100LL);
    if (outPct > 100) outPct = 100;
    return true;
}

// Resolve current capacity in mAh: reject missing/negative values, and treat 0
// (or < 1000 uAh truncating to 0 mAh) as invalid unless SOC is genuinely 0%.
inline int32_t batteryResolveCurMah(bool hasCurUah, int32_t curUah,
                                    bool hasPct, int32_t pct) {
    if (!hasCurUah || curUah < 0) return -1;
    const int32_t curMah = curUah / 1000;
    if (curMah > 0) return curMah;
    return (hasPct && pct == 0) ? 0 : -1;
}

// Resolve max capacity in mAh: prefer FullChargeCapacity (prop 17), fall back
// to DesignCapacity (prop 16) when missing or <= 0 mAh.
inline int32_t batteryResolveMaxMah(bool hasFullUah, int32_t fullUah,
                                    bool hasDesignUah, int32_t designUah) {
    if (hasFullUah && fullUah > 0) {
        const int32_t fullMah = fullUah / 1000;
        if (fullMah > 0) return fullMah;
    }
    if (hasDesignUah && designUah > 0) {
        const int32_t designMah = designUah / 1000;
        if (designMah > 0) return designMah;
    }
    return 0;
}

struct BatteryTimeEstimator {
    uint8_t mode   = 0u; // 0=none, 1=discharging, 2=charging, 3=ac_idle_or_full
    bool    hasAvg = false;
    int32_t avgMa  = 0;

    void reset() {
        mode   = 0u;
        hasAvg = false;
        avgMa  = 0;
    }

    BatteryTimeEstimate update(bool present, bool ext, bool charging, bool full,
                               bool hasPct, int32_t pct,
                               bool hasCurMah, int32_t curMah,
                               bool hasMaxMah, int32_t maxMah,
                               bool hasMa, int32_t ma) {
        if (!present) {
            reset();
            return { kBatteryTimeUnknown, kBatteryTimeUnknown, kBatteryTimeUnknown, false };
        }

        const bool warn = hasPct && !ext && pct >= 0 && pct <= kBatteryWarnPct;
        const int32_t effMax = (hasMaxMah && maxMah > 0) ? maxMah : 0;
        const bool validCurMah = hasCurMah && (curMah > 0 || (curMah == 0 && hasPct && pct == 0));
        const int32_t effCur = validCurMah
            ? curMah
            : ((effMax > 0 && hasPct && pct >= 0 && pct <= 100)
                   ? static_cast<int32_t>((static_cast<int64_t>(effMax) * pct + 50LL) / 100LL)
                   : -1);

        const uint8_t nextMode = !ext ? 1u : ((charging && !full) ? 2u : 3u);
        if (nextMode != mode) {
            mode   = nextMode;
            hasAvg = false;
            avgMa  = 0;
        }

        if (ext && full) {
            hasAvg = false;
            avgMa  = 0;
            return { 0, kBatteryTimeUnknown, 0, warn };
        }

        if (ext && !charging) {
            hasAvg = false;
            avgMa  = 0;
            return { kBatteryTimeUnknown, kBatteryTimeUnknown, kBatteryTimeUnknown, warn };
        }

        if (ext) {
            // Mode 2: ext && charging && !full
            if (hasMa) {
                if (ma > 0) {
                    if (!hasAvg) {
                        avgMa  = ma;
                        hasAvg = true;
                    } else {
                        avgMa = static_cast<int32_t>(
                            (3LL * static_cast<int64_t>(avgMa) + static_cast<int64_t>(ma) + 2LL) / 4LL);
                    }
                } else {
                    hasAvg = false;
                    avgMa  = 0;
                    return { kBatteryTimeUnknown, kBatteryTimeUnknown, kBatteryTimeUnknown, warn };
                }
            }

            const int32_t remMah = (effMax > 0 && effCur >= 0 && effMax > effCur) ? (effMax - effCur) : 0;
            if (effMax <= 0 || effCur < 0 || remMah == 0 || !hasAvg || avgMa < kBatteryMinChgEstMa) {
                return { kBatteryTimeUnknown, kBatteryTimeUnknown, kBatteryTimeUnknown, warn };
            }

            int64_t mins = (static_cast<int64_t>(remMah) * 60LL + static_cast<int64_t>(avgMa) / 2LL) /
                           static_cast<int64_t>(avgMa);
            if (mins < 1LL) mins = 1LL;
            if (mins > kBatteryTimeMaxMin) mins = kBatteryTimeMaxMin;
            const int32_t m = static_cast<int32_t>(mins);
            return { m, kBatteryTimeUnknown, m, warn };
        }

        // Mode 1: !ext (discharging)
        if (hasPct && pct <= 0 && effCur == 0) {
            hasAvg = false;
            avgMa  = 0;
            return { 0, 0, kBatteryTimeUnknown, warn };
        }

        if (hasMa) {
            if (ma < 0) {
                int64_t mag = -static_cast<int64_t>(ma);
                if (mag > static_cast<int64_t>(INT32_MAX)) {
                    mag = static_cast<int64_t>(INT32_MAX);
                }
                if (!hasAvg) {
                    avgMa  = static_cast<int32_t>(mag);
                    hasAvg = true;
                } else {
                    avgMa = static_cast<int32_t>(
                        (3LL * static_cast<int64_t>(avgMa) + mag + 2LL) / 4LL);
                }
            } else {
                hasAvg = false;
                avgMa  = 0;
                return { kBatteryTimeUnknown, kBatteryTimeUnknown, kBatteryTimeUnknown, warn };
            }
        }

        if (effCur < 0 || !hasAvg || avgMa < kBatteryMinDischgEstMa) {
            return { kBatteryTimeUnknown, kBatteryTimeUnknown, kBatteryTimeUnknown, warn };
        }

        int64_t mins = (static_cast<int64_t>(effCur) * 60LL + static_cast<int64_t>(avgMa) / 2LL) /
                       static_cast<int64_t>(avgMa);
        if (mins < 1LL) mins = 1LL;
        if (mins > kBatteryTimeMaxMin) mins = kBatteryTimeMaxMin;
        const int32_t m = static_cast<int32_t>(mins);
        return { m, m, kBatteryTimeUnknown, warn };
    }
};

} // namespace opd2515_power
