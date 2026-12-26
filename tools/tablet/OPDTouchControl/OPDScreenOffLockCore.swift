// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the control center does to the session when the driver turns the panel off (power key, cover, idle blank) and
// when a lock is asked for explicitly. Zero AppKit, shared by OPDUnlockSettingsView.swift and
// tests/screen_off_lock_swift_test.swift.
//
// macOS keeps "Require password after screen saver begins or display is turned off" in AppleKeyStore.
// MKBDeviceGetGracePeriod(NULL) returns it as {GracePeriod = seconds} for the calling account: 0 at once, 0x7fffffff
// never. System Settings, sysadminctl -screenLock status and loginwindow read it the same way; on the tablet the kernel
// answers from the value opd-unlockd restores (docs/SCREEN_LOCK_DELAY.md).

import Foundation

enum OPDScreenOffLock: Equatable {
    case loginWindow  // SACSwitchToLoginWindow: OPDUnlock serves the lock
    case lockScreen   // SACLockScreenImmediate: the stock lock screen, the password is needed at once
    case stayUnlocked // the panel goes dark and the session stays unlocked, as on a Mac set to "Never"
}

enum OPDScreenOffLockCore {
    static let graceNever = 0x7fffffff

    /// - authdbEnabled: whether OPDUnlock is on, as opd-unlockd answered; nil when it did not answer.
    /// - gracePeriod: seconds from `gracePeriod(from:)`; nil when they could not be read.
    /// - screenOff: the driver turned the panel off. False for the lock button and for the idle lock of opd-unlockd,
    ///   which locks always, like the Lock Screen command of a Mac.
    ///
    /// Only a known OPDUnlock off together with a read "Never" leaves the session unlocked.
    static func decide(authdbEnabled: Bool?, prefersNativeLockScreen: Bool, gracePeriod: Int?,
                       screenOff: Bool) -> OPDScreenOffLock {
        if authdbEnabled == true { return prefersNativeLockScreen ? .lockScreen : .loginWindow }
        if screenOff && authdbEnabled == false && gracePeriod == graceNever { return .stayUnlocked }
        return .lockScreen
    }

    /// The dictionary MKBDeviceGetGracePeriod returns. nil unless GracePeriod is a whole number from 0 to never.
    static func gracePeriod(from dict: NSDictionary?) -> Int? {
        guard let value = dict?["GracePeriod"] as? NSNumber,
              CFGetTypeID(value) == CFNumberGetTypeID(), !CFNumberIsFloatType(value) else { return nil }
        let seconds = value.int64Value
        return seconds >= 0 && seconds <= Int64(graceNever) ? Int(seconds) : nil
    }
}
