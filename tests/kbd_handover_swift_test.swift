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
        func accepts(_ login: Bool, _ locked: Bool, _ lockKeyboard: Bool) -> Bool {
            OPDKeyboardRemote.acceptsCommands(isLoginWindow: login, isScreenLocked: locked, isLockScreenKeyboard: lockKeyboard)
        }
        check(accepts(false, false, false), "the desktop takes commands")
        check(!accepts(true, false, false), "the login window takes none")
        check(!accepts(false, true, false), "a locked screen takes none, even before the keyboard switches layout")
        check(!accepts(false, false, true), "the lock screen keyboard takes none, even while it is being lowered")
        check(OPDKeyboardRemote.isLoginWindowUser(0) && !OPDKeyboardRemote.isLoginWindowUser(501), "session user")
        check(OPDKeyboardRemote.isScreenLocked(["CGSSessionScreenIsLocked": 1]), "locked session")
        check(!OPDKeyboardRemote.isScreenLocked([:]) && !OPDKeyboardRemote.isScreenLocked(nil), "unlocked session")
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
