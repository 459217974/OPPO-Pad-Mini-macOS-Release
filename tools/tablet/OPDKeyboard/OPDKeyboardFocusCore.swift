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
    /// A password prompt drawn by macOS itself: loginwindow (lock screen, login window), SecurityAgent and
    /// its helpers (authorization dialogs, login window plug-ins), coreautha (LocalAuthentication).
    case systemPrompt
    case app

    private static let systemPromptNames: Set<String> = [
        "loginwindow", "SecurityAgent", "SecurityAgentHelper", "coreautha",
    ]

    /// `path` is the executable of the process, as proc_pidpath reports it.
    init(path: String) {
        let name = (path as NSString).lastPathComponent
        let isSystem = path.hasPrefix("/System/") && (Self.systemPromptNames.contains(name) || name.hasPrefix("SecurityAgent"))
        self = isSystem ? .systemPrompt : .app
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
        case .owner(let owner, _): return owner == .systemPrompt
        case .none: return false
        }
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
            // The password field of the prompt has the focus. Only the system-wide focus, reporting an element of
            // a system prompt, can say that nothing there takes text. An app knows its own focus only, and the
            // lock screen gives apps no focus or a stand-in element; what an app had before the lock is stale.
            switch ax {
            case .noText(let scope) where speaksForPrompt(scope):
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

    /// The answer is the system-wide focus, and it is an element of a system prompt: the holder of Secure Event
    /// Input, or the prompt it shares the screen with. In the login window loginwindow and SecurityAgent work
    /// together, and the password field there belongs to SecurityAgent.
    static func speaksForPrompt(_ scope: OPDAXScope) -> Bool {
        guard case .system(let owner, _) = scope else { return false }
        return owner == .systemPrompt
    }

    /// The layout for a field of `kind`: only a secure text field, or a password prompt of macOS, gets the
    /// password layout. A terminal with Secure Keyboard Entry keeps its keys.
    static func layoutKind(_ kind: OPDInputContextKind, secure: OPDSecureInputHolder) -> OPDInputContextKind {
        secure.isSystemPrompt ? .password : kind
    }

    /// Whether the frame of a focused field tells where the field that takes the keys is. While a system prompt holds
    /// them, only a field of a system prompt does.
    static func fieldServes(owner: OPDInputOwner, secure: OPDSecureInputHolder) -> Bool {
        !secure.isSystemPrompt || owner == .systemPrompt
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

    /// What the keyboard keeps clear of while a system prompt has the focus: the field Accessibility reported, or,
    /// when it did not, the password area of the lock screen and the login window. nil while no system prompt has it.
    static func promptArea(field: CGRect?, isSystemPrompt: Bool, in screen: CGRect) -> CGRect? {
        guard isSystemPrompt else { return nil }
        if let field, !field.isEmpty { return field }
        return defaultPromptArea(in: screen)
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
