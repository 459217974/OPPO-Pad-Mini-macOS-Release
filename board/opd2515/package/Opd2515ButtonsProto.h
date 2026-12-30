// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): when a held power key asks for a shutdown, which presses only light the panel, and which display rotations trade
// the volume keys. No kernel dependencies; shared by Opd2515Buttons.cpp and tests/buttons_host_test.cpp.
#pragma once

#include <stdint.h>

namespace opd2515_buttons {

constexpr uint64_t kPowerHoldNs = 2500ULL * 1000000ULL;

enum class KeyLevel : uint8_t { Up, Down, Unknown }; // Unknown: the PMIC could not be read

struct PowerHoldSample {
    bool     enabled; // `kern.opd2515.power_long_press`
    bool     asleep;  // the system sleeps, is on its way there, or is still waking
    bool     screenOff; // the panel is off
    KeyLevel power;
    bool     volume;  // a volume key is down
    uint64_t nowNs;
};

// A press counts only from a key that was seen up while the setting was on, the system awake and the panel on. The
// press that ends system sleep is therefore never a long press, however long it lasts, and neither is one that began
// on a dark panel, as in a bag or under a cover, even if something lights the panel meanwhile.
struct PowerHold {
    uint64_t sinceNs = 0;
    uint8_t  ups     = 0;     // consecutive samples with the key up
    bool     armed   = false; // the next press counts
    bool     timing  = false; // the key is down since sinceNs
};

constexpr uint8_t kPowerHoldUps = 2u;

// Call once per poll. True exactly once per press: the power key alone has been down for kPowerHoldNs.
inline bool powerHoldStep(PowerHold &s, const PowerHoldSample &in) {
    if (!in.enabled || in.asleep || in.screenOff) {
        s = PowerHold{};
        return false;
    }
    if (in.power != KeyLevel::Down) {
        s.timing = false;
        s.ups = in.power == KeyLevel::Unknown ? 0u : s.ups < kPowerHoldUps ? static_cast<uint8_t>(s.ups + 1u) : s.ups;
        if (s.ups >= kPowerHoldUps) s.armed = true;
        return false;
    }
    s.ups = 0u;
    if (in.volume) s.armed = false; // a combination, until the key is up again
    if (!s.armed) {
        s.timing = false;
        return false;
    }
    if (!s.timing || in.nowNs < s.sinceNs) {
        s.timing = true;
        s.sinceNs = in.nowNs;
        return false;
    }
    if (in.nowNs - s.sinceNs < kPowerHoldNs) return false;
    s.armed = false;
    s.timing = false;
    return true;
}

// The press that ended system sleep: its release leaves the panel on, however long the key was down. It lasts until the
// key is seen up, so a tap that was over before the first poll does not take the next press with it.
struct WakePress {
    uint8_t ups  = 0;     // consecutive samples with the key up
    bool    held = false;
};

// System sleep ended with a wake that lights the panel. The key may still be down, or not be down at all.
inline void wakePressBegin(WakePress &s) { s = WakePress{0u, true}; }

// Call once per poll, after its key transitions were handled. `pressed`: the debounced state still has the key down.
inline void wakePressStep(WakePress &s, KeyLevel power, bool pressed) {
    if (!s.held) return;
    s.ups = power != KeyLevel::Up ? 0u : s.ups < kPowerHoldUps ? static_cast<uint8_t>(s.ups + 1u) : s.ups;
    if (s.ups >= kPowerHoldUps && !pressed) s.held = false;
}

// A press that began on a dark panel is meant to light it: its release leaves the panel on even if a wake, the cover or
// the charger lit it while the key was down. After a wake the panel stays dark for some 300 ms with the key usable.
struct PressStart {
    bool dark = false;
};

// Call once per poll, before its key transitions are handled. `down`, `wasDown`: the key in this sample and in the one
// before; `pressed`: the debounced state, which a stray sample during a press does not change.
inline void pressStartStep(PressStart &s, bool down, bool wasDown, bool pressed, bool screenOff) {
    if (down && !wasDown && !pressed) s.dark = screenOff;
}

// A queued wake may run after the cover worker has already blanked the panel.
// A direct key press still works if the cover sensor is stuck or disabled.
enum class ScreenSource : uint8_t { Key, PowerToggle, Automatic };

constexpr bool allowsScreenAction(bool wantOff, ScreenSource source, int lid) {
    return wantOff || source != ScreenSource::Automatic || lid != 1;
}

// macOS's display on lights the panel only if it went off for macOS (its display off, or the blank on the way into sleep)
// and has not changed since: a press of the power key changes it, and macOS never undoes that. `epoch` counts the panel's
// changes, `macOffEpoch` is the count after the latest one made for macOS.
constexpr bool macLightsPanel(bool screenOff, uint64_t macOffEpoch, uint64_t epoch) {
    return screenOff && macOffEpoch == epoch;
}

// Dynamic volume keys follow the iPadOS rule: the volume key that sits higher, or further right, raises the volume.
// `rot` is the display rotation (0..3 = 0°/90°/180°/270°, macOS CGDisplayRotation). Where the key the PMIC reports as
// Vol+ (PON RESIN) sits, and so whether the two keys trade roles. The keys are on the portrait top edge (the front
// camera's edge), with the power key at its end:
//   0°   Vol+ right of Vol-       -> keep
//   90°  Vol+ below Vol-          -> swap
//   180° Vol+ left of Vol-        -> swap
//   270° Vol+ above Vol-          -> keep
// The 270° row is checked on the tablet in hand; 90° is its mirror image. The portrait rows (0°, 180°) are not checked.
// Power + volume changes the brightness through the same mapping, so the key that raises the volume also raises the
// brightness.
constexpr bool volumeKeysSwapped(uint32_t rot, bool dynamic) {
    return dynamic && ((rot & 3u) == 1u || (rot & 3u) == 2u);
}

constexpr uint32_t kVolumeMask = 6u;

// Either press order consumes the power tap once both keys are down.
// A volume key already reported keeps its original usage until release.
constexpr bool powerPressConsumed(uint32_t previous, uint32_t now, bool consumed) {
    if ((now & 1u) == 0u) return consumed;
    return (now & kVolumeMask) != 0u || ((previous & 1u) != 0u && consumed);
}

constexpr uint32_t mapVolumeKeys(uint32_t physical, bool swap) {
    if (!swap) return physical;
    return (physical & ~kVolumeMask) | ((physical & 2u) << 1) | ((physical & 4u) >> 1);
}

// Keep the first sample's mapping until both volume keys have cleared the debounce filter.
// Rotation during a hold must not produce a release and a press of the opposite key.
struct VolumePress {
    bool swapped = false;
    uint32_t reported = 0u;

    struct Change {
        bool release;
        uint32_t press;
    };

    // The consumer report has one slot. Release it before a new press, and
    // ignore a late lift of the key that no longer owns it.
    Change transition(uint32_t pressed, uint32_t released) {
        const uint32_t next = pressed & kVolumeMask;
        const bool release = reported != 0u && (next != 0u || (released & reported) != 0u);
        if (release) reported = 0u;
        // Simultaneous presses resolve to down without a transient increment.
        if (next != 0u) reported = next == kVolumeMask ? 4u : next;
        return {release, next != 0u ? reported : 0u};
    }

    uint32_t map(uint32_t physical, uint32_t candidate, uint32_t stable, bool swap) {
        if (((candidate | stable) & kVolumeMask) == 0u) swapped = swap;
        return mapVolumeKeys(physical, swapped);
    }
};

} // namespace opd2515_buttons
