// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDKeyboardFocusCore.swift: the keyboard follows the input focus alone, on the desktop,
// in system password prompts, on the lock screen and in the login window alike.
//
// The process paths are those of macOS 27.3. The lock screen and login window cases use what the tablet
// logged: the login window keyboard (root, Accessibility trusted) found SecurityAgent's AXTextField,
// and loginwindow holds Secure Event Input on the lock screen, also before its password field shows.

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

private let lockScreenSecure = OPDSecureInputHolder(isSecureInput: true, holderPath: loginwindow)
private let agentSecure = OPDSecureInputHolder(isSecureInput: true, holderPath: securityAgent)
private let noSecure = OPDSecureInputHolder(isSecureInput: false, holderPath: nil)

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

@main
struct KeyboardFocusCoreTest {
    static func main() {
        testOwners()
        testLaunchOnLockScreen()
        testLockScreenPasswordField()
        testUnlockToDesktop()
        testLoginWindow()
        testSecurityAgentPrompt()
        testPinScreen()
        testDesktop()
        testWithoutAccessibility()
        testUserChoices()
        testPlacement()
        if failures > 0 {
            print("FAIL: kbd_focus_core_swift_test (\(failures) failures)")
            exit(1)
        }
        print("PASS: kbd_focus_core_swift_test (lock screen, login window, SecurityAgent, PIN, desktop)")
    }

    static func testOwners() {
        for path in [loginwindow, securityAgent, securityAgentHelper, coreautha] {
            check(OPDInputOwner(path: path) == .systemPrompt, "\(path) is a system prompt")
        }
        for path in [safari, terminal, "/Users/x/loginwindow", "/Applications/SecurityAgent.app/Contents/MacOS/SecurityAgent"] {
            check(OPDInputOwner(path: path) == .app, "\(path) is an app")
        }
        check(noSecure == .none && !noSecure.isOn, "Secure Event Input off")
        check(lockScreenSecure.isSystemPrompt && agentSecure.isSystemPrompt, "prompts hold Secure Event Input")
        check(OPDSecureInputHolder(isSecureInput: true, holderPath: nil).isSystemPrompt, "an unknown holder may be a prompt")
        check(!OPDSecureInputHolder(isSecureInput: true, holderPath: terminal).isSystemPrompt, "a terminal is no prompt")
    }

    /// The keyboard or the control center starts while the screen is locked: it decides from the focus
    /// at once, with no lock notification and no unlock status.
    static func testLaunchOnLockScreen() {
        // loginwindow shows its password field: Accessibility sees it.
        check(act(.field(.password, owner: .systemPrompt, frame: passwordField), lockScreenSecure) == .show(.password),
              "launch, password field shown: keyboard")
        // The field is still hidden (no area) or nothing is focused: no keyboard until the user taps it.
        check(act(.field(.password, owner: .systemPrompt, frame: .zero), lockScreenSecure) == .hide, "launch, hidden field")
        check(act(.none, lockScreenSecure) == .hide, "launch, no focus")
        // Accessibility cannot reach loginwindow, or reports the desktop app behind the lock screen: the keys
        // go to loginwindow's password field.
        check(act(.failed, lockScreenSecure) == .show(.password), "launch, Accessibility fails")
        check(act(.field(.normal, owner: .app, frame: CGRect(x: 0, y: 500, width: 400, height: 20)), lockScreenSecure)
              == .show(.password), "launch, stale desktop field")
        check(act(.unavailable, lockScreenSecure) == .show(.password), "launch without Accessibility")
        // The display is off and loginwindow has not taken Secure Event Input yet: nothing to type into.
        check(act(.none, noSecure) == .hide, "launch, nothing focused")
    }

    static func testLockScreenPasswordField() {
        // A tap on the lock screen shows the password field and gives it the focus.
        let before = act(.field(.password, owner: .systemPrompt, frame: .zero), lockScreenSecure)
        let after = act(.field(.password, owner: .systemPrompt, frame: passwordField), lockScreenSecure)
        check(before == .hide && after == .show(.password), "the password field gets the focus")
        // Typing makes it blink out of Accessibility for a moment: the keyboard stays.
        check(act(.none, lockScreenSecure, typing: true) == .keep, "typing keeps the keyboard")
        // The finger is just landing: the focus may still move.
        check(act(.none, lockScreenSecure, mayHide: false) == .keep, "an early look does not hide")
        // A wrong password: loginwindow keeps the field and Secure Event Input.
        check(after == act(.field(.password, owner: .systemPrompt, frame: passwordField), lockScreenSecure), "rejected password")
    }

    static func testUnlockToDesktop() {
        // Unlocked into a desktop where nothing takes text.
        check(act(.none, noSecure) == .hide, "desktop without focus hides")
        // Electron types through a text area of no size.
        check(act(.field(.normal, owner: .app, frame: .zero), noSecure) == .show(.normal), "a text area of no size")
        check(act(.failed, noSecure) == .hide, "an app that does not answer is no text input")
        // Unlocked into a text field.
        check(act(.field(.normal, owner: .app, frame: CGRect(x: 10, y: 600, width: 500, height: 300)), noSecure) == .show(.normal),
              "desktop text field")
    }

    static func testLoginWindow() {
        let field = CGRect(x: 550, y: 76, width: 160, height: 28)
        // The list of users: loginwindow already holds Secure Event Input, but no field has the focus.
        check(act(.none, lockScreenSecure) == .hide, "list of users")
        check(act(.none, agentSecure) == .hide, "list of users, SecurityAgent holds it")
        // The password field of the chosen user, and the name field of "Other User".
        check(act(.field(.password, owner: .systemPrompt, frame: field), agentSecure) == .show(.password), "password field")
        check(act(.field(.normal, owner: .systemPrompt, frame: field), noSecure) == .show(.normal), "user name field")
    }

    static func testSecurityAgentPrompt() {
        let field = CGRect(x: 500, y: 400, width: 260, height: 24)
        check(act(.field(.password, owner: .systemPrompt, frame: field), agentSecure) == .show(.password), "authorization dialog")
        // Accessibility still reports the app below the dialog, or does not answer.
        check(act(.field(.url, owner: .app, frame: field), agentSecure) == .show(.password), "stale app focus")
        check(act(.failed, agentSecure) == .show(.password), "Accessibility fails")
        check(act(.field(.password, owner: .systemPrompt, frame: field),
                  OPDSecureInputHolder(isSecureInput: true, holderPath: coreautha)) == .show(.password), "LocalAuthentication")
        // The dialog closes and the app below has no text focus.
        check(act(.none, noSecure) == .hide, "dialog closed")
    }

    /// OPDUnlock draws a PIN pad or a pattern in the login window: buttons, no text input.
    static func testPinScreen() {
        check(act(.none, agentSecure) == .hide, "PIN pad")
        check(act(.none, lockScreenSecure) == .hide, "PIN pad, loginwindow holds Secure Event Input")
        check(act(.none, noSecure) == .hide, "PIN pad without Secure Event Input")
        // "Use system password" focuses its SecureField.
        let field = CGRect(x: 450, y: 500, width: 380, height: 30)
        check(act(.field(.password, owner: .systemPrompt, frame: field), agentSecure) == .show(.password), "system password")
    }

    static func testDesktop() {
        let field = CGRect(x: 10, y: 600, width: 500, height: 30)
        let safariSecure = OPDSecureInputHolder(isSecureInput: true, holderPath: safari)
        check(act(.field(.url, owner: .app, frame: field), noSecure) == .show(.url), "address field")
        check(act(.field(.search, owner: .systemPrompt, frame: field), noSecure) == .show(.search), "Spotlight")
        check(act(.field(.password, owner: .app, frame: field), safariSecure) == .show(.password), "web password field")
        // WebKit hides the password field from Accessibility while it is typed in.
        check(act(.none, safariSecure) == .keep, "WebKit password field")
        check(act(.field(.password, owner: .app, frame: .zero), safariSecure) == .show(.password), "password field without area")
        check(act(.failed, safariSecure) == .keep, "app holding Secure Event Input does not answer")
        // Secure Keyboard Entry in a terminal: Secure Event Input with or without a field.
        let terminalSecure = OPDSecureInputHolder(isSecureInput: true, holderPath: terminal)
        check(act(.none, terminalSecure) == .keep, "terminal without field")
        check(act(.field(.terminal, owner: .app, frame: field), terminalSecure) == .show(.password), "terminal field")
    }

    static func testWithoutAccessibility() {
        check(act(.unavailable, agentSecure) == .show(.password), "Secure Event Input shows it")
        check(act(.unavailable, OPDSecureInputHolder(isSecureInput: true, holderPath: safari)) == .show(.password), "app password field")
        check(act(.unavailable, noSecure) == .keep, "a keyboard shown by hand stays")
    }

    static func testUserChoices() {
        let field = OPDAXFocus.field(.password, owner: .systemPrompt, frame: passwordField)
        check(act(field, lockScreenSecure, autoPopup: false) == .keep, "automatic showing off")
        check(act(.none, noSecure, autoPopup: false) == .keep, "automatic hiding off")
        check(act(field, lockScreenSecure, silenced: true) == .keep, "hardware keyboard attached")
        // Put away by hand: it stays away from this field, and hiding still works.
        check(act(field, lockScreenSecure, suppressed: true) == .keep, "dismissed by hand")
        check(act(.none, noSecure, suppressed: true) == .hide, "dismissed and the focus left")
    }

    static func testPlacement() {
        let landscape = CGRect(x: 0, y: 0, width: 1260, height: 840)
        let docked = CGRect(x: 0, y: 0, width: 1260, height: 320)
        let lifted = OPDFocusPlacement.keyboardFrame(docked, clearOf: passwordField, in: landscape)
        check(lifted.minY == passwordField.maxY + OPDFocusPlacement.margin && lifted.size == docked.size, "lifted above the field")
        check(!lifted.intersects(passwordField), "the field stays visible")
        let high = CGRect(x: 500, y: 500, width: 260, height: 24)
        check(OPDFocusPlacement.keyboardFrame(docked, clearOf: high, in: landscape) == docked, "a field above the keyboard")
        check(OPDFocusPlacement.keyboardFrame(docked, clearOf: nil, in: landscape) == docked, "unknown field")
        check(OPDFocusPlacement.keyboardFrame(docked, clearOf: .zero, in: landscape) == docked, "empty field")
        let short = CGRect(x: 0, y: 0, width: 1260, height: 400)
        let clamped = OPDFocusPlacement.keyboardFrame(docked, clearOf: passwordField, in: short)
        check(clamped.maxY <= short.maxY && clamped.minY >= short.minY, "the keyboard stays on a short screen")
    }
}
