// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure HID helpers of the standalone keyboard, shared with tests/kbd_hid_core_host_test.cpp.
#pragma once

#include "Opd2515KbdProto.h"
#include "Opd2515TouchGesture.h"

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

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

/// The tablet's own virtual keyboard and the pencil's button also register as HID keyboards.
inline bool isExternalKeyboard(int vendor, int product, const char *name) {
    if (vendor == 0x0627 && product == 0x0001) return false;
    if (vendor == 0x00d2 && product == 0x0580) return false;
    if (!name) return true;
    return strcmp(name, "OPD2515 Virtual Keyboard") != 0 && !containsIgnoringCase(name, "OPPO Pencil");
}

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
