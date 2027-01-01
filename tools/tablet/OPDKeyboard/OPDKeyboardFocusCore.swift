// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure decision logic for showing the virtual keyboard: like a hardware keyboard, it is there when
// something on screen takes text and goes away when nothing does. The desktop, Spotlight, system
// password prompts, the lock screen and the login window all follow the same rules; none of them is
// recognized as such.
//
// The focused element of the whole system (AXUIElementCreateSystemWide) is the one source of the decision.
// On macOS 27.3 it is the focused element of the app in front on the desktop, and loginwindow's
// AXTextField or AXSecureTextField, with its real frame, on the lock screen once loginwindow holds Secure
// Event Input; in the login window it is SecurityAgent's password field. Secure Event Input and the process
// that holds it only say when to look again, and stand in for Accessibility when it is not granted.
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
        case .url:       return OPDL10n.s(en: "Go", zh: "前往")
        case .search:    return OPDL10n.s(en: "Search", zh: "搜索")
        case .messaging: return OPDL10n.s(en: "Send", zh: "发送")
        case .password, .email: return OPDL10n.s(en: "Done", zh: "完成")
        case .terminal, .normal: return OPDL10n.s(en: "Return", zh: "换行")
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

    /// A password prompt of macOS holds it: loginwindow, SecurityAgent and coreautha turn it on when their password
    /// field becomes the first responder.
    var isSystemPrompt: Bool {
        switch self {
        case .unknown: return true
        case .owner(let owner, _): return owner.isSystemPrompt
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

    /// The kind of the holder's process; nil when it is off or could not be read.
    var owner: OPDInputOwner? {
        if case .owner(let owner, _) = self { return owner }
        return nil
    }

    var logDescription: String {
        switch self {
        case .none: return "none"
        case .unknown: return "unknown"
        case .owner(let owner, let pid): return "\(owner)(\(pid))"
        }
    }
}

/// The focused element of the whole system, as one query found it.
struct OPDFocusElement: Equatable, Sendable {
    /// The kind of its process; nil when the executable of the process could not be read.
    var owner: OPDInputOwner?
    /// The name of the executable of its process, for the log.
    var processName: String
    var role: String
    var subrole: String
    /// A text role or subrole that is enabled, or an element that says it is editable.
    var isEditable: Bool
    /// The kind of input: password for an AXSecureTextField role or subrole, terminal for the text area of a terminal.
    var kind: OPDInputContextKind
    /// Its frame in AppKit screen coordinates; nil when it could not be read.
    var frame: CGRect?
    /// Tells this element from others: the same element gives the same value in each query.
    var identity: UInt

    init(owner: OPDInputOwner?, processName: String = "", role: String = "", subrole: String = "",
         isEditable: Bool = false, kind: OPDInputContextKind = .normal, frame: CGRect? = nil, identity: UInt = 1) {
        self.owner = owner
        self.processName = processName
        self.role = role
        self.subrole = subrole
        self.isEditable = isEditable
        self.kind = kind
        self.frame = frame
        self.identity = identity
    }

    var hasArea: Bool { frame.map { $0.width >= 1 && $0.height >= 1 } ?? false }

    /// Whether it takes text. Electron and other apps type through a text area of no size; a field of a system prompt
    /// whose frame has no area is hidden.
    var takesText: Bool {
        guard isEditable else { return false }
        guard let owner, owner.isSystemPrompt, let frame else { return true }
        return frame.width >= 1 && frame.height >= 1
    }

    var logDescription: String {
        let area = frame.map { String(format: "%.0fx%.0f", $0.width, $0.height) } ?? "?"
        return "\(processName.isEmpty ? "?" : processName) role=\(role.isEmpty ? "-" : role)/\(subrole.isEmpty ? "-" : subrole) area=\(area)"
    }
}

/// What one query for the focused element of the whole system found.
enum OPDSystemFocus: Equatable, Sendable {
    /// It cannot be asked: no Accessibility, or the focus is in this process, whose windows Accessibility would draw
    /// off the main thread.
    case unavailable
    /// It failed, timed out, or returned no element or an element of this process. Nothing changes.
    case unknown
    case element(OPDFocusElement)

    var logDescription: String {
        switch self {
        case .unavailable: return "unavailable"
        case .unknown: return "unknown"
        case .element(let element): return element.logDescription
        }
    }
}

/// Whether something takes text right now.
enum OPDFocusVerdict: Equatable, Sendable {
    case focused(OPDInputContextKind)
    case notFocused
    /// Nothing can tell; nothing changes.
    case unknown
}

/// AX can reject a subscription while the front application is launching. A focus read
/// and a subscription have separate lifetimes: a read cannot replace a missing observer.
struct OPDFocusSubscriptionRetry: Equatable, Sendable {
    let pid: Int32
    let generation: UInt64
    let attempt: Int

    func delay(cannotComplete: Bool) -> CFTimeInterval? {
        guard cannotComplete else { return nil }
        switch attempt {
        case 0: return 0.15
        case 1: return 0.45
        case 2: return 1.0
        default: return nil
        }
    }

    func stillNeeded(generation current: UInt64, front: Int32?, active: Int32, enabled: Bool) -> Bool {
        enabled && generation == current && pid > 0 && front == pid && active == 0
    }
}

/// A new tap or dismissal invalidates both scheduled checks and in-flight focus queries.
struct OPDDoubleTapChecks: Sendable {
    enum Decision { case accept, drop, recheck }
    private var generation: UInt64 = 0

    mutating func cancel() { generation &+= 1 }
    mutating func begin() -> UInt64 {
        cancel()
        return generation
    }

    func decision(_ ticket: UInt64, startedIn: pid_t, front: pid_t?, target: pid_t,
                  silenced: Bool, mayRecheck: Bool) -> Decision {
        guard generation == ticket, !silenced else { return .drop }
        guard let front, front != startedIn, front != target else { return .accept }
        // A result for the previous app is stale. A web child has no visible owner here.
        return target != startedIn && mayRecheck ? .recheck : .drop
    }
}

/// A web view may still own focus at lift, and its content process can be busy on the first followup.
/// A window change can arrive before the new field gains focus.
enum OPDTapFocusCheck: Equatable, Sendable {
    case initial, notification, window, followup, retry

    /// A delayed focus result can still cancel an outstanding hide.
    static func needsRecheck(isVisible: Bool, hidePending: Bool) -> Bool {
        !isVisible || hidePending
    }

    /// Focus can stay in the same field when the last external keyboard leaves.
    static func afterDisconnect(autoPopup: Bool, silenceOnExternal: Bool, isVisible: Bool) -> Self? {
        autoPopup && silenceOnExternal && !isVisible ? .notification : nil
    }

    var delay: CFTimeInterval {
        switch self {
        case .initial, .notification, .window: return 0
        case .followup: return 0.022
        case .retry: return 0.080
        }
    }

    func next(takesText: Bool, cannotComplete: Bool) -> Self? {
        guard !takesText else { return nil }
        switch self {
        case .initial: return .followup
        case .window: return cannotComplete ? .retry : .followup
        case .notification, .followup: return cannotComplete ? .retry : nil
        case .retry: return nil
        }
    }
}

/// What the keyboard should do.
enum OPDKeyboardFocusAction: Equatable, Sendable {
    case show(OPDInputContextKind)
    case hide
    case keep
}

/// Who asked for a keyboard that comes up.
enum OPDShowRequest: Equatable, Sendable {
    /// The user, by hand: five fingers, the edge capsule, the menu.
    case hand
    /// The user, with a double tap on an input.
    case doubleTap
    /// A look at the focus.
    case focus

    /// A keyboard the user asked for stays until the focused element changes or it is put away by hand (OPDFocusPin).
    var pinsFocus: Bool { self != .focus }
}

/// What a hide that waited out its debounce does (OPDKeyboardFocusPolicy.autoHideStep).
enum OPDAutoHideStep: Equatable, Sendable {
    case hide
    case keep
    /// Look at the focus again once the typing has been quiet for OPDKeyboardFocusPolicy.typingQuiet.
    case lookAgain
}

/// A touch lift and its synthesized mouse-up can both start a focus query for the same tap.
struct OPDDismissedTap: Sendable {
    let point: CGPoint
    let tolerance: CGFloat
    let liftedAt: CFTimeInterval

    func matchesLift(at time: CFTimeInterval, moved: Bool) -> Bool {
        !moved && time >= liftedAt && time - liftedAt < 0.14
    }
}

/// A choice made by the user, showing the keyboard (by hand or with a double tap) or putting it away by hand, that lasts
/// until the focused element of the whole system changes. The element is the one the first look after the choice
/// reports, so that a look begun before it or a focus last seen long ago does not end it at once.
struct OPDFocusPin: Equatable, Sendable {
    private(set) var isActive = false
    private(set) var confirmsRetap = false
    private var element: UInt?

    mutating func begin() {
        isActive = true
        confirmsRetap = false
        element = nil
    }

    mutating func end() {
        isActive = false
        confirmsRetap = false
        element = nil
    }

    private func retapFrame(_ field: OPDFocusElement) -> CGRect? {
        guard field.owner == .app, field.isEditable,
              field.role == "AXTextField" || field.role == "AXTextArea" || field.role == "AXSearchField",
              let frame = field.frame, frame.width > 1, frame.height > 1 else { return nil }
        switch field.kind {
        case .normal, .search, .email, .url, .messaging: return frame
        case .password, .terminal: return nil
        }
    }

    mutating func observeDismissedField(_ field: OPDFocusElement) -> Bool {
        let held = observe(field.identity)
        confirmsRetap = held && retapFrame(field) != nil
        return held
    }

    /// A window can return to its resting place while its text field keeps focus.
    func containsRetap(_ focus: OPDSystemFocus, at point: CGPoint, tolerance: CGFloat = 0) -> Bool {
        guard isActive, case .element(let field) = focus, element == field.identity,
              let frame = retapFrame(field) else { return false }
        return frame.insetBy(dx: -tolerance, dy: -tolerance).contains(point)
    }

    /// A look found `element`. Returns whether the choice still holds.
    mutating func observe(_ element: UInt) -> Bool {
        guard isActive else { return false }
        if let pinned = self.element, pinned != element {
            end()
            return false
        }
        self.element = element
        return true
    }
}

enum OPDKeyboardFocusPolicy {
    /// A generic address label can also name an email field.
    static func addressKind(lowercased desc: String) -> OPDInputContextKind? {
        if desc.contains("url") || desc.contains("网址") || desc.contains("http") || desc.contains("website") {
            return .url
        }
        if desc.contains("email") || desc.contains("e-mail") || desc.contains("邮箱") ||
            desc.contains("邮件地址") || desc.contains("电邮地址") {
            return .email
        }
        // A postal field needs plain paste. The URL shortcut also sends Return.
        guard desc.contains("address") || desc.contains("地址") else { return nil }
        if desc.contains("地址栏") || desc.contains("address bar") || desc.contains("web address") ||
            desc.contains("address and search") || desc.contains("search or enter address") ||
            desc.contains("搜索或输入地址") || desc.contains("address or search") || desc.contains("web site") {
            return .url
        }
        let postal = ["收货地址", "收件地址", "送货地址", "配送地址", "街道地址",
                      "住宅地址", "居住地址", "家庭地址", "邮寄地址"]
        if postal.contains(where: { desc.contains($0) }) { return nil }
        let qualifiers: [Substring] = ["shipping", "delivery", "street", "residential", "home", "mailing", "postal", "billing"]
        for line in desc.split(whereSeparator: \.isNewline) where line.contains("address") {
            let words = line.split { !$0.isLetter && !$0.isNumber }
            if zip(words, words.dropFirst()).contains(where: { $1 == "address" && qualifiers.contains($0) }) { return nil }
        }
        return .url
    }

    /// A selectable text view can move its selection without accepting text. Unknown
    /// attributes and zero-sized input proxies keep the role's normal focus behavior.
    static func isReadOnlyTextArea(role: String, subrole: String?, owner: OPDInputOwner,
                                   kind: OPDInputContextKind, frame: CGRect?,
                                   enabledKnown: Bool, canSet: (String) -> Bool?,
                                   noEditFlag: () -> Bool) -> Bool {
        guard enabledKnown, role == "AXTextArea", subrole == "", owner == .app, kind == .normal,
              let frame, frame.width > 1, frame.height > 1 else { return false }
        return canSet("AXValue") == false && canSet("AXSelectedText") == false
            && canSet("AXSelectedTextRange") == true && noEditFlag()
    }

    /// A delayed hide requires a second observation of the same non-editable text area.
    static func readOnlyAreaID(_ focus: OPDSystemFocus) -> UInt? {
        guard case .element(let e) = focus, e.identity != 0, e.owner == .app,
              e.role == "AXTextArea", e.subrole.isEmpty, !e.isEditable, e.kind == .normal,
              let frame = e.frame, frame.width > 1, frame.height > 1 else { return nil }
        return e.identity
    }

    /// How long after the last key the keyboard counts as being typed on: the 0.45 s of
    /// OPDMultiTouchKeyView.isTypingRecently, which is built without this file.
    static let typingQuiet: CFTimeInterval = 0.45

    /// Seconds after Secure Event Input goes off at which the focus is looked at again, each look able to hide the
    /// keyboard: the system-wide focus can still name loginwindow's password field, or fail, at the moment it goes off.
    static let secureOffLooks: [CFTimeInterval] = [0.3, 1.0]

    /// What a hide that waited out its debounce does. A keyboard the user asked for stays. One typed on in the last
    /// `typingQuiet` seconds stays too, and the focus is looked at once more when that time is over, unless this hide
    /// came from that second look (`mayLookAgain` false).
    static func autoHideStep(isTyping: Bool, isPinned: Bool, mayLookAgain: Bool) -> OPDAutoHideStep {
        if isPinned { return .keep }
        if isTyping { return mayLookAgain ? .lookAgain : .keep }
        return .hide
    }

    /// A look of the polling while Secure Event Input is on never hides the keyboard. When nothing takes text it still
    /// gives a keyboard that is up with the password layout, or lifted clear of a prompt's field, the plain layout at
    /// its docked or floating place.
    static func dropsPromptLayout(_ verdict: OPDFocusVerdict, isPoll: Bool, isVisible: Bool,
                                  layout: OPDInputContextKind, isLifted: Bool) -> Bool {
        isPoll && isVisible && verdict == .notFocused && (layout == .password || isLifted)
    }

    /// `secure` counts only when the system-wide focus cannot be asked at all.
    static func verdict(_ focus: OPDSystemFocus, secure: OPDSecureInputHolder) -> OPDFocusVerdict {
        switch focus {
        case .element(let element):
            return element.takesText ? .focused(element.kind) : .notFocused
        case .unknown:
            return .unknown
        case .unavailable:
            // A password prompt of macOS holds the keys while its password field has the focus. An app's field cannot
            // be told from a terminal: the full layout serves both.
            if secure.isSystemPrompt { return .focused(.password) }
            return secure.isApp ? .focused(.normal) : .unknown
        }
    }

    /// Whether the lift of the last finger or the mouse button may hide the keyboard. A press that dragged, scrolled or
    /// had other fingers join moved no focus; it may still show the keyboard for a field that took the focus.
    static func liftMayHide(moved: Bool) -> Bool {
        !moved
    }

    /// `mayHide` is false for looks taken while the focus may still be moving, such as the moment a finger lands, for
    /// the polling while Secure Event Input is on, and while a keyboard the user asked for stays (OPDFocusPin).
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

/// Drops a line of the polling that repeats the last one the polling logged. A line of any other look is always logged
/// and lets the next line of the polling through.
struct OPDPollLog: Equatable, Sendable {
    private var last = ""

    mutating func shouldLog(_ line: String, isPoll: Bool) -> Bool {
        guard isPoll else {
            last = ""
            return true
        }
        guard line != last else { return false }
        last = line
        return true
    }
}

/// Keeps the keyboard clear of the field it serves when the window of that field cannot be moved: the password
/// fields of the lock screen, the login window and other system prompts. All frames are in AppKit screen coordinates.
enum OPDFocusPlacement {
    static let margin: CGFloat = 8

    /// Where the keyboard goes for the focus as it is now. `frame` is its docked or floating frame, `field` the frame
    /// of the focused input and `owner` the kind of its process (nil when nothing takes text).
    static func target(_ frame: CGRect, field: CGRect?, owner: OPDInputOwner?, in screen: CGRect) -> CGRect {
        keyboardFrame(frame, clearOf: promptArea(field: field, owner: owner, in: screen), in: screen)
    }

    /// What the keyboard keeps clear of: the field of a system prompt, or, when its frame is unknown or has no area
    /// and it belongs to loginwindow, the password area of the lock screen and the login window. The dialogs of
    /// SecurityAgent and coreautha sit in the middle of the screen, clear of a keyboard at the bottom edge, and the
    /// windows of apps make room for the keyboard themselves.
    static func promptArea(field: CGRect?, owner: OPDInputOwner?, in screen: CGRect) -> CGRect? {
        guard let owner, owner.isSystemPrompt else { return nil }
        if let field, !field.isEmpty { return field }
        return owner == .loginwindow ? defaultPromptArea(in: screen) : nil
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
