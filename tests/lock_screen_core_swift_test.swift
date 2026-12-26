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

// The panel at 2x. Upside down has the same screen as upright; tests/kbd_hid_core_host_test.cpp checks
// how touches are turned into these coordinates for all four rotations.
private let portrait = CGRect(x: 0, y: 0, width: 840, height: 1260)
private let landscape = CGRect(x: 0, y: 0, width: 1260, height: 840)
private let screens = [portrait, landscape]

private func field(_ screen: CGRect) -> CGPoint { CGPoint(x: screen.midX, y: screen == portrait ? 110 : 84) }
private func userName(_ screen: CGRect) -> CGPoint { CGPoint(x: screen.midX, y: field(screen).y + 36) }

private func others(_ screen: CGRect) -> [(String, CGPoint)] {
    let y = field(screen).y
    return [
        ("avatar", CGPoint(x: screen.midX, y: y + 83)),
        ("back button", CGPoint(x: screen.midX - 100, y: y)),
        ("help button", CGPoint(x: screen.midX + 100, y: y)),
        ("bottom left corner", CGPoint(x: screen.minX + 40, y: 40)),
        ("bottom right corner", CGPoint(x: screen.maxX - 40, y: 40)),
        ("bottom edge", CGPoint(x: screen.midX, y: 5)),
        ("power menu", CGPoint(x: screen.maxX - 34, y: screen.maxY - 15)),
        ("input menu", CGPoint(x: screen.maxX - 123, y: screen.maxY - 15)),
        ("clock", CGPoint(x: screen.midX, y: screen.maxY - 200)),
        ("wallpaper", CGPoint(x: screen.minX + 100, y: screen.midY + 100)),
    ]
}

/// The docked keyboard as the lock screen places it.
private func keyboardFrame(_ screen: CGRect) -> CGRect {
    let height = min(max(screen.height * 0.335, 236), min(336, screen.height * 0.36))
    let width = min(screen.width - 12, 980)
    return OPDLockScreenPlacement.lifted(CGRect(x: screen.midX - width / 2, y: 6, width: width, height: height), in: screen)
}

private extension OPDLockScreenKeyboardPolicy {
    mutating func touch(_ point: CGPoint, _ screen: CGRect, keyboard: CGRect? = nil) {
        noteUserTouch(at: point, in: screen, keyboard: keyboard)
    }
}

@main
struct LockScreenCoreSwiftTest {
    static func main() {
        testDesktopIsUntouched()
        testNothingShowsItUnasked()
        testPasswordFieldTouchShows()
        testOtherTouchesDoNotShow()
        testOtherTouchesHide()
        testAreaMatchesLoginWindow()
        testAreaEdges()
        testTouchesFromTheTablet()
        testAreaMatchesScreenshot()
        testRotationWhileVisible()
        testTouchPositionOnEveryDisplay()
        testRestingHand()
        testUnlocatedPress()
        testClicksCausedByFingers()
        testLostLiftDoesNotBlockClicks()
        testTypingWhilePasswordIsChecked()
        testToggleRemembersGestureStart()
        testDismissKey()
        testToggleGesture()
        testRejectedPassword()
        testDisplaySleepStartsOver()
        testUnlockStartsOver()
        testOPDUnlockOwnsLockScreen()
        testUnknownUnlockStateKeepsKeyboardDown()
        testUnlockReply()
        testUnlockQueryWaitsForDaemon()
        testHardwareKeyboard()
        testNeverVisibleWithoutRaise()
        testSessionLockValues()
        testHandover()
        testPasswordAreaStaysVisible()
        if failures > 0 {
            fputs("FAILED: lock_screen_core_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: lock_screen_core_swift_test (29 suites)")
    }

    private static func testDesktopIsUntouched() {
        var p = OPDLockScreenKeyboardPolicy()
        p.touch(field(portrait), portrait)
        check(p.evaluate(inputs(locked: false)) == .inactive, "password sheets on the desktop are not lock screen")
        check(!p.isRequested, "desktop touches do not count for the next lock")
    }

    private static func testNothingShowsItUnasked() {
        var p = OPDLockScreenKeyboardPolicy()
        for _ in 0..<3 { check(p.evaluate(inputs()) == raised, "hidden while nobody touches the password field") }
    }

    private static func testPasswordFieldTouchShows() {
        for screen in screens {
            for (name, point) in [("password", field(screen)), ("user name", userName(screen))] {
                var p = OPDLockScreenKeyboardPolicy()
                p.touch(point, screen)
                check(p.evaluate(inputs(secure: false)) == raised, "no password asked, no keyboard")
                check(p.evaluate(inputs()) == shown, "\(name) field touched on \(screen.size)")
            }
        }
    }

    private static func testOtherTouchesDoNotShow() {
        for screen in screens {
            for (name, point) in others(screen) {
                var p = OPDLockScreenKeyboardPolicy()
                p.touch(point, screen)
                check(p.evaluate(inputs()) == raised, "\(name) touched on \(screen.size)")
            }
        }
    }

    private static func testOtherTouchesHide() {
        for screen in screens {
            let keyboard = keyboardFrame(screen)
            for (name, point) in others(screen) where !keyboard.insetBy(dx: -12, dy: -12).contains(point) {
                var p = OPDLockScreenKeyboardPolicy()
                p.touch(field(screen), screen)
                p.touch(CGPoint(x: keyboard.midX, y: keyboard.midY), screen, keyboard: keyboard)
                p.touch(CGPoint(x: keyboard.midX, y: keyboard.minY - 4), screen, keyboard: keyboard)
                p.touch(field(screen), screen, keyboard: keyboard)
                check(p.evaluate(inputs()) == shown, "keys, near misses and the field itself keep it on \(screen.size)")
                p.touch(point, screen, keyboard: keyboard)
                check(p.evaluate(inputs()) == raised, "\(name) puts it away on \(screen.size)")
                p.touch(field(screen), screen)
                check(p.evaluate(inputs()) == shown, "the field brings it back on \(screen.size)")
            }
        }
    }

    /// Frames of LoginUIKit in macOS 27.3, as distances from the bottom of the screen: lower edge of
    /// the password field and of the list of users.
    private static func testAreaMatchesLoginWindow() {
        let measured: [(CGFloat, CGFloat, CGFloat, CGFloat)] = [
            (840, 1260, 96, 164), (1260, 840, 70, 140), (672, 1008, 80, 150),
            (1008, 672, 60, 130), (640, 960, 78, 146), (960, 640, 58, 128),
        ]
        for (w, h, bottom, users) in measured {
            for origin in [CGPoint.zero, CGPoint(x: -300, y: 50)] {
                let screen = CGRect(origin: origin, size: CGSize(width: w, height: h))
                let area = OPDLockScreenPlacement.passwordTouchArea(in: screen)
                let passwordField = CGRect(x: screen.midX - 80, y: screen.minY + bottom, width: 160, height: 28)
                let nameField = passwordField.offsetBy(dx: 0, dy: 36)
                check(area.contains(passwordField.insetBy(dx: -2, dy: 0)) && area.contains(nameField), "text fields on \(w)x\(h)")
                check(area.minY <= passwordField.minY - 30, "room for a low finger on \(w)x\(h)")
                check(area.maxY <= screen.minY + users, "avatars stay out on \(w)x\(h)")
                for x in [screen.midX - 114, screen.midX + 86] {
                    check(!area.intersects(CGRect(x: x, y: passwordField.minY, width: 28, height: 28)), "field buttons stay out on \(w)x\(h)")
                }
                check(screen.contains(area) && area.maxY <= screen.minY + OPDLockScreenPlacement.passwordAreaHeight,
                      "the raised keyboard leaves the area free on \(w)x\(h)")
            }
        }
    }

    private static func testAreaEdges() {
        for screen in screens {
            let a = OPDLockScreenPlacement.passwordTouchArea(in: screen)
            for (point, inside) in [
                (CGPoint(x: a.minX + 1, y: a.midY), true), (CGPoint(x: a.minX - 1, y: a.midY), false),
                (CGPoint(x: a.maxX - 1, y: a.midY), true), (CGPoint(x: a.maxX + 1, y: a.midY), false),
                (CGPoint(x: a.midX, y: a.minY + 1), true), (CGPoint(x: a.midX, y: a.minY - 1), false),
                (CGPoint(x: a.midX, y: a.maxY - 1), true), (CGPoint(x: a.midX, y: a.maxY + 1), false),
            ] {
                var p = OPDLockScreenKeyboardPolicy()
                p.touch(point, screen)
                check(p.evaluate(inputs()).isVisible == inside, "\(point) on \(screen.size)")
            }
        }
    }

    /// Touches on the lock screen of the tablet at 1260x840, from the log of the keyboard. The field is at
    /// x 550...710 there. The help button is at x 716...744 and keeps its touches; the last two that do not count
    /// are above the button.
    private static func testTouchesFromTheTablet() {
        for (x, y, onField) in [
            (741.0, 69.0, false), (736, 64, false), (737, 77, false), (728, 140, false), (772, 219, false), (717, 70, false),
            (618, 76, true), (622, 72, true), (625, 74, true),
        ] {
            var p = OPDLockScreenKeyboardPolicy()
            p.touch(CGPoint(x: x, y: y), landscape)
            check(p.evaluate(inputs()).isVisible == onField, "touch at (\(x),\(y))")
        }
    }

    /// Measured in a screenshot of the lock screen at 960x640 (2.625x): the field at x 400...559 and the
    /// help button around x 580 with a radius of 11. As parts of the width they are 1.31 times as large as at 1260x840.
    private static func testAreaMatchesScreenshot() {
        let area = OPDLockScreenPlacement.passwordTouchArea(in: CGRect(x: 0, y: 0, width: 960, height: 640))
        check(area.minX < 400 && area.maxX > 559, "the whole field")
        check(area.maxX < 580 - 11, "not the help button")
    }

    private static func testRotationWhileVisible() {
        var p = OPDLockScreenKeyboardPolicy()
        p.touch(field(portrait), portrait)
        p.touch(field(landscape), landscape, keyboard: keyboardFrame(landscape))
        check(p.evaluate(inputs()) == shown, "the field is looked up on the rotated screen")
        p.touch(CGPoint(x: 420, y: 60), landscape, keyboard: keyboardFrame(landscape))
        check(p.evaluate(inputs()) == raised, "its place on the portrait screen means nothing any more")
    }

    /// The tablet's screen starts away from the origin when an external display is the main one.
    private static func testTouchPositionOnEveryDisplay() {
        for size in [portrait.size, landscape.size] {
            let screen = CGRect(origin: CGPoint(x: -300, y: 50), size: size)
            let point = OPDLockScreenPlacement.touchPoint(CGPoint(x: 0.6, y: 0.9), in: screen)
            check(abs(point.x - (screen.minX + 0.6 * size.width)) < 0.01 && abs(point.y - (screen.minY + 0.1 * size.height)) < 0.01,
                  "\(size): \(point)")
            var p = OPDLockScreenKeyboardPolicy()
            let field = OPDLockScreenPlacement.passwordTouchArea(in: screen)
            let normalized = CGPoint(x: 0.5, y: (screen.maxY - field.midY) / size.height)
            p.touch(OPDLockScreenPlacement.touchPoint(normalized, in: screen), screen)
            check(p.evaluate(inputs()) == shown, "the field on the tablet is found next to an external main display")
        }
    }

    private static func testRestingHand() {
        for screen in screens {
            var p = OPDLockScreenKeyboardPolicy()
            p.touch(CGPoint(x: 100, y: 500), screen)
            for (_, point) in others(screen) { p.noteExtraTouch(at: point, in: screen) }
            check(p.evaluate(inputs()) == raised, "more fingers elsewhere show nothing")
            p.noteExtraTouch(at: field(screen), in: screen)
            check(p.evaluate(inputs()) == shown, "the field works with a palm on the glass")
            p.noteExtraTouch(at: CGPoint(x: 5, y: 5), in: screen)
            check(p.evaluate(inputs()) == shown, "a palm that lands while typing does not hide it")
        }
    }

    private static func testUnlocatedPress() {
        var p = OPDLockScreenKeyboardPolicy()
        check(p.evaluate(inputs()) == raised, "still nothing unasked")
        p.noteUnlocatedPress()
        check(p.evaluate(inputs()) == shown, "without touch positions any press shows it")
        p.noteUnlocatedPress()
        check(p.evaluate(inputs()) == shown, "typing does not hide it")
        check(p.evaluate(inputs(hw: true)) == raised, "a hardware keyboard still silences it")
        p.noteManualDismiss()
        check(p.evaluate(inputs()) == raised, "the dismiss key hides it")
    }

    private static func testClicksCausedByFingers() {
        var log = OPDLockScreenPressLog()
        log.ignoreClicks(before: 10)
        check(!log.acceptClick(at: 9.9) && !log.acceptClick(at: 10.01), "clicks from before the lock")
        check(log.acceptClick(at: 11), "a mouse click")
        check(!log.acceptClick(at: 11.01), "the same click read again")
        log.noteTouch(.firstDown(.zero), at: 20, isKeyboardVisible: false)
        check(!log.acceptClick(at: 25), "a finger is down")
        log.noteTouch(.lastUp, at: 26, isKeyboardVisible: false)
        check(!log.acceptClick(at: 26.4), "synthesized after the finger lifted")
        check(log.acceptClick(at: 26.6), "a mouse click after that")
        log.noteTouch(.extraDown(.zero), at: 30, isKeyboardVisible: false)
        check(!log.acceptClick(at: 31), "fingers that landed together")
    }

    private static func testLostLiftDoesNotBlockClicks() {
        var log = OPDLockScreenPressLog()
        log.noteTouch(.firstDown(.zero), at: 10, isKeyboardVisible: false)
        log.noteDisplayChange(at: 20)
        check(!log.acceptClick(at: 20.3), "the finger that woke the display may still click")
        check(log.acceptClick(at: 21), "a lift lost while the display slept does not block the mouse")
    }

    private static func testTypingWhilePasswordIsChecked() {
        let screen = portrait
        let key = CGPoint(x: keyboardFrame(screen).midX, y: keyboardFrame(screen).midY)
        for (delay, returns) in [(1.0, true), (4.9, true), (5.1, false)] {
            var p = OPDLockScreenKeyboardPolicy()
            var log = OPDLockScreenPressLog()
            check(!log.keyboardOwnsItsPlace(at: 1, isVisible: false), "no keyboard has been there yet")
            p.touch(field(screen), screen)
            check(p.evaluate(inputs()) == shown && log.keyboardOwnsItsPlace(at: 1, isVisible: true), "visible")
            check(p.evaluate(inputs(secure: false)) == raised, "hidden while the password is checked")
            log.noteKeyboardHidden(at: 10)
            let owns = log.keyboardOwnsItsPlace(at: 10 + delay, isVisible: false)
            p.touch(key, screen, keyboard: owns ? keyboardFrame(screen) : nil)
            check(p.evaluate(inputs()).isVisible == returns, "a key tapped \(delay) s after hiding")
        }
    }

    private static func testToggleRemembersGestureStart() {
        var log = OPDLockScreenPressLog()
        check(log.wasVisibleBeforeToggle(at: 5, isVisible: true), "no finger seen: the current state counts")
        log.noteTouch(.firstDown(.zero), at: 10, isKeyboardVisible: true)
        log.noteTouch(.extraDown(.zero), at: 10.1, isKeyboardVisible: false)
        check(log.wasVisibleBeforeToggle(at: 10.5, isVisible: false), "the first finger hid it")
        check(!log.wasVisibleBeforeToggle(at: 11.1, isVisible: false), "an old touch belongs to another gesture")
    }

    private static func testDismissKey() {
        var p = OPDLockScreenKeyboardPolicy()
        p.touch(field(portrait), portrait)
        p.touch(CGPoint(x: 800, y: 230), portrait, keyboard: keyboardFrame(portrait))
        p.noteManualDismiss()
        check(p.evaluate(inputs()) == raised, "dismiss hides")
        p.touch(field(portrait), portrait)
        check(p.evaluate(inputs()) == shown, "the field brings it back")
    }

    private static func testToggleGesture() {
        var p = OPDLockScreenKeyboardPolicy()
        let away = CGPoint(x: 100, y: 900)
        p.touch(away, portrait)
        p.noteToggle(isVisible: false)
        check(p.evaluate(inputs()) == shown, "five fingers show it from anywhere")
        p.touch(away, portrait, keyboard: keyboardFrame(portrait))
        p.noteToggle(isVisible: true)
        check(p.evaluate(inputs()) == raised, "the first finger outside must not turn hiding into showing")
    }

    private static func testRejectedPassword() {
        var p = OPDLockScreenKeyboardPolicy()
        p.touch(field(portrait), portrait)
        check(p.evaluate(inputs()) == shown, "visible")
        check(p.evaluate(inputs(secure: false)) == raised, "hidden while the password is checked")
        check(p.evaluate(inputs()) == shown, "back for the next attempt without a touch")
    }

    private static func testDisplaySleepStartsOver() {
        var p = OPDLockScreenKeyboardPolicy()
        p.touch(field(portrait), portrait)
        check(p.evaluate(inputs()) == shown, "visible")
        check(p.evaluate(inputs(awake: false)) == raised, "hidden while the display is off, still raised")
        check(p.evaluate(inputs()) == raised, "waking shows the clock first")
        p.touch(field(portrait), portrait)
        check(p.evaluate(inputs(awake: false)) == raised && p.evaluate(inputs()) == raised, "the touch that wakes the display does not count")
        p.touch(field(portrait), portrait)
        check(p.evaluate(inputs(secure: false)) == raised, "the first touch only brings up the field")
        check(p.evaluate(inputs()) == shown, "and is remembered until the field has focus")
    }

    private static func testUnlockStartsOver() {
        var p = OPDLockScreenKeyboardPolicy()
        p.touch(field(portrait), portrait)
        check(p.evaluate(inputs(locked: false)) == .inactive, "unlock lowers the keyboard")
        check(p.evaluate(inputs()) == raised, "the next lock starts without it")
    }

    private static func testOPDUnlockOwnsLockScreen() {
        var p = OPDLockScreenKeyboardPolicy()
        p.touch(field(portrait), portrait)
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
        for screen in screens {
            var p = OPDLockScreenKeyboardPolicy()
            check(p.evaluate(inputs(hw: true)) == raised && p.evaluate(inputs()) == raised, "unplugging alone shows nothing")
            p.touch(field(screen), screen)
            check(p.evaluate(inputs(hw: true)) == raised, "hardware keyboard silences it")
            check(p.evaluate(inputs()) == shown, "unplugging brings it back")
            check(p.evaluate(inputs(hw: true)) == raised, "plugging in hides it")
        }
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

    private static func testSessionLockValues() {
        check(OPDSessionLock([0, 0, 0, 0]) == .unavailable && OPDSessionLock([]) == .unavailable, "no lock state")
        check(OPDSessionLock([1, 0, 0, 1]) == .unlocked && OPDSessionLock([3, 0, 0, 1]) == .locked, "two states")
        check(OPDSessionLock([2, 300, 300, 1]) == .pending(300) && OPDSessionLock([2, -1]) == .pending(0), "delay")
        check(OPDSessionLock([4, 0, 0, 1]) == .unavailable && OPDSessionLock([3]) == .unavailable, "unknown values")
    }

    private static func testHandover() {
        // A kernel without a lock state, and a session that needs the password: OPDUnlock at once, lit or not.
        for lock in [OPDSessionLock.unavailable, .locked] {
            for awake in [false, true] {
                var h = OPDLockHandover()
                check(h.step(lock, isDisplayAwake: awake, isPrompting: false, now: 5) == .switchNow, "\(lock) goes over")
            }
        }
        // Back from OPDUnlock and covered again: no second round.
        check(!OPDLockHandover.staysOnStockLockScreen(returnedAt: nil, now: 0), "no return yet")
        check(OPDLockHandover.staysOnStockLockScreen(returnedAt: 10, now: 12.9), "just back")
        check(!OPDLockHandover.staysOnStockLockScreen(returnedAt: 10, now: 13), "a lock of its own")
        // "Never", then a delay: the cover stays while the display is off, and the next look is when the delay ends.
        var h = OPDLockHandover()
        check(h.step(.unlocked, isDisplayAwake: false, isPrompting: true, now: 0) == .waitForDisplay, "never")
        check(h.step(.pending(300), isDisplayAwake: false, isPrompting: true, now: 100) == .wait(300), "delay")
        check(h.step(.pending(300), isDisplayAwake: true, isPrompting: false, now: 101) == .wait(1), "screen saver")
        check(h.step(.pending(0), isDisplayAwake: true, isPrompting: false, now: 102) == .wait(0.1), "never a busy loop")
        // Another program that holds Secure Event Input is no prompt.
        let loginwindow = "/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow"
        check(OPDLockHandover.isPrompting(secureInput: true, holder: loginwindow), "loginwindow asks")
        check(OPDLockHandover.isPrompting(secureInput: true, holder: nil), "an unknown holder may be loginwindow")
        check(!OPDLockHandover.isPrompting(secureInput: false, holder: loginwindow), "no secure input")
        check(!OPDLockHandover.isPrompting(secureInput: true, holder: "/System/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal"), "a terminal")
        // loginwindow asks although the kernel does not: nobody could type there, so OPDUnlock takes over.
        for lock in [OPDSessionLock.unlocked, .pending(300)] {
            var h = OPDLockHandover()
            check(h.step(lock, isDisplayAwake: true, isPrompting: true, now: 10) == .wait(1), "loginwindow may still let in")
            check(h.step(lock, isDisplayAwake: true, isPrompting: true, now: 11) == .wait(1), "not yet")
            check(h.step(lock, isDisplayAwake: true, isPrompting: true, now: 11.5) == .switchNow, "a prompt that stays")
            var broken = OPDLockHandover()
            _ = broken.step(lock, isDisplayAwake: true, isPrompting: true, now: 10)
            _ = broken.step(lock, isDisplayAwake: false, isPrompting: true, now: 11)
            check(broken.step(lock, isDisplayAwake: true, isPrompting: true, now: 60) == .wait(1), "counts from the last wake")
        }
    }

    private static func testNeverVisibleWithoutRaise() {
        for bits in 0..<32 {
            for screen in screens {
                var p = OPDLockScreenKeyboardPolicy()
                p.touch(field(screen), screen)
                let i = inputs(locked: bits & 1 != 0, secure: bits & 2 != 0, unlock: bits & 4 != 0,
                               hw: bits & 8 != 0, awake: bits & 16 != 0)
                let d = p.evaluate(i)
                check(!d.isVisible || (d.isRaised && i.isLocked && i.isSecureInput && i.isDisplayAwake && !i.isOPDUnlockActive),
                      "visible only on a lit, locked, password-asking native screen (\(i))")
            }
        }
    }
}
