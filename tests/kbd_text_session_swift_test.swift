// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for the rules that turn a text session report into showing or hiding the keyboard.

import Foundation

private nonisolated(unsafe) var failures = 0

private func check(_ cond: Bool, _ msg: String, line: UInt = #line) {
    if !cond {
        failures += 1
        print("FAIL [\(line)]: \(msg)")
    }
}

@main
struct TextSessionTest {
    static func main() {
        let ready = OPDTextSession.State(autoPopup: true, signalEnabled: true, accessibilityTrusted: false,
                                         isSilenced: false, isDismissed: false)
        check(OPDTextSession.action(for: .began, in: ready) == .show, "a session shows the keyboard")
        check(OPDTextSession.action(for: .ended, in: ready) == .hide, "its end hides it")

        let blocked: [(String, (inout OPDTextSession.State) -> Void)] = [
            ("auto popup off", { $0.autoPopup = false }),
            ("signal off", { $0.signalEnabled = false }),
            ("Accessibility granted", { $0.accessibilityTrusted = true }),
            ("hardware keyboard", { $0.isSilenced = true }),
        ]
        for (name, change) in blocked {
            var state = ready
            change(&state)
            check(OPDTextSession.action(for: .began, in: state) == .none, "\(name): began")
            check(OPDTextSession.action(for: .ended, in: state) == .none, "\(name): ended")
        }

        var dismissed = ready
        dismissed.isDismissed = true
        check(OPDTextSession.action(for: .began, in: dismissed) == .none, "a dismissed keyboard stays away")

        let first = NSObject(), second = NSObject()
        var tracker = OPDTextSession.Tracker()
        tracker.began(first)
        check(tracker.ended(first), "the end of the only session counts")
        check(!tracker.ended(first), "once")
        tracker.began(first)
        tracker.began(second)
        check(!tracker.ended(first), "a late end of the previous session does not count")
        check(tracker.ended(second), "the end of the present one does")

        // A client without a text field reports a length of INT_MAX; the Finder's icons ask for the floating window.
        check(OPDTextSession.takesText(length: 0, markedTextAttributes: ["NSUnderline"]), "an empty text field")
        check(OPDTextSession.takesText(length: 42, markedTextAttributes: []), "a text field with text")
        check(!OPDTextSession.takesText(length: Int(Int32.max), markedTextAttributes: []), "no text field")
        check(!OPDTextSession.takesText(length: 3, markedTextAttributes: ["__NSUsesFloatingInputWindow"]), "Finder icons")

        func step(_ typing: Bool, _ secure: Bool, _ waited: TimeInterval) -> OPDTextSession.HideStep {
            OPDTextSession.hideStep(isTyping: typing, isSecureInput: secure, waited: waited)
        }
        check(step(false, false, 0.16) == .hide, "hides after the delay")
        check(step(true, false, 0.16) == .wait && step(true, false, 5) == .wait, "waits for the typing to end")
        check(step(false, true, 0.16) == .wait && step(false, true, 3) == .keep, "secure input that stays on keeps the keyboard")

        // The helper bundle and the code that finds it have to agree.
        guard CommandLine.arguments.count > 1,
              let info = NSDictionary(contentsOfFile: CommandLine.arguments[1]) else { fatalError("usage: test Info.plist") }
        check(info["CFBundleIdentifier"] as? String == OPDTextSession.helperBundleID, "bundle ID")
        check(info["TISInputSourceID"] as? String == OPDTextSession.helperBundleID, "input source ID")
        check(info["InputMethodType"] as? String == "palette", "a palette leaves the keyboard input source alone")
        check(info["ComponentInvisibleInSystemUI"] as? Bool == true, "not listed in the input menu")
        let executable = info["CFBundleExecutable"] as? String
        check(executable.map { $0 + ".app" } == OPDTextSession.helperURL.lastPathComponent, "bundle name")

        if failures > 0 { exit(1) }
        print("PASS: kbd_text_session_swift_test")
    }
}
