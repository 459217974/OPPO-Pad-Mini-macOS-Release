// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side unit tests for OPDLockScreenCore.swift: when the virtual keyboard is lifted above the
// stock lock screen, when it is visible, and that OPDUnlock keeps exclusive ownership.

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, line: UInt = #line) {
    if !cond {
        fputs("FAIL [line \(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func inputs(
    locked: Bool = true, secure: Bool = true, unlock: Bool = false, hw: Bool = false, awake: Bool = true
) -> OPDLockScreenInputs {
    OPDLockScreenInputs(isLocked: locked, isSecureInput: secure, isOPDUnlockActive: unlock,
                        isSilencedByHardwareKeyboard: hw, isDisplayAwake: awake)
}

private let raised = OPDLockScreenDecision(isRaised: true, isVisible: false)
private let shown = OPDLockScreenDecision(isRaised: true, isVisible: true)

@main
struct LockScreenCoreSwiftTest {
    static func main() {
        testDesktopIsUntouched()
        testAppearsAfterTouch()
        testDismissAndReturn()
        testDisplaySleepStartsOver()
        testUnlockStartsOver()
        testOPDUnlockOwnsLockScreen()
        testHardwareKeyboard()
        testLoginWindow()
        testNeverVisibleWithoutRaise()
        if failures > 0 {
            fputs("FAILED: lock_screen_core_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: lock_screen_core_swift_test (9 suites)")
    }

    private static func testDesktopIsUntouched() {
        var p = OPDLockScreenKeyboardPolicy()
        p.noteUserTouch(insideKeyboard: false)
        check(p.evaluate(inputs(locked: false)) == .inactive, "password sheets on the desktop are not lock screen")
        check(!p.hasUserInteracted, "desktop touches do not count for the next lock")
    }

    private static func testAppearsAfterTouch() {
        var p = OPDLockScreenKeyboardPolicy()
        check(p.evaluate(inputs()) == raised, "stays hidden until touched")
        p.noteUserTouch(insideKeyboard: false)
        check(p.evaluate(inputs(secure: false)) == raised, "no password field, no keyboard")
        check(p.evaluate(inputs()) == shown, "appears once the field has focus")
    }

    private static func testDismissAndReturn() {
        var p = OPDLockScreenKeyboardPolicy()
        p.noteUserTouch(insideKeyboard: false)
        p.noteManualDismiss()
        check(p.evaluate(inputs()) == raised, "dismiss hides")
        p.noteUserTouch(insideKeyboard: true)
        check(p.evaluate(inputs()) == raised, "lifting the finger off the dismiss key does not reopen")
        p.noteUserTouch(insideKeyboard: false)
        check(p.evaluate(inputs()) == shown, "tap outside brings it back")
    }

    private static func testDisplaySleepStartsOver() {
        var p = OPDLockScreenKeyboardPolicy()
        p.noteUserTouch(insideKeyboard: false)
        check(p.evaluate(inputs()) == shown, "visible")
        check(p.evaluate(inputs(awake: false)) == raised, "hidden while the display is off, still raised")
        check(p.evaluate(inputs()) == raised, "waking shows the clock first")
    }

    private static func testUnlockStartsOver() {
        var p = OPDLockScreenKeyboardPolicy()
        p.noteUserTouch(insideKeyboard: false)
        p.noteManualDismiss()
        check(p.evaluate(inputs(locked: false)) == .inactive, "unlock lowers the keyboard")
        p.noteUserTouch(insideKeyboard: false)
        check(p.evaluate(inputs()) == shown, "dismissal does not leak into the next lock")
    }

    private static func testOPDUnlockOwnsLockScreen() {
        var p = OPDLockScreenKeyboardPolicy()
        p.noteUserTouch(insideKeyboard: false)
        check(p.evaluate(inputs(unlock: true)) == .inactive, "OPDUnlock brings its own keyboard")
    }

    private static func testHardwareKeyboard() {
        var p = OPDLockScreenKeyboardPolicy()
        p.noteUserTouch(insideKeyboard: false)
        check(p.evaluate(inputs(hw: true)) == raised, "hardware keyboard silences it")
        check(p.evaluate(inputs()) == shown, "unplugging brings it back")
    }

    private static func testLoginWindow() {
        var p = OPDLockScreenKeyboardPolicy(waitsForTouch: false)
        check(p.evaluate(inputs()) == shown, "login window asks for a password right away")
        p.noteManualDismiss()
        check(p.evaluate(inputs()) == raised, "dismiss works at the login window")
        p.noteUserTouch(insideKeyboard: false)
        check(p.evaluate(inputs()) == shown, "tap brings it back")
    }

    private static func testNeverVisibleWithoutRaise() {
        for bits in 0..<32 {
            for waits in [true, false] {
                var p = OPDLockScreenKeyboardPolicy(waitsForTouch: waits)
                p.noteUserTouch(insideKeyboard: false)
                let i = inputs(locked: bits & 1 != 0, secure: bits & 2 != 0, unlock: bits & 4 != 0,
                               hw: bits & 8 != 0, awake: bits & 16 != 0)
                let d = p.evaluate(i)
                check(!d.isVisible || (d.isRaised && i.isLocked && i.isSecureInput && i.isDisplayAwake && !i.isOPDUnlockActive),
                      "visible only on a lit, locked, password-asking native screen (\(i))")
            }
        }
    }
}
