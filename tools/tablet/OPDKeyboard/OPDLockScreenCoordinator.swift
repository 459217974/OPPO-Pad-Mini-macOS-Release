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
    private var applied = OPDLockScreenDecision.inactive
    private var isDisplayAwake = true
    private var timer: Timer?
    private var workspaceObservers: [NSObjectProtocol] = []

    /// Pointer clicks older than this belong to the desktop or to waking the display.
    private var clicksCountAfter: CFTimeInterval = 0
    /// Last time a finger went down or the last one went up.
    private var lastTouchTime: CFTimeInterval = 0
    private var isTouching = false
    private var lastTouchDown: (time: CFTimeInterval, wasVisible: Bool) = (0, false)

    /// The timer runs only while the lock screen is up and the display is lit.
    private static let pollInterval: TimeInterval = 0.2
    /// Fingers also produce synthesized clicks at a stale position, some only after they lift.
    private static let touchClickWindow: CFTimeInterval = 0.5
    /// The driver reports a five-finger tap after the fingers have lifted.
    private static let toggleGestureWindow: CFTimeInterval = 1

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
        if inputs.isLocked, !applied.isRaised { clicksCountAfter = CACurrentMediaTime() }
        noteClickIfAny(isLocked: inputs.isLocked)
        let decision = policy.evaluate(inputs)
        apply(decision)
        updateTimer(needed: decision.isRaised && isDisplayAwake)
    }

    /// The first finger went down at `point`, in screen coordinates of the current orientation.
    func noteTouch(at point: NSPoint) {
        guard applied.isRaised else { return }
        lastTouchTime = CACurrentMediaTime()
        isTouching = true
        lastTouchDown = (lastTouchTime, applied.isVisible)
        notePress(at: point, source: "touch")
        refresh()
    }

    /// The last finger went up. Fingers that land together end here without a `noteTouch`.
    func noteTouchEnded() {
        isTouching = false
        lastTouchTime = CACurrentMediaTime()
    }

    func noteManualDismiss() {
        guard applied.isRaised else { return }
        policy.noteManualDismiss()
        refresh()
    }

    func toggleRequested() {
        guard applied.isRaised else { return }
        let isSameGesture = CACurrentMediaTime() - lastTouchDown.time < Self.toggleGestureWindow
        policy.noteToggle(isVisible: isSameGesture ? lastTouchDown.wasVisible : applied.isVisible)
        refresh()
    }

    // MARK: - Internals

    private func setDisplayAwake(_ awake: Bool) {
        isDisplayAwake = awake
        clicksCountAfter = CACurrentMediaTime()
        refresh()
    }

    /// Mouse and trackpad-mode clicks do not reach the touch screen HID edge, and global event
    /// monitors are silent under Secure Event Input, so clicks are read from their timestamp.
    private func noteClickIfAny(isLocked: Bool) {
        guard isLocked, isDisplayAwake else { return }
        let now = CACurrentMediaTime()
        let clickTime = now - CGEventSource.secondsSinceLastEventType(.combinedSessionState, eventType: .leftMouseDown)
        guard clickTime > clicksCountAfter + 0.02 else { return }
        clicksCountAfter = clickTime
        guard !isTouching, abs(clickTime - lastTouchTime) > Self.touchClickWindow else { return }
        notePress(at: NSEvent.mouseLocation, source: "click")
    }

    private func notePress(at point: NSPoint, source: String) {
        guard let keyboard, let screen = (NSScreen.screens.first ?? NSScreen.main)?.frame else { return }
        let frame = keyboard.isVisible ? keyboard.currentPanelFrame : nil
        policy.noteUserTouch(at: point, in: screen, keyboard: frame)
        // Positions on the keyboard would tell the keys of a password, so they are never logged.
        if frame?.contains(point) != true {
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
                keyboard.hide(animated: decision.isRaised && isDisplayAwake, manual: false)
            }
        }
        if !decision.isRaised && previous.isRaised {
            isTouching = false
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
