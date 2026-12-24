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
        testUnknownUnlockStateKeepsKeyboardDown()
        testUnlockReply()
        testUnlockQueryWaitsForDaemon()
        testHardwareKeyboard()
        testLoginWindow()
        testNeverVisibleWithoutRaise()
        testPasswordAreaStaysVisible()
        if failures > 0 {
            fputs("FAILED: lock_screen_core_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: lock_screen_core_swift_test (13 suites)")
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

    private static func testUnknownUnlockStateKeepsKeyboardDown() {
        var p = OPDLockScreenKeyboardPolicy()
        func decide(_ known: Bool?, finished: Bool) -> OPDLockScreenDecision {
            p.evaluate(inputs(unlock: OPDLockScreenInputs.isOPDUnlockActive(known: known, isQueryFinished: finished)))
        }
        check(decide(nil, finished: false) == .inactive, "OPDUnlock may own the lock screen until the daemon answers")
        check(decide(nil, finished: true) == raised, "no daemon: the stock lock screen gets the keyboard")
        for finished in [false, true] {
            check(decide(true, finished: finished) == .inactive, "OPDUnlock is on")
            check(decide(false, finished: finished) == raised, "OPDUnlock is off")
        }
    }

    private static func testUnlockReply() {
        func reply(_ s: String) -> OPDUnlockReply { OPDUnlockReply(status: Data(s.utf8)) }
        check(reply("{\"ok\":true,\"authdbEnabled\":true}\n") == .enabled, "OPDUnlock is on")
        check(reply("{\"ok\":true,\"authdbEnabled\":false}\n") == .disabled, "OPDUnlock is off")
        check(reply("{\"ok\":false,\"error\":\"unknown_cmd\"}\n") == .disabled, "a daemon that answers is not asked again")
        check(reply("") == .noAnswer && reply("{\"ok\":tr") == .noAnswer, "nothing or a cut-off line is no answer")
    }

    /// Runs the query against a daemon that starts answering `answer` at `readyAt`. A silent attempt takes
    /// `silence` seconds, or its whole limit if that is shorter.
    private static func runQuery(
        patience: TimeInterval, readyAt: TimeInterval, answer: OPDUnlockReply, silence: TimeInterval = 0
    ) -> (enabled: Bool, attempts: Int, elapsed: TimeInterval) {
        var clock: TimeInterval = 0
        var attempts = 0
        let enabled = OPDUnlockQuery.isEnabled(patience: patience, now: { clock }, sleep: { clock += $0 }) { limit in
            attempts += 1
            check(limit > 0 && limit <= OPDUnlockQuery.timeout, "attempt limit \(limit)")
            if clock >= readyAt { return answer }
            clock += min(silence, limit)
            return .noAnswer
        }
        return (enabled, attempts, clock)
    }

    private static func testUnlockQueryWaitsForDaemon() {
        let wait = OPDUnlockQuery.loginWindowPatience
        let late = runQuery(patience: wait, readyAt: 1.5, answer: .enabled)
        check(late.enabled && late.elapsed < 1.8, "a daemon that starts late is found soon after it listens (\(late))")
        for answer in [OPDUnlockReply.enabled, .disabled] {
            let ready = runQuery(patience: wait, readyAt: 0, answer: answer)
            check(ready.enabled == (answer == .enabled) && ready.attempts == 1 && ready.elapsed == 0,
                  "an answer ends the wait (\(ready))")
        }
        for silence in [0, 0.7, 4, 10] {
            let r = runQuery(patience: wait, readyAt: .infinity, answer: .enabled, silence: silence)
            check(!r.enabled && r.attempts > 1 && r.elapsed > wait - 0.5 && r.elapsed < wait + 0.5,
                  "a silent daemon counts as off after the wait (\(r))")
        }
        let absent = runQuery(patience: 0, readyAt: 1, answer: .enabled)
        check(!absent.enabled && absent.attempts == 1 && absent.elapsed == 0, "no daemon installed, no wait (\(absent))")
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

    private static func testPasswordAreaStaysVisible() {
        // Logical screen sizes of the panel at 2.0x, 2.5x and 2.625x, both orientations.
        for (w, h) in [(840.0, 1260.0), (672.0, 1008.0), (640.0, 960.0)] {
            for size in [CGSize(width: w, height: h), CGSize(width: h, height: w)] {
                let screen = CGRect(origin: .zero, size: size)
                let kbd = min(max(size.height * 0.335, 236), min(336, size.height * 0.36))
                let docked = CGRect(x: 6, y: 6, width: size.width - 12, height: kbd)
                let f = OPDLockScreenPlacement.lifted(docked, in: screen)
                check(f.minY >= OPDLockScreenPlacement.passwordAreaHeight, "covers the password field on \(size)")
                check(screen.contains(f) && f.size == docked.size && f.minX == docked.minX, "off screen on \(size)")
            }
        }
        let high = CGRect(x: 10, y: 400, width: 352, height: 258)
        let tall = CGRect(x: 0, y: 0, width: 672, height: 1008)
        check(OPDLockScreenPlacement.lifted(high, in: tall) == high, "a keyboard already above stays put")
        let short = CGRect(x: 0, y: 0, width: 800, height: 400)
        let g = OPDLockScreenPlacement.lifted(CGRect(x: 6, y: 6, width: 788, height: 258), in: short)
        check(short.contains(g), "a short screen keeps every key reachable")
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
