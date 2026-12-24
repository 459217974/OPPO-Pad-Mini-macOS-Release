// SPDX-License-Identifier: BSD-2-Clause-Patent
// A per-user file lock that lets only one process drive the keyboard: the standalone OPDKeyboard
// app, or OPDTouchControl when that app is not running. The kernel drops the lock when its holder
// exits, so a crash never leaves it behind.

import Darwin
import Foundation

final class OPDKeyboardLease: @unchecked Sendable {
    /// Asks OPDTouchControl to hand the keyboard over to the standalone app.
    static let yieldNotification = Notification.Name("org.unixnu.opdkbd.YieldRequest")

    enum Attempt: Equatable {
        case acquired
        /// Another process holds the lease.
        case held
        /// The lock file cannot be used.
        case unavailable
    }

    private let path: String
    private let state = NSLock()
    private var fd: Int32 = -1
    private var isWaiting = false
    private var generation: UInt64 = 0

    init(path: String) {
        self.path = path
    }

    deinit {
        if fd >= 0 { close(fd) }
    }

    /// In the user's private system directory, where no other user can create the file first.
    static func defaultPath() -> String? {
        var buf = [CChar](repeating: 0, count: Int(PATH_MAX))
        let n = confstr(_CS_DARWIN_USER_DIR, &buf, buf.count)
        guard n > 1, n <= buf.count else { return nil }
        return String(cString: buf) + "org.unixnu.opdkbd.lock"
    }

    var isHeld: Bool {
        state.withLock { fd >= 0 }
    }

    func tryAcquire() -> Attempt {
        if isHeld { return .acquired }
        let (result, newFD) = Self.lock(path: path, wait: false)
        if newFD >= 0 { state.withLock { fd = newFD } }
        return result
    }

    /// Waits on a background thread and reports on the main queue. The completion does not run after
    /// `release()`. It receives false when the lock file cannot be used.
    func acquireInBackground(completion: @escaping @Sendable (Bool) -> Void) {
        let ticket: UInt64? = state.withLock {
            guard fd < 0, !isWaiting else { return nil }
            isWaiting = true
            return generation
        }
        guard let ticket else { return }
        let path = path
        let thread = Thread { [weak self] in
            let (result, newFD) = Self.lock(path: path, wait: true)
            DispatchQueue.main.async {
                guard let self else {
                    if newFD >= 0 { close(newFD) }
                    return
                }
                let current: Bool = self.state.withLock {
                    guard self.generation == ticket else { return false }
                    self.isWaiting = false
                    self.fd = newFD
                    return true
                }
                if current {
                    completion(result == .acquired)
                } else if newFD >= 0 {
                    close(newFD)
                }
            }
        }
        thread.name = "org.unixnu.opdkbd.lease"
        thread.stackSize = 64 * 1024
        thread.start()
    }

    /// Gives the lease up and abandons a pending wait.
    func release() {
        state.withLock {
            generation &+= 1
            isWaiting = false
            if fd >= 0 { close(fd) }
            fd = -1
        }
    }

    private static func lock(path: String, wait: Bool) -> (Attempt, Int32) {
        while true {
            let fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0o600)
            guard fd >= 0 else { return (.unavailable, -1) }
            var rc: Int32
            repeat {
                rc = flock(fd, wait ? LOCK_EX : (LOCK_EX | LOCK_NB))
            } while rc != 0 && errno == EINTR
            if rc != 0 {
                let busy = errno == EWOULDBLOCK
                close(fd)
                return (busy ? .held : .unavailable, -1)
            }
            // A lock on a deleted file excludes nobody.
            var mine = stat(), current = stat()
            if fstat(fd, &mine) == 0, stat(path, &current) == 0,
               mine.st_ino == current.st_ino, mine.st_dev == current.st_dev {
                return (.acquired, fd)
            }
            close(fd)
        }
    }
}
