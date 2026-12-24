// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace opd2515_bl {
// Nominal SDR mapping for XN254. Keep HBM and panel blanking separate.
// Percentages refer to DCS drive, not calibrated photometer measurements.
constexpr uint32_t kMaxNits = 600;
constexpr uint32_t kMinPct = 5;
constexpr uint32_t kSliderMax = 65536;
constexpr uint32_t kMaxDbv = 3515;
constexpr uint32_t clampPct(int pct) {
    return pct < 5 ? kMinPct : pct > 100 ? 100u : static_cast<uint32_t>(pct);
}
constexpr uint32_t pctFromFixedNits(int32_t fixed) {
    return fixed <= 0 ? kMinPct : clampPct(static_cast<int>(
        (static_cast<uint64_t>(fixed) * 100u + (kMaxNits << 15)) / (kMaxNits << 16)));
}
constexpr uint32_t pctFromSlider(uint32_t value) {
    return value >= kSliderMax ? 100u : clampPct((value * 100u + kSliderMax / 2) / kSliderMax);
}
constexpr uint32_t dbv(int pct) { return clampPct(pct) * kMaxDbv / 100u; }
constexpr uint32_t slider(int pct) { return (clampPct(pct) * kSliderMax + 50u) / 100u; }
constexpr uint32_t milliNits(int pct) { return clampPct(pct) * kMaxNits * 10u; }

// macOS keeps its own brightness level and does not see what the light sensor sets.
// Its idle dimming, and the way back, apply as a fraction of the sensor's level. A
// change while the user is active on any input device is a new level from the user.
constexpr uint64_t kInputActiveMs  = 5000; // input this recent can cause a brightness change
constexpr uint64_t kLevelFadeMs    = 5000; // macOS's fades after registration and after a wake end within this time
constexpr uint64_t kUndimQuietMs   = 2000; // an undimming fade starts and ends within this time after the input
enum class NativePhase : uint8_t {
    Live,     // macOS is at osPct
    Learning, // macOS fades to the level it saved
    Waking,   // macOS fades back to osPct after the panel was off
    Dimmed,   // macOS has dimmed the idle screen
};
struct NativeLevel {
    uint32_t    osPct;     // macOS's undimmed level; 0 = not known yet
    uint32_t    lastPct;   // macOS's last request
    uint32_t    sensorPct; // panel level when dimming began
    uint64_t    phaseMs;   // when the phase began
    uint64_t    requestMs; // when macOS's last request came
    NativePhase phase;
};
struct NativeResult { uint32_t pct; bool manual; };

// Reads the value of `<integer size="64">0x1f</integer>`; the ID attribute is optional.
inline bool parseSerializedInteger(const char *s, uint64_t &out) {
    constexpr char kTag[] = "<integer ";
    for (const char *t = kTag; *t; ++t, ++s)
        if (*s != *t) return false;
    while (*s && *s != '>') ++s;
    if (s[0] != '>' || s[1] != '0' || s[2] != 'x') return false;
    uint64_t v = 0;
    unsigned digits = 0;
    for (s += 3; *s && *s != '<'; ++s) {
        const char c = *s;
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0 || ++digits > 16) return false;
        v = v << 4 | static_cast<uint64_t>(d);
    }
    if (digits == 0 || *s != '<') return false;
    out = v;
    return true;
}

inline void nativeSettle(NativeLevel &st) {
    st.osPct = st.lastPct;
    st.phase = NativePhase::Live;
}
// idleMs: time since the last input on any device; 0 if it cannot be read.
inline NativeResult nativeRequest(NativeLevel &st, uint32_t reqPct, uint32_t livePct, uint64_t nowMs, uint64_t idleMs) {
    if ((st.phase == NativePhase::Learning || st.phase == NativePhase::Waking) && nowMs - st.phaseMs > kLevelFadeMs)
        nativeSettle(st);
    if (st.osPct == 0) {
        st.phase = NativePhase::Learning;
        st.phaseMs = nowMs;
    }
    st.lastPct = reqPct;
    st.requestMs = nowMs;
    if (st.phase == NativePhase::Learning) {
        st.osPct = reqPct;
        return { livePct, false };
    }
    if (st.phase == NativePhase::Waking) {
        if (reqPct < st.osPct) return { livePct, false };
        st.phase = NativePhase::Live;
    }
    if (st.phase == NativePhase::Dimmed) {
        if (reqPct < st.osPct) return { clampPct(static_cast<int>(st.sensorPct * reqPct / st.osPct)), false };
        st.phase = NativePhase::Live;
        if (reqPct == st.osPct) return { st.sensorPct, false };
    }
    if (reqPct == st.osPct) return { livePct, false };
    if (reqPct < st.osPct && idleMs >= kInputActiveMs) {
        st.phase = NativePhase::Dimmed;
        st.phaseMs = nowMs;
        st.sensorPct = livePct;
        return { clampPct(static_cast<int>(livePct * reqPct / st.osPct)), false };
    }
    st.osPct = reqPct;
    return { reqPct, true };
}
// Whether the sensor must leave the panel alone because macOS dims the idle screen.
// Dimming also ends when input came after it began and macOS stopped below osPct.
inline bool nativeHoldsSensor(NativeLevel &st, uint64_t nowMs, uint64_t idleMs) {
    if (st.phase != NativePhase::Dimmed) return false;
    if (idleMs < nowMs - st.phaseMs && idleMs >= kUndimQuietMs && nowMs - st.requestMs >= kUndimQuietMs)
        nativeSettle(st);
    return st.phase == NativePhase::Dimmed;
}
// The panel turns on. Returns the level to show: the one from before idle dimming.
inline uint32_t nativeWake(NativeLevel &st, uint32_t livePct, uint64_t nowMs) {
    if (st.phase == NativePhase::Dimmed) livePct = st.sensorPct;
    if (st.osPct == 0) return livePct;
    if (st.phase != NativePhase::Learning) {
        st.phase = NativePhase::Waking;
        st.lastPct = st.osPct;
    }
    st.phaseMs = nowMs;
    return livePct;
}
// The brightness buttons set the panel level and macOS does not see it.
inline void nativeStep(NativeLevel &st, uint64_t nowMs) {
    if (st.phase == NativePhase::Dimmed) (void)nativeWake(st, 0, nowMs);
}
// Automatic brightness is off: the panel follows macOS.
inline void nativeFollow(NativeLevel &st, uint32_t reqPct) {
    st.lastPct = reqPct;
    nativeSettle(st);
}
// Automatic brightness was switched on or off.
inline void nativeSensorSwitched(NativeLevel &st) {
    if (st.osPct != 0) nativeSettle(st);
}
}
