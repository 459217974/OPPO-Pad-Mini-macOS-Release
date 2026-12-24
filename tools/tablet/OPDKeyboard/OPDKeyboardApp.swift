// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone virtual keyboard. launchd starts one instance in the login window and one in each
// user session (org.unixnu.opd-keyboard.plist). Settings live in OPDTouchControl.

import AppKit
import Darwin

extension OPDKeyboardHIDDevice: OPDKeyboardHID {}

@available(macOS 26.0, *)
@MainActor
final class OPDKeyboardAppDelegate: NSObject, NSApplicationDelegate {
    private let hid = OPDKeyboardHIDDevice()
    private let lease = OPDKeyboardLease.defaultPath().map(OPDKeyboardLease.init(path:))
    private let unlockStatus = OPDUnlockStatus()
    private var keyboard: OPDKeyboardController?
    private var focus: OPDFocusMonitor?
    private var coordinator: OPDLockScreenCoordinator?
    private var terminationSignal: DispatchSourceSignal?

    private let isLoginWindow = OPDKeyboardRemote.isLoginWindowUser(geteuid())

    /// OPDUnlock draws its own keyboard at once; the delay keeps this one out of its transition.
    private static let unlockScreenStartDelay: TimeInterval = 3.5
    private static let unusableLeaseRetryDelay: TimeInterval = 30

    func applicationDidFinishLaunching(_ notification: Notification) {
        // launchd stops this app with SIGTERM; the driver must not keep a touch zone behind.
        signal(SIGTERM, SIG_IGN)
        let source = DispatchSource.makeSignalSource(signal: SIGTERM, queue: .main)
        source.setEventHandler { NSApp.terminate(nil) }
        source.resume()
        terminationSignal = source

        opdKbdPerfLog("[kbd-app] launched euid=\(geteuid()) loginwindow=\(isLoginWindow ? 1 : 0)")
        takeKeyboard()
    }

    func applicationWillTerminate(_ notification: Notification) {
        coordinator?.stop()
        focus?.stop()
        keyboard?.stop()
        hid.stop()
    }

    // MARK: - Ownership

    private func takeKeyboard() {
        switch lease?.tryAcquire() ?? .unavailable {
        case .acquired:
            startKeyboard()
        case .held:
            opdKbdPerfLog("[kbd-app] waiting for the current keyboard to step aside")
            lease?.acquireInBackground { [weak self] acquired in
                MainActor.assumeIsolated {
                    if acquired { self?.startKeyboard() } else { self?.retryLater() }
                }
            }
            requestYield(nextDelay: 2)
        case .unavailable:
            // OPDTouchControl draws the keyboard in this case.
            retryLater()
        }
    }

    private func retryLater() {
        opdKbdPerfLog("[kbd-app] lock file unusable, retrying")
        DispatchQueue.main.asyncAfter(deadline: .now() + Self.unusableLeaseRetryDelay) { [weak self] in
            self?.takeKeyboard()
        }
    }

    /// Repeats with growing pauses: the holder may still be launching and miss the first request.
    private func requestYield(nextDelay: TimeInterval) {
        guard keyboard == nil else { return }
        OPDKeyboardRemote.post(OPDKeyboardLease.yieldNotification)
        DispatchQueue.main.asyncAfter(deadline: .now() + nextDelay) { [weak self] in
            self?.requestYield(nextDelay: min(nextDelay * 2, 60))
        }
    }

    // MARK: - Keyboard

    private func startKeyboard() {
        guard keyboard == nil else { return }
        if !isLoginWindow { OPDKeyboardSettingsImport.runIfNeeded() }

        let kbd = OPDKeyboardController(bridge: hid)
        let focus = OPDFocusMonitor(keyboard: kbd, bridge: hid)
        kbd.focusMonitor = focus
        keyboard = kbd
        self.focus = focus
        kbd.onManualDismiss = { [weak self] in
            self?.focus?.noteManualDismiss()
            self?.coordinator?.noteManualDismiss()
        }
        kbd.onAutoPopupSettingChanged = { [weak focus] _ in focus?.refreshSettingAndTrust() }

        hid.onToggleKeyboardRequested = { [weak self] in
            // A session behind another one sees the same gesture.
            guard OPDKeyboardRemote.isOnConsole(OPDKeyboardRemote.currentSession) else { return }
            self?.beginKeyboard()
            self?.keyboard?.toggle()
        }
        hid.onExternalKeyboardChanged = { [weak self] connected in
            guard let kbd = self?.keyboard else { return }
            kbd.notifyExternalKeyboardChanged(connected)
            if connected && kbd.silenceOnExternalKeyboard && kbd.isVisible {
                kbd.hide(animated: true, manual: false)
            }
        }
        hid.start()

        if isLoginWindow {
            unlockStatus.refresh(waitsForDaemon: true) { [weak self] in
                guard let self else { return }
                let delay = self.unlockStatus.isActive ? Self.unlockScreenStartDelay : 0
                DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
                    guard let self else { return }
                    self.beginKeyboard()
                    // The stock login window has no keyboard of its own.
                    if !self.unlockStatus.isActive { self.startCoordinator() }
                }
            }
        } else {
            kbd.onStatusChanged = { status in
                OPDKeyboardRemote.post(OPDKeyboardRemote.statusNotification, status.encoded())
            }
            focus.onScreenLockedDetected = { [weak self] in
                OPDKeyboardRemote.post(OPDKeyboardRemote.screenLockedNotification)
                self?.screenLockChanged()
            }
            observeSession()
            beginKeyboard()
            unlockStatus.refresh { [weak self] in self?.startCoordinator() }
        }
    }

    private func beginKeyboard() {
        keyboard?.start()
        focus?.start()
    }

    private func startCoordinator() {
        guard coordinator == nil, let keyboard, let focus else { return }
        let c = OPDLockScreenCoordinator(
            keyboard: keyboard,
            bridge: hid,
            isLoginWindow: isLoginWindow,
            isOPDUnlockActive: { [unlockStatus] in unlockStatus.isActive }
        )
        coordinator = c
        focus.onLockScreenTouch = { [weak c] point in
            if let point { c?.noteTouch(at: point) } else { c?.noteTouchEnded() }
        }
        keyboard.onLockScreenToggle = { [weak c] in c?.toggleRequested() }
        c.start()
    }

    // MARK: - Session

    private func observeSession() {
        for name in ["com.apple.screenIsLocked", "com.apple.screenIsUnlocked"] {
            DistributedNotificationCenter.default().addObserver(
                self, selector: #selector(screenLockNotification), name: Notification.Name(name), object: nil,
                suspensionBehavior: .deliverImmediately)
        }
        NSWorkspace.shared.notificationCenter.addObserver(
            self, selector: #selector(sessionResigned), name: NSWorkspace.sessionDidResignActiveNotification, object: nil)
    }

    @objc private func screenLockNotification() {
        screenLockChanged()
    }

    private func screenLockChanged() {
        // The notification can arrive before the session dictionary reports the lock.
        for delay in [0.0, 0.3, 1.0] {
            DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
                self?.coordinator?.refresh()
            }
        }
        unlockStatus.refresh { [weak self] in self?.coordinator?.refresh() }
    }

    @objc private func sessionResigned() {
        keyboard?.hide(animated: false, manual: false)
        OPDKeySoundAudioCore.suspendAllSync()
    }
}

@main
struct OPDKeyboardMain {
    static func main() {
        guard #available(macOS 26.0, *) else { return }
        redirectOutput()
        MainActor.assumeIsolated {
            let app = NSApplication.shared
            app.setActivationPolicy(.accessory)
            let delegate = OPDKeyboardAppDelegate()
            app.delegate = delegate
            withExtendedLifetime(delegate) { app.run() }
        }
    }

    /// Each user has a log file of their own; /tmp is shared, so a file or link planted by another
    /// user is refused.
    private static func redirectOutput() {
        guard isatty(STDOUT_FILENO) == 0 else { return }
        let fd = open("/tmp/opd-keyboard-\(geteuid()).log", O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0o644)
        guard fd >= 0 else { return }
        defer { close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0, st.st_mode & S_IFMT == S_IFREG, st.st_uid == geteuid(), st.st_nlink == 1 else { return }
        if st.st_size > 4 << 20 { ftruncate(fd, 0) }
        dup2(fd, STDOUT_FILENO)
        dup2(fd, STDERR_FILENO)
    }
}
