// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace opd2515_bl {
// Nominal SDR mapping for XN254. Keep HBM and panel blanking separate.
// The panel's DBV (DCS 0x51, 0..3515) is taken as linear in nits: 600 nits at 3515, as the calibration table of the
// backlight service has it (30, 120 and 600 nits at its lowest, middle and highest slider positions). 30 nits is
// DBV 176; the lowest level is DBV 175 (5%). Percentages refer to DCS drive, not calibrated photometer measurements.
constexpr uint32_t kMaxNits = 600;
// SDR drive levels are nominal nits. Allowing an HDR boost also raises the brightness of SDR white on this panel.
constexpr uint32_t kHeadroom = 1u << 16;  // 16.16 EDR multiplier
constexpr uint32_t kMinPct = 5;
constexpr uint32_t kSliderMax = 65536;
constexpr uint32_t kMaxDbv = 3515;
constexpr uint32_t kMinDbv = kMaxDbv * kMinPct / 100u;
constexpr uint32_t clampPct(int pct) {
    return pct < 5 ? kMinPct : pct > 100 ? 100u : static_cast<uint32_t>(pct);
}
constexpr uint32_t clampDbv(uint64_t level) {
    return level < kMinDbv ? kMinDbv : level > kMaxDbv ? kMaxDbv : static_cast<uint32_t>(level);
}
constexpr uint32_t dbv(int pct) { return clampPct(pct) * kMaxDbv / 100u; }
// macOS sends signed 16.16 nits ("brightness-nits") or a slider value of 0..65536 ("brightness"). Each becomes the
// nearest DBV, so a ramp moves in steps of about 1/6 nit.
constexpr uint32_t dbvFromFixedNits(int32_t fixed) {
    return fixed <= 0 ? kMinDbv : clampDbv((static_cast<uint64_t>(fixed) * kMaxDbv + (kMaxNits << 15)) / (kMaxNits << 16));
}
constexpr uint32_t dbvFromSlider(uint32_t value) {
    return clampDbv((static_cast<uint64_t>(value) * kMaxDbv + kSliderMax / 2u) / kSliderMax);
}
constexpr uint32_t pctFromDbv(uint32_t level) { return (clampDbv(level) * 100u + kMaxDbv / 2u) / kMaxDbv; }
constexpr uint32_t sliderFromDbv(uint32_t level) {
    return static_cast<uint32_t>((static_cast<uint64_t>(clampDbv(level)) * kSliderMax + kMaxDbv / 2u) / kMaxDbv);
}
constexpr uint32_t milliNitsFromDbv(uint32_t level) {
    return static_cast<uint32_t>((static_cast<uint64_t>(clampDbv(level)) * kMaxNits * 1000u + kMaxDbv / 2u) / kMaxDbv);
}

// A request from macOS while the display is off: a zero is macOS blanking it and is left out; any other level is kept as
// the level and sent when the display comes on.
constexpr bool keepsRequest(uint32_t raw, bool screenOff) { return raw != 0u || !screenOff; }
// A kept level goes to the panel at once while the display is on.
constexpr bool sendsLevel(bool changed, bool screenOff) { return changed && !screenOff; }
// macOS also sends a zero as its display goes off while the panel is still lit. The panel shows the lowest level for
// it, but the zero never becomes the level the next wake restores: that stays the last level that was not a zero.
constexpr uint32_t keptLevel(bool blank, uint32_t level, uint32_t kept) { return blank ? kept : level; }
// The level the panel gets when it comes on: the last one kept.
constexpr uint32_t wakeLevel(uint32_t target) { return target ? clampDbv(target) : dbv(55); }
// A request that arrives while the panel comes on, before the display counts as on, is kept but not sent; once the
// display is on, the panel gets it if it differs from what the wake sent (0: the wake sent nothing).
constexpr bool resendsAfterWake(uint32_t wakeSent, uint32_t target) {
    return wakeSent != 0u && wakeLevel(target) != wakeSent;
}
// A completed panel restore bypasses the slider worker. Publish it only while it is still the requested level.
constexpr bool publishesRestore(uint32_t restored, uint32_t target, bool screenOff) {
    return restored != 0u && restored == target && !screenOff;
}

// A blank and a low nonzero request can have the same target but differ on
// wake. Compare the whole request so a wake cannot erase either update.
struct Levels {
    uint32_t target;
    uint16_t kept;
    uint16_t percent;
};

class BacklightState {
    static constexpr uint64_t pack(uint32_t target, uint32_t kept, uint32_t percent) {
        return uint64_t(target) | (uint64_t(kept) << 32) | (uint64_t(percent) << 48);
    }
    static constexpr Levels unpack(uint64_t value) {
        return {uint32_t(value), uint16_t(value >> 32), uint16_t(value >> 48)};
    }
    uint64_t value = pack(dbv(55), dbv(55), 55);
    uint64_t load() const { return __atomic_load_n(&value, __ATOMIC_ACQUIRE); }
    bool update(uint64_t &old, uint64_t next) {
        return old == next || __atomic_compare_exchange_n(&value, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
public:
    Levels read() const { return unpack(load()); }
    bool request(uint32_t level, bool blank) {
        uint64_t old = load();
        for (;;) {
            const Levels before = unpack(old);
            const bool changed = before.target != level;
            const uint32_t pct = changed ? pctFromDbv(level) : before.percent;
            if (update(old, pack(level, keptLevel(blank, level, before.kept), pct))) return changed;
        }
    }
    uint32_t restore() {
        uint64_t old = load();
        for (;;) {
            const Levels before = unpack(old);
            const uint32_t level = wakeLevel(before.kept);
            if (before.target == level || update(old, pack(level, before.kept, pctFromDbv(level)))) return level;
        }
    }
    // HBM is diagnostic and leaves the next ordinary wake level alone.
    void diagnostic(uint32_t level, bool hbm) {
        uint64_t old = load();
        for (;;) {
            const Levels before = unpack(old);
            const uint32_t pct = (level * 100u + kMaxDbv / 2u) / kMaxDbv;
            const uint32_t kept = level > kMaxDbv ? kMaxDbv : level;
            if (update(old, pack(level, hbm ? before.kept : kept,
                                 hbm ? before.percent : (pct > 100u ? 100u : pct)))) return;
        }
    }
};

}
