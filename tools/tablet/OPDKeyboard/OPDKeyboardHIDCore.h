// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure HID helpers of the standalone keyboard, shared with tests/kbd_hid_core_host_test.cpp.
#pragma once

#include "Opd2515KbdProto.h"
#include "Opd2515TouchGesture.h"

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

namespace opd_kbd_hid {

constexpr int kVendorId = 0x27c6;
constexpr int kControlProductId = 0x9969;
constexpr int kTouchScreenProductId = 0x9966;

/// Changes the touch mode and nothing else: without the config and rotation bits the driver
/// ignores every other field of the report.
inline bool encodeModeOnlyReport(uint32_t mode, uint32_t modeSeq, uint8_t out[opd2515_touch::kTouchCtrlReportLen]) {
    if (mode < 1u || mode > 4u) return false;
    opd2515_touch::encodeTouchControlReport(mode, modeSeq, opd2515_touch::defaultGestureConfig(),
                                            opd2515_touch::kCtrlApplyMode, out);
    return true;
}

struct ScreenRect {
    double x, y, w, h;
};

/// AppKit rectangle (bottom-left origin) to the driver's direct-touch rectangle. An empty panel or
/// an unusable screen clears the zone.
inline void encodePanelRect(const ScreenRect &panel, const ScreenRect &screen, int rotationDeg, bool secondary,
                            uint8_t out[opd2515_kbd::kKbdInjectReportLen]) {
    const uint8_t zone = secondary ? opd2515_kbd::kKbdRectFlagSecondary : 0u;
    if (panel.w <= 0.0 || panel.h <= 0.0 || screen.w <= 1.0 || screen.h <= 1.0) {
        opd2515_kbd::encodeKbdSetDirectRect(opd2515_kbd::KbdDirectRect{0, 0, 0, 0}, zone, out);
        return;
    }
    const double screenTop = screen.y + screen.h;
    opd2515_kbd::NormRect nr;
    nr.x0 = (panel.x - screen.x) / screen.w;
    nr.x1 = (panel.x + panel.w - screen.x) / screen.w;
    nr.y0 = (screenTop - (panel.y + panel.h)) / screen.h;
    nr.y1 = (screenTop - panel.y) / screen.h;
    const opd2515_kbd::KbdDirectRect r = opd2515_kbd::logicalRectToSensorRect(nr, rotationDeg);
    const uint8_t rot = static_cast<uint8_t>(opd2515_kbd::normalizeRotationDeg(rotationDeg) / 90);
    opd2515_kbd::encodeKbdSetDirectRect(r, static_cast<uint8_t>(rot | zone), out);
}

inline bool containsIgnoringCase(const char *text, const char *needle) {
    const size_t n = strlen(needle);
    for (; *text; ++text) {
        size_t i = 0;
        while (i < n && text[i] && tolower(static_cast<unsigned char>(text[i])) == tolower(static_cast<unsigned char>(needle[i]))) ++i;
        if (i == n) return true;
    }
    return false;
}

/// The tablet, the pencil button and keyboard remappers can all register as HID keyboards.
inline bool isExternalKeyboard(int vendor, int product, const char *name) {
    if (vendor == 0x0627 && product == 0x0001) return false;
    if (vendor == 0x00d2 && product == 0x0580) return false;
    if (!name) return true;
    // The remapper stays present after unplugging the physical keyboard. Its vendor and product IDs can vary.
    constexpr char remapper[] = "Karabiner DriverKit VirtualHIDKeyboard";
    constexpr size_t n = sizeof(remapper) - 1;
    if (strncmp(name, remapper, n) == 0 &&
        (name[n] == '\0' || (name[n] == ' ' && isdigit(static_cast<unsigned char>(name[n + 1]))))) return false;
    return strcmp(name, "OPD2515 Virtual Keyboard") != 0 && !containsIgnoringCase(name, "OPPO Pencil");
}

/// CGEvent key codes (kVK_ANSI_*) of the 26 letters and the digit row. The codes name key positions, so the
/// set holds for every layout and input method. Space, return and the keypad stay out: remotes, presenters and
/// mouse buttons send those, and a keypad alone is no reason to hide the on-screen keyboard.
constexpr uint64_t kTypingKeyCodeMask =
    0x3FFull | (1ull << 0x0B) | (0x7Full << 0x0C) | (1ull << 0x13) | (1ull << 0x14) | (1ull << 0x15) |
    (1ull << 0x16) | (1ull << 0x17) | (1ull << 0x19) | (1ull << 0x1A) | (1ull << 0x1C) | (1ull << 0x1D) |
    (1ull << 0x1F) | (1ull << 0x20) | (1ull << 0x22) | (1ull << 0x23) | (1ull << 0x25) | (1ull << 0x26) |
    (1ull << 0x28) | (1ull << 0x2D) | (1ull << 0x2E);
/// kCGEventFlagMaskControl | Alternate | Command | SecondaryFn: the shortcuts that mouse buttons send.
constexpr uint64_t kShortcutFlagMask = 0x00040000ull | 0x00080000ull | 0x00100000ull | 0x00800000ull;

/// A letter or digit typed with no modifier other than shift or caps lock.
inline bool isTypingKeyDown(uint16_t keyCode, uint64_t flags) {
    return keyCode < 64u && ((kTypingKeyCodeMask >> keyCode) & 1u) != 0u && (flags & kShortcutFlagMask) == 0u;
}

/// What names a physical keyboard across reconnects, launches and new registry IDs: vendor, product, primary usage,
/// transport and serial number or unique ID. Empty when the device reports no vendor and no product.
inline std::string keyboardIdentity(int vendor, int product, int primaryUsagePage, int primaryUsage,
                                    const char *transport, const char *serial) {
    if (vendor == 0 && product == 0) return std::string();
    char head[48];
    snprintf(head, sizeof(head), "%04x:%04x:%x:%x:", vendor & 0xffff, product & 0xffff, primaryUsagePage & 0xffff,
             primaryUsage & 0xffff);
    return std::string(head) + (transport ? transport : "") + ":" + (serial ? serial : "");
}

/// Keyboards other than the tablet's own, by the registry ID of their IOHIDDevice. Many mice and remotes
/// declare a keyboard too, so a device counts as a physical keyboard only once it typed. The identities of the
/// keyboards that typed are remembered, so the same keyboard counts again at once when it reconnects, also under a
/// new registry ID or in a new launch.
class TypedKeyboards {
public:
    static constexpr size_t kRememberedLimit = 16;

    /// Returns true when hasTyped() changes.
    bool matched(uint64_t device, const std::string &identity) {
        if (device == 0u || find(device)) return false;
        const bool before = hasTyped();
        entries_.push_back({device, identity, isRemembered(identity)});
        return before != hasTyped();
    }

    /// Returns true when hasTyped() changes.
    bool removed(uint64_t device) {
        const bool before = hasTyped();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->device != device) continue;
            entries_.erase(it);
            break;
        }
        return before != hasTyped();
    }

    /// `device` is the IOHIDDevice above the event's sender, 0 when the event has none. Returns true when the
    /// key marks a device that had not typed yet; its identity is then remembered.
    bool keyDown(uint64_t device, uint16_t keyCode, uint64_t flags) {
        if (!isTypingKeyDown(keyCode, flags)) return false;
        Entry *e = find(device);
        if (!e || e->typed) return false;
        e->typed = true;
        remember(e->identity);
        return true;
    }

    /// A key typed while Secure Event Input is on, which no event tap sees and no device can be named for, counts
    /// for the keyboards that have not typed yet until `typed` is false again. Returns true when hasTyped() changes.
    bool setSecureTyping(bool typed) {
        const bool before = hasTyped();
        secureTyping_ = typed;
        return before != hasTyped();
    }

    bool isTyped(uint64_t device) const {
        for (const auto &e : entries_) if (e.device == device) return e.typed;
        return false;
    }

    bool hasTyped() const {
        for (const auto &e : entries_) if (e.typed) return true;
        return secureTyping_ && !entries_.empty();
    }

    /// Key events need watching only while a keyboard has not typed yet.
    bool awaitsTyping() const {
        for (const auto &e : entries_) if (!e.typed) return true;
        return false;
    }

    /// Oldest first. An identity that types again moves to the end; past kRememberedLimit the oldest goes.
    const std::vector<std::string> &remembered() const { return remembered_; }

    void setRemembered(const std::vector<std::string> &identities) {
        remembered_.clear();
        for (const auto &identity : identities) remember(identity);
        for (auto &e : entries_) if (isRemembered(e.identity)) e.typed = true;
    }

    size_t count() const { return entries_.size(); }

    /// Forgets the devices and the secure typing; the remembered identities stay.
    void clear() {
        entries_.clear();
        secureTyping_ = false;
    }

private:
    struct Entry {
        uint64_t device;
        std::string identity;
        bool typed;
    };
    Entry *find(uint64_t device) {
        for (auto &e : entries_) if (e.device == device) return &e;
        return nullptr;
    }
    bool isRemembered(const std::string &identity) const {
        if (identity.empty()) return false;
        for (const auto &r : remembered_) if (r == identity) return true;
        return false;
    }
    void remember(const std::string &identity) {
        if (identity.empty()) return;
        for (auto it = remembered_.begin(); it != remembered_.end(); ++it) {
            if (*it != identity) continue;
            remembered_.erase(it);
            break;
        }
        remembered_.push_back(identity);
        if (remembered_.size() > kRememberedLimit) remembered_.erase(remembered_.begin());
    }
    std::vector<Entry> entries_;
    std::vector<std::string> remembered_;
    bool secureTyping_ = false;
};

/// While Secure Event Input is on no event tap gets key events, so typing shows only as a rise of the HID system's
/// key-down counter, which also counts the keys of the tablet's own keyboard. A rise between two samples counts as
/// typing when no finger is on the glass and no touch edge or key sent through the tablet's keyboard came after
/// kLagSeconds before the earlier sample. What counted stays until Secure Event Input goes off.
class SecureKeyCounter {
public:
    /// How long a key sent through the tablet's keyboard may take to reach the counter.
    static constexpr double kLagSeconds = 0.25;

    /// `keyDowns` is the counter now, `lastOwnInput` the time of the last touch edge or key sent through the tablet's
    /// keyboard, on the clock of `now`. Returns whether a key was typed in the current Secure Event Input period.
    bool sample(bool secure, uint32_t keyDowns, double now, bool touched, double lastOwnInput) {
        if (!secure) {
            reset();
            return false;
        }
        if (watching_ && keyDowns != base_ && !touched && lastOwnInput < since_ - kLagSeconds) typed_ = true;
        watching_ = true;
        base_ = keyDowns;
        since_ = now;
        return typed_;
    }

    void reset() {
        watching_ = false;
        typed_ = false;
    }

private:
    bool watching_ = false;
    bool typed_ = false;
    uint32_t base_ = 0u;
    double since_ = 0.0;
};

enum class TouchEdge { none, down, up, extraDown };

/// Finds the first finger down and the last finger up in the touch screen's input reports, and single
/// fingers that join others on the glass. The driver keeps each finger in one slot while it is down.
class TouchEdgeTracker {
public:
    /// How far, in panel units (the pixels of the display), the finger of a tap may travel: 12 points at 2x.
    static constexpr int32_t kTapSlop = 24;

    /// Where the first finger went down. `up` leaves it alone.
    double normX = 0.0;
    double normY = 0.0;
    /// Where the finger of the last `extraDown` went down.
    double extraX = 0.0;
    double extraY = 0.0;
    /// The touch is no tap: the finger of its `down` traveled more than kTapSlop, lifted before the others, or
    /// other fingers joined it; or fingers landed together. False from a `down` until one of those happens.
    bool moved = false;

    /// The driver stops reading the panel while the display sleeps, so the lifting of a
    /// finger can go unreported.
    void forget() { mask_ = 0u; }

    /// Fingers that land together are down without a `down` edge.
    bool isTouched() const { return mask_ != 0u; }

    /// `rotationDeg` returns the rotation of the display and is only asked when a finger goes down.
    template <typename Rotation>
    TouchEdge feed(const uint8_t *report, size_t length, Rotation rotationDeg) {
        if (!report || length < opd2515_touch::kTouchReportLen) return TouchEdge::none;
        uint32_t mask = 0u;
        const uint8_t *added = nullptr;
        uint32_t addedSlot = 0u;
        uint32_t addedCount = 0u;
        const uint8_t *first = nullptr;
        for (uint32_t i = 0u; i < opd2515_touch::kMaxContacts; ++i) {
            const uint8_t *slot = report + 1u + i * opd2515_touch::kTouchSlotBytes;
            if ((slot[0] & opd2515_touch::kFlagTip) == 0u) continue;
            mask |= 1u << i;
            if (i == firstSlot_) first = slot;
            if ((mask_ & (1u << i)) != 0u) continue;
            added = slot;
            addedSlot = i;
            ++addedCount;
        }
        const uint32_t prev = mask_;
        mask_ = mask;
        if (prev != 0u && mask == 0u) return TouchEdge::up;
        if (prev != 0u && (addedCount != 0u || !first || isFar(first))) moved = true;
        // Fingers landing together are a gesture, not a tap.
        if (addedCount != 1u) {
            if (prev == 0u && addedCount > 1u) moved = true;
            return TouchEdge::none;
        }

        const uint8_t rot = static_cast<uint8_t>(opd2515_kbd::normalizeRotationDeg(rotationDeg()) / 90);
        int32_t lx = 0, ly = 0, maxX = 0, maxY = 0;
        opd2515_touch::physToLogicalPx(rawX(added), rawY(added), rot, lx, ly);
        opd2515_touch::logicalBoundsForRotation(rot, maxX, maxY);
        (prev != 0u ? extraX : normX) = maxX > 0 ? static_cast<double>(lx) / maxX : 0.0;
        (prev != 0u ? extraY : normY) = maxY > 0 ? static_cast<double>(ly) / maxY : 0.0;
        if (prev != 0u) return TouchEdge::extraDown;
        firstSlot_ = addedSlot;
        downX_ = rawX(added);
        downY_ = rawY(added);
        moved = false;
        return TouchEdge::down;
    }

private:
    static int32_t rawX(const uint8_t *slot) { return slot[2] | (slot[3] << 8); }
    static int32_t rawY(const uint8_t *slot) { return slot[4] | (slot[5] << 8); }
    bool isFar(const uint8_t *slot) const {
        const int32_t dx = rawX(slot) - downX_, dy = rawY(slot) - downY_;
        return dx * dx + dy * dy > kTapSlop * kTapSlop;
    }

    uint32_t mask_ = 0u;
    uint32_t firstSlot_ = opd2515_touch::kMaxContacts;
    int32_t downX_ = 0;
    int32_t downY_ = 0;
};

} // namespace opd_kbd_hid
