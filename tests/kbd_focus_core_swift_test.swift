// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDKeyboardFocusCore.swift: the keyboard follows the focused element of the whole system, on the
// desktop, in system password prompts, on the lock screen and in the login window alike.
//
// The process paths are those of macOS 27.3. The lock screen cases use what the tablet measured (macOS 27.3.1, landscape,
// sampled every 0.5 s from an app process that runs NSApplication): on the desktop the system-wide focus is the focused
// element of the app in front; for 1 to 2 s after the lock it is the AXApplication element of that app (System Settings)
// while Secure Event Input stays off; then loginwindow (pid 184) holds Secure Event Input and the system-wide focus is its
// AXTextField or AXSecureTextField at 563,746 (top left origin), 133 x 18, without a tap. In the login window the
// password field belongs to SecurityAgent (pid 303 in the tablet's log).

import CoreGraphics
import Foundation

private nonisolated(unsafe) var failures = 0

private func check(_ cond: Bool, _ msg: String, line: UInt = #line) {
    if !cond {
        failures += 1
        print("FAIL [\(line)]: \(msg)")
    }
}

private let loginwindow = "/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow"
private let securityAgent = "/System/Library/Frameworks/Security.framework/Versions/A/MachServices/SecurityAgent.bundle/Contents/MacOS/SecurityAgent"
private let securityAgentHelper = "/System/Library/Frameworks/Security.framework/Versions/A/MachServices/SecurityAgentHelper-arm64.xpc/Contents/MacOS/SecurityAgentHelper-arm64"
private let coreautha = "/System/Library/Frameworks/LocalAuthentication.framework/Support/coreautha.bundle/Contents/MacOS/coreautha"
private let safari = "/Applications/Safari.app/Contents/MacOS/Safari"
private let terminal = "/System/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal"

private let lwPID: pid_t = 184
private let agentPID: pid_t = 303
private let lockHolder = OPDSecureInputHolder(isSecureInput: true, holderPID: lwPID, holderPath: loginwindow)
private let agentHolder = OPDSecureInputHolder(isSecureInput: true, holderPID: agentPID, holderPath: securityAgent)
private let unknownHolder = OPDSecureInputHolder(isSecureInput: true, holderPID: 0, holderPath: nil)
private let noHolder = OPDSecureInputHolder(isSecureInput: false, holderPID: 0, holderPath: nil)
private let safariHolder = OPDSecureInputHolder(isSecureInput: true, holderPID: 700, holderPath: safari)
private let terminalHolder = OPDSecureInputHolder(isSecureInput: true, holderPID: 701, holderPath: terminal)

private let landscape = CGRect(x: 0, y: 0, width: 1260, height: 840)
private let portrait = CGRect(x: 0, y: 0, width: 840, height: 1260)
/// loginwindow's password field as measured, in AppKit coordinates of the landscape screen.
private let lockField = CGRect(x: 563, y: 76, width: 133, height: 18)
private let docked = CGRect(x: 6, y: 6, width: 1248, height: 320)

/// Elements of the system-wide focus.
private func element(_ owner: OPDInputOwner?, _ role: String, subrole: String = "", editable: Bool = false,
                     kind: OPDInputContextKind = .normal, frame: CGRect? = nil, id: UInt) -> OPDSystemFocus {
    .element(OPDFocusElement(owner: owner, processName: "\(owner.map { "\($0)" } ?? "?")", role: role, subrole: subrole,
                             isEditable: editable, kind: kind, frame: frame, identity: id))
}

private let lockPassword = element(.loginwindow, "AXTextField", subrole: "AXSecureTextField", editable: true, kind: .password,
                                   frame: lockField, id: 10)
private let settingsApp = element(.app, "AXApplication", id: 20)
private let desktopButton = element(.app, "AXButton", id: 21)
private let desktopField = element(.app, "AXTextField", editable: true, kind: .url, frame: CGRect(x: 10, y: 600, width: 500, height: 30), id: 22)
private let electronArea = element(.app, "AXTextArea", editable: true, frame: .zero, id: 23)

/// What applyFocus in OPDFocusMonitor does with one look: the choices made by the user hold until the element changes,
/// and a keyboard the user asked for is never hidden while it holds.
private struct Monitor {
    var manualShow = OPDFocusPin()
    var manualDismissal = OPDFocusPin()
    var autoPopup = true
    var silenced = false
    var typing = false

    /// The keyboard came up (noteShown): one the user asked for, by hand or with a double tap, is pinned.
    mutating func shown(by request: OPDShowRequest) {
        guard request.pinsFocus else { return }
        manualShow.begin()
        manualDismissal.end()
    }

    /// `mayHide`: the look was started by an event that may hide (a tap, a lift, a focus notification, Secure Event Input
    /// going off); false for the polling and the moment a finger lands.
    mutating func look(_ focus: OPDSystemFocus, _ secure: OPDSecureInputHolder = noHolder, mayHide: Bool = true) -> OPDKeyboardFocusAction {
        var held = manualShow.isActive
        var suppressed = manualDismissal.isActive
        if case .element(let e) = focus {
            held = manualShow.observe(e.identity)
            suppressed = manualDismissal.observeDismissedField(e)
        }
        return OPDKeyboardFocusPolicy.action(
            for: OPDKeyboardFocusPolicy.verdict(focus, secure: secure), autoPopup: autoPopup, isSilenced: silenced,
            isSuppressed: suppressed, isTyping: typing, mayHide: mayHide && !held)
    }
}

private func act(_ focus: OPDSystemFocus, _ secure: OPDSecureInputHolder = noHolder, mayHide: Bool = true) -> OPDKeyboardFocusAction {
    var m = Monitor()
    return m.look(focus, secure, mayHide: mayHide)
}

@main
struct KeyboardFocusCoreTest {
    static func testReadOnlyTextArea() {
        var queries = [String]()
        func readOnly(_ role: String = "AXTextArea", subrole: String? = "", owner: OPDInputOwner = .app,
                      kind: OPDInputContextKind = .normal, frame: CGRect? = CGRect(x: 250, y: 10, width: 460, height: 304),
                      value: Bool? = false, replacement: Bool? = false, selection: Bool? = true,
                      noEditFlag: Bool = true, enabledKnown: Bool = true) -> Bool {
            queries = []
            return OPDKeyboardFocusPolicy.isReadOnlyTextArea(
                role: role, subrole: subrole, owner: owner, kind: kind, frame: frame,
                enabledKnown: enabledKnown,
                canSet: { name in
                    queries.append(name)
                    switch name {
                    case "AXValue": return value
                    case "AXSelectedText": return replacement
                    case "AXSelectedTextRange": return selection
                    default: fatalError("unexpected accessibility attribute")
                    }
                }, noEditFlag: { noEditFlag })
        }
        check(readOnly(), "a selectable read-only area does not take text")
        check(!readOnly(enabledKnown: false) && queries.isEmpty, "failed enablement queries keep input available")
        check(!readOnly(value: true), "an editable text area accepts typing")
        check(queries == ["AXValue"], "writable text needs a single access check")
        check(!readOnly(replacement: true), "selection replacement accepts typing")
        check(!readOnly(selection: false), "missing selection support is inconclusive")
        check(!readOnly(noEditFlag: false), "an editing declaration or failed query preserves input")
        check(!readOnly(value: nil) && !readOnly(replacement: nil) && !readOnly(selection: nil),
              "an unknown write result keeps input available")
        for role in ["AXTextField", "AXTextView", "AXSecureTextField", "AXWebArea", "AXSearchField", "AXComboBox"] {
            check(!readOnly(role) && queries.isEmpty, "unrelated roles need no write probes")
        }
        for kind in [OPDInputContextKind.terminal, .messaging, .search, .password, .url, .email] {
            check(!readOnly(kind: kind) && queries.isEmpty, "specialized inputs keep their focus")
        }
        check(!readOnly(owner: .loginwindow) && !readOnly(owner: .authorizationPrompt), "system prompts")
        check(!readOnly(subrole: "AXSearchField") && !readOnly(subrole: nil), "special or unresolved subrole")
        check(!readOnly(frame: nil) && !readOnly(frame: .zero)
            && !readOnly(frame: CGRect(x: 0, y: 0, width: 1, height: 18)), "input proxies")
    }

    static func testReadOnlyTypingRetry() {
        let id = OPDKeyboardFocusPolicy.readOnlyAreaID
        let page = element(.app, "AXTextArea", frame: landscape, id: 80)
        var m = Monitor()
        check(id(element(.app, "AXTextArea", frame: landscape, id: 0)) == nil, "missing identity")
        m.typing = true
        check(m.look(page) == .keep && id(page) == 80, "typing defers hiding on read-only text")
        m.typing = false
        check(m.look(page) == .hide, "the same read-only area after typing")
        for other in [OPDSystemFocus.unknown, .unavailable, element(.app, "AXWebArea", id: 80),
                      element(nil, "AXTextArea", frame: landscape, id: 80),
                      element(.app, "AXTextArea", subrole: "AXSearchField", frame: landscape, id: 80),
                      element(.app, "AXTextArea", kind: .terminal, frame: landscape, id: 80),
                      element(.app, "AXTextArea", id: 80),
                      element(.app, "AXWindow", id: 80), element(.app, "AXTextArea", editable: true, frame: landscape, id: 80),
                      element(.app, "AXTextArea", frame: .zero, id: 80), element(.app, "AXTextArea", frame: landscape, id: 81)] {
            check(id(other) != id(page), "a different or uncertain focus cannot complete this hide")
        }
    }

    static func main() {
        testReadOnlyTextArea()
        testReadOnlyTypingRetry()
        testOwners()
        testMeasuredLock()
        testStaleLoginwindowHold()
        testQueryFails()
        testWithoutAccessibility()
        testLoginWindow()
        testDesktop()
        testPasswordLayout()
        testManualShow()
        testManualDismissal()
        testAddressKind()
        testDismissedWindowRetap()
        testUserChoices()
        testLift()
        testTapFocusRetry()
        testSubscriptionRetry()
        testDoubleTap()
        testAfterSecureInputOff()
        testPollDropsPromptLayout()
        testPollLog()
        testPlacement()
        testDefaultPromptArea()
        if failures > 0 {
            print("FAIL: kbd_focus_core_swift_test (\(failures) failures)")
            exit(1)
        }
        print("PASS: kbd_focus_core_swift_test (measured lock, stale hold, failed query, no Accessibility, login window, desktop, layout, manual show and hide, double tap, Secure Event Input off, polling, placement)")
    }

    static func testOwners() {
        check(OPDInputOwner(path: loginwindow) == .loginwindow, "loginwindow")
        for path in [securityAgent, securityAgentHelper, coreautha] {
            check(OPDInputOwner(path: path) == .authorizationPrompt, "\(path) is an authorization prompt")
        }
        for path in [safari, terminal, "/Users/x/loginwindow", "/Applications/SecurityAgent.app/Contents/MacOS/SecurityAgent"] {
            check(OPDInputOwner(path: path) == .app, "\(path) is an app")
        }
        check(noHolder == .none && !noHolder.isOn && !noHolder.isApp && noHolder.owner == nil, "Secure Event Input off")
        check(lockHolder.isSystemPrompt && agentHolder.isSystemPrompt && unknownHolder.isSystemPrompt, "prompts hold it")
        check(lockHolder.pid == lwPID && lockHolder.owner == .loginwindow, "the holder's process")
        check(unknownHolder == .unknown && unknownHolder.owner == nil, "a holder that could not be read")
        check(OPDSecureInputHolder(isSecureInput: true, holderPID: 12, holderPath: nil) == .unknown, "a holder whose path is unknown")
        check(!terminalHolder.isSystemPrompt && terminalHolder.isApp, "a terminal is no prompt")
    }

    /// The lock measured on the tablet (see the header), with the keyboard up on the desktop.
    static func testMeasuredLock() {
        // 0 to 2 s after the lock: no hold, the system-wide focus is System Settings' AXApplication.
        check(OPDKeyboardFocusPolicy.verdict(settingsApp, secure: noHolder) == .notFocused, "before the hold: nothing takes text")
        check(act(settingsApp) == .hide, "before the hold: a look that may hide hides")
        var typing = Monitor()
        typing.typing = true
        check(typing.look(settingsApp) == .keep, "before the hold: typing keeps the keyboard")

        // loginwindow holds Secure Event Input and the system-wide focus is its password field: shown at once, by the
        // look that the change of Secure Event Input starts or by the polling.
        check(act(lockPassword, lockHolder, mayHide: false) == .show(.password), "the look after Secure Event Input goes on")
        check(act(lockPassword, lockHolder) == .show(.password), "a tap on the field")
        let placed = OPDFocusPlacement.target(docked, field: lockField, owner: .loginwindow, in: landscape)
        check(placed.minY == 102 && placed.size == docked.size, "the keyboard sits 8 points above the field, at y = 102")
        check(!placed.intersects(lockField), "the field stays visible")
        // The field reported as AXTextField without the secure subrole takes text too, with the full layout.
        let plain = element(.loginwindow, "AXTextField", editable: true, frame: lockField, id: 11)
        check(act(plain, lockHolder) == .show(.normal), "loginwindow's AXTextField")

        // The unlock: Secure Event Input goes off and the desktop's focus decides.
        check(act(desktopField) == .show(.url), "unlocked into a text field")
        check(OPDFocusPlacement.target(docked, field: CGRect(x: 10, y: 600, width: 500, height: 30), owner: .app, in: landscape) == docked,
              "unlocked: docked, the app makes room itself")
        check(act(desktopButton) == .hide, "unlocked onto a button")
    }

    /// loginwindow can keep holding Secure Event Input after the unlock (a known macOS issue). The holder plays no part
    /// in the decision: the system-wide focus on the desktop decides.
    static func testStaleLoginwindowHold() {
        check(OPDKeyboardFocusPolicy.verdict(desktopButton, secure: lockHolder) == .notFocused, "a button of an app: no focus")
        check(act(desktopButton, lockHolder) == .hide, "a tap hides the keyboard")
        check(act(desktopButton, lockHolder, mayHide: false) == .keep, "the polling neither hides nor shows")
        check(act(settingsApp, lockHolder, mayHide: false) == .keep, "an app's AXApplication element, polled")
        check(act(desktopField, lockHolder) == .show(.url), "an app's text field: its own layout")
        check(act(electronArea, lockHolder) == .show(.normal), "an app's text area of no size")
        // Another process held it for a while (a Safari password field) and loginwindow holds it again: nothing changes.
        for holder in [safariHolder, lockHolder] {
            check(act(desktopButton, holder, mayHide: false) == .keep, "polled under \(holder): no keyboard")
        }
        check(OPDFocusPlacement.target(docked, field: nil, owner: nil, in: landscape) == docked, "nothing lifts the keyboard")
    }

    /// A query that fails, times out, returns no element or an element of this process changes nothing.
    static func testQueryFails() {
        for holder in [noHolder, lockHolder, agentHolder, safariHolder, unknownHolder] {
            check(OPDKeyboardFocusPolicy.verdict(.unknown, secure: holder) == .unknown, "unknown under \(holder)")
            check(act(.unknown, holder) == .keep && act(.unknown, holder, mayHide: false) == .keep, "nothing changes under \(holder)")
        }
        // Nor does it end a choice made by hand.
        var m = Monitor()
        m.manualShow.begin()
        _ = m.look(lockPassword, lockHolder)
        _ = m.look(.unknown, lockHolder)
        check(m.manualShow.isActive && m.look(lockPassword, lockHolder) == .show(.password), "a failed look keeps the manual show")
    }

    /// Without Accessibility, or over this process's own windows, the holder of Secure Event Input stands in.
    static func testWithoutAccessibility() {
        let v = OPDKeyboardFocusPolicy.verdict
        check(v(.unavailable, lockHolder) == .focused(.password), "loginwindow holds it")
        check(v(.unavailable, agentHolder) == .focused(.password), "SecurityAgent holds it")
        check(v(.unavailable, unknownHolder) == .focused(.password), "a holder that could not be read")
        // An app's password field cannot be told from a terminal: the full layout serves both.
        check(v(.unavailable, safariHolder) == .focused(.normal) && v(.unavailable, terminalHolder) == .focused(.normal), "an app holds it")
        check(v(.unavailable, noHolder) == .unknown && act(.unavailable) == .keep, "no holder: a keyboard shown by hand stays")
        // The place: the holder's kind stands in for the field's process.
        let lockArea = OPDFocusPlacement.defaultPromptArea(in: landscape)
        check(OPDFocusPlacement.promptArea(field: nil, owner: lockHolder.owner, in: landscape) == lockArea, "loginwindow: its password area")
        check(OPDFocusPlacement.promptArea(field: nil, owner: agentHolder.owner, in: landscape) == nil, "SecurityAgent: its dialog is in the middle")
        check(OPDFocusPlacement.promptArea(field: nil, owner: unknownHolder.owner, in: landscape) == nil, "unknown holder: nothing")
    }

    static func testLoginWindow() {
        let field = CGRect(x: 550, y: 76, width: 160, height: 28)
        // The password field of the chosen user belongs to SecurityAgent.
        let agentPassword = element(.authorizationPrompt, "AXTextField", subrole: "AXSecureTextField", editable: true, kind: .password,
                                    frame: field, id: 30)
        for holder in [agentHolder, lockHolder, noHolder] {
            check(act(agentPassword, holder) == .show(.password), "SecurityAgent's password field under \(holder)")
        }
        check(OPDFocusPlacement.target(docked, field: field, owner: .authorizationPrompt, in: landscape).minY == field.maxY + OPDFocusPlacement.margin,
              "lifted above SecurityAgent's field")
        // The list of users and OPDUnlock's PIN pad: buttons, no text input.
        check(act(element(.loginwindow, "AXButton", id: 31), lockHolder) == .hide, "list of users")
        check(act(element(.authorizationPrompt, "AXButton", id: 32), lockHolder) == .hide, "PIN pad while loginwindow holds")
        check(act(element(.authorizationPrompt, "AXButton", id: 32), agentHolder) == .hide, "PIN pad while SecurityAgent holds")
        // The name field of "Other User"; a field of a prompt whose frame has no area is hidden.
        check(act(element(.loginwindow, "AXTextField", editable: true, frame: field, id: 33)) == .show(.normal), "user name field")
        check(act(element(.loginwindow, "AXTextField", editable: true, frame: .zero, id: 34)) == .hide, "hidden field of a prompt")
        check(act(element(.loginwindow, "AXTextField", editable: true, frame: nil, id: 35)) == .show(.normal), "a prompt field without a frame")
        // LocalAuthentication.
        let coreauthaHolder = OPDSecureInputHolder(isSecureInput: true, holderPID: 900, holderPath: coreautha)
        check(act(element(.authorizationPrompt, "AXSecureTextField", editable: true, kind: .password, frame: field, id: 36), coreauthaHolder)
              == .show(.password), "coreautha")
    }

    static func testDesktop() {
        check(act(desktopField) == .show(.url), "address field")
        check(act(element(.app, "AXTextField", subrole: "AXSearchField", editable: true, kind: .search, frame: lockField, id: 40)) == .show(.search),
              "Spotlight")
        check(act(electronArea) == .show(.normal), "Electron types through a text area of no size")
        check(act(element(.app, "AXTextArea", editable: true, frame: nil, id: 41)) == .show(.normal), "a text area without a frame")
        check(act(element(nil, "AXTextField", editable: true, frame: nil, id: 42)) == .show(.normal), "a process that could not be read")
        check(act(element(.app, "AXTextField", editable: false, frame: lockField, id: 43)) == .hide, "a disabled field")
        // A web password field, and the web area around it, while Safari holds Secure Event Input.
        let webPassword = element(.app, "AXTextField", subrole: "AXSecureTextField", editable: true, kind: .password, frame: lockField, id: 44)
        check(act(webPassword, safariHolder) == .show(.password), "web password field")
        let webArea = element(.app, "AXWebArea", id: 45)
        check(act(webArea, safariHolder) == .hide, "a tap on the page hides")
        check(act(webArea, safariHolder, mayHide: false) == .keep, "the polling does not hide")
        var typing = Monitor()
        typing.typing = true
        check(typing.look(webArea, safariHolder) == .keep, "typing keeps the keyboard")
        // Secure Keyboard Entry in a terminal: its text area keeps the terminal keys.
        let terminalArea = element(.app, "AXTextArea", editable: true, kind: .terminal, frame: CGRect(x: 0, y: 0, width: 800, height: 600), id: 46)
        check(act(terminalArea, terminalHolder) == .show(.terminal), "terminal with Secure Keyboard Entry")
        check(act(desktopField, terminalHolder) == .show(.url), "a field elsewhere while a terminal holds it")
    }

    /// The password layout comes from the focused element only: an AXSecureTextField role or subrole.
    static func testPasswordLayout() {
        let v = OPDKeyboardFocusPolicy.verdict
        check(v(lockPassword, lockHolder) == .focused(.password), "loginwindow's secure field")
        check(v(element(.loginwindow, "AXTextField", editable: true, frame: lockField, id: 50), lockHolder) == .focused(.normal),
              "loginwindow's plain text field")
        check(v(desktopField, lockHolder) == .focused(.url), "an app's field while loginwindow holds")
        check(v(element(.app, "AXTextArea", editable: true, kind: .terminal, frame: lockField, id: 51), terminalHolder) == .focused(.terminal),
              "a terminal keeps its keys")
        check(v(desktopField, safariHolder) == .focused(.url), "an app's Secure Event Input alone is no password field")
    }

    /// Shown by hand: no look hides it until the system-wide focused element changes or it is put away by hand.
    static func testManualShow() {
        var pin = OPDFocusPin()
        check(!pin.isActive && !pin.observe(1), "no pin")
        pin.begin()
        check(pin.observe(1) && pin.observe(1), "the first look records the element, the next sees the same")
        check(!pin.observe(2) && !pin.isActive, "another element ends it")
        check(!pin.observe(1), "and it stays ended")
        pin.begin()
        pin.end()
        check(!pin.isActive && !pin.observe(1), "ended by hand")

        // On the desktop with a button in focus: taps that leave the focus where it is do not hide it.
        var m = Monitor()
        m.manualShow.begin()
        check(m.look(desktopButton) == .keep, "the look after the manual show records the button")
        check(m.look(desktopButton) == .keep, "a tap on the same element")
        check(m.look(.unknown) == .keep && m.look(.unavailable) == .keep, "failed looks")
        check(m.look(desktopField) == .show(.url), "the focus moves to a field")
        check(m.look(element(.app, "AXButton", id: 60)) == .hide, "then to another button: hidden as usual")
        // A text field in focus: the keyboard is up anyway, and stays up while the element stays.
        var n = Monitor()
        n.manualShow.begin()
        check(n.look(lockPassword, lockHolder) == .show(.password), "shown by hand on the lock screen")
        check(n.look(lockPassword, lockHolder, mayHide: false) == .show(.password), "polled")
        // Without Accessibility only the hand ends it.
        var o = Monitor()
        o.manualShow.begin()
        check(o.look(.unavailable) == .keep && o.manualShow.isActive, "no element, no end")
    }

    /// Put away by hand: no look shows it until the focused element changes; a tap on the input ends it in the monitor.
    static func testManualDismissal() {
        var m = Monitor()
        m.manualDismissal.begin()
        check(m.look(lockPassword, lockHolder, mayHide: false) == .keep, "the look after the dismissal records the field")
        check(m.look(lockPassword, lockHolder, mayHide: false) == .keep, "the polling does not bring it back")
        check(m.look(lockPassword, lockHolder) == .keep, "a tap elsewhere that leaves the focus there")
        check(m.look(.unknown, lockHolder) == .keep && m.manualDismissal.isActive, "a failed look")
        check(m.look(desktopField) == .show(.url), "the focus moves to another field: shown again")
        check(!m.manualDismissal.isActive, "the dismissal ended")
        // Without Accessibility the dismissal holds until a tap or a manual show ends it.
        var n = Monitor()
        n.manualDismissal.begin()
        check(n.look(.unavailable, lockHolder) == .keep && n.manualDismissal.isActive, "no element")
    }

    static func testAddressKind() {
        for label in ["Email address", "E-mail address", "邮箱地址", "电子邮件地址", "电邮地址", "邮箱"] {
            check(OPDKeyboardFocusPolicy.addressKind(lowercased: label.lowercased()) == .email, "email label: \(label)")
        }
        for label in ["Website address", "网址", "地址", "https://email.invalid", "URL or email"] {
            check(OPDKeyboardFocusPolicy.addressKind(lowercased: label.lowercased()) == .url, "web label: \(label)")
        }
        for label in ["请输入收货地址", "送货地址", "街道地址", "住宅地址", "邮寄地址", "家庭地址",
                      "Shipping address", "DELIVERY ADDRESS", "Street address (required)",
                      "Residential address", "Mailing address", "Postal address", "Billing address", "Form\nHome address\n"] {
            check(OPDKeyboardFocusPolicy.addressKind(lowercased: label.lowercased()) == nil, "postal label: \(label)")
        }
        for label in ["地址栏", "Address", "Search or enter address", "Web address", "IP address",
                      "收货地址查询网址", "Shipping address URL", "https://example.invalid/shipping-address",
                      "Home\nAddress and Search", "Shipping\nAddress", "Search or enter address\nHome address",
                      "邮寄地址\n搜索或输入地址", "Wallstreet address", "Shipping addressable"] {
            check(OPDKeyboardFocusPolicy.addressKind(lowercased: label.lowercased()) == .url, "keep URL label: \(label)")
        }
        check(OPDKeyboardFocusPolicy.addressKind(lowercased: "shipping address or email") == .email, "explicit email hint")
        check(OPDKeyboardFocusPolicy.addressKind(lowercased: "搜索") == nil, "leave search to its own rule")
    }

    static func testDismissedWindowRetap() {
        var pin = OPDFocusPin()
        let home = CGRect(x: 95, y: 124, width: 466, height: 88)
        let point = CGPoint(x: home.midX, y: home.midY)
        func area(_ frame: CGRect?, id: UInt = 8, editable: Bool = true) -> OPDSystemFocus {
            .element(OPDFocusElement(owner: .app, role: "AXTextArea", isEditable: editable, frame: frame, identity: id))
        }
        pin.begin()
        check(!pin.containsRetap(area(home), at: point), "a dismissal has to know its field")
        check(pin.observe(8), "remember the dismissed field")
        check(!pin.containsRetap(area(home.offsetBy(dx: 0, dy: 171)), at: point), "outside the raised field")
        check(pin.containsRetap(area(home), at: point), "inside the same field after its window returns")
        check(!pin.containsRetap(area(home, id: 9), at: point), "different field")
        check(!pin.containsRetap(area(home, editable: false), at: point), "read-only text")
        check(!pin.containsRetap(area(nil), at: point), "missing frame")
        check(!pin.containsRetap(.unknown, at: point), "unconfirmed focus")
        pin.end()
        check(!pin.containsRetap(area(home), at: point), "expired dismissal")

        for kind in [OPDInputContextKind.password, .terminal] {
            let special = OPDFocusElement(owner: .app, role: "AXTextField", isEditable: true,
                                          kind: kind, frame: home, identity: 8)
            pin.begin()
            check(pin.observeDismissedField(special) && !pin.confirmsRetap, "special input keeps tap detection")
            check(!pin.containsRetap(.element(special), at: point), "a special input does not confirm a tap")
        }
        let editors: [(String, String, OPDInputContextKind)] = [
            ("AXTextArea", "", .normal), ("AXTextField", "", .normal),
            ("AXTextField", "AXSearchField", .search), ("AXSearchField", "", .search),
            ("AXTextField", "", .search),
            ("AXTextField", "", .url), ("AXTextArea", "", .url),
            ("AXTextField", "", .email), ("AXTextArea", "", .email),
            ("AXTextField", "", .messaging), ("AXTextArea", "", .messaging)
        ]
        for (role, subrole, kind) in editors {
            var field = OPDFocusElement(owner: .app, role: role, subrole: subrole, isEditable: true,
                                        kind: kind, frame: home, identity: 8)
            let raised = home.offsetBy(dx: 0, dy: 171)
            let oldPoint = CGPoint(x: raised.midX, y: raised.midY)
            pin.begin()
            check(!pin.confirmsRetap, "no geometry before the first look")
            field.frame = raised
            check(pin.observeDismissedField(field) && pin.confirmsRetap, "defer the hit until lift")
            field.frame = home
            check(!pin.containsRetap(.element(field), at: oldPoint, tolerance: 16), "empty old position")
            check(pin.containsRetap(.element(field), at: point), "first tap inside the returned field")
            let near = CGPoint(x: home.minX - 16, y: home.midY)
            check(pin.containsRetap(.element(field), at: near, tolerance: 16), "preserve hit margin")
            check(!pin.containsRetap(.element(field), at: near), "a miss needs a direct hit")
            check(!pin.containsRetap(.element(field), at: CGPoint(x: near.x - 1, y: near.y), tolerance: 16),
                  "outside the hit margin")
            field.frame = CGRect(x: point.x, y: point.y, width: 1, height: 2)
            check(!pin.containsRetap(.element(field), at: point, tolerance: 16), "ignore input proxies before expanding")
            check(pin.observeDismissedField(field) && !pin.confirmsRetap, "a proxy keeps tap detection")
            field.frame = home
            field.isEditable = false
            check(pin.observeDismissedField(field) && !pin.confirmsRetap, "read-only field")
            field.isEditable = true
            check(pin.observeDismissedField(field) && pin.confirmsRetap, "ordinary input again")
            field.identity = 9
            check(!pin.observeDismissedField(field) && !pin.confirmsRetap, "focus changed")
        }
        let tap = OPDDismissedTap(point: point, tolerance: 16, liftedAt: 1)
        check(tap.matchesLift(at: 1.1, moved: false), "synthesized lift can repeat the query")
        check(!tap.matchesLift(at: 1.1, moved: true), "motion cancels a repeated lift")
        check(!tap.matchesLift(at: 1.15, moved: false), "late lift")
        check(!tap.matchesLift(at: 0.9, moved: false), "earlier lift")
    }

    static func testUserChoices() {
        var off = Monitor()
        off.autoPopup = false
        check(off.look(lockPassword, lockHolder) == .keep && off.look(desktopButton) == .keep, "automatic showing off")
        var silenced = Monitor()
        silenced.silenced = true
        check(silenced.look(lockPassword, lockHolder) == .keep, "hardware keyboard attached")
        check(silenced.look(desktopButton) == .hide, "hiding still works")
    }

    static func testSubscriptionRetry() {
        let first = OPDFocusSubscriptionRetry(pid: 31, generation: 4, attempt: 0)
        check(first.stillNeeded(generation: 4, front: 31, active: 0, enabled: true), "launch without a tap needs an observer")
        check(!first.stillNeeded(generation: 5, front: 31, active: 0, enabled: true), "stopping or switching away and back invalidates the request")
        check(!first.stillNeeded(generation: 4, front: 32, active: 0, enabled: true), "a different app is in front")
        check(!first.stillNeeded(generation: 4, front: nil, active: 0, enabled: true), "no app in front")
        check(!first.stillNeeded(generation: 4, front: 31, active: 31, enabled: true), "a tap already attached the observer")
        check(!first.stillNeeded(generation: 4, front: 31, active: 0, enabled: false), "automatic keyboard is off")
        for attempt in 0...5 {
            let retry = OPDFocusSubscriptionRetry(pid: 31, generation: 4, attempt: attempt)
            check(retry.delay(cannotComplete: false) == nil, "no repeated request for unsupported notifications")
            let expected: CFTimeInterval? = attempt < 3 ? [0.15, 0.45, 1.0][attempt] : nil
            check(retry.delay(cannotComplete: true) == expected, "at most three attempts after the first refusal")
        }
    }

    static func testTapFocusRetry() {
        let lift = OPDTapFocusCheck.initial
        let followup = lift.next(takesText: false, cannotComplete: false)
        check(followup == .followup, "the web area can still own focus on release")
        let retry = followup?.next(takesText: false, cannotComplete: true)
        check(retry == .retry, "a busy app may not answer the focus check after release")
        check(retry?.next(takesText: false, cannotComplete: true) == nil, "the retry is bounded")
        check(retry?.next(takesText: true, cannotComplete: false) == nil, "the field now owns focus")
        check(followup?.next(takesText: false, cannotComplete: false) == nil, "no extra read for plain content")
        check(lift.next(takesText: true, cannotComplete: false) == nil, "no followup for a focused field")
        check(lift.next(takesText: false, cannotComplete: true) == .followup, "busy on release")
        check(OPDTapFocusCheck.retry.delay > OPDTapFocusCheck.followup.delay, "let the app finish handling the tap")
        check(OPDTapFocusCheck.retry.delay <= 0.15, "keep the retry within the tap")

        let notice = OPDTapFocusCheck.notification
        check(notice.delay == 0, "read the new focus immediately")
        let replacement = notice.next(takesText: false, cannotComplete: true)
        check(replacement == .retry, "a busy AX notification can supersede the pending lift follow-up")
        check(replacement?.next(takesText: false, cannotComplete: true) == nil, "no retry loop for an unresponsive field")
        check(replacement?.next(takesText: true, cannotComplete: false) == nil, "the notification retry reached the field")
        check(notice.next(takesText: false, cannotComplete: false) == nil, "no second read on an ordinary focus change")
        check(notice.next(takesText: true, cannotComplete: false) == nil, "a focused notification needs no retry")

        let window = OPDTapFocusCheck.window
        let nextField = window.next(takesText: false, cannotComplete: false)
        check(window.delay == 0 && nextField == .followup && nextField?.delay == 0.022,
              "a new window may still report its container before the field")
        check(nextField?.next(takesText: false, cannotComplete: false) == nil, "a plain window stops after one recheck")
        check(window.next(takesText: true, cannotComplete: false) == nil, "no extra read for a ready field")
        check(window.next(takesText: false, cannotComplete: true) == .retry, "one delayed retry for a busy window")
        let recheck = OPDTapFocusCheck.needsRecheck
        check(recheck(true, true) && !recheck(true, false), "only a pending hide needs another read while visible")
        check(recheck(false, false) && recheck(false, true), "a hidden keyboard can still follow a delayed field")

        let detach = OPDTapFocusCheck.afterDisconnect
        let checkOnLoss = detach(true, true, false)
        check(checkOnLoss?.delay == 0, "check focus at disconnect")
        let recovery = checkOnLoss?.next(takesText: false, cannotComplete: true)
        check(recovery == .retry && recovery?.delay == 0.080, "one delayed read after a busy disconnect")
        check(recovery?.next(takesText: false, cannotComplete: true) == nil, "no retry loop on disconnect")
        check(checkOnLoss?.next(takesText: true, cannotComplete: false) == nil, "the current field needs no retry")
        check(checkOnLoss?.next(takesText: false, cannotComplete: false) == nil, "plain content needs no retry")
        check(detach(false, true, false) == nil && detach(true, false, false) == nil && detach(true, true, true) == nil,
              "retry only for a hidden keyboard that respects external keyboards and shows automatically")
    }

    /// The touch screen and the mouse judge a press by the same rule: a drag or a scroll never hides.
    static func testLift() {
        check(OPDKeyboardFocusPolicy.liftMayHide(moved: false), "a tap may hide")
        check(!OPDKeyboardFocusPolicy.liftMayHide(moved: true), "a drag, a scroll, or more fingers")
    }

    /// A double tap shows the keyboard as if by hand: it is there for an input that the system-wide focus does not report
    /// (found by hit-testing the tap), and the look of the lift, which sees the web area around it, does not take it back.
    static func testDoubleTap() {
        var probes = OPDDoubleTapChecks()
        let ticket = probes.begin()
        func reply(_ front: pid_t, _ target: pid_t, muted: Bool = false, again: Bool = true) -> OPDDoubleTapChecks.Decision {
            probes.decision(ticket, startedIn: 20, front: front, target: target, silenced: muted, mayRecheck: again)
        }
        check(reply(20, 22) == .accept && reply(21, 21) == .accept, "Web child or newly focused app")
        check(reply(21, 20) == .drop, "a closed document must not pin the next app")
        check(reply(21, 22) == .recheck && reply(21, 22, again: false) == .drop, "verify a web child once")
        check(reply(20, 20, muted: true) == .drop, "external keyboard connected before the reply")
        probes.cancel()
        check(reply(20, 20) == .drop, "a manual dismissal invalidates a running probe")
        let next = probes.begin()
        check(reply(21, 22) == .drop, "a new tap must not retry a discarded web query")
        check(probes.decision(next, startedIn: 21, front: 21, target: 22, silenced: false, mayRecheck: false) == .accept,
              "a new tap can focus a web child after a manual dismissal")

        check(OPDShowRequest.hand.pinsFocus && OPDShowRequest.doubleTap.pinsFocus && !OPDShowRequest.focus.pinsFocus,
              "the user's requests pin, the focus's do not")
        let webArea = element(.app, "AXWebArea", id: 70)
        var m = Monitor()
        m.shown(by: .doubleTap)
        check(m.look(webArea) == .keep, "the lift: the web area is recorded, the keyboard stays")
        check(m.look(webArea) == .keep, "another tap in the same web area")
        check(m.look(desktopField) == .show(.url), "the focus moves to a field")
        check(m.look(element(.app, "AXButton", id: 71)) == .hide, "then to a button: hidden as usual")
        // A double tap also ends a dismissal by hand.
        var d = Monitor()
        d.manualDismissal.begin()
        _ = d.look(desktopField)
        d.shown(by: .doubleTap)
        check(!d.manualDismissal.isActive && d.look(webArea) == .keep, "a double tap after a dismissal by hand")
        // Without the pin the lift would take it back.
        var f = Monitor()
        f.shown(by: .focus)
        check(f.look(webArea) == .hide, "a keyboard shown by the focus goes with it")
    }

    /// After the unlock the system-wide focus can still name loginwindow's field, or fail, when Secure Event Input goes
    /// off; the looks that follow it may hide. A hide given up because of typing looks once more after the typing.
    static func testAfterSecureInputOff() {
        let looks = OPDKeyboardFocusPolicy.secureOffLooks
        check(looks == [0.3, 1.0], "looks again at 0.3 s and 1 s")
        check(looks.last! > OPDKeyboardFocusPolicy.typingQuiet, "the last one comes after the typing of the password went quiet")
        // Typing the password and its return key ends less than typingQuiet before Secure Event Input goes off.
        var m = Monitor()
        m.typing = true
        check(m.look(lockPassword) == .show(.password), "off: the field still named, the keyboard stays")
        check(m.look(.unknown) == .keep, "0.3 s: the query fails")
        m.typing = false
        check(m.look(desktopButton) == .hide, "1 s: the desktop's button, hidden")
        var n = Monitor()
        n.typing = true
        check(n.look(settingsApp) == .keep, "off within the typing: kept")
        n.typing = false
        check(n.look(settingsApp) == .hide, "a later look of the same focus hides")

        let step = OPDKeyboardFocusPolicy.autoHideStep
        check(step(false, false, true) == .hide && step(false, false, false) == .hide, "no typing: hidden")
        check(step(true, false, true) == .lookAgain, "typed during the debounce: looks again after the typing")
        check(step(true, false, false) == .keep, "the second look gives up for good")
        check(step(false, true, true) == .keep && step(true, true, true) == .keep, "a keyboard the user asked for stays")
        check(OPDKeyboardFocusPolicy.typingQuiet == 0.45, "typing counts for 0.45 s")
    }

    /// The polling never hides; with nothing taking text it gives a keyboard left with the password layout or lifted
    /// above a prompt's field the plain layout at its place (loginwindow still holding Secure Event Input after the
    /// unlock).
    static func testPollDropsPromptLayout() {
        check(act(desktopButton, lockHolder, mayHide: false) == .keep, "polled: not hidden")
        let drops = OPDKeyboardFocusPolicy.dropsPromptLayout
        let none = OPDKeyboardFocusPolicy.verdict(desktopButton, secure: lockHolder)
        check(drops(none, true, true, .password, false), "password layout")
        check(drops(none, true, true, .normal, true), "lifted above the field")
        check(drops(none, true, true, .password, true), "both")
        check(!drops(none, true, true, .normal, false) && !drops(none, true, true, .url, false), "plain and docked: nothing to do")
        check(!drops(none, false, true, .password, true), "other looks hide or keep as they decide")
        check(!drops(none, true, false, .password, false), "the keyboard is down")
        check(!drops(.focused(.password), true, true, .password, true), "a field takes text")
        check(!drops(.unknown, true, true, .password, true), "a failed look changes nothing")
    }

    /// The polling logs a line only when it differs from the last one; any other look logs and lets the next one through.
    static func testPollLog() {
        var log = OPDPollLog()
        check(log.shouldLog("a", isPoll: true) && !log.shouldLog("a", isPoll: true), "a repeated line of the polling")
        check(log.shouldLog("b", isPoll: true), "a changed line")
        check(log.shouldLog("b", isPoll: false) && log.shouldLog("b", isPoll: false), "other looks always log")
        check(log.shouldLog("b", isPoll: true), "the polling logs again after another look")
        check(!log.shouldLog("b", isPoll: true), "and then drops the repeat")
    }

    static func testPlacement() {
        let lifted = OPDFocusPlacement.keyboardFrame(docked, clearOf: lockField, in: landscape)
        check(lifted.minY == lockField.maxY + OPDFocusPlacement.margin && lifted.size == docked.size, "lifted above the field")
        let high = CGRect(x: 500, y: 500, width: 260, height: 24)
        check(OPDFocusPlacement.keyboardFrame(docked, clearOf: high, in: landscape) == docked, "a field above the keyboard")
        check(OPDFocusPlacement.keyboardFrame(docked, clearOf: nil, in: landscape) == docked, "nothing to keep clear of")
        check(OPDFocusPlacement.keyboardFrame(docked, clearOf: .zero, in: landscape) == docked, "empty field")
        let short = CGRect(x: 0, y: 0, width: 1260, height: 400)
        let clamped = OPDFocusPlacement.keyboardFrame(docked, clearOf: lockField, in: short)
        check(clamped.maxY <= short.maxY && clamped.minY >= short.minY, "the keyboard stays on a short screen")
        let area = OPDFocusPlacement.promptArea
        for screen in [landscape, portrait] {
            let lockArea = OPDFocusPlacement.defaultPromptArea(in: screen)
            check(area(lockField, .loginwindow, screen) == lockField && area(lockField, .authorizationPrompt, screen) == lockField,
                  "a prompt's field with an area")
            check(area(nil, .loginwindow, screen) == lockArea && area(.zero, .loginwindow, screen) == lockArea,
                  "loginwindow's field without an area: its password area")
            check(area(nil, .authorizationPrompt, screen) == nil, "a dialog's field without an area: nothing")
            check(area(lockField, .app, screen) == nil && area(lockField, nil, screen) == nil, "an app's field or no focus: nothing")
            let d = CGRect(x: screen.minX + 6, y: screen.minY + 6, width: screen.width - 12, height: 320)
            let locked = OPDFocusPlacement.target(d, field: nil, owner: .loginwindow, in: screen)
            check(!locked.intersects(lockArea) && locked.size == d.size, "lock screen, field unknown: clear of the password area")
        }
    }

    /// The lock screen's password field at the bottom middle, when Accessibility does not tell where it is.
    static func testDefaultPromptArea() {
        for (name, screen) in [("landscape", landscape), ("portrait", portrait),
                               ("2x landscape", CGRect(x: 0, y: 0, width: 1680, height: 1120)),
                               ("offset", CGRect(x: -840, y: 100, width: 840, height: 1260))] {
            let area = OPDFocusPlacement.defaultPromptArea(in: screen)
            check(area.minY == screen.minY && area.midX == screen.midX, "\(name): bottom middle")
            check(area.height >= 200, "\(name): at least the 200 points of the stock layout")
            // The password field (160 wide, 28 tall) and the user name above it, as loginwindow lays them out.
            let fieldBottom = screen.minY + 18 + 0.062 * screen.height
            let stock = CGRect(x: screen.midX - 80, y: fieldBottom, width: 160, height: 64)
            check(area.contains(stock), "\(name): covers the password field and the user name")
            for d in [CGRect(x: screen.minX, y: screen.minY, width: screen.width, height: 320),
                      CGRect(x: screen.minX, y: screen.minY, width: screen.width, height: 420)] {
                let frame = OPDFocusPlacement.keyboardFrame(d, clearOf: area, in: screen)
                check(!frame.intersects(stock) && frame.maxY <= screen.maxY && frame.size == d.size,
                      "\(name): a docked keyboard \(d.height) tall leaves the field free")
            }
            let floating = CGRect(x: screen.minX + 8, y: screen.minY + 8, width: 200, height: 258)
            check(OPDFocusPlacement.keyboardFrame(floating, clearOf: area, in: screen) == floating, "\(name): floating at the side")
        }
        check(OPDFocusPlacement.defaultPromptArea(in: landscape).height == 200, "1260 x 840: 200 points")
        check(OPDFocusPlacement.defaultPromptArea(in: CGRect(x: 0, y: 0, width: 1000, height: 2000)).height == 18 + 124 + 104,
              "a tall screen follows the stock layout")
    }
}
