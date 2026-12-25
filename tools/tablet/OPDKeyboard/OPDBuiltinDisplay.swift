// SPDX-License-Identifier: BSD-2-Clause-Patent
// Finds the tablet's own panel among the online displays. The keyboard, touch positions and rotation belong to it, also
// while an external display is the main one. The ObjC++ side uses OPDBuiltinDisplay.h.

import AppKit

/// Resolves the built-in OPD2515 tablet OLED `CGDirectDisplayID` via `CGGetOnlineDisplayList`
/// (including when an external DP/HDMI monitor is Main Display or Mirror Master).
func opdResolveBuiltinDisplayID() -> CGDirectDisplayID {
    var ids = [CGDirectDisplayID](repeating: kCGNullDirectDisplay, count: 16)
    var count: UInt32 = 0
    guard CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count) == .success, count > 0 else {
        return CGMainDisplayID()
    }
    if count == 1 { return ids[0] }
    let mainID = CGMainDisplayID()
    var descs: [OPDDisplayDescriptor] = []
    descs.reserveCapacity(Int(count))
    for i in 0..<Int(count) {
        let d = ids[i]
        let rot = opdNormalizeRotationDeg(Int(CGDisplayRotation(d).rounded()))
        var curW = Int(CGDisplayPixelsWide(d))
        var curH = Int(CGDisplayPixelsHigh(d))
        if let mode = CGDisplayCopyDisplayMode(d) {
            if mode.pixelWidth > 0 && mode.pixelHeight > 0 {
                curW = mode.pixelWidth
                curH = mode.pixelHeight
            }
        }
        let options = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue as Any] as CFDictionary
        let modes = CGDisplayCopyAllDisplayModes(d, options) as? [CGDisplayMode] ?? []
        let native = opdNativeDisplaySize(
            modes: modes.map { ($0.pixelWidth, $0.pixelHeight) }, current: (curW, curH), rotationDeg: rot
        )
        descs.append(OPDDisplayDescriptor(
            id: d,
            isBuiltin: CGDisplayIsBuiltin(d) != 0,
            isMain: d == mainID,
            isInMirrorSet: CGDisplayIsInMirrorSet(d) != 0,
            rotationDeg: rot,
            nativeWidth: native.width,
            nativeHeight: native.height,
            frame: .zero,
            visibleFrame: .zero
        ))
    }
    if let picked = opdSelectBuiltinDisplay(descs) {
        return CGDirectDisplayID(picked.id)
    }
    return mainID
}

/// The `NSScreen` of the built-in OPD2515 tablet display, or of the display it mirrors: a mirrored panel has none.
@MainActor
func opdBuiltinNSScreen() -> NSScreen? {
    // The keyboard asks on every key press; the only screen needs no lookup.
    if NSScreen.screens.count == 1 { return NSScreen.screens.first }
    let targetID = opdResolveBuiltinDisplayID()
    if let match = NSScreen.screens.first(where: {
        ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == targetID
    }) {
        return match
    }
    return NSScreen.screens.first ?? NSScreen.main
}
