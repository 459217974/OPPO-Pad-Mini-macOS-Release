// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDKeyboardFocusCore.swift: the keyboard follows the input focus alone, on the desktop,
// in system password prompts, on the lock screen and in the login window alike.
//
// The process paths are those of macOS 27.3. The lock screen and login window cases use what the tablet
// logged: the login window keyboard (root, Accessibility trusted) found SecurityAgent's AXTextField (pid
// 303), and loginwindow holds Secure Event Input while its password field is the first responder. On the
// lock screen the system-wide focus is an element of loginwindow or nothing.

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

private let loginwindowPID: pid_t = 160
private let agentPID: pid_t = 303
private let lockScreenSecure = OPDSecureInputHolder(isSecureInput: true, holderPID: loginwindowPID, holderPath: loginwindow)
private let agentSecure = OPDSecureInputHolder(isSecureInput: true, holderPID: agentPID, holderPath: securityAgent)
private let noSecure = OPDSecureInputHolder(isSecureInput: false, holderPID: 0, holderPath: nil)
private let safariSecure = OPDSecureInputHolder(isSecureInput: true, holderPID: 700, holderPath: safari)
private let terminalSecure = OPDSecureInputHolder(isSecureInput: true, holderPID: 701, holderPath: terminal)

/// Answers of the system-wide focus, with an element of loginwindow, SecurityAgent or an app.
private let fromLoginwindow = OPDAXScope.system(.loginwindow, pid: loginwindowPID)
private let fromAgent = OPDAXScope.system(.authorizationPrompt, pid: agentPID)
private let fromSafari = OPDAXScope.system(.app, pid: 700)

/// What the system-wide query found in a look whose answer is `ax`: the element's process for a system-wide answer,
/// nothing asked otherwise.
private func systemWide(of ax: OPDAXFocus) -> OPDSystemWideAnswer {
    switch ax {
    case .field(_, _, _, .system(let owner, _)), .noText(.system(let owner, _)): return .element(owner)
    default: return .notAsked
    }
}

/// What the monitor does with a look: the defaults are those of a look that may hide the keyboard. A stale hold of
/// loginwindow counts as none, as OPDFocusMonitor.applyFocus does it.
private func act(
    _ ax: OPDAXFocus, _ secure: OPDSecureInputHolder, systemWide sw: OPDSystemWideAnswer? = nil, wasStale: Bool = false,
    autoPopup: Bool = true, silenced: Bool = false, suppressed: Bool = false, typing: Bool = false, mayHide: Bool = true
) -> OPDKeyboardFocusAction {
    let stale = OPDKeyboardFocusPolicy.loginwindowHoldIsStale(systemWide: sw ?? systemWide(of: ax), secure: secure, wasStale: wasStale)
    let holder = OPDKeyboardFocusPolicy.effectiveHolder(secure, isStale: stale)
    return OPDKeyboardFocusPolicy.action(
        for: OPDKeyboardFocusPolicy.verdict(ax: ax, secure: holder),
        autoPopup: autoPopup, isSilenced: silenced, isSuppressed: suppressed, isTyping: typing, mayHide: mayHide)
}

private let passwordField = CGRect(x: 550, y: 70, width: 160, height: 28)
private let landscape = CGRect(x: 0, y: 0, width: 1260, height: 840)
private let portrait = CGRect(x: 0, y: 0, width: 840, height: 1260)

@main
struct KeyboardFocusCoreTest {
    static func main() {
        testOwners()
        testLaunchOnLockScreen()
        testLockScreenPasswordField()
        testNoHideWhileSystemPromptHolds()
        testUnlockToDesktop()
        testLoginWindow()
        testSecurityAgentPrompt()
        testPinScreen()
        testDesktop()
        testPasswordLayout()
        testWithoutAccessibility()
        testUserChoices()
        testOnlyTheHolderSaysNoText()
        testStaleLoginwindowHold()
        testPlacement()
        testPlacementFollowsFocus()
        testDefaultPromptArea()
        testLiftAndManualShow()
        if failures > 0 {
            print("FAIL: kbd_focus_core_swift_test (\(failures) failures)")
            exit(1)
        }
        print("PASS: kbd_focus_core_swift_test (lock screen, login window, SecurityAgent, PIN, desktop, stale hold, placement, lift)")
    }

    static func testOwners() {
        check(OPDInputOwner(path: loginwindow) == .loginwindow, "loginwindow")
        for path in [securityAgent, securityAgentHelper, coreautha] {
            check(OPDInputOwner(path: path) == .authorizationPrompt, "\(path) is an authorization prompt")
        }
        for path in [loginwindow, securityAgent, coreautha] {
            check(OPDInputOwner(path: path).isSystemPrompt, "\(path) is a system prompt")
        }
        for path in [safari, terminal, "/Users/x/loginwindow", "/Applications/SecurityAgent.app/Contents/MacOS/SecurityAgent"] {
            check(OPDInputOwner(path: path) == .app, "\(path) is an app")
        }
        check(noSecure == .none && !noSecure.isOn && !noSecure.isApp, "Secure Event Input off")
        check(lockScreenSecure.isSystemPrompt && agentSecure.isSystemPrompt, "prompts hold Secure Event Input")
        check(lockScreenSecure.pid == loginwindowPID, "the holder's process")
        check(lockScreenSecure.isLoginwindow && !agentSecure.isLoginwindow && !noSecure.isLoginwindow, "loginwindow holds it")
        check(!OPDSecureInputHolder(isSecureInput: true, holderPID: 0, holderPath: nil).isLoginwindow, "an unknown holder")
        check(OPDSecureInputHolder(isSecureInput: true, holderPID: 0, holderPath: nil).isSystemPrompt, "an unknown holder may be a prompt")
        check(OPDSecureInputHolder(isSecureInput: true, holderPID: 12, holderPath: nil) == .unknown, "a holder whose path is unknown")
        check(!terminalSecure.isSystemPrompt && terminalSecure.isApp, "a terminal is no prompt")
    }

    /// The keyboard or the control center starts while the screen is locked: it decides from the focus at once, with no
    /// lock notification and no unlock status. loginwindow holds Secure Event Input: its password field has the focus.
    static func testLaunchOnLockScreen() {
        check(act(.field(.password, owner: .loginwindow, frame: passwordField, scope: fromLoginwindow), lockScreenSecure)
              == .show(.password), "launch, password field seen")
        check(act(.field(.password, owner: .loginwindow, frame: .zero, scope: fromLoginwindow), lockScreenSecure)
              == .show(.password), "launch, password field without a frame yet")
        // Accessibility cannot reach loginwindow: it fails, finds nothing, or the app behind the lock screen answers
        // for itself.
        check(act(.failed, lockScreenSecure, systemWide: .nothing) == .show(.password), "launch, Accessibility fails")
        check(act(.noText(.app), lockScreenSecure, systemWide: .nothing) == .show(.password),
              "launch, the system-wide query has no element")
        check(act(.noText(.app), lockScreenSecure) == .show(.password), "launch, a stand-in element of an app")
        check(act(.field(.normal, owner: .app, frame: CGRect(x: 0, y: 500, width: 400, height: 20)),
                  lockScreenSecure) == .show(.password), "launch, the desktop field from before the lock")
        check(act(.unavailable, lockScreenSecure) == .show(.password), "launch without Accessibility")
        // The display is off and loginwindow has not taken Secure Event Input: nothing to type into.
        check(act(.noText(.app), noSecure) == .hide, "launch, nothing focused")
    }

    static func testLockScreenPasswordField() {
        // Only the system-wide focus on loginwindow itself can tell that its password field lost the focus.
        check(act(.noText(fromLoginwindow), lockScreenSecure) == .hide, "loginwindow reports no text input")
        check(act(.field(.password, owner: .loginwindow, frame: passwordField, scope: fromLoginwindow), lockScreenSecure)
              == .show(.password), "the password field gets the focus")
        // Typing makes it blink out of Accessibility for a moment, and a finger that is just landing may still move it.
        check(act(.noText(fromLoginwindow), lockScreenSecure, typing: true) == .keep, "typing keeps the keyboard")
        check(act(.noText(fromLoginwindow), lockScreenSecure, mayHide: false) == .keep, "an early look does not hide")
    }

    /// The looks of one app (ax_win, ax_focus, a switch of the front app, the look after a tap) while a system prompt
    /// holds the keys: none hides the keyboard, all count as the prompt's field.
    static func testNoHideWhileSystemPromptHolds() {
        for secure in [lockScreenSecure, agentSecure, OPDSecureInputHolder(isSecureInput: true, holderPID: 0, holderPath: nil)] {
            for ax in [OPDAXFocus.noText(.app), .failed, .unavailable,
                       .field(.url, owner: .app, frame: CGRect(x: 0, y: 700, width: 600, height: 24)),
                       .field(.normal, owner: .app, frame: .zero)] {
                check(act(ax, secure) == .show(.password), "\(ax) under \(secure) shows")
                check(act(ax, secure, suppressed: true) == .keep, "\(ax) under \(secure) keeps a keyboard put away by hand")
            }
        }
        // The system-wide focus on an app under a dialog of SecurityAgent or coreautha says nothing about the dialog.
        check(act(.noText(fromSafari), agentSecure) == .show(.password), "an app's element under an authorization dialog")
        // A hide decided before the prompt took the keys does not run once it has them.
        check(!OPDKeyboardFocusPolicy.hideStillHolds(decidedUnderSystemPrompt: false, secureNow: lockScreenSecure),
              "the prompt came up during the delay")
        check(OPDKeyboardFocusPolicy.hideStillHolds(decidedUnderSystemPrompt: false, secureNow: noSecure), "no prompt")
        check(OPDKeyboardFocusPolicy.hideStillHolds(decidedUnderSystemPrompt: false, secureNow: terminalSecure), "a terminal")
        check(OPDKeyboardFocusPolicy.hideStillHolds(decidedUnderSystemPrompt: true, secureNow: lockScreenSecure),
              "loginwindow itself reported no text input")
    }

    static func testUnlockToDesktop() {
        check(act(.noText(.app), noSecure) == .hide, "desktop without focus hides")
        check(act(.noText(fromSafari), noSecure) == .hide, "system-wide focus on a button hides")
        // Electron types through a text area of no size.
        check(act(.field(.normal, owner: .app, frame: .zero), noSecure) == .show(.normal), "a text area of no size")
        check(act(.failed, noSecure) == .hide, "an app that does not answer is no text input")
        check(act(.field(.normal, owner: .app, frame: CGRect(x: 10, y: 600, width: 500, height: 300)), noSecure) == .show(.normal),
              "desktop text field")
    }

    static func testLoginWindow() {
        let field = CGRect(x: 550, y: 76, width: 160, height: 28)
        // The list of users: nothing takes text. The holder's own element says so; no holder, no keyboard.
        check(act(.noText(fromLoginwindow), lockScreenSecure) == .hide, "list of users")
        check(act(.noText(fromAgent), agentSecure) == .hide, "list of users, SecurityAgent holds it")
        check(act(.noText(fromAgent), noSecure) == .hide, "list of users without Secure Event Input")
        // The password field of the chosen user belongs to SecurityAgent (pid 303 in the tablet's log).
        check(act(.field(.password, owner: .authorizationPrompt, frame: field, scope: fromAgent), agentSecure) == .show(.password),
              "password field")
        check(act(.field(.password, owner: .authorizationPrompt, frame: field, scope: fromAgent), lockScreenSecure)
              == .show(.password), "password field while loginwindow holds Secure Event Input")
        // The name field of "Other User", without Secure Event Input; a hidden one has no focus a user could see.
        check(act(.field(.normal, owner: .loginwindow, frame: field, scope: fromLoginwindow), noSecure) == .show(.normal),
              "user name field")
        check(act(.field(.normal, owner: .loginwindow, frame: .zero, scope: fromLoginwindow), noSecure) == .hide, "hidden field")
    }

    static func testSecurityAgentPrompt() {
        let field = CGRect(x: 500, y: 400, width: 260, height: 24)
        check(act(.field(.password, owner: .authorizationPrompt, frame: field, scope: fromAgent), agentSecure) == .show(.password),
              "authorization dialog")
        // Accessibility still reports the app below the dialog, or does not answer.
        check(act(.field(.url, owner: .app, frame: field), agentSecure) == .show(.password), "stale app focus")
        check(act(.failed, agentSecure) == .show(.password), "Accessibility fails")
        let coreauthaSecure = OPDSecureInputHolder(isSecureInput: true, holderPID: 900, holderPath: coreautha)
        check(act(.field(.password, owner: .authorizationPrompt, frame: field, scope: .system(.authorizationPrompt, pid: 900)),
                  coreauthaSecure) == .show(.password), "LocalAuthentication")
        // The dialog closes and the app below has no text focus.
        check(act(.noText(.app), noSecure) == .hide, "dialog closed")
    }

    /// OPDUnlock draws a PIN pad or a pattern in the login window: buttons, no text input.
    static func testPinScreen() {
        check(act(.noText(fromAgent), agentSecure) == .hide, "PIN pad")
        check(act(.noText(fromAgent), noSecure) == .hide, "PIN pad without Secure Event Input")
        // Only the holder's own element can say that nothing takes text: while loginwindow holds Secure Event Input,
        // its password field has the focus whatever SecurityAgent shows.
        check(act(.noText(fromAgent), lockScreenSecure) == .show(.password), "PIN pad, loginwindow holds Secure Event Input")
        // "Use system password" focuses its SecureField.
        let field = CGRect(x: 450, y: 500, width: 380, height: 30)
        check(act(.field(.password, owner: .authorizationPrompt, frame: field, scope: fromAgent), agentSecure) == .show(.password),
              "system password")
    }

    static func testDesktop() {
        let field = CGRect(x: 10, y: 600, width: 500, height: 30)
        check(act(.field(.url, owner: .app, frame: field, scope: fromSafari), noSecure) == .show(.url), "address field")
        check(act(.field(.search, owner: .app, frame: field), noSecure) == .show(.search), "Spotlight")
        check(act(.field(.password, owner: .app, frame: field), safariSecure) == .show(.password), "web password field")
        // WebKit hides the password field from Accessibility while it is typed in.
        check(act(.noText(.app), safariSecure) == .keep, "WebKit password field")
        check(act(.noText(fromSafari), safariSecure) == .keep, "WebKit password field, system-wide")
        check(act(.field(.password, owner: .app, frame: .zero), safariSecure) == .show(.password), "password field without area")
        check(act(.failed, safariSecure) == .keep, "app holding Secure Event Input does not answer")
        // Secure Keyboard Entry in a terminal: Secure Event Input with or without a field, and the terminal keeps its keys.
        check(act(.noText(.app), terminalSecure) == .keep, "terminal without field")
        check(act(.field(.terminal, owner: .app, frame: field), terminalSecure) == .show(.terminal), "terminal field")
        // An app that leaks Secure Event Input does not turn other fields into password fields.
        check(act(.field(.normal, owner: .app, frame: field), terminalSecure) == .show(.normal), "a text field elsewhere")
    }

    static func testPasswordLayout() {
        let layout = OPDKeyboardFocusPolicy.layoutKind
        check(layout(.normal, lockScreenSecure) == .password && layout(.normal, agentSecure) == .password,
              "a password prompt of macOS gets the password layout")
        check(layout(.terminal, terminalSecure) == .terminal, "Secure Keyboard Entry keeps the terminal layout")
        check(layout(.normal, safariSecure) == .normal, "an app's Secure Event Input alone is no password field")
        check(layout(.password, safariSecure) == .password && layout(.password, noSecure) == .password, "a secure text field")
        check(layout(.url, noSecure) == .url, "no Secure Event Input")
        let serves = OPDKeyboardFocusPolicy.fieldServes
        check(serves(.loginwindow, .password, loginwindowPID, lockScreenSecure), "the lock screen's password field")
        check(serves(.authorizationPrompt, .password, agentPID, lockScreenSecure),
              "a password field of SecurityAgent while loginwindow holds the keys (login window)")
        check(serves(.loginwindow, .normal, loginwindowPID, lockScreenSecure), "a field of the holder itself")
        check(!serves(.authorizationPrompt, .normal, agentPID, lockScreenSecure), "a text field of another prompt process")
        check(!serves(.app, .password, 700, lockScreenSecure) && !serves(.app, .normal, 700, agentSecure),
              "an app's field while a prompt holds the keys")
        check(serves(.app, .normal, 700, safariSecure) && serves(.app, .url, 700, noSecure), "an app's field on the desktop")
    }

    static func testWithoutAccessibility() {
        check(act(.unavailable, agentSecure) == .show(.password), "Secure Event Input of a prompt shows it")
        // A password field or a terminal: the full layout serves both.
        check(act(.unavailable, safariSecure) == .show(.normal), "app password field")
        check(act(.unavailable, terminalSecure) == .show(.normal), "terminal")
        check(act(.unavailable, noSecure) == .keep, "a keyboard shown by hand stays")
    }

    static func testUserChoices() {
        let field = OPDAXFocus.field(.password, owner: .loginwindow, frame: passwordField, scope: fromLoginwindow)
        check(act(field, lockScreenSecure, autoPopup: false) == .keep, "automatic showing off")
        check(act(.noText(.app), noSecure, autoPopup: false) == .keep, "automatic hiding off")
        check(act(field, lockScreenSecure, silenced: true) == .keep, "hardware keyboard attached")
        // Put away by hand: it stays away from this field, and hiding still works.
        check(act(field, lockScreenSecure, suppressed: true) == .keep, "dismissed by hand")
        check(act(.noText(.app), noSecure, suppressed: true) == .hide, "dismissed and the focus left")
    }

    static func testPlacement() {
        let docked = CGRect(x: 0, y: 0, width: 1260, height: 320)
        let lifted = OPDFocusPlacement.keyboardFrame(docked, clearOf: passwordField, in: landscape)
        check(lifted.minY == passwordField.maxY + OPDFocusPlacement.margin && lifted.size == docked.size, "lifted above the field")
        check(!lifted.intersects(passwordField), "the field stays visible")
        let high = CGRect(x: 500, y: 500, width: 260, height: 24)
        check(OPDFocusPlacement.keyboardFrame(docked, clearOf: high, in: landscape) == docked, "a field above the keyboard")
        check(OPDFocusPlacement.keyboardFrame(docked, clearOf: nil, in: landscape) == docked, "nothing to keep clear of")
        check(OPDFocusPlacement.keyboardFrame(docked, clearOf: .zero, in: landscape) == docked, "empty field")
        let short = CGRect(x: 0, y: 0, width: 1260, height: 400)
        let clamped = OPDFocusPlacement.keyboardFrame(docked, clearOf: passwordField, in: short)
        check(clamped.maxY <= short.maxY && clamped.minY >= short.minY, "the keyboard stays on a short screen")
        // The prompt field Accessibility reported counts, whoever holds the keys.
        let area = OPDFocusPlacement.promptArea
        for holder in [lockScreenSecure, agentSecure, noSecure] {
            check(area(passwordField, holder, landscape) == passwordField, "the reported field under \(holder)")
        }
        // Without it only loginwindow's password area at the bottom middle is kept clear of. SecurityAgent and coreautha
        // dialogs sit in the middle of the screen, and on the desktop windows make room instead.
        let lockArea = OPDFocusPlacement.defaultPromptArea(in: landscape)
        check(area(nil, lockScreenSecure, landscape) == lockArea, "lock screen, unknown field: the default area")
        check(area(.zero, lockScreenSecure, landscape) == lockArea, "lock screen, a field without a frame: the default area")
        check(area(nil, agentSecure, landscape) == nil, "authorization dialog, unknown field: nothing")
        check(area(nil, OPDSecureInputHolder(isSecureInput: true, holderPID: 0, holderPath: nil), landscape) == nil,
              "unknown holder, unknown field: nothing")
        check(area(nil, noSecure, landscape) == nil && area(nil, safariSecure, landscape) == nil, "desktop")
    }

    /// Only the system-wide focus on an element of the holder of Secure Event Input can say that nothing takes text.
    static func testOnlyTheHolderSaysNoText() {
        check(act(.noText(fromLoginwindow), lockScreenSecure) == .hide, "loginwindow's own element")
        check(act(.noText(fromAgent), agentSecure) == .hide, "SecurityAgent's own element")
        check(act(.noText(fromAgent), lockScreenSecure) == .show(.password), "SecurityAgent's element while loginwindow holds")
        check(act(.noText(fromLoginwindow), agentSecure) == .show(.password), "loginwindow's element while SecurityAgent holds")
        check(act(.noText(.system(.authorizationPrompt, pid: 304)), agentSecure) == .show(.password), "another SecurityAgent process")
        // A holder whose pid is unknown: nothing can say no.
        let unknown = OPDSecureInputHolder(isSecureInput: true, holderPID: 0, holderPath: nil)
        check(act(.noText(fromLoginwindow), unknown) == .show(.password) && act(.noText(fromAgent), unknown) == .show(.password),
              "unknown holder")
        check(OPDKeyboardFocusPolicy.isHolder(fromLoginwindow, of: lockScreenSecure), "loginwindow's element")
        check(!OPDKeyboardFocusPolicy.isHolder(.app, of: lockScreenSecure), "a look of one app")
        check(!OPDKeyboardFocusPolicy.isHolder(fromLoginwindow, of: noSecure), "no holder")
    }

    /// loginwindow keeps Secure Event Input after the unlock (a known macOS issue): the system-wide focus on an element
    /// of an app shows that the lock screen is not in front, and the keyboard follows Accessibility as on the desktop.
    static func testStaleLoginwindowHold() {
        let stale = OPDKeyboardFocusPolicy.loginwindowHoldIsStale
        check(stale(.element(.app), lockScreenSecure, false), "an app's element: stale")
        check(!stale(.element(.loginwindow), lockScreenSecure, true), "loginwindow's element: live again")
        check(!stale(.element(.authorizationPrompt), lockScreenSecure, true), "SecurityAgent's element: live")
        check(!stale(.nothing, lockScreenSecure, true), "the system-wide query fails or has no element, as on the lock screen")
        check(stale(.notAsked, lockScreenSecure, true) && !stale(.notAsked, lockScreenSecure, false),
              "a look of one app keeps what the last system-wide look found")
        check(!stale(.element(.app), agentSecure, false) && !stale(.element(.app), safariSecure, false) && !stale(.element(.app), noSecure, true),
              "only a hold of loginwindow can be stale")
        check(OPDKeyboardFocusPolicy.effectiveHolder(lockScreenSecure, isStale: true) == .none, "a stale hold counts as none")
        check(OPDKeyboardFocusPolicy.effectiveHolder(lockScreenSecure, isStale: false) == lockScreenSecure, "a live hold")

        // On the desktop after the unlock: a text field shows the full layout, a button or an empty spot hides it.
        let field = CGRect(x: 10, y: 600, width: 500, height: 30)
        check(act(.field(.url, owner: .app, frame: field, scope: fromSafari), lockScreenSecure) == .show(.url), "address field")
        check(act(.noText(fromSafari), lockScreenSecure) == .hide, "nothing takes text")
        check(act(.field(.normal, owner: .app, frame: .zero, scope: fromSafari), lockScreenSecure) == .show(.normal),
              "a text area of no size")
        // Later looks of one app go by the last system-wide look.
        check(act(.noText(.app), lockScreenSecure, wasStale: true) == .hide, "an app's notification, stale hold")
        check(act(.field(.normal, owner: .app, frame: field), lockScreenSecure, wasStale: true) == .show(.normal), "an app's field")
        let holder = OPDKeyboardFocusPolicy.effectiveHolder(lockScreenSecure, isStale: true)
        check(OPDKeyboardFocusPolicy.layoutKind(.normal, secure: holder) == .normal, "the full layout")
        check(OPDKeyboardFocusPolicy.fieldServes(owner: .app, kind: .normal, pid: 700, secure: holder), "the app's field places it")
        check(OPDFocusPlacement.promptArea(field: nil, holder: holder, in: landscape) == nil, "nothing lifts it")
        // The screen locks again: loginwindow's element or nothing makes the hold live.
        check(act(.noText(.app), lockScreenSecure, systemWide: .nothing, wasStale: true) == .show(.password), "locked again")
        check(act(.field(.password, owner: .loginwindow, frame: passwordField, scope: fromLoginwindow), lockScreenSecure,
                  wasStale: true) == .show(.password), "locked again, the password field")
    }

    /// The keyboard's frame for the focus as it is now; a keyboard that is up moves there when the focus changes.
    static func testPlacementFollowsFocus() {
        for screen in [landscape, portrait] {
            let docked = CGRect(x: screen.minX + 6, y: screen.minY + 6, width: screen.width - 12, height: 320)
            let target = OPDFocusPlacement.target
            let lockArea = OPDFocusPlacement.defaultPromptArea(in: screen)
            // Typing on the desktop, the keyboard docked.
            let desktop = target(docked, nil, noSecure, screen)
            check(desktop == docked, "desktop: docked")
            // The screen locks with the keyboard up: loginwindow takes the keys, its field's frame is unknown.
            let locked = target(docked, nil, lockScreenSecure, screen)
            check(locked != desktop && !locked.intersects(lockArea) && locked.size == docked.size,
                  "locked with the keyboard up: lifted clear of the password area")
            // Accessibility reports the field: the keyboard sits just above it.
            let field = CGRect(x: screen.midX - 80, y: screen.minY + 70, width: 160, height: 28)
            let onField = target(docked, field, lockScreenSecure, screen)
            check(onField.minY == field.maxY + OPDFocusPlacement.margin, "lifted above the reported field")
            // Unlocked into a desktop field: back to the bottom edge, also while loginwindow's hold is stale.
            check(target(docked, nil, noSecure, screen) == docked, "unlocked: docked again")
            check(target(docked, nil, OPDKeyboardFocusPolicy.effectiveHolder(lockScreenSecure, isStale: true), screen) == docked,
                  "unlocked with a stale hold: docked again")
            // An authorization dialog without its field's frame: docked as usual.
            check(target(docked, nil, agentSecure, screen) == docked, "SecurityAgent, unknown field: docked")
            let dialogField = CGRect(x: screen.midX - 130, y: screen.minY + 100, width: 260, height: 24)
            check(target(docked, dialogField, agentSecure, screen).minY == dialogField.maxY + OPDFocusPlacement.margin,
                  "SecurityAgent, reported field low on the screen: lifted above it")
        }
    }

    /// A keyboard shown by hand stays, and only a tap has the focus looked at again when it lifts.
    static func testLiftAndManualShow() {
        let grace = OPDKeyboardFocusPolicy.manualShowGrace
        check(grace == 0.5, "half a second")
        check(OPDKeyboardFocusPolicy.manualShowHolds(sinceManualShow: 0) && OPDKeyboardFocusPolicy.manualShowHolds(sinceManualShow: 0.49),
              "just shown by hand")
        check(!OPDKeyboardFocusPolicy.manualShowHolds(sinceManualShow: 0.5) && !OPDKeyboardFocusPolicy.manualShowHolds(sinceManualShow: 1000),
              "long ago")
        let looks = OPDKeyboardFocusPolicy.looksAgainAfterLift
        check(looks(false, 1000), "a tap")
        check(!looks(true, 1000), "a drag, a scroll, or more fingers")
        check(!looks(false, 0.1), "the lift of the gesture that showed it")
        check(!looks(true, 0.1), "both")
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
            for docked in [CGRect(x: screen.minX, y: screen.minY, width: screen.width, height: 320),
                           CGRect(x: screen.minX, y: screen.minY, width: screen.width, height: 420)] {
                let frame = OPDFocusPlacement.keyboardFrame(docked, clearOf: area, in: screen)
                check(!frame.intersects(stock) && frame.maxY <= screen.maxY && frame.size == docked.size,
                      "\(name): a docked keyboard \(docked.height) tall leaves the field free")
            }
            // A floating keyboard off to the side stays where it is.
            let floating = CGRect(x: screen.minX + 8, y: screen.minY + 8, width: 200, height: 258)
            check(OPDFocusPlacement.keyboardFrame(floating, clearOf: area, in: screen) == floating, "\(name): floating at the side")
        }
        check(OPDFocusPlacement.defaultPromptArea(in: landscape).height == 200, "1260 x 840: 200 points")
        check(OPDFocusPlacement.defaultPromptArea(in: CGRect(x: 0, y: 0, width: 1000, height: 2000)).height == 18 + 124 + 104,
              "a tall screen follows the stock layout")
    }
}
