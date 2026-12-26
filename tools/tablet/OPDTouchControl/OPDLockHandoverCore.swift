// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure decision logic for handing the stock macOS lock screen over to OPDUnlock, which then asks for
// the PIN or pattern in the login window. The lock screen and the authentication belong to macOS.
//
// Compiled standalone by tests/lock_handover_swift_test.swift.

import Foundation

/// Whether the login session is locked, from `sysctl kern.opd2515_screen_lock_state`.
public enum OPDSessionLock: Equatable, Sendable {
    /// The kernel does not keep a lock state, or it is turned off.
    case unavailable
    /// loginwindow lets the user in without a password.
    case unlocked
    /// The same, until this many seconds have passed.
    case pending(TimeInterval)
    case locked

    /// `values`: state, seconds until a pending lock, and more that is not needed here.
    public init(_ values: [Int32]) {
        guard values.count >= 2 else {
            self = .unavailable
            return
        }
        switch values[0] {
        case 1: self = .unlocked
        case 2: self = .pending(TimeInterval(max(0, values[1])))
        case 3: self = .locked
        default: self = .unavailable
        }
    }
}

/// When a session that macOS has covered with its own lock screen goes over to the login window, where OPDUnlock is.
///
/// macOS covers the screen as soon as the display goes off, also while the user may still come back without a password.
/// Until then the cover stays, and loginwindow takes it away by itself. It hides the desktop all the time.
public struct OPDLockHandover: Sendable {
    public enum Step: Equatable, Sendable {
        case switchNow
        /// Look again after this many seconds.
        case wait(TimeInterval)
        /// Look again when the display comes on.
        case waitForDisplay
    }

    /// loginwindow takes this long at most to let the user in when the display comes on.
    public static let promptPatience: TimeInterval = 1.5
    public static let interval: TimeInterval = 1

    /// A stock lock screen this soon after OPDUnlock has let the user in is not left for OPDUnlock again: that could go
    /// round in circles. It stays and takes the account password.
    public static let returnPeriod: TimeInterval = 3

    public static func staysOnStockLockScreen(returnedAt: TimeInterval?, now: TimeInterval) -> Bool {
        guard let returnedAt else { return false }
        return now - returnedAt < returnPeriod
    }

    /// Whether loginwindow takes a password. Any program can hold Secure Event Input, a terminal or a focused password field
    /// for example, and that is no prompt. `holder` is the path of the program that holds it; an unknown one counts as
    /// loginwindow, so that a prompt is never missed.
    public static func isPrompting(secureInput: Bool, holder: String?) -> Bool {
        secureInput && (holder == nil || holder == loginWindowPath)
    }

    private static let loginWindowPath = "/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow"

    /// Whether the once-a-second look for a stock lock screen runs. `authDBEnabled` is what opd-unlockd last reported
    /// about OPDUnlock, nil before it has answered: a lock only goes over while OPDUnlock is on.
    public static func watchesForLock(authDBEnabled: Bool?) -> Bool {
        authDBEnabled == true
    }

    private var promptSince: TimeInterval?

    public init() {}

    /// `isPrompting`: loginwindow takes a password. With OPDUnlock on, a prompt that stays always goes over,
    /// whatever the kernel says.
    public mutating func step(_ lock: OPDSessionLock, isDisplayAwake: Bool, isPrompting: Bool, now: TimeInterval) -> Step {
        if isDisplayAwake && isPrompting {
            let since = promptSince ?? now
            promptSince = since
            if now - since >= Self.promptPatience { return .switchNow }
        } else {
            promptSince = nil
        }
        switch lock {
        case .unavailable, .locked: return .switchNow
        case .unlocked: return isDisplayAwake ? .wait(Self.interval) : .waitForDisplay
        case .pending(let seconds): return .wait(isDisplayAwake ? min(Self.interval, max(0.1, seconds)) : max(0.1, seconds))
        }
    }
}
