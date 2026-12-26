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
    /// loginwindow takes a password (Secure Event Input). The login window turns this on as soon as it
    /// opens, so it is also on for the list of users and while it asks for a user name.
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
    /// round in circles. It stays, with the virtual keyboard, and takes the account password.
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

    private var promptSince: TimeInterval?

    public init() {}

    /// `isPrompting`: loginwindow takes a password. The virtual keyboard leaves its password field to
    /// OPDUnlock, so a prompt that stays always goes over, whatever the kernel says.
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

/// The keyboard follows the user: it appears once the user touches the password field while loginwindow
/// takes a password, and leaves with a touch anywhere else, the display or the lock screen. Nothing
/// shows it on its own, because it would cover the wallpaper and catch touches meant for other controls.
public struct OPDLockScreenKeyboardPolicy: Sendable {
    /// The user asked for the keyboard. It stays set while no password is accepted, so a touch that comes
    /// before the field has focus counts, and a rejected password does not cost another touch.
    public private(set) var isRequested = false

    public init() {}

    /// `point` and `screen` share the bottom-left origin of AppKit in the current display orientation.
    /// `keyboard` is the place that belongs to the keyboard, nil while there is none.
    public mutating func noteUserTouch(at point: CGPoint, in screen: CGRect, keyboard: CGRect?) {
        if OPDLockScreenPlacement.isOnKeyboard(point, keyboard: keyboard) { return }
        isRequested = OPDLockScreenPlacement.passwordTouchArea(in: screen).contains(point)
    }

    /// A finger that joins others on the glass, such as a palm resting there. It asks for the keyboard like
    /// any other touch, but does not put it away: hands rest on the glass while typing.
    public mutating func noteExtraTouch(at point: CGPoint, in screen: CGRect) {
        if OPDLockScreenPlacement.passwordTouchArea(in: screen).contains(point) { isRequested = true }
    }

    /// A press at an unknown position. Without the keyboard nobody can log in, so it counts as a request,
    /// and it may be a key, so it never puts the keyboard away.
    public mutating func noteUnlocatedPress() {
        isRequested = true
    }

    public mutating func noteManualDismiss() {
        isRequested = false
    }

    /// The five-finger tap works anywhere on the screen. `isVisible` is the state the user saw when the
    /// fingers came down: the first finger alone already counts as a touch.
    public mutating func noteToggle(isVisible: Bool) {
        isRequested = !isVisible
    }

    public mutating func evaluate(_ inputs: OPDLockScreenInputs) -> OPDLockScreenDecision {
        guard inputs.isLocked, !inputs.isOPDUnlockActive else {
            isRequested = false
            return .inactive
        }
        guard inputs.isDisplayAwake else {
            isRequested = false
            return OPDLockScreenDecision(isRaised: true, isVisible: false)
        }
        let visible = inputs.isSecureInput && isRequested && !inputs.isSilencedByHardwareKeyboard
        return OPDLockScreenDecision(isRaised: true, isVisible: visible)
    }
}

/// What the touch screen reports. Positions are normalized to the upright main display, top-left origin.
public enum OPDLockScreenTouch: Equatable, Sendable {
    case firstDown(CGPoint)
    /// Fingers that land together end with `lastUp` without a `firstDown`.
    case extraDown(CGPoint)
    case lastUp
}

/// Tells real clicks from the ones that fingers cause, and remembers what the user saw before a gesture.
/// All times are seconds of one monotonic clock.
public struct OPDLockScreenPressLog: Sendable {
    /// Fingers also produce synthesized clicks at a stale position, some only after they lift.
    public static let touchClickWindow: TimeInterval = 0.5
    /// The driver reports a five-finger tap after the fingers have lifted.
    public static let toggleGestureWindow: TimeInterval = 1
    /// The keyboard hides while a password is checked, and the user may still be typing.
    public static let hiddenKeyboardWindow: TimeInterval = 5

    /// Pointer clicks older than this belong to the desktop or to waking the display.
    private var clicksCountAfter: TimeInterval = 0
    /// Last time a finger went down or the last one went up.
    private var lastTouchTime = -TimeInterval.infinity
    private var isTouching = false
    private var gestureStart = -TimeInterval.infinity
    private var wasVisibleAtGestureStart = false
    private var hiddenAt = -TimeInterval.infinity

    public init() {}

    public mutating func noteTouch(_ touch: OPDLockScreenTouch, at now: TimeInterval, isKeyboardVisible: Bool) {
        lastTouchTime = now
        switch touch {
        case .firstDown:
            isTouching = true
            gestureStart = now
            wasVisibleAtGestureStart = isKeyboardVisible
        case .extraDown:
            isTouching = true
        case .lastUp:
            isTouching = false
        }
    }

    /// The display went to sleep or woke up. Fingers lifted in between may go unreported.
    public mutating func noteDisplayChange(at now: TimeInterval) {
        if isTouching { lastTouchTime = now }
        isTouching = false
        clicksCountAfter = now
    }

    public mutating func ignoreClicks(before now: TimeInterval) {
        clicksCountAfter = now
    }

    /// Whether the latest click is new and comes from a mouse or trackpad.
    public mutating func acceptClick(at time: TimeInterval) -> Bool {
        guard time > clicksCountAfter + 0.02 else { return false }
        clicksCountAfter = time
        return !isTouching && abs(time - lastTouchTime) > Self.touchClickWindow
    }

    /// Whether the keyboard was visible when the five fingers that end now came down.
    public func wasVisibleBeforeToggle(at now: TimeInterval, isVisible: Bool) -> Bool {
        now - gestureStart < Self.toggleGestureWindow ? wasVisibleAtGestureStart : isVisible
    }

    public mutating func noteKeyboardHidden(at now: TimeInterval) {
        hiddenAt = now
    }

    /// Whether touches where the keyboard is, or has just been, are still meant for its keys.
    public func keyboardOwnsItsPlace(at now: TimeInterval, isVisible: Bool) -> Bool {
        isVisible || now - hiddenAt < Self.hiddenKeyboardWindow
    }
}

/// Where the password field of the stock lock screen is, and how the keyboard keeps clear of it.
///
/// Neither accessibility nor the window list is available at the login window, so the position comes
/// from the layout of LoginUIKit in macOS 27.3. The lock screen and the login window share it. All of
/// it is centered, in points, measured from the bottom of the screen (`field` is `fieldBottom`):
///
///     field + 68 ...              list of users; a single avatar starts 8 higher
///     field + 72 ... field + 100  pop-up button of managed logins, usually hidden
///     field + 36 ... field + 64   user name: a label, or the text field of "Other User"
///     field      ... field + 28   password field, 160 wide, with 28 pt buttons 6 pt beside it
///     field - 24 ... field - 8    hint text
///
/// These are points at every display scale: a larger scale leaves fewer points on the screen, and the
/// field and its buttons take up more of it. Only `field` depends on the height of the screen.
///
/// The clock and the menus for power and input sources are at the top.
public enum OPDLockScreenPlacement {
    /// The password field, both text fields of "Other User" and the pop-up button lie below this height
    /// on every screen up to 1260 pt tall. loginwindow does not move them for our keyboard.
    public static let passwordAreaHeight: CGFloat = 200
    /// A finger that just misses an edge key is still typing.
    public static let keyboardTouchSlop: CGFloat = 12

    /// Where a finger is on `screen`. The touch screen reports positions from 0 to 1, from the top left corner of the
    /// tablet's display as it is turned now.
    public static func touchPoint(_ normalized: CGPoint, in screen: CGRect) -> CGPoint {
        CGPoint(x: screen.minX + normalized.x * screen.width, y: screen.maxY - normalized.y * screen.height)
    }

    /// Whether `point` is on the keyboard or just beside it.
    public static func isOnKeyboard(_ point: CGPoint, keyboard: CGRect?) -> Bool {
        keyboard?.insetBy(dx: -keyboardTouchSlop, dy: -keyboardTouchSlop).contains(point) == true
    }

    /// Lower edge of the password field.
    static func fieldBottom(screenHeight: CGFloat) -> CGFloat {
        18 + 0.062 * screenHeight
    }

    /// The area whose touches ask for the keyboard: the password field and the user name above it. The
    /// sides end 2 pt before the buttons next to the field, which leaves 4 pt beside the field, and the top
    /// before the pop-up button and the avatar.
    /// Fingers tend to land low and only text is below the field, so most of the tolerance is there.
    public static func passwordTouchArea(in screen: CGRect) -> CGRect {
        let halfWidth: CGFloat = 84
        let field = screen.minY + fieldBottom(screenHeight: screen.height)
        return CGRect(x: screen.midX - halfWidth, y: field - 40, width: halfWidth * 2, height: 106)
    }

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
