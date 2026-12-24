// SPDX-License-Identifier: BSD-2-Clause-Patent
// Asks the OPDUnlock daemon whether its own login screen, which has its own keyboard, is enabled.

import Darwin
import Foundation

@MainActor
final class OPDUnlockStatus {
    private(set) var isActive = false

    /// Readable by every user, unlike the daemon's own directory.
    private nonisolated static let daemonPlist = "/Library/LaunchDaemons/org.unixnu.opd-unlockd.plist"

    /// `waitsForDaemon` gives an installed daemon time to start listening.
    func refresh(waitsForDaemon: Bool = false, completion: (@MainActor () -> Void)? = nil) {
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let waits = waitsForDaemon && FileManager.default.fileExists(atPath: Self.daemonPlist)
            let active = OPDUnlockQuery.isEnabled(patience: waits ? OPDUnlockQuery.loginWindowPatience : 0, ask: Self.query)
            DispatchQueue.main.async {
                MainActor.assumeIsolated {
                    self?.isActive = active
                    completion?()
                }
            }
        }
    }

    private nonisolated static func query(timeout: TimeInterval) -> OPDUnlockReply {
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return .noAnswer }
        defer { close(fd) }
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: Int(timeout), tv_usec: Int32(timeout.truncatingRemainder(dividingBy: 1) * 1_000_000))
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        withUnsafeMutableBytes(of: &addr.sun_path) { dst in
            "/var/run/org.unixnu.opdunlock.sock".utf8CString.withUnsafeBytes { dst.copyMemory(from: $0) }
        }
        let connected = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        let request = Array("{\"cmd\":\"status\"}\n".utf8)
        guard connected == 0, write(fd, request, request.count) == request.count else { return .noAnswer }

        var reply = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while reply.count < 16384, !reply.contains(UInt8(ascii: "\n")) {
            let n = read(fd, &buf, buf.count)
            if n <= 0 { break }
            reply.append(contentsOf: buf[0..<n])
        }
        return OPDUnlockReply(status: reply)
    }
}
