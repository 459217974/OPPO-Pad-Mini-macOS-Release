// SPDX-License-Identifier: BSD-2-Clause-Patent
// Drives the virtual keyboard while the stock macOS lock screen or login window is up.
//
// Inputs come from public session state (CGSession dictionary, Secure Event Input, event
// timestamps) and the touch screen HID edge. Key presses travel through the keyboard HID device
// straight to loginwindow; nothing here reads, stores or logs them.

import AppKit
import Carbon

@MainActor
final class OPDLockScreenCoordinator {
    private weak var keyboard: OPDKeyboardController?
    private let isOPDUnlockActive: () -> Bool

    private let isLoginWindow: Bool
    private let isLocked: () -> Bool
    private let bridge: any OPDKeyboardHID
    private var policy = OPDLockScreenKeyboardPolicy()
    private var presses = OPDLockScreenPressLog()
    private var applied = OPDLockScreenDecision.inactive
    private var isDisplayAwake = true
    private var timer: Timer?
    private var workspaceObservers: [NSObjectProtocol] = []

    /// The timer runs only while the lock screen is up and the display is lit.
    private static let pollInterval: TimeInterval = 0.2

    init(
        keyboard: OPDKeyboardController,
        bridge: any OPDKeyboardHID,
        isLoginWindow: Bool,
        isOPDUnlockActive: @escaping () -> Bool
    ) {
        self.keyboard = keyboard
        self.bridge = bridge
        self.isLoginWindow = isLoginWindow
        // A login window behind an active user session must stay idle.
        self.isLocked = isLoginWindow ? { Self.isSessionOnConsole() } : { Self.isSessionLockedOnConsole() }
        self.isOPDUnlockActive = isOPDUnlockActive
    }

    func start() {
        let center = NSWorkspace.shared.notificationCenter
        workspaceObservers.append(center.addObserver(
            forName: NSWorkspace.screensDidSleepNotification, object: nil, queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated { self?.setDisplayAwake(false) }
        })
        workspaceObservers.append(center.addObserver(
            forName: NSWorkspace.screensDidWakeNotification, object: nil, queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated { self?.setDisplayAwake(true) }
        })
        isDisplayAwake = CGDisplayIsAsleep(CGMainDisplayID()) == 0
        // Covers launchd restarting this process while the screen is locked.
        refresh()
        if !applied.isRaised { restoreTrackpadMode() }
    }

    func stop() {
        timer?.invalidate()
        timer = nil
        for o in workspaceObservers { NSWorkspace.shared.notificationCenter.removeObserver(o) }
        workspaceObservers.removeAll()
        apply(.inactive)
    }

    // MARK: - Events

    /// Lock state may have changed.
    func refresh() {
        let inputs = OPDLockScreenInputs(
            isLocked: isLocked(),
            isSecureInput: IsSecureEventInputEnabled(),
            isOPDUnlockActive: isOPDUnlockActive(),
            isSilencedByHardwareKeyboard: (keyboard?.silenceOnExternalKeyboard ?? false) && bridge.hasExternalHardwareKeyboard,
            isDisplayAwake: isDisplayAwake
        )
        if inputs.isLocked, !applied.isRaised { presses.ignoreClicks(before: CACurrentMediaTime()) }
        noteClickIfAny(isLocked: inputs.isLocked)
        let decision = policy.evaluate(inputs)
        apply(decision)
        updateTimer(needed: decision.isRaised && isDisplayAwake)
    }

    func noteTouch(_ touch: OPDLockScreenTouch) {
        guard applied.isRaised else { return }
        presses.noteTouch(touch, at: CACurrentMediaTime(), isKeyboardVisible: applied.isVisible)
        switch touch {
        case .firstDown(let normalized):
            let (point, screen) = Self.locate(normalized)
            notePress(at: point, in: screen, source: "touch")
            refresh()
        case .extraDown(let normalized):
            let (point, screen) = Self.locate(normalized)
            let wasRequested = policy.isRequested
            policy.noteExtraTouch(at: point, in: screen)
            if policy.isRequested != wasRequested { opdKbdPerfLog("[kbd-lock] extra touch keyboard=1") }
            refresh()
        case .lastUp:
            break
        }
    }

    func noteManualDismiss() {
        guard applied.isRaised else { return }
        policy.noteManualDismiss()
        refresh()
    }

    func toggleRequested() {
        guard applied.isRaised else { return }
        policy.noteToggle(isVisible: presses.wasVisibleBeforeToggle(at: CACurrentMediaTime(), isVisible: applied.isVisible))
        refresh()
    }

    // MARK: - Internals

    private func setDisplayAwake(_ awake: Bool) {
        isDisplayAwake = awake
        presses.noteDisplayChange(at: CACurrentMediaTime())
        // Not on waking: the finger that woke the display would count as a new touch.
        if !awake {
            bridge.forgetTouches()
            keyboard?.releaseAllKeys()
        }
        refresh()
    }

    /// Mouse and trackpad-mode clicks do not reach the touch screen HID edge, and global event
    /// monitors are silent under Secure Event Input, so clicks are read from their timestamp.
    private func noteClickIfAny(isLocked: Bool) {
        guard isLocked, isDisplayAwake else { return }
        let now = CACurrentMediaTime()
        let clickTime = now - CGEventSource.secondsSinceLastEventType(.combinedSessionState, eventType: .leftMouseDown)
        guard presses.acceptClick(at: clickTime) else { return }
        guard bridge.isTouchScreenReadable else {
            // The click may come from a finger, and then the pointer is not where the finger is.
            if !policy.isRequested { opdKbdPerfLog("[kbd-lock] click without touch screen keyboard=1") }
            policy.noteUnlocatedPress()
            return
        }
        let point = NSEvent.mouseLocation
        guard let screen = NSScreen.screens.first(where: { NSMouseInRect(point, $0.frame, false) }) ?? NSScreen.screens.first
        else { return }
        notePress(at: point, in: screen.frame, source: "click")
    }

    /// Touches land on the built-in display, also while an external one is the main display.
    private static func locate(_ normalized: CGPoint) -> (point: CGPoint, screen: CGRect) {
        func id(_ screen: NSScreen) -> CGDirectDisplayID {
            (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value ?? CGMainDisplayID()
        }
        func rotation(_ display: CGDirectDisplayID) -> Int { Int(CGDisplayRotation(display).rounded()) }
        let screen = NSScreen.screens.first { CGDisplayIsBuiltin(id($0)) != 0 } ?? NSScreen.screens.first
        let frame = screen?.frame ?? CGDisplayBounds(CGMainDisplayID())
        let point = OPDLockScreenPlacement.touchPoint(
            normalized, mainRotation: rotation(CGMainDisplayID()),
            rotation: rotation(screen.map(id) ?? CGMainDisplayID()), in: frame)
        return (point, frame)
    }

    private func notePress(at point: NSPoint, in screen: CGRect, source: String) {
        guard let keyboard else { return }
        let ownsPlace = presses.keyboardOwnsItsPlace(at: CACurrentMediaTime(), isVisible: keyboard.isVisible)
        let frame = ownsPlace ? keyboard.currentPanelFrame : nil
        policy.noteUserTouch(at: point, in: screen, keyboard: frame)
        // Positions on the keyboard would tell the keys of a password, so they are never logged.
        if !OPDLockScreenPlacement.isOnKeyboard(point, keyboard: frame) {
            opdKbdPerfLog(String(format: "[kbd-lock] %@ at (%.0f,%.0f) of %.0fx%.0f keyboard=%d", source,
                                 point.x, point.y, screen.width, screen.height, policy.isRequested ? 1 : 0))
        }
    }

    private func updateTimer(needed: Bool) {
        if !needed {
            timer?.invalidate()
            timer = nil
        } else if timer == nil {
            let t = Timer(timeInterval: Self.pollInterval, repeats: true) { [weak self] _ in
                MainActor.assumeIsolated { self?.refresh() }
            }
            t.tolerance = Self.pollInterval / 2
            RunLoop.main.add(t, forMode: .common)
            timer = t
        }
    }

    private func apply(_ decision: OPDLockScreenDecision) {
        guard decision != applied, let keyboard else { return }
        let previous = applied
        applied = decision
        if decision.isRaised && !previous.isRaised {
            useTouchMode()
            let ok = keyboard.enterLockScreen()
            opdKbdPerfLog("[kbd-lock] native lock screen: keyboard raised=\(ok ? 1 : 0)")
        }
        if decision.isVisible != previous.isVisible {
            if decision.isVisible {
                keyboard.show(animated: true)
            } else {
                presses.noteKeyboardHidden(at: CACurrentMediaTime())
                keyboard.hide(animated: decision.isRaised && isDisplayAwake, manual: false)
            }
        }
        if !decision.isRaised && previous.isRaised {
            presses = OPDLockScreenPressLog()
            keyboard.leaveLockScreen()
            restoreTrackpadMode()
            opdKbdPerfLog("[kbd-lock] native lock screen: keyboard lowered")
        }
    }

    // Trackpad mode without tap-to-click leaves no way to reach the password field, so the lock
    // screen always takes direct touches. The flag survives a restart of this process.
    private static let trackpadModeKey = "KbdLockScreenRestoreTrackpadMode"
    private static let touchMode: UInt32 = 1
    private static let trackpadMode: UInt32 = 4

    private func useTouchMode() {
        guard bridge.mode == Self.trackpadMode else { return }
        // The login window runs as another user and ends at login, so it has nothing to restore.
        if !isLoginWindow { UserDefaults.standard.set(true, forKey: Self.trackpadModeKey) }
        bridge.setTouchMode(Self.touchMode)
    }

    private func restoreTrackpadMode() {
        guard UserDefaults.standard.bool(forKey: Self.trackpadModeKey) else { return }
        UserDefaults.standard.removeObject(forKey: Self.trackpadModeKey)
        if bridge.mode == Self.touchMode { bridge.setTouchMode(Self.trackpadMode) }
    }

    private static func isSessionOnConsole(_ dict: [String: Any]? = CGSessionCopyCurrentDictionary() as? [String: Any]) -> Bool {
        (dict?[kCGSessionOnConsoleKey as String] as? NSNumber)?.boolValue ?? true
    }

    private static func isSessionLockedOnConsole() -> Bool {
        guard let dict = CGSessionCopyCurrentDictionary() as? [String: Any] else { return false }
        let locked = (dict["CGSSessionScreenIsLocked"] as? NSNumber)?.boolValue ?? false
        return locked && isSessionOnConsole(dict)
    }
}
