// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side unit tests for OPDLockHandoverCore.swift: when the stock lock screen goes over to OPDUnlock.

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, line: UInt = #line) {
    if !cond {
        fputs("FAIL [line \(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
struct LockHandoverSwiftTest {
    static func main() {
        testSessionLockValues()
        testHandover()
        if failures > 0 {
            fputs("FAILED: lock_handover_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: lock_handover_swift_test")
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
        check(OPDLockHandover.watchesForLock(authDBEnabled: true), "the look runs while OPDUnlock is on")
        check(!OPDLockHandover.watchesForLock(authDBEnabled: false), "no look while OPDUnlock is off")
        check(!OPDLockHandover.watchesForLock(authDBEnabled: nil), "no look before opd-unlockd has answered")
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
}
