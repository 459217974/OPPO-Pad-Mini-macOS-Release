// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure decision logic for showing the virtual keyboard: like a hardware keyboard, it is there when
// something on screen takes text and goes away when nothing does. The desktop, Spotlight, system
// password prompts, the lock screen and the login window all follow the same rules; none of them is
// recognized as such.
//
// Two sources tell where the keys go:
//   - Accessibility: the focused element, its process, kind and frame.
//   - Secure Event Input and the process that holds it. A system prompt (loginwindow, SecurityAgent,
//     coreautha) holds it while its password field has the focus, and needs no permission to be seen.
//     loginwindow can keep holding it after the screen is unlocked (a known macOS issue); the system-wide
//     focus on a text input of another process tells such a stale hold apart.
//
// Compiled standalone by tests/kbd_focus_core_swift_test.swift.

import CoreGraphics
import Foundation

enum OPDInputContextKind: Int, Equatable, Sendable {
    case normal = 0
    case url = 1
    case email = 2
    case search = 3
    case password = 4
    case terminal = 5
    case messaging = 6

    var returnKeyLabel: String {
        switch self {
        case .url:       return "前往"
        case .search:    return "搜索"
        case .messaging: return "发送"
        case .password, .email: return "完成"
        case .terminal, .normal: return "换行"
        }
    }

    var returnKeySymbol: String {
        switch self {
        case .url:       return "arrow.right"
        case .search:    return "magnifyingglass"
        case .messaging: return "paperplane.fill"
        case .password, .email: return "checkmark"
        case .terminal, .normal: return "return"
        }
    }
}

/// What kind of process a focused element or the holder of Secure Event Input belongs to.
enum OPDInputOwner: Equatable, Sendable {
    /// loginwindow: the lock screen and the login window, with the password field at the bottom middle of the screen.
    case loginwindow
    /// Another password prompt drawn by macOS itself: SecurityAgent and its helpers (authorization dialogs, login
    /// window plug-ins), coreautha (LocalAuthentication).
    case authorizationPrompt
    case app

    /// loginwindow, SecurityAgent and coreautha: the processes that draw the password prompts of macOS.
    var isSystemPrompt: Bool { self != .app }

    /// `path` is the executable of the process, as proc_pidpath reports it.
    init(path: String) {
        let name = (path as NSString).lastPathComponent
        guard path.hasPrefix("/System/") else {
            self = .app
            return
        }
        if name == "loginwindow" {
            self = .loginwindow
        } else if name == "coreautha" || name.hasPrefix("SecurityAgent") {
            self = .authorizationPrompt
        } else {
            self = .app
        }
    }
}

/// Who holds Secure Event Input.
enum OPDSecureInputHolder: Equatable, Sendable {
    /// Secure Event Input is off.
    case none
    case owner(OPDInputOwner, pid: pid_t)
    /// It is on, and the holder could not be read. Counts as a system prompt, so that a password prompt is never missed.
    case unknown

    /// `holderPID` is kCGSSessionSecureInputPID of the session, `holderPath` the executable of that process.
    init(isSecureInput: Bool, holderPID: pid_t, holderPath: String?) {
        guard isSecureInput else {
            self = .none
            return
        }
        guard holderPID > 0, let holderPath else {
            self = .unknown
            return
        }
        self = .owner(OPDInputOwner(path: holderPath), pid: holderPID)
    }

    var isOn: Bool { self != .none }

    /// Keys go to a password prompt of macOS. loginwindow, SecurityAgent and coreautha turn Secure Event Input on
    /// when their password field becomes the first responder, so this alone means that field has the focus.
    var isSystemPrompt: Bool {
        switch self {
        case .unknown: return true
        case .owner(let owner, _): return owner.isSystemPrompt
        case .none: return false
        }
    }

    /// loginwindow holds it: the lock screen or the login window.
    var isLoginwindow: Bool {
        if case .owner(.loginwindow, _) = self { return true }
        return false
    }

    /// An app holds it: its own password field, or a terminal with Secure Keyboard Entry and no field at all.
    var isApp: Bool {
        if case .owner(.app, _) = self { return true }
        return false
    }

    var pid: pid_t? {
        if case .owner(_, let pid) = self { return pid }
        return nil
    }
}

/// Which query an answer of Accessibility comes from.
enum OPDAXScope: Equatable, Sendable {
    /// The focused element of the whole system (AXUIElementCreateSystemWide), an element of process `pid`.
    case system(OPDInputOwner, pid: pid_t)
    /// Anything else: the focus of one app, a notification of one app, a hit test, or a system-wide query that
    /// returned no element. On the lock screen an app answers for itself only, with no focus or a stand-in element.
    case app
}

/// The element that the query for the focused element of the whole system returned.
struct OPDSystemWideElement: Equatable, Sendable {
    /// The kind of its process; nil when the executable of the process could not be read.
    var owner: OPDInputOwner?
    /// The name of the executable of its process, for the log.
    var processName: String
    var role: String
    var subrole: String
    /// It is an editable text input whose frame was read and has an area.
    var isInputWithArea: Bool

    init(owner: OPDInputOwner?, processName: String = "", role: String = "", subrole: String = "", isInputWithArea: Bool = false) {
        self.owner = owner
        self.processName = processName
        self.role = role
        self.subrole = subrole
        self.isInputWithArea = isInputWithArea
    }

    var logDescription: String {
        "\(processName.isEmpty ? "?" : processName) role=\(role.isEmpty ? "-" : role)/\(subrole.isEmpty ? "-" : subrole) area=\(isInputWithArea ? 1 : 0)"
    }
}

/// What the query for the focused element of the whole system found in one look at the focus.
enum OPDSystemWideAnswer: Equatable, Sendable {
    /// The look did not ask it: the focus of one app, a notification of one app, or no Accessibility.
    case notAsked
    /// It failed or reported no element.
    case nothing
    /// An element of another process.
    case element(OPDSystemWideElement)

    var logDescription: String {
        switch self {
        case .notAsked: return "not-asked"
        case .nothing: return "nothing"
        case .element(let element): return element.logDescription
        }
    }
}

/// What Accessibility says about the focused element.
enum OPDAXFocus: Equatable, Sendable {
    /// This process may not use Accessibility.
    case unavailable
    /// The query failed or timed out.
    case failed
    /// The query answered: nothing that takes text has the focus.
    case noText(OPDAXScope)
    /// A text input has the focus. `isVisible` is false when its frame is known and has no area. Electron and
    /// other apps type through a text area of no size, so only a system prompt without Secure Event Input is
    /// judged by it.
    case field(OPDInputContextKind, owner: OPDInputOwner, isVisible: Bool, scope: OPDAXScope)

    /// `frame` is nil when it could not be read.
    static func field(_ kind: OPDInputContextKind, owner: OPDInputOwner, frame: CGRect?, scope: OPDAXScope = .app) -> OPDAXFocus {
        let isVisible = frame.map { $0.width >= 1 && $0.height >= 1 } ?? true
        return .field(kind, owner: owner, isVisible: isVisible, scope: scope)
    }
}

/// Whether something takes text right now.
enum OPDFocusVerdict: Equatable, Sendable {
    case focused(OPDInputContextKind)
    case notFocused
    /// Neither source can tell; nothing changes.
    case unknown
}

/// What the keyboard should do.
enum OPDKeyboardFocusAction: Equatable, Sendable {
    case show(OPDInputContextKind)
    case hide
    case keep
}

enum OPDKeyboardFocusPolicy {
    static func verdict(ax: OPDAXFocus, secure: OPDSecureInputHolder) -> OPDFocusVerdict {
        if secure.isSystemPrompt {
            // The password field of the prompt has the focus. Only the system-wide focus, reporting an element of the
            // process that holds Secure Event Input, can say that nothing there takes text. An app knows its own focus
            // only, the lock screen gives apps no focus or a stand-in element, and what an app had before the lock is
            // stale. `secure` is the holder as returned by effectiveHolder.
            switch ax {
            case .noText(let scope) where isHolder(scope, of: secure):
                return .notFocused
            default:
                return .focused(.password)
            }
        }
        switch ax {
        case .field(let kind, let owner, let isVisible, _):
            return isVisible || owner == .app ? .focused(kind) : .notFocused
        case .noText, .failed:
            // An app that holds Secure Event Input can hide its password field from Accessibility while it is typed
            // in (WebKit), and a terminal holds it without any field.
            return secure.isApp ? .unknown : .notFocused
        case .unavailable:
            // Without Accessibility the field cannot be told from a terminal: the full layout serves both.
            return secure.isApp ? .focused(.normal) : .unknown
        }
    }

    /// The answer is the system-wide focus, and it is an element of the process that holds Secure Event Input.
    static func isHolder(_ scope: OPDAXScope, of secure: OPDSecureInputHolder) -> Bool {
        guard case .system(_, let pid) = scope, let holder = secure.pid else { return false }
        return pid == holder
    }

    /// Whether a hold of loginwindow is stale. On the lock screen and in the login window the system-wide focus is a
    /// text field of loginwindow or SecurityAgent once loginwindow holds Secure Event Input (macOS 27.3: loginwindow's
    /// AXTextField or AXSecureTextField, with its real frame). Only two answers change what the last look found,
    /// `wasStale`:
    ///   - an element of a system prompt process: the hold is live;
    ///   - an editable text input with an area in a process that draws no password prompt: keys go there, the hold
    ///     is stale.
    /// An application element, a stand-in element, an element that takes no text, an element whose process could not
    /// be read, no element and a failed query tell nothing either way.
    static func loginwindowHoldIsStale(systemWide: OPDSystemWideAnswer, secure: OPDSecureInputHolder, wasStale: Bool) -> Bool {
        guard secure.isLoginwindow else { return false }
        guard case .element(let element) = systemWide, let owner = element.owner else { return wasStale }
        if owner.isSystemPrompt { return false }
        return element.isInputWithArea ? true : wasStale
    }

    /// The holder that the decisions go by: a stale hold of loginwindow counts as none.
    static func effectiveHolder(_ secure: OPDSecureInputHolder, isStale: Bool) -> OPDSecureInputHolder {
        isStale ? .none : secure
    }

    /// The layout for a field of `kind`: only a secure text field, or a password prompt of macOS, gets the
    /// password layout. A terminal with Secure Keyboard Entry keeps its keys.
    static func layoutKind(_ kind: OPDInputContextKind, secure: OPDSecureInputHolder) -> OPDInputContextKind {
        secure.isSystemPrompt ? .password : kind
    }

    /// Whether a focused field is the one that takes the keys, so that its frame tells where it is. While a system
    /// prompt holds them, that is a password field of any system prompt process (in the login window loginwindow and
    /// SecurityAgent work together, and the password field belongs to SecurityAgent), or a field of the holder itself.
    static func fieldServes(owner: OPDInputOwner, kind: OPDInputContextKind, pid: pid_t, secure: OPDSecureInputHolder) -> Bool {
        guard secure.isSystemPrompt else { return true }
        guard owner.isSystemPrompt else { return false }
        return kind == .password || pid == secure.pid
    }

    /// How long a keyboard shown by hand (five fingers, the menu bar, the control center) stays whatever the looks at
    /// the focus find: the lift of the finger that asked for it, or a look begun before, does not put it away.
    static let manualShowGrace: TimeInterval = 0.5

    /// `sinceManualShow`: seconds since the keyboard was last shown by hand.
    static func manualShowHolds(sinceManualShow: TimeInterval) -> Bool {
        sinceManualShow < manualShowGrace
    }

    /// Whether the lift of the last finger has the focus looked at again. Only a tap does: a touch that dragged,
    /// scrolled or had other fingers join moved no focus, and an app whose focus Accessibility cannot read would lose
    /// the keyboard to every scroll.
    static func looksAgainAfterLift(moved: Bool, sinceManualShow: TimeInterval) -> Bool {
        !moved && !manualShowHolds(sinceManualShow: sinceManualShow)
    }

    /// `mayHide` is false for looks taken while the focus may still be moving, such as the moment a finger lands.
    /// `isSuppressed`: the user put the keyboard away and has not moved the focus since.
    static func action(
        for verdict: OPDFocusVerdict,
        autoPopup: Bool,
        isSilenced: Bool,
        isSuppressed: Bool,
        isTyping: Bool,
        mayHide: Bool
    ) -> OPDKeyboardFocusAction {
        guard autoPopup else { return .keep }
        switch verdict {
        case .focused(let kind):
            return isSilenced || isSuppressed ? .keep : .show(kind)
        case .notFocused:
            return mayHide && !isTyping ? .hide : .keep
        case .unknown:
            return .keep
        }
    }

    /// A hide decided while no system prompt held the keys runs only if none holds them when it fires.
    static func hideStillHolds(decidedUnderSystemPrompt: Bool, secureNow: OPDSecureInputHolder) -> Bool {
        decidedUnderSystemPrompt || !secureNow.isSystemPrompt
    }
}

/// Keeps the keyboard clear of the field it serves when the window of that field cannot be moved: the password
/// fields of the lock screen, the login window and other system prompts. All frames are in AppKit screen coordinates.
enum OPDFocusPlacement {
    static let margin: CGFloat = 8

    /// Where the keyboard goes for the focus as it is now. `frame` is its docked or floating frame, `promptField` the
    /// frame of the system prompt's field that takes the keys (nil for a field of an app or no field), `holder` the
    /// holder of Secure Event Input as returned by OPDKeyboardFocusPolicy.effectiveHolder.
    static func target(_ frame: CGRect, promptField: CGRect?, holder: OPDSecureInputHolder, in screen: CGRect) -> CGRect {
        keyboardFrame(frame, clearOf: promptArea(field: promptField, holder: holder, in: screen), in: screen)
    }

    /// What the keyboard keeps clear of: the field of a system prompt that Accessibility reported, or, when it did not
    /// and loginwindow holds the keys, the password area of the lock screen and the login window. The dialogs of
    /// SecurityAgent and coreautha sit in the middle of the screen, clear of a keyboard at the bottom edge.
    static func promptArea(field: CGRect?, holder: OPDSecureInputHolder, in screen: CGRect) -> CGRect? {
        if let field, !field.isEmpty { return field }
        return holder.isLoginwindow ? defaultPromptArea(in: screen) : nil
    }

    /// The password area of the lock screen and the login window, centered at the bottom of the screen as it is
    /// turned now. In macOS 27.3 loginwindow puts the lower edge of the password field 18 + 0.062 × height points
    /// above the bottom, and the user name and a pop-up button of managed logins up to 104 points above that edge.
    /// It is at least 200 points tall, the height that covers all of it on every screen up to 1260 points.
    static func defaultPromptArea(in screen: CGRect) -> CGRect {
        let height = max(200, 18 + 0.062 * screen.height + 104)
        let halfWidth: CGFloat = 110
        return CGRect(x: screen.midX - halfWidth, y: screen.minY, width: halfWidth * 2, height: height)
    }

    /// `field` is nil or empty when there is nothing to keep clear of; the keyboard then stays where it is.
    static func keyboardFrame(_ frame: CGRect, clearOf field: CGRect?, in screen: CGRect) -> CGRect {
        guard let field, !field.isEmpty, frame.intersects(field.insetBy(dx: 0, dy: -margin)) else { return frame }
        var lifted = frame
        lifted.origin.y = field.maxY + margin
        // A screen too short for both keeps the whole keyboard on it.
        lifted.origin.y = min(lifted.origin.y, max(screen.minY, screen.maxY - frame.height))
        return lifted
    }
}
