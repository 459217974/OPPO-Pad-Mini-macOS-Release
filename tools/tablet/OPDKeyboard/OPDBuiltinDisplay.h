// SPDX-License-Identifier: BSD-2-Clause-Patent
// Finds the tablet's own panel among the online displays, also while an external one is the main display or the mirror
// master. Shared by OPDTouchControl, OPDKeyboard and the OPDUnlock plugin; the Swift side uses OPDBuiltinDisplay.swift.
#pragma once

#include <CoreGraphics/CoreGraphics.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <vector>
#include "Opd2515OrientProto.h"

namespace opd_display {

// Pixel sizes of every mode of the display, the HiDPI ones included.
inline std::vector<opd2515_orient::DisplayPixelSize> displayModePixelSizes(CGDirectDisplayID display) {
    std::vector<opd2515_orient::DisplayPixelSize> out;
    const void *keys[] = { kCGDisplayShowDuplicateLowResolutionModes };
    const void *values[] = { kCFBooleanTrue };
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1,
                                                 &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(display, options);
    if (options) CFRelease(options);
    if (!modes) return out;
    const CFIndex count = CFArrayGetCount(modes);
    out.reserve(static_cast<size_t>(count));
    for (CFIndex i = 0; i < count; ++i) {
        CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        out.push_back({ static_cast<uint32_t>(CGDisplayModeGetPixelWidth(mode)),
                        static_cast<uint32_t>(CGDisplayModeGetPixelHeight(mode)) });
    }
    CFRelease(modes);
    return out;
}

inline std::vector<opd2515_orient::OnlineDisplayInfo> collectOnlineDisplays() {
    std::vector<opd2515_orient::OnlineDisplayInfo> out;
    CGDirectDisplayID ids[16] = {};
    uint32_t count = 0u;
    if (CGGetOnlineDisplayList(16u, ids, &count) != kCGErrorSuccess || count == 0u) return out;
    const CGDirectDisplayID mainId = CGMainDisplayID();
    out.reserve(count);
    for (uint32_t i = 0u; i < count; ++i) {
        const CGDirectDisplayID d = ids[i];
        opd2515_orient::OnlineDisplayInfo info = {};
        info.displayId        = static_cast<uint32_t>(d);
        info.isBuiltin        = CGDisplayIsBuiltin(d) ? true : false;
        info.isMain           = (d == mainId);
        info.isInMirrorSet    = CGDisplayIsInMirrorSet(d) ? true : false;
        info.mirrorsDisplayId = static_cast<uint32_t>(CGDisplayMirrorsDisplay(d));
        info.rotationDeg      = opd2515_orient::normalizeDisplayRotDeg(static_cast<int32_t>(llround(CGDisplayRotation(d))));

        uint32_t curW = static_cast<uint32_t>(CGDisplayPixelsWide(d));
        uint32_t curH = static_cast<uint32_t>(CGDisplayPixelsHigh(d));
        if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(d)) {
            const size_t pw = CGDisplayModeGetPixelWidth(mode);
            const size_t ph = CGDisplayModeGetPixelHeight(mode);
            if (pw > 0u && ph > 0u) {
                curW = static_cast<uint32_t>(pw);
                curH = static_cast<uint32_t>(ph);
            }
            CGDisplayModeRelease(mode);
        }
        const auto modes = displayModePixelSizes(d);
        opd2515_orient::resolveNativeDisplayDims(modes.data(), modes.size(), curW, curH, info.rotationDeg,
                                                 &info.nativeWidth, &info.nativeHeight);
        out.push_back(info);
    }
    return out;
}

inline CGDirectDisplayID builtinDisplayIn(const std::vector<opd2515_orient::OnlineDisplayInfo> &displays) {
    return static_cast<CGDirectDisplayID>(opd2515_orient::selectBuiltinDisplayId(
        displays.data(), displays.size(), static_cast<uint32_t>(CGMainDisplayID())));
}

inline CGDirectDisplayID resolveBuiltinDisplayID() {
    // The only display needs no comparison, so a touch without an external display costs one call.
    CGDirectDisplayID ids[2] = {};
    uint32_t count = 0u;
    if (CGGetOnlineDisplayList(2u, ids, &count) == kCGErrorSuccess && count == 1u) return ids[0];
    return builtinDisplayIn(collectOnlineDisplays());
}

} // namespace opd_display
