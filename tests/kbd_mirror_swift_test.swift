// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDKeyboardController while it mirrors the standalone keyboard: it forwards
// requests, follows reported state without echoing it, and never draws or touches the driver.

import AppKit

@MainActor
private final class RecordingHID: OPDKeyboardHID {
    nonisolated let mode: UInt32 = 1
    nonisolated let hasExternalHardwareKeyboard = false
    nonisolated(unsafe) var onTouchScreenEdge: ((Bool, Double, Double, Bool) -> Void)?
    nonisolated(unsafe) var onExtraTouchDown: ((Double, Double) -> Void)?
    nonisolated let isTouchScreenReadable = true
    nonisolated let isTouchScreenTouched = false
    nonisolated func forgetTouches() { calls += 1 }
    nonisolated(unsafe) var calls = 0

    nonisolated func setTouchMode(_ newMode: UInt32) { calls += 1 }
    nonisolated func sendKeyStateMods(_ mods: UInt8, keys: UnsafePointer<UInt8>?, count: UInt32) -> Bool { calls += 1; return true }
    nonisolated func sendConsumerTap(_ usage: UInt16) -> Bool { calls += 1; return true }
    nonisolated func clearAllKeys() -> Bool { calls += 1; return true }
    nonisolated func syncLogicalPanelFrame(_ p: NSRect, inScreenFrame s: NSRect, rotationDeg: Int32) -> Bool { calls += 1; return true }
    nonisolated func syncSecondaryLogicalPanelFrame(_ p: NSRect, inScreenFrame s: NSRect, rotationDeg: Int32) -> Bool { calls += 1; return true }
    nonisolated func clearDirectTouchRect() -> Bool { calls += 1; return true }
}

@available(macOS 26.0, *)
@main
@MainActor
struct KeyboardMirrorTest {
    static var failures = 0

    static func check(_ cond: Bool, _ msg: String, line: UInt = #line) {
        if !cond {
            fputs("FAIL [line \(line)]: \(msg)\n", stderr)
            failures += 1
        }
    }

    static func main() {
        let domain = ProcessInfo.processInfo.processName
        UserDefaults.standard.removePersistentDomain(forName: domain)
        defer { UserDefaults.standard.removePersistentDomain(forName: domain) }
        NSApplication.shared.setActivationPolicy(.prohibited)

        let hid = RecordingHID()
        let kbd = OPDKeyboardController(bridge: hid)
        var sent: [String] = []
        var visibility: [Bool] = []
        kbd.onVisibilityChanged = { visibility.append($0) }
        hid.calls = 0
        check(!kbd.keyFlickEnabled && !kbd.longPressVariantsEnabled && !kbd.spaceCursorEnabled
              && !kbd.slideToChangeKeyEnabled && !kbd.backspaceSwipeEnabled, "touch gestures are off by default")
        check(!kbd.textSessionSignalEnabled, "the focus helper is off by default")

        kbd.beginMirroring { sent.append($0) }
        check(sent == ["status:publish"], "asks for the current state: \(sent)")

        sent = []
        kbd.toggle()
        check(sent == ["show"] && !kbd.isVisible, "visibility follows the report, not the request: \(sent)")

        sent = []
        kbd.keySoundEnabled = false
        kbd.presentationMode = .split
        kbd.landscapeLayoutStyle = .pro
        kbd.themeMode = .system
        kbd.themeMode = .dark
        kbd.showEdgeCapsule = true
        kbd.keyFlickEnabled = true
        kbd.longPressVariantsEnabled = true
        kbd.spaceCursorEnabled = true
        kbd.slideToChangeKeyEnabled = true
        kbd.backspaceSwipeEnabled = true
        kbd.textSessionSignalEnabled = true
        kbd.windowAvoidanceEnabled = false
        kbd.customShortcuts = [OPDCustomShortcut.presets[3], OPDCustomShortcut.presets[4], OPDCustomShortcut.presets[5]]
        check(sent == ["sound:off", "split", "landscape:pro", "theme:auto", "theme:dark", "capsule:on",
                       "flick:on", "variants:on", "spacecursor:on", "slidekey:on", "backspaceswipe:on", "textsession:on", "avoidwindow:off",
                       "shortcuts:reload,back,forward"],
              "settings go out as commands: \(sent)")

        sent = []
        let status = OPDKeyboardStatus(
            isVisible: true, frames: [.init(CGRect(x: 0, y: 0, width: 600, height: 300))], isAccessibilityTrusted: true,
            presentationMode: 0, landscapeLayoutStyle: 0, themeMode: 1, showEdgeCapsule: false, autoPopupEnabled: false,
            doubleTapToShowEnabled: false, silenceOnExternalKeyboard: false, keySoundEnabled: true, dynamicHitBiasEnabled: true, keyFlickEnabled: false,
            longPressVariantsEnabled: true, spaceCursorEnabled: false, slideToChangeKeyEnabled: false, backspaceSwipeEnabled: false, textSessionSignalEnabled: false, windowAvoidanceEnabled: true,
            customShortcuts: ["quit", "unknown"])
        kbd.applyMirroredStatus(status)
        check(sent.isEmpty, "reported settings are not sent back: \(sent)")
        check(kbd.presentationMode == .docked && kbd.themeMode == .light && kbd.keySoundEnabled && !kbd.autoPopupEnabled
              && kbd.dynamicHitBiasEnabled && !kbd.keyFlickEnabled && kbd.longPressVariantsEnabled && !kbd.spaceCursorEnabled
              && !kbd.slideToChangeKeyEnabled && !kbd.backspaceSwipeEnabled
              && !kbd.textSessionSignalEnabled && kbd.windowAvoidanceEnabled, "settings follow the report")
        check(kbd.customShortcuts.map(\.id) == ["reload", "back", "forward"], "unknown shortcut slots are ignored")
        check(kbd.isVisible && visibility == [true] && kbd.isAccessibilityTrusted, "state follows the report")
        check(kbd.containsScreenPoint(NSPoint(x: 10, y: 10)) && !kbd.containsScreenPoint(NSPoint(x: 10, y: 400)), "reported frames")

        kbd.toggle()
        kbd.hide(animated: false, manual: false)
        check(sent == ["hide", "hide:auto"], "hide requests: \(sent)")

        kbd.stop()
        check(hid.calls == 0, "the driver belongs to the standalone keyboard: \(hid.calls) calls")
        check(!NSApp.windows.contains(where: \.isVisible), "no window appears")

        kbd.endMirroring()
        check(!kbd.isVisible && visibility == [true, false], "nothing is shown once the standalone keyboard is gone")
        sent = []
        kbd.keySoundEnabled = false
        kbd.applyMirroredStatus(status)
        check(sent.isEmpty && !kbd.isVisible, "a late report has no effect")

        let relaunched = OPDKeyboardController(bridge: hid)
        check(!relaunched.keyFlickEnabled && relaunched.longPressVariantsEnabled && !relaunched.spaceCursorEnabled,
              "touch gesture settings survive a relaunch")

        if failures > 0 { exit(1) }
        print("PASS: kbd_mirror_swift_test")
    }
}
