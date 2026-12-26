// SPDX-License-Identifier: BSD-2-Clause-Patent
// Direct touch on the stock lock screen and in the login window, so that one touch reaches the password
// field without moving a pointer there first. Trackpad mode comes back after unlock. The keyboard has
// nothing to do with this.

import AppKit

@available(macOS 26.0, *)
@MainActor
final class OPDLockScreenTouchMode: NSObject {
    private let bridge: OPDTouchBridge
    private let isLoginWindow: Bool
    private var isApplied = false

    /// The flag survives a restart of this process, so a lock that outlives it still ends in trackpad mode.
    private static let trackpadModeKey = "KbdLockScreenRestoreTrackpadMode"
    private static let touchMode: UInt32 = 1
    private static let trackpadMode: UInt32 = 4

    init(bridge: OPDTouchBridge, isLoginWindow: Bool) {
        self.bridge = bridge
        self.isLoginWindow = isLoginWindow
        super.init()
    }

    func start() {
        if !isLoginWindow {
            for name in ["com.apple.screenIsLocked", "com.apple.screenIsUnlocked"] {
                DistributedNotificationCenter.default().addObserver(
                    self, selector: #selector(lockChanged), name: Notification.Name(name), object: nil,
                    suspensionBehavior: .deliverImmediately)
            }
        }
        refresh()
    }

    @objc private func lockChanged() {
        // The notification can arrive before the session dictionary reports the lock.
        for delay in [0.0, 0.3, 1.0] {
            DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in self?.refresh() }
        }
    }

    private func refresh() {
        let session = CGSessionCopyCurrentDictionary() as? [String: Any]
        let onConsole = (session?[kCGSessionOnConsoleKey as String] as? NSNumber)?.boolValue ?? true
        let locked = (session?["CGSSessionScreenIsLocked"] as? NSNumber)?.boolValue ?? false
        // The login window is a lock screen of its own while it is on the console.
        let covered = onConsole && (isLoginWindow || locked)
        guard covered != isApplied else {
            if !covered { restoreTrackpadMode() }
            return
        }
        isApplied = covered
        if covered { useTouchMode() } else { restoreTrackpadMode() }
    }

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
}
