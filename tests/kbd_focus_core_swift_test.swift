// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDKeyboardFocusCore.swift: the keyboard follows the input focus alone, on the desktop,
// in system password prompts, on the lock screen and in the login window alike.
//
// The process paths are those of macOS 27.3. The lock screen and login window cases use what the tablet
// logged: the login window keyboard (root, Accessibility trusted) found SecurityAgent's AXTextField (pid
// 303), and loginwindow holds Secure Event Input while its password field is the first responder.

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
private let fromLoginwindow = OPDAXScope.system(.systemPrompt, pid: loginwindowPID)
private let fromAgent = OPDAXScope.system(.systemPrompt, pid: agentPID)
private let fromSafari = OPDAXScope.system(.app, pid: 700)

/// What the monitor does with a look: the defaults are those of a look that may hide the keyboard.
private func act(
    _ ax: OPDAXFocus, _ secure: OPDSecureInputHolder,
    autoPopup: Bool = true, silenced: Bool = false, suppressed: Bool = false, typing: Bool = false, mayHide: Bool = true
) -> OPDKeyboardFocusAction {
    OPDKeyboardFocusPolicy.action(
        for: OPDKeyboardFocusPolicy.verdict(ax: ax, secure: secure),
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
        testPlacement()
        testDefaultPromptArea()
        if failures > 0 {
            print("FAIL: kbd_focus_core_swift_test (\(failures) failures)")
            exit(1)
        }
        print("PASS: kbd_focus_core_swift_test (lock screen, login window, SecurityAgent, PIN, desktop, placement)")
    }

    static func testOwners() {
        for path in [loginwindow, securityAgent, securityAgentHelper, coreautha] {
            check(OPDInputOwner(path: path) == .systemPrompt, "\(path) is a system prompt")
        }
        for path in [safari, terminal, "/Users/x/loginwindow", "/Applications/SecurityAgent.app/Contents/MacOS/SecurityAgent"] {
            check(OPDInputOwner(path: path) == .app, "\(path) is an app")
        }
        check(noSecure == .none && !noSecure.isOn && !noSecure.isApp, "Secure Event Input off")
        check(lockScreenSecure.isSystemPrompt && agentSecure.isSystemPrompt, "prompts hold Secure Event Input")
        check(lockScreenSecure.pid == loginwindowPID, "the holder's process")
        check(OPDSecureInputHolder(isSecureInput: true, holderPID: 0, holderPath: nil).isSystemPrompt, "an unknown holder may be a prompt")
        check(OPDSecureInputHolder(isSecureInput: true, holderPID: 12, holderPath: nil) == .unknown, "a holder whose path is unknown")
        check(!terminalSecure.isSystemPrompt && terminalSecure.isApp, "a terminal is no prompt")
    }

    /// The keyboard or the control center starts while the screen is locked: it decides from the focus at once, with no
    /// lock notification and no unlock status. loginwindow holds Secure Event Input: its password field has the focus.
    static func testLaunchOnLockScreen() {
        check(act(.field(.password, owner: .systemPrompt, frame: passwordField, scope: fromLoginwindow), lockScreenSecure)
              == .show(.password), "launch, password field seen")
        check(act(.field(.password, owner: .systemPrompt, frame: .zero, scope: fromLoginwindow), lockScreenSecure)
              == .show(.password), "launch, password field without a frame yet")
        // Accessibility cannot reach loginwindow: it fails, finds nothing, or asks the app behind the lock screen.
        check(act(.failed, lockScreenSecure) == .show(.password), "launch, Accessibility fails")
        check(act(.noText(.app), lockScreenSecure) == .show(.password), "launch, the system-wide query has no element")
        check(act(.noText(.system(.app, pid: 700)), lockScreenSecure) == .show(.password), "launch, a stand-in element of an app")
        check(act(.field(.normal, owner: .app, frame: CGRect(x: 0, y: 500, width: 400, height: 20), scope: fromSafari),
                  lockScreenSecure) == .show(.password), "launch, the desktop field from before the lock")
        check(act(.unavailable, lockScreenSecure) == .show(.password), "launch without Accessibility")
        // The display is off and loginwindow has not taken Secure Event Input: nothing to type into.
        check(act(.noText(.app), noSecure) == .hide, "launch, nothing focused")
    }

    static func testLockScreenPasswordField() {
        // Only the system-wide focus on loginwindow itself can tell that its password field lost the focus.
        check(act(.noText(fromLoginwindow), lockScreenSecure) == .hide, "loginwindow reports no text input")
        check(act(.field(.password, owner: .systemPrompt, frame: passwordField, scope: fromLoginwindow), lockScreenSecure)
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
                       .field(.normal, owner: .app, frame: .zero), .noText(fromSafari)] {
                check(act(ax, secure) == .show(.password), "\(ax) under \(secure) shows")
                check(act(ax, secure, suppressed: true) == .keep, "\(ax) under \(secure) keeps a keyboard put away by hand")
            }
        }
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
        // The list of users: the system-wide focus is on loginwindow or SecurityAgent, and nothing there takes text.
        check(act(.noText(fromLoginwindow), lockScreenSecure) == .hide, "list of users")
        check(act(.noText(fromLoginwindow), agentSecure) == .hide, "list of users, SecurityAgent holds it")
        check(act(.noText(fromAgent), lockScreenSecure) == .hide, "list of users, SecurityAgent has the focus")
        // The password field of the chosen user belongs to SecurityAgent (pid 303 in the tablet's log).
        check(act(.field(.password, owner: .systemPrompt, frame: field, scope: fromAgent), agentSecure) == .show(.password),
              "password field")
        check(act(.field(.password, owner: .systemPrompt, frame: field, scope: fromAgent), lockScreenSecure) == .show(.password),
              "password field while loginwindow holds Secure Event Input")
        // The name field of "Other User", without Secure Event Input; a hidden one has no focus a user could see.
        check(act(.field(.normal, owner: .systemPrompt, frame: field, scope: fromLoginwindow), noSecure) == .show(.normal),
              "user name field")
        check(act(.field(.normal, owner: .systemPrompt, frame: .zero, scope: fromLoginwindow), noSecure) == .hide, "hidden field")
    }

    static func testSecurityAgentPrompt() {
        let field = CGRect(x: 500, y: 400, width: 260, height: 24)
        check(act(.field(.password, owner: .systemPrompt, frame: field, scope: fromAgent), agentSecure) == .show(.password),
              "authorization dialog")
        // Accessibility still reports the app below the dialog, or does not answer.
        check(act(.field(.url, owner: .app, frame: field), agentSecure) == .show(.password), "stale app focus")
        check(act(.failed, agentSecure) == .show(.password), "Accessibility fails")
        let coreauthaSecure = OPDSecureInputHolder(isSecureInput: true, holderPID: 900, holderPath: coreautha)
        check(act(.field(.password, owner: .systemPrompt, frame: field, scope: .system(.systemPrompt, pid: 900)), coreauthaSecure)
              == .show(.password), "LocalAuthentication")
        // The dialog closes and the app below has no text focus.
        check(act(.noText(.app), noSecure) == .hide, "dialog closed")
    }

    /// OPDUnlock draws a PIN pad or a pattern in the login window: buttons, no text input.
    static func testPinScreen() {
        check(act(.noText(fromAgent), agentSecure) == .hide, "PIN pad")
        check(act(.noText(fromAgent), lockScreenSecure) == .hide, "PIN pad, loginwindow holds Secure Event Input")
        check(act(.noText(fromAgent), noSecure) == .hide, "PIN pad without Secure Event Input")
        // "Use system password" focuses its SecureField.
        let field = CGRect(x: 450, y: 500, width: 380, height: 30)
        check(act(.field(.password, owner: .systemPrompt, frame: field, scope: fromAgent), agentSecure) == .show(.password),
              "system password")
    }

    static func testDesktop() {
        let field = CGRect(x: 10, y: 600, width: 500, height: 30)
        check(act(.field(.url, owner: .app, frame: field, scope: fromSafari), noSecure) == .show(.url), "address field")
        check(act(.field(.search, owner: .systemPrompt, frame: field), noSecure) == .show(.search), "Spotlight")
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
        check(serves(.systemPrompt, lockScreenSecure) && !serves(.app, lockScreenSecure), "only the prompt's field places the keyboard")
        check(serves(.app, safariSecure) && serves(.app, noSecure), "an app's field on the desktop")
    }

    static func testWithoutAccessibility() {
        check(act(.unavailable, agentSecure) == .show(.password), "Secure Event Input of a prompt shows it")
        // A password field or a terminal: the full layout serves both.
        check(act(.unavailable, safariSecure) == .show(.normal), "app password field")
        check(act(.unavailable, terminalSecure) == .show(.normal), "terminal")
        check(act(.unavailable, noSecure) == .keep, "a keyboard shown by hand stays")
    }

    static func testUserChoices() {
        let field = OPDAXFocus.field(.password, owner: .systemPrompt, frame: passwordField, scope: fromLoginwindow)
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
        // The field Accessibility reported counts; on the desktop nothing is kept clear of (windows make room instead).
        check(OPDFocusPlacement.promptArea(field: passwordField, isSystemPrompt: true, in: landscape) == passwordField,
              "the reported field")
        check(OPDFocusPlacement.promptArea(field: passwordField, isSystemPrompt: false, in: landscape) == nil, "no prompt")
        check(OPDFocusPlacement.promptArea(field: nil, isSystemPrompt: true, in: landscape)
              == OPDFocusPlacement.defaultPromptArea(in: landscape), "unknown field: the default area")
        check(OPDFocusPlacement.promptArea(field: .zero, isSystemPrompt: true, in: landscape)
              == OPDFocusPlacement.defaultPromptArea(in: landscape), "a field without a frame: the default area")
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
