// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDScreenOffLockCore.swift: which lock follows a screen off or an
// explicit lock, and how the MobileKeyBag grace period dictionary is read.

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
struct ScreenOffLockSwiftTest {
    static func main() {
        testOPDUnlockOnKeepsItsLock()
        testNeverLeavesScreenOffUnlocked()
        testEverythingElseLocks()
        testGracePeriodParsing()

        if failures > 0 {
            fputs("FAILED: screen_off_lock_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: screen_off_lock_swift_test")
    }

    private static let never = OPDScreenOffLockCore.graceNever

    private static func decide(_ authdb: Bool?, native: Bool = false, _ grace: Int?, screenOff: Bool = true)
        -> OPDScreenOffLock {
        OPDScreenOffLockCore.decide(authdbEnabled: authdb, prefersNativeLockScreen: native, gracePeriod: grace,
                                    screenOff: screenOff)
    }

    static func testOPDUnlockOnKeepsItsLock() {
        for grace in [nil, 0, 300, never] as [Int?] {
            for screenOff in [true, false] {
                check(decide(true, grace, screenOff: screenOff) == .loginWindow,
                      "OPDUnlock on switches to the login window whatever the setting (\(String(describing: grace)))")
                check(decide(true, native: true, grace, screenOff: screenOff) == .lockScreen,
                      "OPDUnlock on with the native lock screen preferred locks on the stock lock screen")
            }
        }
    }

    static func testNeverLeavesScreenOffUnlocked() {
        check(decide(false, never) == .stayUnlocked, "OPDUnlock off and Never: the screen goes off without a lock")
        check(decide(false, native: true, never) == .stayUnlocked,
              "the native lock screen preference only matters while OPDUnlock is on")
    }

    static func testEverythingElseLocks() {
        check(decide(false, 0) == .lockScreen, "immediate locks")
        check(decide(false, 300) == .lockScreen, "a delay still locks at once on a screen off")
        check(decide(false, never - 1) == .lockScreen, "one second short of Never is a delay")
        check(decide(false, nil) == .lockScreen, "an unreadable setting locks")
        check(decide(nil, never) == .lockScreen, "an unknown OPDUnlock state locks even with Never")
        check(decide(nil, nil) == .lockScreen, "nothing known locks")
        check(decide(false, never, screenOff: false) == .lockScreen,
              "the lock button and the idle lock of opd-unlockd lock even with Never")
    }

    static func testGracePeriodParsing() {
        let read = OPDScreenOffLockCore.gracePeriod(from:)
        check(read(["GracePeriod": NSNumber(value: 0x7fffffff)]) == never, "Never as MobileKeyBag returns it")
        check(read(["GracePeriod": NSNumber(value: 0)]) == 0, "immediate")
        check(read(["GracePeriod": NSNumber(value: 300)]) == 300, "five minutes")
        check(read(["GracePeriod": NSNumber(value: Int64(0x80000000))]) == nil, "above Never is not a setting")
        check(read(["GracePeriod": NSNumber(value: -1)]) == nil, "negative is not a setting")
        check(read(["GracePeriod": NSNumber(value: 300.5)]) == nil, "a fraction is not a setting")
        check(read(["GracePeriod": kCFBooleanTrue as Any]) == nil, "a boolean is not a setting")
        check(read(["GracePeriod": "2147483647"]) == nil, "a string is not a setting")
        check(read(["Other": NSNumber(value: 0x7fffffff)]) == nil, "no GracePeriod key")
        check(read([:]) == nil, "an empty dictionary")
        check(read(nil) == nil, "no dictionary")
    }
}
