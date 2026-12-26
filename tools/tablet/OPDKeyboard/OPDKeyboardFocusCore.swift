// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure decision logic for showing the virtual keyboard: like a hardware keyboard, it is there when
// something on screen takes text and goes away when nothing does. The desktop, Spotlight, system
// password prompts, the lock screen and the login window all follow the same rules; none of them is
// recognized as such.
//
// Two sources tell where the keys go:
//   - Accessibility: the focused element, its process, kind and frame.
//   - Secure Event Input and the process that holds it. A system prompt (loginwindow, SecurityAgent,
//     coreautha) holds it while it takes a password, and needs no permission to be seen.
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
    case owner(OPDInputOwner)
    /// It is on, and the holder could not be read. Counts as a system prompt, so that a password prompt is never missed.
    case unknown

    init(isSecureInput: Bool, holderPath: String?) {
        guard isSecureInput else {
            self = .none
            return
        }
        self = holderPath.map { .owner(OPDInputOwner(path: $0)) } ?? .unknown
    }

    var isOn: Bool { self != .none }

    /// Keys go to a password prompt of macOS.
    var isSystemPrompt: Bool { self == .unknown || self == .owner(.systemPrompt) }
}

/// What Accessibility says about the focused element.
enum OPDAXFocus: Equatable, Sendable {
    /// This process may not use Accessibility.
    case unavailable
    /// The query failed or timed out.
    case failed
    /// The query answered: nothing that takes text has the focus.
    case none
    /// A text input has the focus. `isVisible` is false when its frame is known and has no area. Only a system
    /// prompt is judged by it: the lock screen keeps its focused password field hidden until it is touched, while
    /// apps such as Electron type through a text area of no size.
    case field(OPDInputContextKind, owner: OPDInputOwner, isVisible: Bool)

    /// `frame` is nil when it could not be read.
    static func field(_ kind: OPDInputContextKind, owner: OPDInputOwner, frame: CGRect?) -> OPDAXFocus {
        let isVisible = frame.map { $0.width >= 1 && $0.height >= 1 } ?? true
        return .field(kind, owner: owner, isVisible: isVisible)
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
        switch ax {
        case .field(let kind, let owner, let isVisible):
            // A system prompt holds the keys while Accessibility still reports a field of an app: the
            // report is stale, and the prompt takes the text.
            if owner == .app && secure.isSystemPrompt { return .focused(.password) }
            guard isVisible || owner == .app else { return .notFocused }
            return .focused(secure.isOn ? .password : kind)
        case .none:
            // An app that holds Secure Event Input can hide its password field from Accessibility while
            // it is typed in (WebKit), and a terminal holds it without any field.
            return secure == .owner(.app) ? .unknown : .notFocused
        case .failed:
            if secure.isSystemPrompt { return .focused(.password) }
            return secure == .none ? .notFocused : .unknown
        case .unavailable:
            return secure.isOn ? .focused(.password) : .unknown
        }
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
}

/// Keeps the keyboard clear of the field it serves when the window of that field cannot be moved, such as
/// the password field of the lock screen. All frames are in AppKit screen coordinates.
enum OPDFocusPlacement {
    static let margin: CGFloat = 8

    /// `field` is nil or empty when its frame is unknown; the keyboard then stays where it is.
    static func keyboardFrame(_ frame: CGRect, clearOf field: CGRect?, in screen: CGRect) -> CGRect {
        guard let field, !field.isEmpty, frame.intersects(field.insetBy(dx: 0, dy: -margin)) else { return frame }
        var lifted = frame
        lifted.origin.y = field.maxY + margin
        // A screen too short for both keeps the whole keyboard on it.
        lifted.origin.y = min(lifted.origin.y, max(screen.minY, screen.maxY - frame.height))
        return lifted
    }
}
