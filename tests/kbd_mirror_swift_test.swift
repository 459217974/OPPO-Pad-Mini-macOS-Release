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
    nonisolated(unsafe) var primary = NSRect.zero
    nonisolated(unsafe) var secondary = NSRect.zero

    nonisolated func setTouchMode(_ newMode: UInt32) { calls += 1 }
    nonisolated func sendKeyStateMods(_ mods: UInt8, keys: UnsafePointer<UInt8>?, count: UInt32) -> Bool { calls += 1; return true }
    nonisolated func sendConsumerTap(_ usage: UInt16) -> Bool { calls += 1; return true }
    nonisolated func clearAllKeys() -> Bool { calls += 1; return true }
    nonisolated func syncLogicalPanelFrame(_ p: NSRect, inScreenFrame s: NSRect, rotationDeg: Int32) -> Bool {
        calls += 1
        primary = p
        return true
    }
    nonisolated func syncSecondaryLogicalPanelFrame(_ p: NSRect, inScreenFrame s: NSRect, rotationDeg: Int32) -> Bool {
        calls += 1
        secondary = p
        return true
    }
    nonisolated func clearDirectTouchRect() -> Bool {
        calls += 1
        primary = .zero
        secondary = .zero
        return true
    }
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

    static func checkSplitForm(_ kbd: OPDKeyboardController) {
        let frame = kbd.currentPanelFrame
        let gap = NSRect(x: frame.midX - 1, y: frame.midY - 1, width: 2, height: 2)
        check(kbd.bottomKeyboardFrame(over: frame)?.maxY == frame.maxY, "split keyboard covers the form")
        check(kbd.bottomKeyboardFrame(over: gap) == nil, "the center gap stays open")

        guard var status = OPDKeyboardStatus.decode(kbd.currentStatus.encoded()), status.frames.count == 2 else {
            check(false, "split keyboard reports both sides")
            return
        }
        let left = status.frames[0].rect, right = status.frames[1].rect
        let hid = RecordingHID()
        let mirror = OPDKeyboardController(bridge: hid)
        var sent: [String] = []
        mirror.beginMirroring { sent.append($0) }
        defer { mirror.endMirroring() }
        func apply(_ frames: [NSRect]) {
            status.frames = frames.map { .init($0) }
            mirror.applyMirroredStatus(status)
        }
        apply([left, right, gap])
        check(mirror.bottomKeyboardFrame(over: left) == left, "left side covers the form")
        check(mirror.bottomKeyboardFrame(over: right) == right, "right side covers the form")
        check(mirror.bottomKeyboardFrame(over: gap) == nil, "a popover in the gap is not a keyboard")
        for invalid in [[left], [right, left], [left, left], [left.offsetBy(dx: 1, dy: 0), right]] {
            apply(invalid)
            check(mirror.bottomKeyboardFrame(over: frame) == nil, "ignore stale or incomplete geometry")
        }
        status.isVisible = false
        apply([left, right])
        check(mirror.bottomKeyboardFrame(over: frame) == nil, "hidden keyboard")
        status.isVisible = true
        status.presentationMode = OPDKeyboardPresentationMode.floating.rawValue
        apply([frame])
        check(mirror.bottomKeyboardFrame(over: frame) == nil, "floating keyboard")
        check(sent == ["status:publish"] && hid.calls == 0, "reading form geometry has no side effects")
    }

    // --capsule orders nonactivating panels on the current desktop. The driver stays disconnected.
    static func checkCapsule() {
        let hid = RecordingHID()
        let kbd = OPDKeyboardController(bridge: hid)
        kbd.windowAvoidanceEnabled = false
        kbd.keySoundEnabled = false
        kbd.presentationMode = .docked
        kbd.showEdgeCapsule = false
        kbd.start()
        defer { kbd.stop() }

        func checkHidden(_ reason: String) {
            let frames = NSApp.windows.filter { $0.isVisible && $0.frame.size == NSSize(width: 48, height: 48) }
            check(!kbd.isVisible && frames.count == 1, "\(reason): one visible capsule")
            check(hid.primary == frames.first?.frame && hid.secondary == .zero,
                  "\(reason): only the capsule accepts direct touches")
        }

        kbd.show(animated: false)
        kbd.showEdgeCapsule = true
        check(hid.primary == kbd.currentPanelFrame, "the open keyboard keeps its zone")
        kbd.hide(animated: false, manual: true)
        checkHidden("enabled while open")
        kbd.showEdgeCapsule = false
        check(hid.primary == .zero && hid.secondary == .zero, "disabling clears both zones")
        kbd.showEdgeCapsule = true
        checkHidden("enabled while hidden")
        kbd.presentationMode = .split
        kbd.show(animated: false)
        check(!hid.primary.isEmpty && !hid.secondary.isEmpty, "both wings accept direct touches")
        checkSplitForm(kbd)
        kbd.hide(animated: false)
        checkHidden("split keyboard dismissed")
        kbd.hide(animated: false)
        checkHidden("already hidden")
        kbd.presentationMode = .docked
        kbd.show(animated: false)
        kbd.onVisibilityChanged = { [weak kbd] visible in
            if !visible { kbd?.show(animated: false) }
        }
        kbd.hide(animated: false)
        kbd.onVisibilityChanged = nil
        check(kbd.bottomKeyboardFrame(over: kbd.currentPanelFrame) == kbd.currentPanelFrame && hid.primary == kbd.currentPanelFrame,
              "a show from the visibility callback keeps its panel and zone")
        kbd.hide(animated: false)
        kbd.stop()
        check(hid.primary == .zero && hid.secondary == .zero, "stopping clears both zones")
        kbd.start()
        kbd.show(animated: false)
        kbd.stop()
        check(!kbd.isVisible && hid.primary == .zero && hid.secondary == .zero,
              "stopping with the keyboard open leaves no zone")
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

        if CommandLine.arguments.contains("--capsule") { checkCapsule() }
        if failures > 0 { exit(1) }
        print("PASS: kbd_mirror_swift_test")
    }
}
