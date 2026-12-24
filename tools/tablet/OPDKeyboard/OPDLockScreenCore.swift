// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure decision logic for showing the virtual keyboard on the stock macOS lock screen.
//
// The lock screen, its password field and the authentication itself belong to macOS
// (loginwindow). This module only decides when the keyboard window is lifted above the lock
// screen and when it is visible. It never sees key contents.
//
// Compiled standalone by tests/lock_screen_core_swift_test.swift.

import CoreGraphics
import Foundation

/// Snapshot of everything the decision depends on.
public struct OPDLockScreenInputs: Equatable, Sendable {
    /// The Aqua session is on console and covered by the stock lock screen.
    public var isLocked: Bool
    /// loginwindow has a password field focused (Secure Event Input).
    public var isSecureInput: Bool
    /// OPDUnlock owns the lock screen and brings its own PIN pad and keyboard.
    public var isOPDUnlockActive: Bool
    /// A hardware keyboard is attached and the user wants the virtual one to stay away.
    public var isSilencedByHardwareKeyboard: Bool
    /// The panel is lit.
    public var isDisplayAwake: Bool

    public init(
        isLocked: Bool,
        isSecureInput: Bool,
        isOPDUnlockActive: Bool,
        isSilencedByHardwareKeyboard: Bool = false,
        isDisplayAwake: Bool = true
    ) {
        self.isLocked = isLocked
        self.isSecureInput = isSecureInput
        self.isOPDUnlockActive = isOPDUnlockActive
        self.isSilencedByHardwareKeyboard = isSilencedByHardwareKeyboard
        self.isDisplayAwake = isDisplayAwake
    }

    /// `known` is what opd-unlockd last reported. Until its first answer arrives OPDUnlock may own the lock screen, so
    /// the keyboard stays down. A query that ended without an answer means that the daemon is not installed or not running.
    public static func isOPDUnlockActive(known: Bool?, isQueryFinished: Bool) -> Bool {
        known ?? !isQueryFinished
    }
}

/// What a status query to opd-unlockd returned.
public enum OPDUnlockReply: Equatable, Sendable {
    case enabled
    case disabled
    /// The daemon is not running, not listening yet, or too slow.
    case noAnswer

    public init(status reply: Data) {
        guard let object = try? JSONSerialization.jsonObject(with: reply) as? [String: Any] else {
            self = .noAnswer
            return
        }
        self = object["authdbEnabled"] as? Bool == true ? .enabled : .disabled
    }
}

/// Asks opd-unlockd whether OPDUnlock is on. At a cold boot the login window can come up before the daemon listens.
public enum OPDUnlockQuery {
    public static let timeout: TimeInterval = 4
    public static let retryInterval: TimeInterval = 0.2
    /// How long the login window waits for an installed daemon.
    public static let loginWindowPatience: TimeInterval = 5

    /// Asks once, then again after each `noAnswer` until `patience` seconds have passed. No answer counts as off.
    /// `ask` gets the number of seconds it may take.
    public static func isEnabled(
        patience: TimeInterval,
        now: () -> TimeInterval = { ProcessInfo.processInfo.systemUptime },
        sleep: (TimeInterval) -> Void = { Thread.sleep(forTimeInterval: $0) },
        ask: (TimeInterval) -> OPDUnlockReply
    ) -> Bool {
        let deadline = now() + patience
        var limit = timeout
        while true {
            let reply = ask(limit)
            if reply != .noAnswer { return reply == .enabled }
            guard now() + retryInterval < deadline else { return false }
            sleep(retryInterval)
            limit = min(timeout, max(retryInterval, deadline - now()))
        }
    }
}

/// What the keyboard should look like right now.
public struct OPDLockScreenDecision: Equatable, Sendable {
    /// Keep the keyboard windows in the space above the lock screen.
    public var isRaised: Bool
    /// Show the keyboard.
    public var isVisible: Bool

    public init(isRaised: Bool, isVisible: Bool) {
        self.isRaised = isRaised
        self.isVisible = isVisible
    }

    public static let inactive = OPDLockScreenDecision(isRaised: false, isVisible: false)
}

/// The keyboard follows the user: it appears once the user touches the lock screen while the
/// password field has focus, and leaves with the display or the lock screen. A tap outside the
/// keyboard brings it back after the user has put it away.
public struct OPDLockScreenKeyboardPolicy: Sendable {
    public private(set) var hasUserInteracted = false
    public private(set) var isDismissed = false
    /// The lock screen opens with a clock and asks for a password after a touch. The login window
    /// asks right away, so the keyboard does not wait there.
    public let waitsForTouch: Bool

    public init(waitsForTouch: Bool = true) {
        self.waitsForTouch = waitsForTouch
    }

    public mutating func noteUserTouch(insideKeyboard: Bool) {
        hasUserInteracted = true
        if !insideKeyboard { isDismissed = false }
    }

    public mutating func noteManualDismiss() {
        isDismissed = true
    }

    public mutating func evaluate(_ inputs: OPDLockScreenInputs) -> OPDLockScreenDecision {
        guard inputs.isLocked, !inputs.isOPDUnlockActive else {
            reset()
            return .inactive
        }
        guard inputs.isDisplayAwake else {
            reset()
            return OPDLockScreenDecision(isRaised: true, isVisible: false)
        }
        let visible = inputs.isSecureInput
            && (hasUserInteracted || !waitsForTouch)
            && !isDismissed
            && !inputs.isSilencedByHardwareKeyboard
        return OPDLockScreenDecision(isRaised: true, isVisible: visible)
    }

    private mutating func reset() {
        hasUserInteracted = false
        isDismissed = false
    }
}

/// Keeps the keyboard clear of what the user has to see on the stock lock screen.
public enum OPDLockScreenPlacement {
    /// loginwindow puts the avatar, the password field and its hint at the bottom center of the
    /// screen, within this distance of the bottom edge. The clock is at the top.
    public static let passwordAreaHeight: CGFloat = 200

    /// Lifts a keyboard frame above the password area. A screen too short for both keeps the
    /// whole keyboard on screen.
    public static func lifted(_ frame: CGRect, in screen: CGRect, margin: CGFloat = 6) -> CGRect {
        var f = frame
        let lowest = max(frame.minY, screen.minY + passwordAreaHeight)
        let highest = max(screen.minY + margin, screen.maxY - margin - frame.height)
        f.origin.y = min(lowest, highest)
        return f
    }
}
