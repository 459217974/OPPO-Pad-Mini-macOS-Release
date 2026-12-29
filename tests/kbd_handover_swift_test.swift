// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for the handover between OPDTouchControl and the standalone keyboard: the lease that
// admits one keyboard at a time, the command gate, and the messages between the two apps.

import CoreGraphics
import Foundation

private nonisolated(unsafe) var failures = 0

private func check(_ cond: Bool, _ msg: String, line: UInt = #line) {
    if !cond {
        fputs("FAIL [line \(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func spin(_ seconds: TimeInterval = 5, until done: () -> Bool) -> Bool {
    let end = Date().addingTimeInterval(seconds)
    while !done(), Date() < end { RunLoop.main.run(until: Date().addingTimeInterval(0.01)) }
    return done()
}

private final class Box: @unchecked Sendable { var results: [Bool] = [] }

@main
struct KeyboardHandoverTest {
    static func main() {
        let dir = NSTemporaryDirectory() + "opdkbd-\(UUID().uuidString)"
        try! FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
        testLeaseHandover(dir + "/a.lock")
        testDeletedLockFile(dir + "/b.lock")
        testAbandonedWait(dir + "/c.lock")
        testUnusableFile(dir)
        testCommandGate()
        testMessages()
        testSettingsImport()
        try? FileManager.default.removeItem(atPath: dir)
        if failures > 0 { exit(1) }
        print("PASS: kbd_handover_swift_test")
    }

    static func testLeaseHandover(_ path: String) {
        let control = OPDKeyboardLease(path: path), standalone = OPDKeyboardLease(path: path)
        check(control.tryAcquire() == .acquired, "a free lease is granted")
        check(control.tryAcquire() == .acquired, "asking again keeps it")
        check(standalone.tryAcquire() == .held, "only one holder")

        let box = Box()
        standalone.acquireInBackground { box.results.append($0) }
        _ = spin(0.2) { !box.results.isEmpty }
        check(box.results.isEmpty, "the waiter must not get a held lease")
        control.release()
        check(spin { !box.results.isEmpty }, "releasing wakes the waiter")
        check(box.results == [true] && standalone.isHeld && !control.isHeld, "the waiter holds it now")

        let back = Box()
        control.acquireInBackground { back.results.append($0) }
        standalone.release()
        check(spin { back.results == [true] }, "the lease returns when the standalone keyboard ends")
        control.release()
    }

    static func testDeletedLockFile(_ path: String) {
        let old = OPDKeyboardLease(path: path), waiter = OPDKeyboardLease(path: path), fresh = OPDKeyboardLease(path: path)
        check(old.tryAcquire() == .acquired, "first holder")
        let box = Box()
        waiter.acquireInBackground { box.results.append($0) }
        _ = spin(0.1) { false }
        unlink(path)
        check(fresh.tryAcquire() == .acquired, "a new file starts a new lease")
        old.release()
        _ = spin(0.3) { !box.results.isEmpty }
        check(box.results.isEmpty, "a lock on the deleted file does not count")
        fresh.release()
        check(spin { box.results == [true] }, "the waiter follows the new file")
        waiter.release()
    }

    static func testAbandonedWait(_ path: String) {
        let holder = OPDKeyboardLease(path: path), waiter = OPDKeyboardLease(path: path), next = OPDKeyboardLease(path: path)
        check(holder.tryAcquire() == .acquired, "holder")
        let box = Box()
        waiter.acquireInBackground { box.results.append($0) }
        waiter.release()
        holder.release()
        check(spin { next.tryAcquire() == .acquired }, "an abandoned wait gives the lease back")
        check(box.results.isEmpty && !waiter.isHeld, "an abandoned wait reports nothing")
        next.release()
    }

    static func testUnusableFile(_ dir: String) {
        let lease = OPDKeyboardLease(path: dir + "/missing/x.lock")
        check(lease.tryAcquire() == .unavailable, "a missing directory is not a held lease")
        let box = Box()
        lease.acquireInBackground { box.results.append($0) }
        check(spin { box.results == [false] }, "the waiter learns about it")
        symlink(dir + "/target", dir + "/link.lock")
        check(OPDKeyboardLease(path: dir + "/link.lock").tryAcquire() == .unavailable, "links are not followed")
    }

    static func testCommandGate() {
        let accepts = OPDKeyboardRemote.accepts
        for cmd in ["sound:off", "context:normal", "shortcuts:back", "theme:dark", "docked"] {
            check(accepts(cmd, false, false), "the desktop takes \(cmd)")
            check(!accepts(cmd, true, false), "the login window takes no \(cmd)")
            check(!accepts(cmd, false, true), "no \(cmd) while a password is typed, on the lock screen or anywhere else")
        }
        // The menu bar button, the control center and the settings page show and hide the keyboard at any time,
        // also over a web password field or the lock screen.
        for cmd in ["show", "hide", "hide:auto", "toggle"] {
            check(accepts(cmd, false, false) && accepts(cmd, false, true) && accepts(cmd, true, false) && accepts(cmd, true, true),
                  "\(cmd) is always accepted")
        }
        check(OPDKeyboardRemote.isLoginWindowUser(0) && !OPDKeyboardRemote.isLoginWindowUser(501), "session user")
        for uid in [uid_t(0), 499, 500, 501] {
            for cached in [false, true] {
                for indicator in [nil, false, true] as [Bool?] {
                    for desktop in [false, true] {
                        var reads = ""
                        let value = OPDKeyboardRemote.capsLockState(
                            uid: uid, cached: cached,
                            readIndicator: { reads += "i"; return indicator },
                            readDesktop: { reads += "d"; return desktop }
                        )
                        check(reads == (uid < 500 ? "i" : "d"), "read only the active session's Caps Lock source")
                        check(value == (uid < 500 ? indicator ?? cached : desktop), "preserve Caps Lock on a failed indicator read")
                    }
                }
            }
        }
        check(!OPDKeyboardRemote.isOnConsole(["kCGSSessionOnConsoleKey": false]), "background session")
    }

    static func testMessages() {
        check(OPDKeyboardRemote.toggleCommand("sound", true) == "sound:on", "switch on")
        check(OPDKeyboardRemote.toggleCommand("sound", false) == "sound:off", "switch off")
        let command = OPDKeyboardRemote.shortcutsCommand(["newtab", "back"])
        check(OPDKeyboardRemote.shortcutIDs(from: command) == ["newtab", "back"], "shortcut slots survive the trip")
        check(OPDKeyboardRemote.shortcutIDs(from: "show") == nil, "other commands are not shortcut slots")

        let status = OPDKeyboardStatus(
            isVisible: true, frames: [.init(CGRect(x: 6, y: 6, width: 660, height: 336))], isAccessibilityTrusted: false,
            presentationMode: 2, landscapeLayoutStyle: 1, themeMode: 0, showEdgeCapsule: true, autoPopupEnabled: false,
            doubleTapToShowEnabled: true, silenceOnExternalKeyboard: true, keySoundEnabled: false,
            dynamicHitBiasEnabled: false, keyFlickEnabled: true,
            longPressVariantsEnabled: false, spaceCursorEnabled: true, slideToChangeKeyEnabled: true, customShortcuts: ["newtab"])
        check(OPDKeyboardStatus.decode(status.encoded()) == status, "status survives the trip")
        let older = status.encoded()?.replacingOccurrences(of: "\"slideToChangeKeyEnabled\":true,", with: "")
            .replacingOccurrences(of: ",\"slideToChangeKeyEnabled\":true", with: "")
        check(older != status.encoded() && OPDKeyboardStatus.decode(older)?.slideToChangeKeyEnabled == .some(nil),
              "a report without the slide setting is still read")
        check(status.encoded()?.contains("\"quickTypeEnabled\":false") == true
              && status.encoded()?.contains("\"quickPathEnabled\":false") == true,
              "an OPDTouchControl that requires these two fields can read the report")
        let without = status.encoded()?.replacingOccurrences(of: "\"quickTypeEnabled\":false,", with: "")
            .replacingOccurrences(of: ",\"quickTypeEnabled\":false", with: "")
        check(without != status.encoded() && OPDKeyboardStatus.decode(without) != nil, "a report without them is still read")
        check(OPDKeyboardStatus.decode(nil) == nil && OPDKeyboardStatus.decode("{\"isVisible\":true}") == nil, "bad status is dropped")
    }

    static func testSettingsImport() {
        let picked = OPDKeyboardSettingsImport.settings(in: [
            "KbdThemeMode": 2, "KbdLockScreenRestoreTrackpadMode": true, "KbdSettingsImported": true, "RotationLocked": true,
        ])
        check(picked.count == 1 && picked["KbdThemeMode"] as? Int == 2, "only keyboard settings are copied: \(picked)")
    }
}
