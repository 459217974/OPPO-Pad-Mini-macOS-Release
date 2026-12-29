// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency BOE XN254 OLED / DPU 13.0 / DSI0 v2.10 protocol & display capability codec.
// Shared by:
//   - board/opd2515/package/Opd2515DpuProbe.cpp
//   - work/UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp (patched via build-opd2515-drivers.py)
//   - tests/display_host_test.cpp (Gate C Mac host ASan+UBSan real-source tests)
//
// Ground truth sources:
//   - capture/live.dts:36824-37019 (BOE XN254 dsi_panel_boe_xn254_144/120/90/60hz timing & v2 DCS sequences)
//   - capture/groundtruth/ko/display/msm_drm.ko (dsi_ctrl_hw_cmn_ulps_request/exit/get_lanes_in_ulps)
//   - capture/groundtruth/display_color/qdcm_calib_data_boe_xn254_25928.xml (native DCI-P3 D65 primaries)

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace opd2515_disp {

// Pace queued lock-screen frames only. Do not synthesize completions, bypass
// GPU fences or delay the initial blank frame. Timestamps are monotonic us.
constexpr uint32_t kScreenOffFrameGapUs = 500000;
// Re-check wake at least every 100 ms while the queue is held. With no
// pending surface there is no timer and no periodic wakeup.
constexpr uint32_t screenOffTimerUs(uint32_t delayUs) {
    return delayUs > 100000 ? 100000 : delayUs;
}
constexpr uint32_t screenOffDelayUs(bool off, uint64_t retiredUs, uint64_t nowUs) {
    return !off || !retiredUs || nowUs < retiredUs || nowUs - retiredUs >= kScreenOffFrameGapUs
        ? 0u : kScreenOffFrameGapUs - static_cast<uint32_t>(nowUs - retiredUs);
}

// ============================================================================
// 1. Panel Geometry, Physical Size & DCI-P3 D65 Native Chromaticity
// ============================================================================
constexpr uint32_t kPanelWidthPx       = 1680u;
constexpr uint32_t kPanelHeightPx      = 2520u;
constexpr uint32_t kPanelWidthMm       = 124u;  // capture/live.dts panel-width-mm / 8.8" 2:3 OLED
constexpr uint32_t kPanelHeightMm      = 186u;  // 124 x 186 mm (~343.6 PPI)
constexpr uint32_t kPanelWidthCm       = 12u;
constexpr uint32_t kPanelHeightCm      = 19u;

// CIE 1931 DCI-P3 D65 primaries in CoreDisplay Q16 (round(coord * 65536))
// Red (0.680, 0.320), Green (0.265, 0.690), Blue (0.150, 0.060), White D65 (0.3127, 0.3290)
constexpr uint32_t kP3RedX_Q16         = 44564u; // 0.6800
constexpr uint32_t kP3RedY_Q16         = 20972u; // 0.3200
constexpr uint32_t kP3GreenX_Q16       = 17367u; // 0.2650
constexpr uint32_t kP3GreenY_Q16       = 45220u; // 0.6900
constexpr uint32_t kP3BlueX_Q16        =  9830u; // 0.1500
constexpr uint32_t kP3BlueY_Q16        =  3932u; // 0.0600
constexpr uint32_t kD65WhiteX_Q16      = 20493u; // 0.3127
constexpr uint32_t kD65WhiteY_Q16      = 21561u; // 0.3290

// Encode Q16 CIE 1931 chromaticity into 10-byte EDID 1.4 chromaticity block (bytes 25..34)
inline void encodeEdidChromaticityQ16(uint32_t rx, uint32_t ry,
                                      uint32_t gx, uint32_t gy,
                                      uint32_t bx, uint32_t by,
                                      uint32_t wx, uint32_t wy,
                                      uint8_t out[10]) {
    auto to10 = [](uint32_t q16) -> uint32_t {
        uint32_t v = (q16 + 32u) >> 6; // round(q16 / 64) == round(coord * 1024)
        return (v > 1023u) ? 1023u : v;
    };
    const uint32_t r10x = to10(rx), r10y = to10(ry);
    const uint32_t g10x = to10(gx), g10y = to10(gy);
    const uint32_t b10x = to10(bx), b10y = to10(by);
    const uint32_t w10x = to10(wx), w10y = to10(wy);

    out[0] = static_cast<uint8_t>(((r10x & 3u) << 6) | ((r10y & 3u) << 4) |
                                  ((g10x & 3u) << 2) | (g10y & 3u));
    out[1] = static_cast<uint8_t>(((b10x & 3u) << 6) | ((b10y & 3u) << 4) |
                                  ((w10x & 3u) << 2) | (w10y & 3u));
    out[2] = static_cast<uint8_t>(r10x >> 2);
    out[3] = static_cast<uint8_t>(r10y >> 2);
    out[4] = static_cast<uint8_t>(g10x >> 2);
    out[5] = static_cast<uint8_t>(g10y >> 2);
    out[6] = static_cast<uint8_t>(b10x >> 2);
    out[7] = static_cast<uint8_t>(b10y >> 2);
    out[8] = static_cast<uint8_t>(w10x >> 2);
    out[9] = static_cast<uint8_t>(w10y >> 2);
}

// ============================================================================
// 2. BOE XN254 Discrete Refresh Rate Modes (60 / 90 / 120 / 144 Hz)
// ============================================================================
constexpr uint32_t kNumFpsModes        = 4u;
constexpr uint32_t kTimingId120Hz      = 1000u; // Boot default (matches vsync=120)
constexpr uint32_t kTimingId144Hz      = 1001u;
constexpr uint32_t kTimingId90Hz       = 1002u;
constexpr uint32_t kTimingId60Hz       = 1003u;

struct FpsModeSpec {
    uint32_t timingId;
    uint32_t score;
    uint32_t hz;
    uint8_t  dcs2fVal; // DCS 0x2F: 00=144Hz, 01=120Hz, 02=90Hz, 03=60Hz
    uint8_t  dcsBeVal; // Page 0 reg 0xBE (offset 0x41): 4b=144/120, 40=90, 5f=60
    uint8_t  use144Page8; // 1 for 144Hz Page 8 0xB7 lut, 0 for 120/90/60Hz
};

// Ordered with 120 Hz highest score (default boot mode matching UEFI/vsync=120)
static constexpr FpsModeSpec kFpsModes[kNumFpsModes] = {
    { kTimingId120Hz, 4000u, 120u, 0x01u, 0x4bu, 0u },
    { kTimingId144Hz, 3000u, 144u, 0x00u, 0x4bu, 1u },
    { kTimingId90Hz,  2000u,  90u, 0x02u, 0x40u, 0u },
    { kTimingId60Hz,  1000u,  60u, 0x03u, 0x5fu, 0u },
};

inline const FpsModeSpec *findModeByHz(uint32_t hz) {
    for (uint32_t i = 0; i < kNumFpsModes; ++i) {
        if (kFpsModes[i].hz == hz) return &kFpsModes[i];
    }
    return nullptr;
}

inline const FpsModeSpec *findModeByTimingId(uint32_t timingId) {
    for (uint32_t i = 0; i < kNumFpsModes; ++i) {
        if (kFpsModes[i].timingId == timingId) return &kFpsModes[i];
    }
    return nullptr;
}

// ProMotion. DisplayAttributes carry the variable range below. For each size QuartzCore (update_digital_modes) builds a
// variable-rate mode from the timing with the highest rate above kVariableMinHz and at most kVariableMaxHz, and that mode sends
// this timing's ID. When the device answers MobileGestalt SupportsPerseus (APT), QuartzCore builds a timing of about 120 Hz on
// the built-in display as the variable-rate mode only, with no fixed mode next to it: System Settings lists ProMotion, 144, 90
// and 60 Hz, as on a MacBook Pro. MobileGestalt reads that answer from IODeviceTree:/arm-io/disp0 "supports-apt", which
// LegacyDisplayProbe.cpp adds; boot-arg dpu-vrr=0 leaves out both the node and the variable range. Without the answer (a kernel
// without the node) the fixed 120 Hz mode is listed next to ProMotion and sends the same timing. For the built-in panel (no
// "external" property) nothing else reaches the kernel: IOMobileFramebufferSetParameter(15) (adaptive sync) goes only to
// external displays. So the kernel takes ProMotion from user space: opd-unlockd reads SkyLight's IsVRR flag of the current mode
// (SLSIsDisplayModeVRR) and writes it to kern.opd2515.promotion. The timing alone sets the panel rate.
constexpr uint32_t kVariableMinHz    = 60u;
constexpr uint32_t kVariableMaxHz    = 120u;
constexpr uint32_t kTimingIdVariable = kTimingId120Hz;

inline bool isVariableTiming(uint32_t timingId) { return timingId == kTimingIdVariable; }

// The timing QuartzCore picks for the variable-rate mode: the highest rate in (kVariableMinHz, kVariableMaxHz].
inline const FpsModeSpec *variableSourceMode() {
    const FpsModeSpec *best = nullptr;
    for (uint32_t i = 0; i < kNumFpsModes; ++i) {
        const FpsModeSpec &m = kFpsModes[i];
        if (m.hz > kVariableMinHz && m.hz <= kVariableMaxHz && (!best || m.hz > best->hz)) best = &m;
    }
    return best;
}

// The timing published with IsPreferred. QuartzCore adds 0x10000 to an IsPreferred timing's score when it picks the default
// mode among the modes it builds from the timings. With APT the 120 Hz timing is built as the ProMotion mode, so a new
// installation starts in ProMotion as on a MacBook Pro; the 120 Hz timing also has the highest score in kFpsModes. Without APT
// the variable-rate mode is added after that choice with the source's score minus 1, and the default is the fixed 120 Hz mode.
inline bool isPreferredTiming(uint32_t timingId) { return timingId == kTimingIdVariable; }

// IOMFBDisplayRefresh range (opd2515_ui_vrr_en) for the built-in panel: 2 reports 1/120..1/60 s, 0 a fixed interval.
constexpr uint32_t kRefreshRangeFixed    = 0u;
constexpr uint32_t kRefreshRangeVariable = 2u;

// ProMotion is in effect when opd-unlockd reported a variable-rate mode, boot-arg dpu-vrr does not forbid it, and macOS runs
// the timing that the variable-rate mode sends. From boot until the first report ProMotion is off and the panel stays at the
// selected rate.
inline bool variableActive(bool reported, bool allowed, uint32_t selectedHz) {
    const FpsModeSpec *src = variableSourceMode();
    return reported && allowed && src && selectedHz == src->hz;
}

// A report of ProMotion counts only while macOS runs the variable-rate mode's timing: written at another rate it is dropped, and
// a switch to another rate ends it. A report that came before macOS switched to that timing therefore does not take effect with
// the switch; opd-unlockd compares the kernel's value with the current mode and writes again.
inline bool acceptVariableReport(bool on, uint32_t selectedHz) {
    const FpsModeSpec *src = variableSourceMode();
    return on && src && selectedHz == src->hz;
}

// The ProMotion state after a rate switch. On failure macOS still uses beforeHz, and the report and the state stay as they were.
struct VariableAfterSwitch {
    bool     reported;     // the report kept
    bool     active;       // variableActive() afterwards
    uint32_t refreshRange; // kRefreshRange* afterwards
};

inline VariableAfterSwitch variableAfterSwitch(bool reported, bool allowed, uint32_t beforeHz, uint32_t requestedHz, bool switched) {
    const uint32_t hz = switched ? requestedHz : beforeHz;
    VariableAfterSwitch v{};
    v.reported     = switched ? acceptVariableReport(reported, hz) : reported;
    v.active       = variableActive(v.reported, allowed, hz);
    v.refreshRange = v.active ? kRefreshRangeVariable : kRefreshRangeFixed;
    return v;
}

// ============================================================================
// 3. DSI 6G v2.10 DMA Packet Builder (BOE XN254 v2 Refresh-Switch Sequence)
// ============================================================================
constexpr uint32_t kDsiMaxPktWords     = 8u;
constexpr uint32_t kFpsSwitchMaxCmds   = 9u;

struct DsiDmaPkt {
    uint32_t words[kDsiMaxPktWords];
    uint32_t nWords;
    uint32_t byteLen;
};

struct DsiCmdBatch {
    DsiDmaPkt cmds[kFpsSwitchMaxCmds];
    uint32_t  count;
};

// Several packets in one buffer, sent by one trigger. msm_drm.ko (dsi_message_tx) packs them the same way: every packet is
// padded with 0xff to four bytes and only the final one carries the LAST bit. It ends a buffer that would exceed 240 bytes.
constexpr uint32_t kDsiPktLast        = 1u << 31;
constexpr uint32_t kDsiPktLong        = 1u << 30;
constexpr uint32_t kDsiMergedMaxBytes = 240u;

struct DsiMergedBatch {
    uint32_t words[kDsiMergedMaxBytes / 4u];
    uint32_t nWords;
    uint32_t byteLen;
};

// Encode a single DSI 6G CMD_DMA packet (DT 0x05/0x15 short or 0x39 long, flags=LAST)
inline bool encodeDsiDmaPacket(uint8_t dt, const uint8_t *payload, uint8_t len, DsiDmaPkt *out) {
    if (!out || !payload || len == 0u) return false;
    memset(out, 0, sizeof(*out));
    if (dt == 0x05u) {
        if (len != 1u) return false;
        out->words[0] = (0x80u << 24) | (0x05u << 16) | static_cast<uint32_t>(payload[0]);
        out->nWords   = 1u;
        out->byteLen  = 4u;
        return true;
    }
    if (dt == 0x15u) {
        if (len != 2u) return false;
        out->words[0] = (0x80u << 24) | (0x15u << 16) |
                        (static_cast<uint32_t>(payload[1]) << 8) |
                        static_cast<uint32_t>(payload[0]);
        out->nWords   = 1u;
        out->byteLen  = 4u;
        return true;
    }
    if (dt == 0x39u) {
        const uint32_t payloadWords = (static_cast<uint32_t>(len) + 3u) / 4u;
        if (1u + payloadWords > kDsiMaxPktWords) return false;
        // Header word: [wc_lo, wc_hi, dt=0x39, flags=0xc0 (LAST | LONG)]
        out->words[0] = (0xc0u << 24) | (0x39u << 16) | static_cast<uint32_t>(len);
        for (uint8_t i = 0; i < len; ++i) {
            out->words[1u + (i / 4u)] |= static_cast<uint32_t>(payload[i]) << ((i % 4u) * 8u);
        }
        out->nWords  = 1u + payloadWords;
        out->byteLen = out->nWords * 4u;
        return true;
    }
    return false;
}

// Build complete 8-command BOE XN254 v2 DCS sequence from capture/live.dts:36824-37019
inline bool buildFpsSwitchBatch(uint32_t hz, DsiCmdBatch *batch) {
    if (!batch) return false;
    const FpsModeSpec *spec = findModeByHz(hz);
    if (!spec) return false;
    memset(batch, 0, sizeof(*batch));

    auto push = [&](uint8_t dt, const uint8_t *p, uint8_t n) -> bool {
        if (batch->count >= kFpsSwitchMaxCmds) return false;
        if (!encodeDsiDmaPacket(dt, p, n, &batch->cmds[batch->count])) return false;
        batch->count++;
        return true;
    };

    const uint8_t cmd0[2] = { 0x2fu, spec->dcs2fVal };
    const uint8_t cmd1[6] = { 0xf0u, 0x55u, 0xaau, 0x52u, 0x08u, 0x00u };
    const uint8_t cmd2[2] = { 0x6fu, 0x41u };
    const uint8_t cmd3[2] = { 0xbeu, spec->dcsBeVal };
    const uint8_t cmd4[6] = { 0xf0u, 0x55u, 0xaau, 0x52u, 0x08u, 0x08u };
    const uint8_t cmd5[2] = { 0x6fu, 0x10u };

    static constexpr uint8_t kB7_10_144[17] = {
        0xb7u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x08u, 0xcau, 0x08u, 0xcau
    };
    static constexpr uint8_t kB7_10_Std[17] = {
        0xb7u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0xdcu, 0x05u, 0xdcu
    };
    const uint8_t cmd7_off[2] = { 0x6fu, 0x20u };
    static constexpr uint8_t kB7_20_144[15] = {
        0xb7u, 0x09u, 0x38u, 0x09u, 0x38u, 0x09u, 0x90u, 0x09u, 0x90u,
        0x09u, 0xe0u, 0x09u, 0xe0u, 0x09u, 0xe0u
    };
    static constexpr uint8_t kB7_20_Std[15] = {
        0xb7u, 0x06u, 0xfeu, 0x06u, 0xfeu, 0x07u, 0x58u, 0x07u, 0x58u,
        0x07u, 0xa8u, 0x07u, 0xa8u, 0x08u, 0x00u
    };

    const uint8_t *b7_10 = spec->use144Page8 ? kB7_10_144 : kB7_10_Std;
    const uint8_t *b7_20 = spec->use144Page8 ? kB7_20_144 : kB7_20_Std;
    return push(0x15u, cmd0, sizeof(cmd0)) &&
           push(0x39u, cmd1, sizeof(cmd1)) &&
           push(0x15u, cmd2, sizeof(cmd2)) &&
           push(0x15u, cmd3, sizeof(cmd3)) &&
           push(0x39u, cmd4, sizeof(cmd4)) &&
           push(0x15u, cmd5, sizeof(cmd5)) &&
           push(0x39u, b7_10, 17u) &&
           push(0x15u, cmd7_off, sizeof(cmd7_off)) &&
           push(0x39u, b7_20, 15u);
}

inline bool mergeDsiBatch(const DsiCmdBatch &batch, DsiMergedBatch *out) {
    if (!out || batch.count == 0u || batch.count > kFpsSwitchMaxCmds) return false;
    memset(out, 0, sizeof(*out));
    for (uint32_t c = 0; c < batch.count; ++c) {
        const DsiDmaPkt &pkt = batch.cmds[c];
        if (pkt.nWords == 0u || pkt.nWords > kDsiMaxPktWords || out->nWords + pkt.nWords > kDsiMergedMaxBytes / 4u) return false;
        uint32_t *w = &out->words[out->nWords];
        memcpy(w, pkt.words, pkt.nWords * 4u);
        if (c + 1u < batch.count) w[0] &= ~kDsiPktLast;
        else w[0] |= kDsiPktLast;
        // The word count in the header bounds the payload; the controller adds ECC and CRC.
        const uint32_t used = (w[0] & kDsiPktLong) ? (w[0] & 0xffffu) % 4u : 0u;
        if (used) w[pkt.nWords - 1u] |= 0xffffffffu << (used * 8u);
        out->nWords += pkt.nWords;
    }
    out->byteLen = out->nWords * 4u;
    return true;
}

// The frame rate follows 0x2F, the first packet of the batch, so a right rate says nothing about the packets behind it.
// These are the last bytes that the three other register writes leave in the panel; each differs between 60 and 144 Hz.
struct PanelRegSpot { uint8_t page, offset, reg; };
constexpr uint32_t kNumFpsSpots = 3u;
static constexpr PanelRegSpot kFpsSpots[kNumFpsSpots] = {
    { 0x00u, 0x41u, 0xbeu },
    { 0x08u, 0x1fu, 0xb7u },
    { 0x08u, 0x2du, 0xb7u },
};

struct FpsSpotValues { uint8_t v[kNumFpsSpots]; };

enum class FpsCheck : uint8_t {
    NotRun,
    Match,      // one trigger leaves the same register values as one trigger per command
    Mismatch,
    Unreadable, // the panel gives no answer, or the same one at both rates: nothing is shown
    Failed,     // a batch could not be sent
};

// Index 0 is 60 Hz and 1 is 144 Hz. Every batch must have been sent while the panel ran at the other rate.
inline FpsCheck judgeFpsCheck(const FpsSpotValues (&split)[2], const FpsSpotValues (&merged)[2]) {
    bool readable = true;
    for (uint32_t i = 0; i < kNumFpsSpots; ++i) {
        if (split[0].v[i] == split[1].v[i]) { readable = false; continue; }
        if (split[0].v[i] != merged[0].v[i] || split[1].v[i] != merged[1].v[i]) return FpsCheck::Mismatch;
    }
    return readable ? FpsCheck::Match : FpsCheck::Unreadable;
}

// The answer to a one-byte DCS read: type 0x21, value, 0, ECC. The controller puts the first byte into the top bits.
inline bool decodeDcsRead1(uint32_t rdbk0, uint8_t *out) {
    if (!out || (rdbk0 >> 24) != 0x21u) return false;
    *out = static_cast<uint8_t>(rdbk0 >> 16);
    return true;
}

// ============================================================================
// 4. DSI PHY v7.2 (3nm) & DSI0 ULPS (verified from msm_drm.ko dsi_phy_hw_v7_2_*)
// ============================================================================
constexpr uint32_t kDsiLaneStatusOff   = 0x0a8u;
constexpr uint32_t kDsiLaneCtrlOff     = 0x0acu;
constexpr uint32_t kDsiClkCtrlOff      = 0x118u;
constexpr uint32_t kDsiClkStatusOff    = 0x120u;
constexpr uint64_t kDsiPhy0Phys        = 0x09ac1000ULL;
constexpr uint64_t kDsiPhy0Size        = 0x00001000ULL;

// SM8845P / OPD2515 DSI PHY v7.2 (qcom,dsi-phy-v7.2) ULPS registers @ 0x09ac1000:
constexpr uint32_t kDsiPhyUlpsReqOff   = 0x0a4u; // write lanes (0x1f) to request ULPS
constexpr uint32_t kDsiPhyUlpsExitOff  = 0x0a8u; // write lanes (0x1f) + 1.1 ms T_WAKEUP to exit
constexpr uint32_t kDsiPhyUlpsClrOff   = 0x0acu; // pulse lanes (0x1f) -> 0 to clear ULPS
constexpr uint32_t kDsiPhyUlpsStatOff  = 0x148u; // active-LOW: (val & lanes) == 0 => in ULPS
constexpr uint32_t kDsiPhyIdleStatOff  = 0x14cu; // active-HIGH: (val & lanes) == lanes => idle
constexpr uint32_t kDsiPhyClkLnCfgOff  = 0x414u; // lane 4 (clk) * 0x80 + 0x214 (zero in ULPS, restore on exit)

constexpr uint32_t kDsiLaneData0       = 1u << 0;
constexpr uint32_t kDsiLaneData1       = 1u << 1;
constexpr uint32_t kDsiLaneData2       = 1u << 2;
constexpr uint32_t kDsiLaneData3       = 1u << 3;
constexpr uint32_t kDsiLaneClk         = 1u << 4;
constexpr uint32_t kDsiLanesData4      = 0x0fu;
constexpr uint32_t kDsiLanesAll5       = 0x1fu;
constexpr uint32_t kDsiLaneCtrlKeepBit = 0x01000000u;

// DSI0 controller status (active-LOW bits [12:8])
inline uint32_t dsiLanesInUlps(uint32_t laneStatus) {
    return ((~laneStatus) >> 8) & kDsiLanesAll5;
}

// DSI PHY v7.2 status @ +0x148 (active-LOW bits [4:0], verified dsi_phy_hw_v7_2_is_lanes_in_ulps)
inline uint32_t dsiPhyLanesInUlps(uint32_t phyStat148) {
    return (~phyStat148) & kDsiLanesAll5;
}

// DSI PHY v7.2 idle @ +0x14c (active-HIGH bits [4:0], verified dsi_phy_hw_v7_2_wait_for_lane_idle)
inline bool dsiPhyLanesIdle(uint32_t phyStat14c, uint32_t lanes) {
    return (phyStat14c & lanes) == lanes;
}

inline uint32_t dsiUlpsReqWord(uint32_t curLaneCtrl, uint32_t lanes) {
    return curLaneCtrl | (lanes & kDsiLanesAll5);
}

inline uint32_t dsiUlpsExitWord(uint32_t curLaneCtrl, uint32_t lanes) {
    return (curLaneCtrl & kDsiLaneCtrlKeepBit) | ((lanes & kDsiLanesAll5) << 8);
}

inline uint32_t dsiUlpsClearWord(uint32_t curLaneCtrl, uint32_t lanes) {
    return (curLaneCtrl & kDsiLaneCtrlKeepBit) | ((lanes & kDsiLanesAll5) << 16);
}

inline uint32_t dsiUlpsIdleWord(uint32_t curLaneCtrl) {
    return (curLaneCtrl & kDsiLaneCtrlKeepBit);
}

// ============================================================================
// 5. DPU 13.0 SSPP / INTF1 / Backlight Constants
// ============================================================================
constexpr uint32_t kVigSsppBase[2]     = { 0x2c000u, 0x35000u };
constexpr uint32_t kSsppSrcFormatOff   = 0x30u;
constexpr uint32_t kSsppUnpackPatOff   = 0x34u;
constexpr uint32_t kIntf1TearSyncCfg   = 0x18f288u;
constexpr uint32_t kIntf1TearAutoref   = 0x18f2b4u;

constexpr uint32_t kDsiBlNormalMax     = 0x0dbbu; // 3515 (100% SDR)
constexpr uint32_t kDsiBlHbmMax        = 0x0ffeu; // 4094 (HBM peak)

// ============================================================================
// 6. DPU 13.0 (SM8845P / alor) INTF_1 CMD-Mode Hardware VBlank IRQ Protocol
// ============================================================================
// Hardware constants verified against alor-sde-common.dtsi & Boot #44 live MMIO:
//   - mdss_mdp@9800000: GIC_SPI 83 (INTID 115), level-high; HW_INTR_STATUS (+0x10) bit 0 = MDP
//   - INTF_1 (DSI0): +0x18f000; qcom,sde-intf-tear-irq-off[1] = +0x18f800 (EN=+0, STAT=+4, CLR=+8)
//   - INTF_TEAR_IRQ bits: BIT(0)=AUTOREFRESH_DONE, BIT(1)=WR_PTR, BIT(2)=RD_PTR, BIT(3)=TE_DETECTED
constexpr uint32_t kMdssGicSpi            = 83u;
constexpr uint32_t kMdssGicIntId          = 32u + kMdssGicSpi; // 115
constexpr uint32_t kMdssHwIntrStatusOff   = 0x00010u;
constexpr uint32_t kMdssIntrMdpBit        = 1u << 0;

constexpr uint32_t kIntf1TearIntrBase     = 0x18f800u;
constexpr uint32_t kIntf1TearIntrEnOff    = kIntf1TearIntrBase + 0x00u;
constexpr uint32_t kIntf1TearIntrStatOff  = kIntf1TearIntrBase + 0x04u;
constexpr uint32_t kIntf1TearIntrClrOff   = kIntf1TearIntrBase + 0x08u;

constexpr uint32_t kIntf1TearIrqAutoref   = 1u << 0;
constexpr uint32_t kIntf1TearIrqWrPtr     = 1u << 1;
constexpr uint32_t kIntf1TearIrqRdPtr     = 1u << 2;
constexpr uint32_t kIntf1TearIrqTe        = 1u << 3;

constexpr uint32_t kVblankMaxSpurious     = 4096u;
constexpr uint32_t kVblankMaxNonMdpStorm  = 16384u;
constexpr uint32_t kVblankDrainMaxSpins   = 200000u; // ~200 ms @ 1 us pause
constexpr uint64_t kVblankWatchdogNs      = 25000000ULL; // 25 ms software fallback while HW VBlank drives vsync

struct DpuVblankIo {
    void *cookie;
    uint32_t (*rdMdss)(void *cookie, uint32_t offset);
    void (*wrMdss)(void *cookie, uint32_t offset, uint32_t value);
    void (*maskGic)(void *cookie, bool masked);
    uint64_t (*nowAbs)(void *cookie);
    void (*barrier)(void *cookie);
    // L-09 IRQ-safe spinlock hooks: thread callers must disable local IRQs before taking the
    // spinlock (ml_set_interrupts_enabled(FALSE) + IOSimpleLockLock/lck_spin_lock, never _nopreempt);
    // hard-IRQ callers use lockIsr/unlockIsr on the same lock.
    uintptr_t (*lockIrqSave)(void *cookie);
    void (*unlockIrqRestore)(void *cookie, uintptr_t flags);
    void (*lockIsr)(void *cookie);
    void (*unlockIsr)(void *cookie);
    // Optional 1 us busy-wait pause for L-20 two-phase teardown drain barrier.
    void (*pause)(void *cookie);
};

typedef void (*DpuVblankCallback)(void *ctx);

struct DpuVblankState {
    DpuVblankIo io;
    uint32_t attached;
    uint32_t armed;
    uint32_t suspended;
    uint32_t softDisabled;
    uint32_t faulted;
    uint32_t inFlightIsr;
    uint32_t emptyIrqs;
    uint32_t spuriousTotal;
    uint32_t spuriousStreak;
    uint32_t nonMdpIrqs;
    uint32_t nonMdpStreak;
    uint32_t nonMdpLastMask;
    uint32_t nonMdpSeenMask;
    uint32_t nonMdpStorm;
    uint32_t disarmedIrqs;
    uint32_t drainLoops;
    uint64_t irqCount;
    uint64_t lastVblankAbs;
    DpuVblankCallback cb;
    void *cbCtx;
};

struct ScopedVblankIrqLock {
    DpuVblankState *st;
    uintptr_t flags;
    explicit ScopedVblankIrqLock(DpuVblankState *s) : st(s), flags(0u) {
        if (st && st->io.lockIrqSave) flags = st->io.lockIrqSave(st->io.cookie);
    }
    ~ScopedVblankIrqLock() {
        if (st && st->io.unlockIrqRestore) st->io.unlockIrqRestore(st->io.cookie, flags);
    }
    ScopedVblankIrqLock(const ScopedVblankIrqLock &) = delete;
    ScopedVblankIrqLock &operator=(const ScopedVblankIrqLock &) = delete;
};

struct ScopedVblankIsrLock {
    DpuVblankState *st;
    explicit ScopedVblankIsrLock(DpuVblankState *s) : st(s) {
        if (st && st->io.lockIsr) st->io.lockIsr(st->io.cookie);
    }
    ~ScopedVblankIsrLock() {
        if (st && st->io.unlockIsr) st->io.unlockIsr(st->io.cookie);
    }
    ScopedVblankIsrLock(const ScopedVblankIsrLock &) = delete;
    ScopedVblankIsrLock &operator=(const ScopedVblankIsrLock &) = delete;
};

struct ScopedVblankIsrFlight {
    DpuVblankState *st;
    explicit ScopedVblankIsrFlight(DpuVblankState *s) : st(s) {
        if (st) __atomic_fetch_add(&st->inFlightIsr, 1u, __ATOMIC_ACQ_REL);
    }
    ~ScopedVblankIsrFlight() {
        if (st) __atomic_fetch_sub(&st->inFlightIsr, 1u, __ATOMIC_RELEASE);
    }
    ScopedVblankIsrFlight(const ScopedVblankIsrFlight &) = delete;
    ScopedVblankIsrFlight &operator=(const ScopedVblankIsrFlight &) = delete;
};

inline void vblankInit(DpuVblankState *st, const DpuVblankIo &io) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->io = io;
}

inline void vblankWriteRdPtrMaskLocked(DpuVblankState *st, bool enable, bool clearPending) {
    if (!st || !st->io.rdMdss || !st->io.wrMdss) return;
    const uint32_t cur = st->io.rdMdss(st->io.cookie, kIntf1TearIntrEnOff);
    if (enable) {
        if (clearPending) {
            st->io.wrMdss(st->io.cookie, kIntf1TearIntrClrOff, kIntf1TearIrqRdPtr);
            if (st->io.barrier) st->io.barrier(st->io.cookie);
        }
        st->io.wrMdss(st->io.cookie, kIntf1TearIntrEnOff, cur | kIntf1TearIrqRdPtr);
        if (st->io.barrier) st->io.barrier(st->io.cookie);
        if (st->io.maskGic) st->io.maskGic(st->io.cookie, false);
    } else {
        st->io.wrMdss(st->io.cookie, kIntf1TearIntrEnOff, cur & ~kIntf1TearIrqRdPtr);
        if (clearPending) {
            st->io.wrMdss(st->io.cookie, kIntf1TearIntrClrOff, kIntf1TearIrqRdPtr);
        }
        if (st->io.barrier) st->io.barrier(st->io.cookie);
        if (st->io.maskGic) st->io.maskGic(st->io.cookie, true);
    }
}

inline void vblankWriteRdPtrMask(DpuVblankState *st, bool enable, bool clearPending) {
    if (!st) return;
    ScopedVblankIrqLock guard(st);
    vblankWriteRdPtrMaskLocked(st, enable, clearPending);
}

inline bool vblankCanRunHw(const DpuVblankState *st) {
    if (!st) return false;
    return __atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) != 0u &&
           __atomic_load_n(&st->suspended, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&st->softDisabled, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&st->faulted, __ATOMIC_ACQUIRE) == 0u;
}

inline int vblankRegister(DpuVblankState *st, DpuVblankCallback cb, void *ctx) {
    if (!st) return -1;
    ScopedVblankIrqLock guard(st);
    if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return -1;
    if (!cb) {
        __atomic_store_n(&st->cb, static_cast<DpuVblankCallback>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&st->cbCtx, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&st->cbCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&st->cb, cb, __ATOMIC_RELEASE);
    return 0;
}

inline void vblankArm(DpuVblankState *st, bool enable) {
    if (!st) return;
    ScopedVblankIrqLock guard(st);
    __atomic_store_n(&st->armed, enable ? 1u : 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return;
    if (enable) {
        if (vblankCanRunHw(st)) {
            vblankWriteRdPtrMaskLocked(st, true, true);
        }
    } else {
        vblankWriteRdPtrMaskLocked(st, false, true);
    }
}

inline void vblankSuspend(DpuVblankState *st) {
    if (!st) return;
    ScopedVblankIrqLock guard(st);
    __atomic_store_n(&st->suspended, 1u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return;
    vblankWriteRdPtrMaskLocked(st, false, true);
}

// Phase 2 of L-20 teardown/suspend barrier: wait outside spinlock (IRQs enabled) until any
// in-flight hard-IRQ handler (including callback dispatch) exits.
inline bool vblankDrainInFlight(DpuVblankState *st, uint32_t maxSpins = kVblankDrainMaxSpins) {
    if (!st) return true;
    for (uint32_t spin = 0u; spin < maxSpins; ++spin) {
        if (__atomic_load_n(&st->inFlightIsr, __ATOMIC_ACQUIRE) == 0u) return true;
        __atomic_fetch_add(&st->drainLoops, 1u, __ATOMIC_RELAXED);
        if (st->io.pause) st->io.pause(st->io.cookie);
    }
    return __atomic_load_n(&st->inFlightIsr, __ATOMIC_ACQUIRE) == 0u;
}

inline bool vblankSuspendAndDrain(DpuVblankState *st, uint32_t maxSpins = kVblankDrainMaxSpins) {
    if (!st) return true;
    vblankSuspend(st);
    return vblankDrainInFlight(st, maxSpins);
}

// L-20 two-phase teardown barrier:
//   Phase 1 (under IRQ-safe spinlock): disarm, clear callback/context, mask INTF_1 RD_PTR & GIC SPI 83.
//   Phase 2 (outside spinlock, IRQs enabled): drain inFlightIsr == 0 before caller releases wake source.
inline bool vblankUnregisterAndDrain(DpuVblankState *st, uint32_t maxSpins = kVblankDrainMaxSpins) {
    if (!st) return true;
    {
        ScopedVblankIrqLock guard(st);
        __atomic_store_n(&st->armed, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->cb, static_cast<DpuVblankCallback>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&st->cbCtx, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
        if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) != 0u) {
            vblankWriteRdPtrMaskLocked(st, false, true);
        }
    }
    return vblankDrainInFlight(st, maxSpins);
}

inline void vblankResume(DpuVblankState *st) {
    if (!st) return;
    ScopedVblankIrqLock guard(st);
    __atomic_store_n(&st->suspended, 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return;
    if (__atomic_load_n(&st->armed, __ATOMIC_ACQUIRE) != 0u && vblankCanRunHw(st)) {
        vblankWriteRdPtrMaskLocked(st, true, true);
    }
}

inline void vblankSetSoftEnable(DpuVblankState *st, bool enable) {
    if (!st) return;
    ScopedVblankIrqLock guard(st);
    __atomic_store_n(&st->softDisabled, enable ? 0u : 1u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return;
    if (enable) {
        if (__atomic_load_n(&st->armed, __ATOMIC_ACQUIRE) != 0u && vblankCanRunHw(st)) {
            vblankWriteRdPtrMaskLocked(st, true, true);
        }
    } else {
        vblankWriteRdPtrMaskLocked(st, false, true);
    }
}

inline uint64_t vblankLastAbs(const DpuVblankState *st) {
    return st ? __atomic_load_n(&st->lastVblankAbs, __ATOMIC_ACQUIRE) : 0ULL;
}

inline void vblankTripSpuriousGuardLocked(DpuVblankState *st) {
    const uint32_t streak = __atomic_fetch_add(&st->spuriousStreak, 1u, __ATOMIC_RELAXED) + 1u;
    __atomic_fetch_add(&st->spuriousTotal, 1u, __ATOMIC_RELAXED);
    if (streak > kVblankMaxSpurious) {
        __atomic_store_n(&st->faulted, 1u, __ATOMIC_RELEASE);
        vblankWriteRdPtrMaskLocked(st, false, true);
    }
}

// Primary ISR for MDSS GIC SPI 83 (INTID 115). Never clears non-RD_PTR bits.
// Runs callback outside the spinlock (while still tracked by inFlightIsr) to avoid lock-order
// inversion with IOWorkLoop/IOInterruptEventSource and guarantee L-20 teardown drain safety.
inline void vblankHandleIrq(DpuVblankState *st) {
    if (!st || !st->io.rdMdss || !st->io.wrMdss) return;
    ScopedVblankIsrFlight flight(st);
    DpuVblankCallback invokeCb = nullptr;
    void *invokeCtx = nullptr;
    {
        ScopedVblankIsrLock guard(st);
        if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return;

        const uint32_t hwStat = st->io.rdMdss(st->io.cookie, kMdssHwIntrStatusOff);
        if (hwStat == 0u) {
            // Benign late GIC delivery raced with thread-side disarm/CLR: IRQ line is already low.
            __atomic_fetch_add(&st->emptyIrqs, 1u, __ATOMIC_RELAXED);
            if (__atomic_load_n(&st->armed, __ATOMIC_ACQUIRE) == 0u || !vblankCanRunHw(st)) {
                vblankWriteRdPtrMaskLocked(st, false, false);
            }
            return;
        }

        if ((hwStat & kMdssIntrMdpBit) == 0u) {
            // Peer MDSS block (e.g. DSI/DP) sharing level-high GIC SPI 83.
            // Decoupled from MDP spurious counter so peer IRQs never poison VBlank;
            // bounded by an independent high-water storm guard against unclaimed level-high storms.
            __atomic_fetch_add(&st->nonMdpIrqs, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&st->nonMdpLastMask, hwStat, __ATOMIC_RELAXED);
            __atomic_fetch_or(&st->nonMdpSeenMask, hwStat, __ATOMIC_RELAXED);
            const uint32_t streak = __atomic_fetch_add(&st->nonMdpStreak, 1u, __ATOMIC_RELAXED) + 1u;
            if (streak > kVblankMaxNonMdpStorm) {
                __atomic_store_n(&st->nonMdpStorm, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&st->faulted, 1u, __ATOMIC_RELEASE);
                vblankWriteRdPtrMaskLocked(st, false, true);
            }
            return;
        }

        const uint32_t tearStat = st->io.rdMdss(st->io.cookie, kIntf1TearIntrStatOff);
        if ((tearStat & kIntf1TearIrqRdPtr) != 0u) {
            st->io.wrMdss(st->io.cookie, kIntf1TearIntrClrOff, kIntf1TearIrqRdPtr);
            if (st->io.barrier) st->io.barrier(st->io.cookie);
            const uint64_t ts = st->io.nowAbs ? st->io.nowAbs(st->io.cookie) : 0ULL;
            __atomic_store_n(&st->lastVblankAbs, ts, __ATOMIC_RELEASE);
            __atomic_store_n(&st->spuriousStreak, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&st->nonMdpStreak, 0u, __ATOMIC_RELAXED);
            __atomic_fetch_add(&st->irqCount, 1u, __ATOMIC_RELAXED);

            if (__atomic_load_n(&st->armed, __ATOMIC_ACQUIRE) != 0u && vblankCanRunHw(st)) {
                invokeCb = __atomic_load_n(&st->cb, __ATOMIC_ACQUIRE);
                invokeCtx = __atomic_load_n(&st->cbCtx, __ATOMIC_ACQUIRE);
            } else {
                __atomic_fetch_add(&st->disarmedIrqs, 1u, __ATOMIC_RELAXED);
                vblankWriteRdPtrMaskLocked(st, false, false);
            }
        } else {
            vblankTripSpuriousGuardLocked(st);
        }
    }
    if (invokeCb) invokeCb(invokeCtx);
}

// Helper for NativeLegacyDisplay retireSwap() wedge recovery:
// clear transferred/timedKickDeferred whenever retirement is active even if retireSwap() returns false.
inline bool shouldReleaseWedgedSwap(bool retirementEnabled, bool retired) {
    return retirementEnabled && !retired;
}

// IOMFBScalingLimits RGBLayer_MaxScale. Above 1, SkyLight accepts modes drawn smaller than the display; the panel takes
// 1344x2016 (2.5x) and 1280x1920 (2.625x), a factor of at most 1.3125. No limit goes below 1 the other way
// (RGBLayer_MinScaleFraction), so a mode never needs a surface larger than the panel. External displays have no such modes.
inline constexpr uint32_t rgbLayerMaxScale(bool externalDisplay) {
    return externalDisplay ? 1u : 2u;
}

// ---------------------------------------------------------------------------
// Validate 1:1 rectangles on both displays. Only the internal scanout uses the black-bar copy.
// (Issue #338: non-2:3 modes such as 960x1280 submit 1680x1260 or 1680x1576
//  letterboxed BGRA swaps to the 1680x2520 internal panel)
// ---------------------------------------------------------------------------

inline bool isFullPanelRect(const uint32_t sr[4], const uint32_t dr[4],
                            uint32_t width, uint32_t height) {
    if (!sr || !dr) return false;
    return width > 0u && height > 0u &&
           sr[0] == 0u && sr[1] == 0u && sr[2] == width && sr[3] == height &&
           dr[0] == 0u && dr[1] == 0u && dr[2] == width && dr[3] == height;
}

// Validate a 1:1 non-empty sub-rectangle swap (`sr` -> `dr`) within `width x height`.
// Computes the required minimum source surface dimensions `(outNeedW, outNeedH)` with
// overflow-safe 64-bit arithmetic so callers can verify IOSurface width/height/bounds.
inline bool validateSubrectSwap(uint32_t width, uint32_t height,
                                const uint32_t sr[4], const uint32_t dr[4],
                                uint32_t *outNeedW, uint32_t *outNeedH) {
    if (!sr || !dr) return false;
    if (width == 0u || height == 0u) return false;
    if (sr[2] == 0u || sr[3] == 0u) return false;
    if (sr[2] != dr[2] || sr[3] != dr[3]) return false;
    const uint64_t srRight = uint64_t(sr[0]) + uint64_t(sr[2]);
    const uint64_t srBottom = uint64_t(sr[1]) + uint64_t(sr[3]);
    const uint64_t drRight = uint64_t(dr[0]) + uint64_t(dr[2]);
    const uint64_t drBottom = uint64_t(dr[1]) + uint64_t(dr[3]);
    if (srRight > 0xffffffffULL || srBottom > 0xffffffffULL) return false;
    if (drRight > uint64_t(width) || drBottom > uint64_t(height)) return false;
    if (outNeedW) *outNeedW = uint32_t(srRight);
    if (outNeedH) *outNeedH = uint32_t(srBottom);
    return true;
}

// Copy a validated 32-bit BGRA/BGRX 1:1 sub-rectangle (`sr` -> `dr`) into the
// scanout framebuffer (`dstW x dstH`), filling only the surrounding letterbox /
// pillarbox bars with opaque black (0xff000000U) to avoid double-writing active pixels.
inline bool copySubrectWithBlackBars(volatile void *dstBase, uint64_t dstBytes,
                                     uint64_t dstStride, uint32_t dstW, uint32_t dstH,
                                     const void *srcBase, uint64_t srcBytes,
                                     uint64_t srcStride, const uint32_t sr[4],
                                     const uint32_t dr[4]) {
    if (!dstBase || !srcBase) return false;
    if (dstBytes > UINTPTR_MAX - reinterpret_cast<uintptr_t>(dstBase) ||
        srcBytes > UINTPTR_MAX - reinterpret_cast<uintptr_t>(srcBase)) return false;
    if ((reinterpret_cast<uintptr_t>(dstBase) & 3u) != 0u ||
        (reinterpret_cast<uintptr_t>(srcBase) & 3u) != 0u) {
        return false;
    }
    uint32_t needW = 0u, needH = 0u;
    if (!validateSubrectSwap(dstW, dstH, sr, dr, &needW, &needH)) return false;

    const uint64_t dstRowBytes = uint64_t(dstW) * 4ULL;
    const uint64_t srcNeedRowBytes = uint64_t(needW) * 4ULL;
    if (dstStride < dstRowBytes || (dstStride & 3ULL) != 0ULL) return false;
    if (srcStride < srcNeedRowBytes || (srcStride & 3ULL) != 0ULL) return false;
    if (uint64_t(dstH - 1u) > (dstBytes >= dstRowBytes ? (dstBytes - dstRowBytes) / dstStride : 0ULL) ||
        dstBytes < dstRowBytes) {
        return false;
    }
    if (uint64_t(needH - 1u) > (srcBytes >= srcNeedRowBytes ? (srcBytes - srcNeedRowBytes) / srcStride : 0ULL) ||
        srcBytes < srcNeedRowBytes) {
        return false;
    }

    auto *dst = reinterpret_cast<volatile uint8_t *>(dstBase);
    const auto *src = static_cast<const uint8_t *>(srcBase);
    const uint32_t black = 0xff000000U;
    const uint32_t topRows = dr[1];
    const uint32_t copyW = dr[2];
    const uint32_t copyH = dr[3];
    const uint32_t leftCols = dr[0];
    const uint32_t rightStart = dr[0] + copyW;
    const uint32_t bottomStart = dr[1] + copyH;

    // Top letterbox bar
    for (uint32_t y = 0u; y < topRows; ++y) {
        auto *out = reinterpret_cast<volatile uint32_t *>(dst + uint64_t(y) * dstStride);
        for (uint32_t x = 0u; x < dstW; ++x) out[x] = black;
    }

    // Active band: left pillarbox bar + active pixels + right pillarbox bar
    for (uint32_t y = 0u; y < copyH; ++y) {
        auto *out = reinterpret_cast<volatile uint32_t *>(dst + uint64_t(topRows + y) * dstStride);
        const auto *in = reinterpret_cast<const uint32_t *>(src + uint64_t(sr[1] + y) * srcStride);
        for (uint32_t x = 0u; x < leftCols; ++x) out[x] = black;
        for (uint32_t x = 0u; x < copyW; ++x) out[leftCols + x] = in[sr[0] + x];
        for (uint32_t x = rightStart; x < dstW; ++x) out[x] = black;
    }

    // Bottom letterbox bar
    for (uint32_t y = bottomStart; y < dstH; ++y) {
        auto *out = reinterpret_cast<volatile uint32_t *>(dst + uint64_t(y) * dstStride);
        for (uint32_t x = 0u; x < dstW; ++x) out[x] = black;
    }
    return true;
}

} // namespace opd2515_disp
