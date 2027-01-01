// SPDX-License-Identifier: BSD-2-Clause-Patent
// System integration, leased p17 FAT32 mount/fsck, GitHub Releases downloader,
// local .opdpkg / boot.img.zst importer, atomic companion installer, and
// root LaunchDaemon (`opd-updaterd`) Unix Socket server for OPD2515.

import CryptoKit
import Darwin
import Foundation
import IOKit
import IOKit.pwr_mgt
import Security

public enum OPDUpdaterSysError: Error, LocalizedError {
    case commandFailed(String, Int32, String)
    case espDeviceNotFound
    case leaseFailed(String)
    case fsckFailed(String)
    case signatureInvalid(String)
    case hashMismatch(String, expected: String, actual: String)
    case blocked([OPDGateBlocker])
    case invalidPackage(String)
    case rootRequired(String)
    case codeSignFailed(String)
    case networkFailed(String)
    case rateLimited(OPDGitHubRateLimitInfo)
    case stateInvalid(String)

    public var errorDescription: String? {
        switch self {
        case .commandFailed(let cmd, let rc, let out): return "\(cmd) exited \(rc): \(out)"
        case .espDeviceNotFound: return "Opd2515EspBlockDevice not found in IORegistry"
        case .leaseFailed(let msg): return "ESP RW lease failed: \(msg)"
        case .fsckFailed(let msg): return "fsck_msdos -n failed: \(msg)"
        case .signatureInvalid(let msg): return "Ed25519 signature verification failed: \(msg)"
        case .hashMismatch(let f, let exp, let act): return "SHA-256 mismatch for \(f): expected \(exp.prefix(16)) got \(act.prefix(16))"
        case .blocked(let list): return list.map { "[\($0.code.rawValue)] \($0.title): \($0.detail)" }.joined(separator: "; ")
        case .invalidPackage(let msg): return "Invalid OTA package: \(msg)"
        case .rootRequired(let msg): return "Root privilege or opd-updaterd required: \(msg)"
        case .codeSignFailed(let msg): return "Companion code-signature check failed: \(msg)"
        case .networkFailed(let msg): return "GitHub Releases request failed: \(msg)"
        case .rateLimited(let info): return info.formattedMessage()
        case .stateInvalid(let msg): return msg
        }
    }
}

// MARK: - Files That Survive a Power Loss

enum OPDDurableFile {
    static func flush(_ url: URL) throws {
        let fd = open(url.path, O_RDONLY | O_CLOEXEC)
        guard fd >= 0 else { throw OPDUpdaterSysError.stateInvalid("open \(url.lastPathComponent): errno \(errno)") }
        defer { close(fd) }
        // The tests only end the process, and the disk of the computer is shared with everything else that runs on it.
        let isolated = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"] != nil
        if isolated || fcntl(fd, F_FULLFSYNC) != 0 { fsync(fd) }
    }

    /// The same for files and bundles. Only the last file waits for the disk's own cache, which holds the others too.
    static func flushTrees(_ roots: [URL]) throws {
        var last: URL?
        func write(_ file: URL) throws {
            let fd = open(file.path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
            guard fd >= 0 else { throw OPDUpdaterSysError.stateInvalid("open \(file.lastPathComponent): errno \(errno)") }
            defer { close(fd) }
            guard fsync(fd) == 0 else { throw OPDUpdaterSysError.stateInvalid("fsync \(file.lastPathComponent): errno \(errno)") }
            last = file
        }
        for root in roots {
            guard try root.resourceValues(forKeys: [.isDirectoryKey]).isDirectory == true else {
                try write(root)
                continue
            }
            var failure: Error?
            let files = FileManager.default.enumerator(at: root, includingPropertiesForKeys: [.isRegularFileKey]) { failure = $1; return false }
            while let file = files?.nextObject() as? URL {
                if try file.resourceValues(forKeys: [.isRegularFileKey]).isRegularFile == true { try write(file) }
            }
            if let failure { throw failure }
        }
        if let last { try flush(last) }
    }

    /// Renames `tmp` over `dst` once its content is on the disk.
    static func replace(dst: URL, with tmp: URL) throws {
        try flush(tmp)
        guard rename(tmp.path, dst.path) == 0 else {
            throw OPDUpdaterSysError.stateInvalid("rename \(dst.lastPathComponent): errno \(errno)")
        }
        OPDPowerLossTest.countWrite()
    }
}

/// Ends the process after a given number of replaced or removed files, for tests/test_ota_pipeline.py. Only works on the mock ESP.
enum OPDPowerLossTest {
    private static var writes = 0

    static func countWrite() {
        let env = ProcessInfo.processInfo.environment
        guard env["OPD_OTA_MOCK_ESP_DIR"] != nil, let limit = env["OPD_OTA_TEST_POWER_LOSS_AFTER"].flatMap(Int.init) else { return }
        writes += 1
        if writes == limit { _exit(86) }
    }
}

// MARK: - Sleep

/// Holds off idle system sleep while an update is staged, built or installed, as softwareupdated does for a macOS update:
/// a sleep would stop the work halfway. The display still goes off as set in System Settings, and closing the cover or the
/// Sleep command still puts the system to sleep.
/// opd-updaterd stays up and its child processes have no time limit, so a child that hangs would hold the assertion for
/// good. powerd turns the assertion off after `timeoutSeconds`; the work itself goes on.
public enum OPDSleepGuard {
    public static let assertionType = "PreventUserIdleSystemSleep" // kIOPMAssertPreventUserIdleSystemSleep
    /// Two hours: well above the longest guarded step. The on-tablet build is incremental (the same kernel build takes
    /// about 3 minutes on a Mac); the first `init-builder` clones the sources and fetches the kernelcache, and takes as long
    /// as the network needs. A hung step then keeps the system awake for two hours at most.
    public static let timeoutSeconds: CFTimeInterval = 2 * 60 * 60
    static let timeoutAction = "TimeoutActionTurnOff" // kIOPMAssertionTimeoutActionTurnOff

    public static func hold(_ reason: String) -> IOPMAssertionID? {
        var id = IOPMAssertionID(0)
        let rc = IOPMAssertionCreateWithDescription(assertionType as CFString, reason as CFString, nil, nil, nil,
                                                    timeoutSeconds, timeoutAction as CFString, &id)
        if rc != kIOReturnSuccess {
            fputs("[opd-updater] IOPMAssertionCreateWithDescription failed: \(rc)\n", stderr)
            return nil
        }
        return id
    }

    public static func release(_ id: IOPMAssertionID?) {
        if let id { IOPMAssertionRelease(id) }
    }
}

// MARK: - Subprocess & Sysctl Helpers

public enum OPDProcessRunner {
    public struct Output {
        public let exitCode: Int32
        public let stdout: String
        public let stderr: String
    }

    public static func run(_ executable: String, _ args: [String], env: [String: String]? = nil) throws -> Output {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: executable)
        proc.arguments = args
        if let env {
            var merged = ProcessInfo.processInfo.environment
            for (k, v) in env { merged[k] = v }
            proc.environment = merged
        }
        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe
        try proc.run()
        // Both pipes are drained at the same time: a child blocks once a pipe nobody reads is full (64 KB), and then
        // never closes the other one.
        var errData = Data()
        let errDone = DispatchGroup()
        errDone.enter()
        Thread.detachNewThread {
            errData = errPipe.fileHandleForReading.readDataToEndOfFile()
            errDone.leave()
        }
        let outData = outPipe.fileHandleForReading.readDataToEndOfFile()
        errDone.wait()
        proc.waitUntilExit()
        return Output(
            exitCode: proc.terminationStatus,
            stdout: String(data: outData, encoding: .utf8) ?? "",
            stderr: String(data: errData, encoding: .utf8) ?? ""
        )
    }

    public static func check(_ executable: String, _ args: [String]) throws -> String {
        let res = try run(executable, args)
        if res.exitCode != 0 {
            throw OPDUpdaterSysError.commandFailed(
                ([executable] + args).joined(separator: " "),
                res.exitCode,
                (res.stderr + " " + res.stdout).trimmingCharacters(in: .whitespacesAndNewlines)
            )
        }
        return res.stdout
    }
}

public enum OPDSystemProbe {
    public static var supportDirURL: URL {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_SUPPORT_DIR"], !ov.isEmpty {
            return URL(fileURLWithPath: ov)
        }
        return URL(fileURLWithPath: OPDUpdaterConstants.supportDir)
    }

    public static var publicKeyHex: String {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_PUBKEY_HEX"], ov.count == 64 {
            return ov
        }
        return OPDUpdaterConstants.defaultPublicKeyHex
    }

    public static func readSysctlString(_ name: String) -> String? {
        var size: Int = 0
        if sysctlbyname(name, nil, &size, nil, 0) != 0 || size == 0 { return nil }
        var buf = [CChar](repeating: 0, count: size + 1)
        var got = size
        if sysctlbyname(name, &buf, &got, nil, 0) != 0 { return nil }
        return String(cString: buf)
    }

    /// Differs on every boot.
    public static func readBootSession() -> String? {
        if let mock = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_BOOT_SESSION"], !mock.isEmpty {
            return mock
        }
        return readSysctlString("kern.bootsessionuuid")
    }

    public static func readSysctlInt(_ name: String) -> Int32? {
        var val: Int32 = 0
        var sz = MemoryLayout<Int32>.size
        if sysctlbyname(name, &val, &sz, nil, 0) != 0 { return nil }
        return val
    }

    public static func writeSysctlInt(_ name: String, value: Int32) -> Int32 {
        if let dir = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"], !dir.isEmpty {
            let log = URL(fileURLWithPath: dir).appendingPathComponent("sysctl.log")
            let old = (try? String(contentsOf: log, encoding: .utf8)) ?? ""
            try? Data("\(old)\(name)=\(value)\n".utf8).write(to: log)
            return 0
        }
        var v = value
        if sysctlbyname(name, nil, nil, &v, MemoryLayout<Int32>.size) != 0 {
            return errno
        }
        return 0
    }

    public static func readBuildInfo() -> OPDBuildInfo {
        if let mock = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_BUILD_INFO"], !mock.isEmpty {
            return OPDBuildInfo.parse(mock)
        }
        if let raw = readSysctlString("kern.opd2515.build_info") {
            return OPDBuildInfo.parse(raw)
        }
        return OPDBuildInfo()
    }

    public static func readBootGuardInfo() -> OPDBootGuardInfo {
        if let mock = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_BOOT_GUARD"], !mock.isEmpty {
            return OPDBootGuardInfo.parse(mock)
        }
        if let raw = readSysctlString("kern.opd2515.boot_guard") {
            return OPDBootGuardInfo.parse(raw)
        }
        return OPDBootGuardInfo()
    }

    public static func readEfiVersion(bootGuard: OPDBootGuardInfo) -> String {
        if let mock = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_EFI_VERSION"], !mock.isEmpty {
            return mock
        }
        let verFile = supportDirURL.appendingPathComponent(OPDUpdaterConstants.efiVersionFileName)
        if let txt = try? String(contentsOf: verFile, encoding: .utf8) {
            let trimmed = txt.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty { return trimmed }
        }
        if bootGuard.sdamOk {
            return "0x3d,0x3e-74ed59f"
        }
        return ""
    }

    /// Walks IORegistry for `Opd2515EspBlockDevice` -> child `IOMedia` -> `BSD Name`.
    /// Never guesses disk numbers.
    public static func findEspBsdDevice() -> String? {
        if let mockImg = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_IMG"], !mockImg.isEmpty {
            return "mock-img:\(mockImg)"
        }
        if let mockDir = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"], !mockDir.isEmpty {
            return "mock-dir:\(mockDir)"
        }
        guard let matching = IOServiceMatching("Opd2515EspBlockDevice") else { return nil }
        let service = IOServiceGetMatchingService(kIOMainPortDefault, matching)
        guard service != 0 else { return nil }
        defer { IOObjectRelease(service) }

        var iter: io_iterator_t = 0
        guard IORegistryEntryCreateIterator(service, kIOServicePlane, IOOptionBits(kIORegistryIterateRecursively), &iter) == KERN_SUCCESS else {
            return nil
        }
        defer { IOObjectRelease(iter) }

        while true {
            let child = IOIteratorNext(iter)
            if child == 0 { break }
            defer { IOObjectRelease(child) }
            if let prop = IORegistryEntryCreateCFProperty(child, "BSD Name" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? String,
               !prop.isEmpty {
                return "/dev/\(prop)"
            }
        }
        return nil
    }

    static let mutatingCommands: Set<String> = [
        "stage-next", "repair-companions", "update-companions", "commit-pending", "promote-stable", "rollback",
        "init-builder", "reboot",
    ]

    static func lockOperation(_ command: String) throws -> Int32? {
        // The CLI and launch daemon share a mount and one durable installation record.
        let reader = command == "status" || command == "check"
        guard reader || mutatingCommands.contains(command) else { return nil }
        if (reader || command == "init-builder") && geteuid() != 0 &&
            ProcessInfo.processInfo.environment["OPD_OTA_SUPPORT_DIR"] == nil { return nil }
        try FileManager.default.createDirectory(at: supportDirURL, withIntermediateDirectories: true)
        let path = supportDirURL.appendingPathComponent("mutation.lock").path
        let mode = reader ? O_SHLOCK : O_EXLOCK
        let fd = open(path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC | mode | O_NONBLOCK, 0o600)
        if fd < 0 && errno == EWOULDBLOCK {
            throw OPDUpdaterSysError.stateInvalid("Updater busy. Retry after the current operation.")
        }
        guard fd >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
        return fd
    }

    public static func loadState() -> OPDUpdaterPersistentState {
        let path = supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName)
        guard let data = try? Data(contentsOf: path),
              let st = try? JSONDecoder().decode(OPDUpdaterPersistentState.self, from: data) else {
            return OPDUpdaterPersistentState()
        }
        return st
    }

    public static func saveState(_ state: OPDUpdaterPersistentState) throws {
        try FileManager.default.createDirectory(at: supportDirURL, withIntermediateDirectories: true)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        let data = try enc.encode(state)
        let path = supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName)
        let tmp = supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName + ".tmp")
        try data.write(to: tmp, options: .atomic)
        try OPDDurableFile.flush(tmp)
        guard rename(tmp.path, path.path) == 0 else {
            throw OPDUpdaterSysError.stateInvalid("rename \(path.lastPathComponent): errno \(errno)")
        }
        OPDPowerLossTest.countWrite()
    }

    public static func isoTimestampNow() -> String {
        let fmt = ISO8601DateFormatter()
        return fmt.string(from: Date())
    }
}

// MARK: - Lease-Gated p17 ESP Mount Session (Real Hardware + Mock FAT32 Image)

public final class OPDEspMountSession {
    public static func withMountedESP<T>(
        writable: Bool,
        leaseSeconds: Int32 = OPDUpdaterConstants.defaultLeaseSeconds,
        _ body: (URL) throws -> T
    ) throws -> T {
        guard let dev = OPDSystemProbe.findEspBsdDevice() else {
            throw OPDUpdaterSysError.espDeviceNotFound
        }

        // Mock directory mode (for fast unit tests)
        if dev.hasPrefix("mock-dir:") {
            let dir = URL(fileURLWithPath: String(dev.dropFirst("mock-dir:".count)))
            return try body(dir)
        }

        // Mock real FAT32 disk image mode (Host Gate C closed-loop test via hdiutil + fsck_msdos -n)
        if dev.hasPrefix("mock-img:") {
            let imgPath = String(dev.dropFirst("mock-img:".count))
            let tmpMnt = FileManager.default.temporaryDirectory
                .appendingPathComponent("opd-esp-mock-\(UUID().uuidString)")
            try FileManager.default.createDirectory(at: tmpMnt, withIntermediateDirectories: true)
            defer { try? FileManager.default.removeItem(at: tmpMnt) }

            var attachArgs = ["attach", "-nobrowse", "-noverify", "-mountpoint", tmpMnt.path, imgPath]
            if !writable { attachArgs.insert("-readonly", at: 1) }
            let attachOut = try OPDProcessRunner.check("/usr/bin/hdiutil", attachArgs)
            let bsdDev = attachOut.split(whereSeparator: \.isWhitespace).first.map(String.init) ?? ""
            guard bsdDev.hasPrefix("/dev/disk") else {
                throw OPDUpdaterSysError.commandFailed("hdiutil attach", 1, attachOut)
            }

            var bodyErr: Error? = nil
            var result: T? = nil
            do {
                result = try body(tmpMnt)
            } catch {
                bodyErr = error
            }
            sync()
            _ = try? OPDProcessRunner.run("/usr/bin/hdiutil", ["detach", "-quiet", bsdDev])

            if writable {
                let verifyAttach = try OPDProcessRunner.check("/usr/bin/hdiutil", ["attach", "-nomount", "-noverify", imgPath])
                let vDev = verifyAttach.split(whereSeparator: \.isWhitespace).first.map(String.init) ?? ""
                defer { if vDev.hasPrefix("/dev/disk") { _ = try? OPDProcessRunner.run("/usr/bin/hdiutil", ["detach", "-quiet", vDev]) } }
                let rawDev = vDev.replacingOccurrences(of: "/dev/disk", with: "/dev/rdisk")
                let fsck = try OPDProcessRunner.run("/sbin/fsck_msdos", ["-n", rawDev])
                if fsck.exitCode != 0 {
                    throw OPDUpdaterSysError.fsckFailed(fsck.stdout + " " + fsck.stderr)
                }
            }
            if let e = bodyErr { throw e }
            return result!
        }

        // Physical OPD2515 p17 unixnu_esp (`Opd2515EspBlockDevice`)
        if writable && geteuid() != 0 {
            throw OPDUpdaterSysError.rootRequired("Writing p17 unixnu_esp requires root esp_rw_lease")
        }

        // Check if macOS fskit / DiskArbitration already mounted `dev` (e.g. /Volumes/UNIXNU_ESP).
        let existingMount: String? = {
            guard let mOut = try? OPDProcessRunner.check("/sbin/mount", []) else { return nil }
            for line in mOut.split(whereSeparator: \.isNewline) {
                let s = String(line)
                if s.hasPrefix(dev + " on "), let paren = s.range(of: " (") {
                    let start = s.index(s.startIndex, offsetBy: (dev + " on ").count)
                    if start < paren.lowerBound {
                        return String(s[start..<paren.lowerBound])
                    }
                }
            }
            return nil
        }()

        if !writable, let mntPath = existingMount {
            return try body(URL(fileURLWithPath: mntPath))
        }
        if writable && existingMount != nil {
            _ = try? OPDProcessRunner.run("/usr/sbin/diskutil", ["unmount", "force", dev])
        }

        let tmpMnt = URL(fileURLWithPath: "/private/tmp/opd-esp-\(getpid())-\(UUID().uuidString.prefix(8))")
        try FileManager.default.createDirectory(at: tmpMnt, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpMnt) }

        var leaseArmed = false
        if writable {
            let sec = min(max(leaseSeconds, 1), OPDUpdaterConstants.maxLeaseSeconds)
            let rc = OPDSystemProbe.writeSysctlInt("kern.opd2515.esp_rw_lease", value: sec)
            if rc != 0 {
                throw OPDUpdaterSysError.leaseFailed("sysctl kern.opd2515.esp_rw_lease=\(sec) errno=\(rc)")
            }
            leaseArmed = true
            usleep(350_000) // Allow kIOMessageMediaParametersHaveChanged to propagate Writable=Yes to IOMedia
        }

        defer {
            if leaseArmed {
                _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.esp_rw_lease", value: 0)
            }
        }

        // macOS 27.3+ mounts FAT32 via FSKit (`diskutil mount`) because legacy msdosfs.kext is codeless.
        var mountArgs = ["mount"]
        if !writable { mountArgs.append("readOnly") }
        mountArgs += ["-mountOptions", "nobrowse", "-mountPoint", tmpMnt.path, dev]
        _ = try OPDProcessRunner.check("/usr/sbin/diskutil", mountArgs)

        var bodyErr: Error? = nil
        var result: T? = nil
        do {
            result = try body(tmpMnt)
        } catch {
            bodyErr = error
        }

        sync()
        var umountErr: Error? = nil
        do {
            let u1 = try OPDProcessRunner.run("/usr/sbin/diskutil", ["unmount", dev])
            if u1.exitCode != 0 {
                _ = try OPDProcessRunner.check("/usr/sbin/diskutil", ["unmount", "force", dev])
            }
        } catch {
            umountErr = error
        }

        var fsckErr: Error? = nil
        if writable && umountErr == nil {
            let rawDev = dev.replacingOccurrences(of: "/dev/disk", with: "/dev/rdisk")
            if let fsck = try? OPDProcessRunner.run("/sbin/fsck_msdos", ["-n", rawDev]), fsck.exitCode != 0 {
                fsckErr = OPDUpdaterSysError.fsckFailed(fsck.stdout + " " + fsck.stderr)
            }
        }

        // Relock immediately before returning
        if leaseArmed {
            _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.esp_rw_lease", value: 0)
            leaseArmed = false
        }

        if let e = bodyErr { throw e }
        if let e = umountErr { throw e }
        if let e = fsckErr { throw e }
        return result!
    }
}

// MARK: - GitHub Releases Client (Exclusive Online Source — Zero Mirrors)

public final class OPDGitHubReleaseClient {
    struct GHAsset: Decodable {
        let name: String
        let size: UInt64
        let browserDownloadUrl: String
        enum CodingKeys: String, CodingKey {
            case name, size
            case browserDownloadUrl = "browser_download_url"
        }
    }

    struct GHRelease: Decodable {
        let tagName: String
        let draft: Bool
        let prerelease: Bool
        let publishedAt: String?
        let body: String?
        let assets: [GHAsset]
        enum CodingKeys: String, CodingKey {
            case tagName = "tag_name"
            case draft, prerelease
            case publishedAt = "published_at"
            case body, assets
        }
    }

    public static func fetchBytesSync(url: URL, headers: [String: String] = [:]) throws -> Data {
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 30)
        req.setValue("OPD2515-Updater/\(OPDUpdaterConstants.updaterVersion)", forHTTPHeaderField: "User-Agent")
        for (k, v) in headers { req.setValue(v, forHTTPHeaderField: k) }

        let sem = DispatchSemaphore(value: 0)
        var gotData: Data?
        var gotResp: URLResponse?
        var gotErr: Error?

        URLSession.shared.dataTask(with: req) { d, r, e in
            gotData = d
            gotResp = r
            gotErr = e
            sem.signal()
        }.resume()
        sem.wait()

        if let e = gotErr { throw OPDUpdaterSysError.networkFailed(e.localizedDescription) }
        if let http = gotResp as? HTTPURLResponse, !(200...299).contains(http.statusCode) {
            var hdrs: [String: String] = [:]
            for (k, v) in http.allHeaderFields {
                hdrs[String(describing: k)] = String(describing: v)
            }
            if let rl = OPDGitHubReleaseHelper.parseRateLimit(
                statusCode: http.statusCode,
                headers: hdrs,
                body: gotData,
                url: url.absoluteString
            ) {
                throw OPDUpdaterSysError.rateLimited(rl)
            }
            throw OPDUpdaterSysError.networkFailed("HTTP \(http.statusCode) for \(url.absoluteString)")
        }
        guard let data = gotData else {
            throw OPDUpdaterSysError.networkFailed("Empty response for \(url.absoluteString)")
        }
        return data
    }

    private static func fetchDirectRelease(
        repo: String,
        tag: String
    ) throws -> (tag: String, manifestData: Data, sigData: Data, assetUrls: [String: String]) {
        guard let mUrlStr = OPDGitHubReleaseHelper.directDownloadURL(repo: repo, tag: tag, assetName: "manifest.json"),
              let sUrlStr = OPDGitHubReleaseHelper.directDownloadURL(repo: repo, tag: tag, assetName: "manifest.json.sig"),
              let mURL = URL(string: mUrlStr),
              let sURL = URL(string: sUrlStr) else {
            throw OPDUpdaterSysError.invalidPackage("Invalid release tag '\(tag)' for direct GitHub Release download")
        }
        let mData = try fetchBytesSync(url: mURL)
        let sData = try fetchBytesSync(url: sURL)
        guard OPDOtaCrypto.verifyEd25519(manifestData: mData, signatureData: sData, publicKeyHex: OPDSystemProbe.publicKeyHex) else {
            throw OPDUpdaterSysError.signatureInvalid("GitHub Release \(tag) manifest.json.sig rejected by embedded Ed25519 public key")
        }
        let manifest = try JSONDecoder().decode(OPDOtaManifest.self, from: mData)
        let urls = OPDGitHubReleaseHelper.buildDirectAssetURLs(repo: repo, tag: tag, manifest: manifest)
        return (tag, mData, sData, urls)
    }

    private static func resolveLatestStableTagViaWebRedirect(repo: String) -> String? {
        guard let url = URL(string: OPDGitHubReleaseHelper.latestReleaseWebURL(repo: repo)) else {
            return nil
        }
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 20)
        req.httpMethod = "HEAD"
        req.setValue("OPD2515-Updater/\(OPDUpdaterConstants.updaterVersion)", forHTTPHeaderField: "User-Agent")

        let sem = DispatchSemaphore(value: 0)
        var finalURL: URL?
        URLSession.shared.dataTask(with: req) { _, resp, _ in
            finalURL = resp?.url
            sem.signal()
        }.resume()
        sem.wait()

        guard let finalStr = finalURL?.absoluteString else { return nil }
        return OPDGitHubReleaseHelper.parseTagFromReleaseWebURL(finalStr)
    }

    public static func downloadFileSync(
        url: URL,
        to destination: URL,
        expectedSize: UInt64,
        onProgress: ((UInt64, UInt64) -> Void)? = nil
    ) throws {
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 300)
        req.setValue("OPD2515-Updater/\(OPDUpdaterConstants.updaterVersion)", forHTTPHeaderField: "User-Agent")

        let sem = DispatchSemaphore(value: 0)
        var moveErr: Error?
        var netErr: Error?

        let task = URLSession.shared.downloadTask(with: req) { tmpURL, resp, err in
            defer { sem.signal() }
            if let err { netErr = err; return }
            if let http = resp as? HTTPURLResponse, !(200...299).contains(http.statusCode) {
                netErr = OPDUpdaterSysError.networkFailed("HTTP \(http.statusCode) downloading \(url.lastPathComponent)")
                return
            }
            guard let tmpURL else {
                netErr = OPDUpdaterSysError.networkFailed("No temp file for \(url.lastPathComponent)")
                return
            }
            do {
                if FileManager.default.fileExists(atPath: destination.path) {
                    try FileManager.default.removeItem(at: destination)
                }
                try FileManager.default.moveItem(at: tmpURL, to: destination)
            } catch {
                moveErr = error
            }
        }
        let obs = task.progress.observe(\.completedUnitCount) { prog, _ in
            onProgress?(UInt64(max(0, prog.completedUnitCount)), expectedSize > 0 ? expectedSize : UInt64(max(0, prog.totalUnitCount)))
        }
        task.resume()
        sem.wait()
        obs.invalidate()

        if let e = netErr { throw OPDUpdaterSysError.networkFailed(e.localizedDescription) }
        if let e = moveErr { throw e }
    }

    public static func fetchRelease(
        channel: OPDOtaChannel,
        exactTag: String? = nil
    ) throws -> (tag: String, manifestData: Data, sigData: Data, assetUrls: [String: String]) {
        let env = ProcessInfo.processInfo.environment
        let customApi = env["OPD_OTA_GITHUB_API"]?.trimmingCharacters(in: .whitespacesAndNewlines)
        let useDefaultGitHub = (customApi == nil || customApi!.isEmpty)
        let repo = OPDUpdaterConstants.githubRepo

        // Fast path: when --release <tag> is specified against default GitHub, fetch signed
        // manifest directly from github.com/<repo>/releases/download/<tag>/ without consuming
        // the 60 req/hr anonymous api.github.com REST quota (Issue #86).
        if useDefaultGitHub, let tag = exactTag, OPDGitHubReleaseHelper.isValidReleaseTag(tag) {
            do {
                return try fetchDirectRelease(repo: repo, tag: tag)
            } catch let err as OPDUpdaterSysError {
                if case .signatureInvalid = err { throw err }
                // Fall back to REST API in case assets differ or release metadata needs inspection.
            } catch {
                // Fall back to REST API below.
            }
        }

        let apiBase = useDefaultGitHub ? OPDUpdaterConstants.githubReleasesAPI : customApi!
        guard let listURL = URL(string: apiBase) else {
            throw OPDUpdaterSysError.networkFailed("Invalid GitHub Releases API URL")
        }

        let raw: Data
        do {
            raw = try fetchBytesSync(url: listURL, headers: OPDGitHubReleaseHelper.apiHeaders(env: env))
        } catch let err as OPDUpdaterSysError {
            if case .rateLimited = err, useDefaultGitHub {
                // Fallback for anonymous api.github.com HTTP 403 rate limit on stable channel:
                // resolve /releases/latest web redirect to /releases/tag/<tag> and fetch direct assets.
                if let tag = exactTag, OPDGitHubReleaseHelper.isValidReleaseTag(tag) {
                    if let direct = try? fetchDirectRelease(repo: repo, tag: tag) {
                        return direct
                    }
                } else if channel == .stable,
                          let latestTag = resolveLatestStableTagViaWebRedirect(repo: repo),
                          let direct = try? fetchDirectRelease(repo: repo, tag: latestTag) {
                    return direct
                }
            }
            throw err
        }

        let releases = try JSONDecoder().decode([GHRelease].self, from: raw)

        let chosen: GHRelease?
        if let tag = exactTag, !tag.isEmpty {
            chosen = releases.first(where: { !$0.draft && $0.tagName == tag })
        } else {
            chosen = releases.first(where: { rel in
                if rel.draft { return false }
                if channel == .stable && rel.prerelease { return false }
                let hasManifest = rel.assets.contains(where: { $0.name == "manifest.json" })
                let hasSig = rel.assets.contains(where: { $0.name == "manifest.json.sig" })
                return hasManifest && hasSig
            })
        }

        guard let rel = chosen else {
            throw OPDUpdaterSysError.networkFailed("\(OPDUpdaterConstants.noReleaseErrorPrefix) for channel \(channel.rawValue)")
        }
        guard let mAsset = rel.assets.first(where: { $0.name == "manifest.json" }),
              let sAsset = rel.assets.first(where: { $0.name == "manifest.json.sig" }),
              let mURL = URL(string: mAsset.browserDownloadUrl),
              let sURL = URL(string: sAsset.browserDownloadUrl) else {
            throw OPDUpdaterSysError.invalidPackage("Release \(rel.tagName) missing manifest.json or manifest.json.sig")
        }

        let mData = try fetchBytesSync(url: mURL)
        let sData = try fetchBytesSync(url: sURL)
        var urls: [String: String] = [:]
        for a in rel.assets { urls[a.name] = a.browserDownloadUrl }
        return (rel.tagName, mData, sData, urls)
    }
}

// MARK: - Local Offline Package Loader (.opdpkg / boot.img / boot.img.zst)

public final class OPDLocalPackage {
    public let source: String // "local_opdpkg" | "local_bootimg"
    public let signatureVerified: Bool
    public let manifest: OPDOtaManifest
    public let workDir: URL
    public let assetLocalURLs: [String: URL]
    private let ownsWorkDir: Bool

    public init(source: String, signatureVerified: Bool, manifest: OPDOtaManifest, workDir: URL, assetLocalURLs: [String: URL], ownsWorkDir: Bool) {
        self.source = source
        self.signatureVerified = signatureVerified
        self.manifest = manifest
        self.workDir = workDir
        self.assetLocalURLs = assetLocalURLs
        self.ownsWorkDir = ownsWorkDir
    }

    deinit {
        if ownsWorkDir {
            try? FileManager.default.removeItem(at: workDir)
        }
    }

    public static func load(from path: String) throws -> OPDLocalPackage {
        let url = URL(fileURLWithPath: path)
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir) else {
            throw OPDUpdaterSysError.invalidPackage("File not found: \(path)")
        }

        if isDir.boolValue {
            return try loadOpdpkgDirectory(url, ownsWorkDir: false)
        }

        let lower = url.lastPathComponent.lowercased()
        if lower.hasSuffix(".opdpkg") || lower.hasSuffix(".tar.gz") || lower.hasSuffix(".tgz") || lower.hasSuffix(".tar") {
            let td = FileManager.default.temporaryDirectory.appendingPathComponent("opd-opdpkg-\(UUID().uuidString)")
            try FileManager.default.createDirectory(at: td, withIntermediateDirectories: true)
            do {
                _ = try OPDProcessRunner.check("/usr/bin/tar", ["-xf", url.path, "-C", td.path])
                return try loadOpdpkgDirectory(td, ownsWorkDir: true)
            } catch {
                try? FileManager.default.removeItem(at: td)
                throw error
            }
        }

        if lower.hasSuffix(".img.zst") || lower.hasSuffix(".zst") || lower.hasSuffix(".img") {
            return try loadLocalBootImage(url)
        }

        throw OPDUpdaterSysError.invalidPackage("Unsupported local package extension: \(url.lastPathComponent) (expected .opdpkg, boot.img, or boot.img.zst)")
    }

    private static func loadOpdpkgDirectory(_ dir: URL, ownsWorkDir: Bool) throws -> OPDLocalPackage {
        let manifestURL = dir.appendingPathComponent("manifest.json")
        let sigURL = dir.appendingPathComponent("manifest.json.sig")
        guard let mData = try? Data(contentsOf: manifestURL),
              let sData = try? Data(contentsOf: sigURL) else {
            throw OPDUpdaterSysError.invalidPackage("Offline .opdpkg missing manifest.json or manifest.json.sig")
        }
        guard OPDOtaCrypto.verifyEd25519(manifestData: mData, signatureData: sData, publicKeyHex: OPDSystemProbe.publicKeyHex) else {
            throw OPDUpdaterSysError.signatureInvalid("Offline .opdpkg signature rejected")
        }
        let manifest = try JSONDecoder().decode(OPDOtaManifest.self, from: mData)
        var map: [String: URL] = [:]
        for c in manifest.components {
            let p = dir.appendingPathComponent(c.assetName)
            if FileManager.default.fileExists(atPath: p.path) { map[c.assetName] = p }
        }
        if let source = manifest.sourceBuild {
            map[source.sourceTarballAsset] = dir.appendingPathComponent(source.sourceTarballAsset)
        }
        for app in manifest.companions {
            let p = dir.appendingPathComponent(app.assetName)
            if FileManager.default.fileExists(atPath: p.path) { map[app.assetName] = p }
        }
        return OPDLocalPackage(source: "local_opdpkg", signatureVerified: true, manifest: manifest, workDir: dir, assetLocalURLs: map, ownsWorkDir: ownsWorkDir)
    }

    private static func loadLocalBootImage(_ url: URL) throws -> OPDLocalPackage {
        let td = FileManager.default.temporaryDirectory.appendingPathComponent("opd-bootimg-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: td, withIntermediateDirectories: true)
        do {
            let rawBootImg: URL
            if url.lastPathComponent.lowercased().hasSuffix(".zst") {
                let zstdBin = ["/opt/homebrew/bin/zstd", "/usr/local/bin/zstd", "/usr/bin/zstd"].first(where: { FileManager.default.isExecutableFile(atPath: $0) })
                guard let zstdBin else {
                    throw OPDUpdaterSysError.invalidPackage("Cannot decompress .zst: `zstd` binary not installed on system (use .opdpkg instead or install zstd)")
                }
                rawBootImg = td.appendingPathComponent("boot.img")
                _ = try OPDProcessRunner.check(zstdBin, ["-d", "-f", url.path, "-o", rawBootImg.path])
            } else {
                rawBootImg = url
            }

            // Parse Android Boot Image Header v0 ("ANDROID!")
            let fh = try FileHandle(forReadingFrom: rawBootImg)
            defer { try? fh.close() }
            let hdr = try fh.read(upToCount: 4096) ?? Data()
            guard hdr.count >= 4096, String(data: hdr[0..<8], encoding: .ascii) == "ANDROID!" else {
                throw OPDUpdaterSysError.invalidPackage("Not a valid Android boot image (missing ANDROID! magic)")
            }
            func le32(_ off: Int) -> UInt32 {
                UInt32(hdr[off]) | (UInt32(hdr[off + 1]) << 8) | (UInt32(hdr[off + 2]) << 16) | (UInt32(hdr[off + 3]) << 24)
            }
            let kernelSize = UInt64(le32(8))
            let ramdiskSize = UInt64(le32(16))
            let pageSize = UInt64(le32(36))
            let hdrVer = le32(40)
            guard hdrVer == 0, pageSize == 2048 || pageSize == 4096, ramdiskSize > 0 else {
                throw OPDUpdaterSysError.invalidPackage("Unsupported Android boot header v\(hdrVer) page=\(pageSize)")
            }
            let alignedKernel = ((kernelSize + pageSize - 1) / pageSize) * pageSize
            let ramdiskOff = pageSize + alignedKernel
            try fh.seek(toOffset: ramdiskOff)
            let ramdiskData = try fh.read(upToCount: Int(ramdiskSize)) ?? Data()
            guard UInt64(ramdiskData.count) == ramdiskSize else {
                throw OPDUpdaterSysError.invalidPackage("Truncated boot image payload ramdisk")
            }

            let ramdiskURL = td.appendingPathComponent("payload.fat32.img")
            try ramdiskData.write(to: ramdiskURL)

            let mnt = td.appendingPathComponent("mnt")
            try FileManager.default.createDirectory(at: mnt, withIntermediateDirectories: true)
            let attachOut = try OPDProcessRunner.check("/usr/bin/hdiutil", ["attach", "-readonly", "-nobrowse", "-noverify", "-mountpoint", mnt.path, ramdiskURL.path])
            let bsdDev = attachOut.split(whereSeparator: \.isWhitespace).first.map(String.init) ?? ""
            guard bsdDev.hasPrefix("/dev/disk") else {
                throw OPDUpdaterSysError.invalidPackage("Failed to attach FAT32 ramdisk from boot image")
            }
            defer { _ = try? OPDProcessRunner.run("/usr/bin/hdiutil", ["detach", "-quiet", bsdDev]) }

            let tomlURL = mnt.appendingPathComponent("EFI/UniXNU/unixnu.toml")
            let tomlText = try String(contentsOf: tomlURL, encoding: .utf8)
            let parsed = OPDUnixnuToml.parse(tomlText)
            let newArgs = parsed.entryArgs.values.first ?? ""
            guard !newArgs.isEmpty else {
                throw OPDUpdaterSysError.invalidPackage("Embedded unixnu.toml missing XNU kernel args")
            }

            let files: [(id: String, src: String, nextRel: String, stableRel: String)] = [
                ("kernel.macho", "EFI/UniXNU/Payloads/kernel.macho", "Payloads/kernel-next.macho", "Payloads/kernel-stable.macho"),
                ("kernel.macho.adt", "EFI/UniXNU/Payloads/kernel.macho.adt", "Payloads/kernel-next.macho.adt", "Payloads/kernel-stable.macho.adt"),
                ("kernel.macho.vroot", "EFI/UniXNU/Payloads/kernel.macho.vroot", "Payloads/kernel-next.macho.vroot", "Payloads/kernel-stable.macho.vroot"),
                ("kernel.macho.trustcache", "EFI/UniXNU/Payloads/kernel.macho.trustcache", "Payloads/kernel-next.macho.trustcache", "Payloads/kernel-stable.macho.trustcache"),
                ("kernel.macho.gpuaddon", "EFI/UniXNU/Payloads/kernel.macho.gpuaddon", "Payloads/kernel-next.macho.gpuaddon", "Payloads/kernel-stable.macho.gpuaddon"),
            ]
            var comps: [OPDOtaComponent] = []
            var localMap: [String: URL] = [:]
            for f in files {
                let srcURL = mnt.appendingPathComponent(f.src)
                let dstURL = td.appendingPathComponent(f.id)
                try FileManager.default.copyItem(at: srcURL, to: dstURL)
                let attrs = try FileManager.default.attributesOfItem(atPath: dstURL.path)
                let sz = (attrs[.size] as? NSNumber)?.uint64Value ?? 0
                let digest = try OPDOtaCrypto.sha256Hex(fileURL: dstURL)
                comps.append(OPDOtaComponent(id: f.id, espRelpath: f.nextRel, stableRelpath: f.stableRel, assetName: f.id, size: sz, sha256: digest, required: true))
                localMap[f.id] = dstURL
            }
            let dbSrc = mnt.appendingPathComponent("EFI/UniXNU/Drivers/DarwinBoot.efi")
            if FileManager.default.fileExists(atPath: dbSrc.path) {
                let dstURL = td.appendingPathComponent("DarwinBoot.efi")
                try FileManager.default.copyItem(at: dbSrc, to: dstURL)
                let attrs = try FileManager.default.attributesOfItem(atPath: dstURL.path)
                let sz = (attrs[.size] as? NSNumber)?.uint64Value ?? 0
                let digest = try OPDOtaCrypto.sha256Hex(fileURL: dstURL)
                comps.append(OPDOtaComponent(id: "DarwinBoot.efi", espRelpath: "Drivers/DarwinBoot.efi", stableRelpath: "Drivers/DarwinBoot.efi", assetName: "DarwinBoot.efi", size: sz, sha256: digest, required: false))
                localMap["DarwinBoot.efi"] = dstURL
            }

            let manifest = OPDOtaManifest(
                schemaVersion: 1,
                release: "local-\(url.deletingPathExtension().lastPathComponent)",
                channel: "local",
                publishedAt: OPDSystemProbe.isoTimestampNow(),
                gitSha: "",
                abiEpoch: OPDUpdaterConstants.currentAbiEpoch,
                breakingLevel: "none",
                minUpdaterVersion: "1.0.0",
                minEfiVersion: "",
                requiredRootVrootSha256: "",
                requiredFirmware: [],
                kernelArgs: newArgs,
                changelogMd: OPDL10n.s(en: "Local offline image import: \(url.lastPathComponent) (Ed25519 online manifest signature is not attached, please confirm the source is trustworthy)", zh: "本地离线镜像导入：\(url.lastPathComponent)（未附带 Ed25519 在线清单签名，请确认来源可信）"),
                components: comps,
                companions: []
            )
            return OPDLocalPackage(source: "local_bootimg", signatureVerified: false, manifest: manifest, workDir: td, assetLocalURLs: localMap, ownsWorkDir: true)
        } catch {
            try? FileManager.default.removeItem(at: td)
            throw error
        }
    }
}

// MARK: - Core Engine Actions (`status`, `check`, `stage-next`, `commit-pending`, `promote-stable`, `rollback`, `update-companions`)

// MARK: - Self-Hosted Compliant Local Builder Bridge (`ota_local_build.py`)

/// Splits the merged stdout and stderr of the builder into progress events and a tail of everything else.
struct OPDBuilderOutput {
    static let tailLimit = 8192
    private var pending = Data()
    private var tail = Data()
    private let decoder = JSONDecoder()

    /// The last `tailLimit` bytes that are not progress events.
    var diagnostics: String {
        String(decoding: (tail + pending).suffix(Self.tailLimit), as: UTF8.self)
            .trimmingCharacters(in: .whitespacesAndNewlines)
    }

    mutating func append(_ chunk: Data) -> [OPDProgressEvent] {
        pending.append(chunk)
        var events: [OPDProgressEvent] = []
        while let nl = pending.firstIndex(of: UInt8(ascii: "\n")) {
            let line = Data(pending[...nl])
            pending.removeSubrange(...nl)
            // Text without a line end on stderr lands in front of an event. Events are flat and JSON escapes quotes, so
            // the last `{"` of the line is where an event starts.
            if let start = line.range(of: Data("{\"".utf8), options: .backwards)?.lowerBound,
               let ev = try? decoder.decode(OPDProgressEvent.self, from: Data(line[start...])), ev.type == "progress" {
                events.append(ev)
                if start > line.startIndex { keep(line[..<start] + [UInt8(ascii: "\n")]) }
            } else {
                keep(line)
            }
        }
        // A progress event is far shorter than this, so an endless line is only worth its tail.
        if pending.count > 8 * Self.tailLimit {
            keep(pending)
            pending = Data()
        }
        return events
    }

    private mutating func keep(_ data: Data) {
        tail = Data((tail + data).suffix(Self.tailLimit))
    }
}

public enum OPDLocalBuilderBridge {
    private struct BuiltComponentJSON: Codable {
        let id: String
        let esp_relpath: String
        let stable_relpath: String
        let local_path: String
        let size: UInt64
        let sha256: String
        let required: Bool
    }

    private struct BuildResultJSON: Codable {
        let ok: Bool
        let kernel_args: String
        let components: [BuiltComponentJSON]
    }

    private struct CheckResultJSON: Codable {
        let ready: Bool
        let detail: String?
        let remediation: String?
    }

    public static var workspaceURL: URL {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_BUILDER_ROOT"], !ov.isEmpty {
            return URL(fileURLWithPath: ov)
        }
        return OPDSystemProbe.supportDirURL.appendingPathComponent("builder")
    }

    public static func builderScriptPath() -> String? {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_BUILDER_SCRIPT"],
           !ov.isEmpty, FileManager.default.fileExists(atPath: ov) {
            return ov
        }
        let exeDir = URL(fileURLWithPath: CommandLine.arguments[0]).deletingLastPathComponent()
        let candidates = [
            exeDir.appendingPathComponent("../Resources/ota/ota_local_build.py").standardizedFileURL.path,
            exeDir.appendingPathComponent("ota_local_build.py").path,
            "/Applications/OPDTouchControl.app/Contents/Resources/ota/ota_local_build.py",
            "/Library/Application Support/org.unixnu.OPDUpdater/ota_local_build.py",
            "/usr/local/share/opd-updater/ota_local_build.py",
        ]
        for c in candidates {
            if FileManager.default.fileExists(atPath: c) { return c }
        }
        return nil
    }

    private static func builderEnvironment(rootContentSha256: String?) throws -> [String: String] {
        switch rootContentSha256?.lowercased() {
        case OPDUpdaterConstants.pinned26C91RootContentSha256:
            return ["OPD_OS_BUILD": "26C91"]
        case OPDUpdaterConstants.pinned26C5035rRootContentSha256:
            return ["OPD_OS_BUILD": "26C5035r"]
        default:
            throw OPDUpdaterSysError.stateInvalid(OPDL10n.s(en: "Couldn’t identify the macOS build from the system root volume. The local build stopped.", zh: "无法根据当前系统根卷识别 macOS 构建版本，已停止本机编译。"))
        }
    }

    public static func checkBuilder(rootContentSha256: String?) -> OPDLocalBuilderCheck {
        guard let script = builderScriptPath() else {
            return OPDLocalBuilderCheck(
                ready: false,
                detail: OPDL10n.s(en: "Native build helper script ota_local_build.py not found", zh: "未找到本机构建辅助脚本 ota_local_build.py"),
                remediation: OPDL10n.s(en: "Please upgrade the new version of OPDTouchControl.app (built-in ota_local_build.py) or set OPD_OTA_BUILDER_SCRIPT first.", zh: "请先升级新版 OPDTouchControl.app（内置 ota_local_build.py）或设置 OPD_OTA_BUILDER_SCRIPT。")
            )
        }
        if let missing = OPDLocalBuilderCheck.developerToolsMissing(
            fileExists: { FileManager.default.fileExists(atPath: $0) }) {
            return missing
        }
        do {
            let out = try OPDProcessRunner.run(
                "/usr/bin/python3",
                [script, "check", "--workspace", workspaceURL.path, "--json"],
                env: try builderEnvironment(rootContentSha256: rootContentSha256)
            )
            if let data = out.stdout.data(using: .utf8),
               let parsed = try? JSONDecoder().decode(CheckResultJSON.self, from: data) {
                return OPDLocalBuilderCheck(
                    ready: out.exitCode == 0 && parsed.ready,
                    detail: parsed.detail ?? "",
                    remediation: parsed.remediation ?? ""
                )
            }
            return OPDLocalBuilderCheck(
                ready: false,
                detail: (out.stderr + " " + out.stdout).trimmingCharacters(in: .whitespacesAndNewlines),
                remediation: OPDLocalBuilderCheck.offlinePackageHint
            )
        } catch OPDUpdaterSysError.stateInvalid(let message) {
            return OPDLocalBuilderCheck(ready: false, detail: message, remediation: OPDLocalBuilderCheck.offlinePackageHint)
        } catch {
            return OPDLocalBuilderCheck(
                ready: false,
                detail: error.localizedDescription,
                remediation: OPDL10n.s(en: "Please confirm that python3 and Xcode CLT are installed on this machine.", zh: "请确认本机已安装 python3 与 Xcode CLT。")
            )
        }
    }

    public static func initBuilder(
        workspace: String? = nil,
        repoDir: String? = nil,
        fwDir: String? = nil,
        espDir: String? = nil,
        runtimeDir: String? = nil,
        skipClone: Bool = false,
        skipKernelCache: Bool = false
    ) throws -> String {
        guard let script = builderScriptPath() else {
            throw OPDUpdaterSysError.stateInvalid("ota_local_build.py not found")
        }
        let content = OPDUpdaterEngine.resolveLiveRootContentSha256(
            buildInfo: OPDSystemProbe.readBuildInfo(), currentSlot: OPDSystemProbe.readBootGuardInfo().slot
        )
        let env = try builderEnvironment(rootContentSha256: content)
        let awake = OPDSleepGuard.hold("OPD update: setting up the on-tablet builder")
        defer { OPDSleepGuard.release(awake) }
        var args = [script, "init", "--workspace", workspace ?? workspaceURL.path, "--json"]
        if let repoDir, !repoDir.isEmpty { args += ["--repo-dir", repoDir] }
        if let fwDir, !fwDir.isEmpty { args += ["--fw-dir", fwDir] }
        if let espDir, !espDir.isEmpty { args += ["--esp-dir", espDir] }
        if let runtimeDir, !runtimeDir.isEmpty { args += ["--runtime-dir", runtimeDir] }
        if skipClone { args.append("--skip-clone") }
        if skipKernelCache { args.append("--skip-kernelcache") }
        let out = try OPDProcessRunner.run("/usr/bin/python3", args, env: env)
        if out.exitCode != 0 {
            throw OPDUpdaterSysError.commandFailed(
                "ota_local_build.py init",
                out.exitCode,
                (out.stderr + " " + out.stdout).trimmingCharacters(in: .whitespacesAndNewlines)
            )
        }
        return out.stdout
    }

    public static func buildFromSourceTarball(
        rootContentSha256: String?,
        tarballURL: URL,
        cameraKit: URL? = nil,
        unixnuCommit: String,
        release: String = "",
        gitSha: String = "",
        outDir: URL,
        onProgress: ((OPDProgressEvent) -> Void)?
    ) throws -> (kernelArgs: String, components: [OPDOtaComponent], localURLs: [String: URL]) {
        guard let script = builderScriptPath() else {
            throw OPDUpdaterSysError.stateInvalid("ota_local_build.py not found for source_build OTA")
        }
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/python3")
        var args = [
            script, "build",
            "--source-tarball", tarballURL.path,
            "--workspace", workspaceURL.path,
            "--out-dir", outDir.path,
            "--progress-ndjson",
        ]
        if !unixnuCommit.isEmpty {
            args += ["--unixnu-commit", unixnuCommit]
        }
        if !release.isEmpty {
            args += ["--release", release]
        }
        if !gitSha.isEmpty {
            args += ["--git-sha", gitSha]
        }
        if let cameraKit {
            args += ["--camera-kit", cameraKit.path]
        }
        let env = try builderEnvironment(rootContentSha256: rootContentSha256)
        proc.environment = ProcessInfo.processInfo.environment.merging(env) { _, selected in selected }
        proc.arguments = args
        // Compilers write any amount to both streams. One pipe with one reader cannot leave the builder blocked.
        let pipe = Pipe()
        proc.standardOutput = pipe
        proc.standardError = pipe
        try proc.run()

        var output = OPDBuilderOutput()
        let fh = pipe.fileHandleForReading
        while true {
            let chunk = try fh.read(upToCount: 4096) ?? Data()
            if chunk.isEmpty { break }
            for ev in output.append(chunk) { onProgress?(ev) }
        }
        proc.waitUntilExit()
        if proc.terminationStatus != 0 {
            throw OPDUpdaterSysError.commandFailed("ota_local_build.py build", proc.terminationStatus, output.diagnostics)
        }

        let resPath = outDir.appendingPathComponent("local-build-result.json")
        let resData = try Data(contentsOf: resPath)
        let parsed = try JSONDecoder().decode(BuildResultJSON.self, from: resData)
        guard parsed.ok, !parsed.components.isEmpty else {
            throw OPDUpdaterSysError.invalidPackage("Local source build produced no kernel payload components")
        }

        var comps: [OPDOtaComponent] = []
        var urls: [String: URL] = [:]
        for c in parsed.components {
            let assetKey = "local-built-\(c.id)"
            comps.append(OPDOtaComponent(
                id: c.id,
                espRelpath: c.esp_relpath,
                stableRelpath: c.stable_relpath,
                assetName: assetKey,
                size: c.size,
                sha256: c.sha256,
                required: c.required
            ))
            urls[assetKey] = URL(fileURLWithPath: c.local_path)
        }
        return (parsed.kernel_args, comps, urls)
    }
}

public final class OPDUpdaterEngine {
    public static func computeInstalledEspHashes(espRoot: URL) -> [String: String] {
        let base = espRoot.appendingPathComponent("EFI/UniXNU")
        let rels = [
            "Payloads/kernel-stable.macho",
            "Payloads/kernel-stable.macho.adt",
            "Payloads/kernel-stable.macho.vroot",
            "Payloads/kernel-stable.macho.trustcache",
            "Payloads/kernel-stable.macho.gpuaddon",
            "Payloads/kernel-next.macho",
            "Payloads/kernel-next.macho.adt",
            "Payloads/kernel-next.macho.vroot",
            "Payloads/kernel-next.macho.trustcache",
            "Payloads/kernel-next.macho.gpuaddon",
            "UniXNU.efi",
            "Drivers/DarwinBoot.efi",
        ]
        var out: [String: String] = [:]
        for rel in rels {
            let p = base.appendingPathComponent(rel)
            if FileManager.default.fileExists(atPath: p.path),
               let h = try? OPDOtaCrypto.sha256Hex(fileURL: p) {
                out[rel] = h
            }
        }
        return out
    }

    public static func status(daemonReachable: Bool = false) -> OPDUpdaterStatus {
        let buildInfo = OPDSystemProbe.readBuildInfo()
        let bootGuard = OPDSystemProbe.readBootGuardInfo()
        let efiVer = OPDSystemProbe.readEfiVersion(bootGuard: bootGuard)
        let state = OPDSystemProbe.loadState()
        let espDev = OPDSystemProbe.findEspBsdDevice() ?? ""

        var defaultEntry = ""
        var startEntry = ""
        var fallbackEntry = ""
        var maxFailures = 0
        var hashes: [String: String] = [:]

        if !espDev.isEmpty {
            _ = try? OPDEspMountSession.withMountedESP(writable: false) { mnt in
                let tomlURL = mnt.appendingPathComponent("EFI/UniXNU/unixnu.toml")
                if let txt = try? String(contentsOf: tomlURL, encoding: .utf8) {
                    let parsed = OPDUnixnuToml.parse(txt)
                    defaultEntry = parsed.defaultEntry
                    startEntry = parsed.startEntry
                    fallbackEntry = parsed.fallbackEntry
                    maxFailures = parsed.maxFailures
                }
                hashes = computeInstalledEspHashes(espRoot: mnt)
            }
        }

        let currentSlot: String
        if buildInfo.boot != "esp" {
            currentSlot = "ramdisk"
        } else if bootGuard.slot == "next" || bootGuard.slot == "stable" {
            currentSlot = bootGuard.slot
        } else if startEntry == "macos-next" {
            currentSlot = "next"
        } else if startEntry == "macos-stable" {
            currentSlot = "stable"
        } else {
            currentSlot = "unknown"
        }

        // Files written to the next slot in this boot are not the ones that Boot Guard confirmed.
        let nextReplaced = state.nextWrittenBootSession != nil && state.nextWrittenBootSession == OPDSystemProbe.readBootSession()
        let canPromote = (buildInfo.boot == "esp" && currentSlot == "next" && bootGuard.confirmed && !bootGuard.tripped && state.pendingCommit == nil && !nextReplaced)

        var result = OPDUpdaterStatus(
            updaterVersion: OPDUpdaterConstants.updaterVersion,
            daemonReachable: daemonReachable,
            buildInfo: buildInfo,
            bootGuard: bootGuard,
            efiVersion: efiVer,
            currentSlot: currentSlot,
            defaultEntry: defaultEntry,
            fallbackEntry: fallbackEntry,
            maxFailures: maxFailures,
            espDevice: espDev,
            canPromoteStable: canPromote,
            pendingCommit: state.pendingCommit,
            lastRollback: state.lastRollback,
            installedComponentSha256: hashes
        )
        result.startEntry = startEntry
        return result
    }

    private static func verifyFirmware(_ req: OPDOtaFirmwareRequirement) -> (Bool, Bool) {
        let url = URL(fileURLWithPath: req.path)
        guard FileManager.default.fileExists(atPath: url.path) else {
            return (false, false)
        }
        if req.sha256.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            return (true, true)
        }
        guard let actual = try? OPDOtaCrypto.sha256Hex(fileURL: url) else {
            return (true, false)
        }
        return (true, actual.lowercased() == req.sha256.lowercased())
    }

    public static func resolveLocalVrootContentSha256(
        buildInfo: OPDBuildInfo,
        currentSlot: String,
        espRoot: URL
    ) -> String? {
        let fromKernel = buildInfo.vrootContent.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if !fromKernel.isEmpty && fromKernel != "none" {
            return fromKernel
        }
        // Fallback for older kernels (e.g. v0.5.0/v0.5.1) that only emit `vroot=<bundle_sha256>`:
        // read the ESP `.vroot` bundle whose full SHA-256 matches `buildInfo.vroot` so an
        // unrelated/unauthenticated file on ESP can never spoof the running kernel's policy.
        let liveVroot = buildInfo.vroot.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard liveVroot.count == 64, OPDOtaCrypto.hexToData(liveVroot) != nil else {
            return nil
        }
        let base = espRoot.appendingPathComponent("EFI/UniXNU")
        let candidates: [String] = (currentSlot == "next")
            ? ["Payloads/kernel-next.macho.vroot", "Payloads/kernel-stable.macho.vroot", "Payloads/kernel.macho.vroot"]
            : ["Payloads/kernel-stable.macho.vroot", "Payloads/kernel-next.macho.vroot", "Payloads/kernel.macho.vroot"]
        for rel in candidates {
            let url = base.appendingPathComponent(rel)
            guard FileManager.default.fileExists(atPath: url.path),
                  let data = try? Data(contentsOf: url) else {
                continue
            }
            if OPDOtaCrypto.sha256Hex(data: data).lowercased() == liveVroot {
                return OPDVrootBundle.contentSha256Hex(bundleData: data)
            }
        }
        return nil
    }

    public static func resolveLiveRootContentSha256(buildInfo: OPDBuildInfo, currentSlot: String) -> String? {
        let fromKernel = buildInfo.vrootContent.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if !fromKernel.isEmpty && fromKernel != "none" {
            return fromKernel
        }
        guard OPDSystemProbe.findEspBsdDevice() != nil else { return nil }
        return try? OPDEspMountSession.withMountedESP(writable: false) { mnt in
            resolveLocalVrootContentSha256(buildInfo: buildInfo, currentSlot: currentSlot, espRoot: mnt)
        }
    }

    public static func check(channel: OPDOtaChannel, localPath: String? = nil, exactTag: String? = nil, ossOnly: Bool = false) throws -> OPDCheckResult {
        let st = status()
        let state = OPDSystemProbe.loadState()
        let rootContentProvider: () -> String? = {
            resolveLiveRootContentSha256(buildInfo: st.buildInfo, currentSlot: st.currentSlot)
        }

        if let lp = localPath, !lp.isEmpty {
            let pkg = try OPDLocalPackage.load(from: lp)
            let blockers = OPDBreakingGate.evaluate(
                manifest: pkg.manifest,
                buildInfo: st.buildInfo,
                efiVersion: st.efiVersion,
                firmwareVerifier: verifyFirmware,
                rootContentDigestProvider: rootContentProvider
            )
            let diff = OPDDiffPlanner.plan(
                manifest: pkg.manifest,
                installedEspHashes: st.installedComponentSha256,
                installedCompanionHashes: state.installedCompanionSha256
            )
            return OPDCheckResult(
                source: pkg.source,
                releaseTag: pkg.manifest.release,
                signatureVerified: pkg.signatureVerified,
                updateAvailable: true,
                canInstall: blockers.isEmpty,
                manifest: pkg.manifest,
                blockers: blockers,
                diffPlan: diff
            )
        }

        let fetched = try OPDGitHubReleaseClient.fetchRelease(channel: channel, exactTag: exactTag)
        guard OPDOtaCrypto.verifyEd25519(manifestData: fetched.manifestData, signatureData: fetched.sigData, publicKeyHex: OPDSystemProbe.publicKeyHex) else {
            throw OPDUpdaterSysError.signatureInvalid("GitHub Release \(fetched.tag) manifest.json.sig rejected by embedded Ed25519 public key")
        }
        let manifest = try JSONDecoder().decode(OPDOtaManifest.self, from: fetched.manifestData)
        let blockers = OPDBreakingGate.evaluate(
            manifest: manifest,
            buildInfo: st.buildInfo,
            efiVersion: st.efiVersion,
            firmwareVerifier: verifyFirmware,
            builderVerifier: { _ in OPDLocalBuilderBridge.checkBuilder(rootContentSha256: rootContentProvider()) },
            ossOnly: ossOnly,
            rootContentDigestProvider: rootContentProvider
        )
        let includeComps = !ossOnly || (st.buildInfo.boot == "esp" && st.buildInfo.espFound)
        let diff = OPDDiffPlanner.plan(
            manifest: manifest,
            installedEspHashes: st.installedComponentSha256,
            installedCompanionHashes: state.installedCompanionSha256,
            ossOnly: ossOnly,
            includeComponents: includeComps
        )
        var result = OPDCheckResult(
            source: "github_releases",
            releaseTag: fetched.tag,
            signatureVerified: true,
            updateAvailable: manifest.hasUpdate(
                for: st.buildInfo, diff: diff, installedCompanionHashes: state.installedCompanionSha256
            ),
            canInstall: blockers.isEmpty,
            manifest: manifest,
            blockers: blockers,
            diffPlan: diff,
            assetUrls: fetched.assetUrls
        )
        if channel == .stable, let (kits, _) = try? repairKits(result, on: st) {
            result.repairCompanionIDs = kits.map(\.id)
        }
        return result
    }

    private static func writeBootConfig(_ text: String, to tomlURL: URL) throws {
        let tmp = tomlURL.deletingLastPathComponent().appendingPathComponent(".unixnu.toml.ota-tmp")
        try Data(text.utf8).write(to: tmp)
        try OPDDurableFile.replace(dst: tomlURL, with: tmp)
    }

    /// Copies that a power loss left unfinished take the room that the next update needs.
    private static func removeUnfinishedCopies(in uniDir: URL) {
        let payloads = uniDir.appendingPathComponent("Payloads")
        for name in (try? FileManager.default.contentsOfDirectory(atPath: payloads.path)) ?? []
        where name.hasPrefix(".kernel-") && name.hasSuffix(".ota-tmp") {
            try? FileManager.default.removeItem(at: payloads.appendingPathComponent(name))
        }
    }

    /// The record goes first: one that names a missing folder could never be completed.
    private static func forgetPending(_ state: inout OPDUpdaterPersistentState) throws {
        guard let pending = state.pendingCommit else { return }
        state.pendingCommit = nil
        try OPDSystemProbe.saveState(state)
        try? FileManager.default.removeItem(atPath: pending.pendingDir)
        OPDPowerLossTest.countWrite()
    }

    private static func copyAtomicVerified(from src: URL, to dst: URL, expectedSha: String) throws {
        let dir = dst.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let tmp = dir.appendingPathComponent(".\(dst.lastPathComponent).ota-tmp")
        if FileManager.default.fileExists(atPath: tmp.path) {
            try FileManager.default.removeItem(at: tmp)
        }
        try FileManager.default.copyItem(at: src, to: tmp)
        let writtenSha = try OPDOtaCrypto.sha256Hex(fileURL: tmp)
        guard writtenSha.lowercased() == expectedSha.lowercased() else {
            try? FileManager.default.removeItem(at: tmp)
            throw OPDUpdaterSysError.hashMismatch(dst.lastPathComponent, expected: expectedSha, actual: writtenSha)
        }
        try OPDDurableFile.replace(dst: dst, with: tmp)
    }

    private static func fetchAssets(_ plan: OPDDiffPlan, result: OPDCheckResult, localPkg: OPDLocalPackage?,
                                    to dlDir: URL, onProgress: ((OPDProgressEvent) -> Void)?) throws -> [String: URL] {
        var fetchedAssets: [String: URL] = [:]
        let toDownload = plan.items.filter { $0.action == "download" }
        var bytesDone: UInt64 = 0
        let totalDl = max(plan.downloadBytes, 1)

        for item in toDownload {
            onProgress?(OPDProgressEvent(
                stage: "download",
                message: OPDL10n.s(en: "Fetching \(item.id)…", zh: "获取 \(item.id)…"),
                fraction: 0.10 + 0.50 * (Double(bytesDone) / Double(totalDl)),
                bytesDone: bytesDone,
                bytesTotal: totalDl
            ))
            let dst = dlDir.appendingPathComponent(item.assetName)
            if let lp = localPkg, let src = lp.assetLocalURLs[item.assetName] {
                try FileManager.default.copyItem(at: src, to: dst)
            } else if let urlStr = result.assetUrls[item.assetName], let url = URL(string: urlStr) {
                try OPDGitHubReleaseClient.downloadFileSync(url: url, to: dst, expectedSize: item.size) { cur, _ in
                    let tot = bytesDone &+ cur
                    onProgress?(OPDProgressEvent(
                        stage: "download",
                        message: OPDL10n.s(en: "Download \(item.id)…", zh: "下载 \(item.id)…"),
                        fraction: 0.10 + 0.50 * min(1.0, Double(tot) / Double(totalDl)),
                        bytesDone: tot,
                        bytesTotal: totalDl
                    ))
                }
            } else {
                throw OPDUpdaterSysError.invalidPackage("Missing asset \(item.assetName) in release \(result.manifest.release)")
            }

            let actualSha = try OPDOtaCrypto.sha256Hex(fileURL: dst)
            guard actualSha.lowercased() == item.sha256.lowercased() else {
                throw OPDUpdaterSysError.hashMismatch(item.assetName, expected: item.sha256, actual: actualSha)
            }
            fetchedAssets[item.assetName] = dst
            bytesDone &+= item.size
        }
        return fetchedAssets
    }

    // A missing or damaged receipt cannot establish that the installed kits belong to this release.
    private static func repairState(_ manifest: OPDOtaManifest) throws -> OPDUpdaterPersistentState {
        let url = OPDSystemProbe.supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName)
        let state = try JSONDecoder().decode(OPDUpdaterPersistentState.self, from: Data(contentsOf: url))
        guard state.pendingCommit == nil,
              state.lastCommittedRelease.map({ $0 == manifest.release }) ?? true,
              state.lastCommittedGitSha.map({ $0.lowercased() == manifest.gitSha.lowercased() }) ?? true,
              manifest.companions.allSatisfy({ kit in
                  guard let hash = state.installedCompanionSha256[kit.id] else { return true }
                  return hash.lowercased() == kit.sha256.lowercased()
              }) else {
            throw OPDUpdaterSysError.stateInvalid("Installation receipts differ or an update is pending")
        }
        return state
    }

    private static func repairKits(_ result: OPDCheckResult, on status: OPDUpdaterStatus) throws
        -> (kits: [OPDOtaCompanion], state: OPDUpdaterPersistentState) {
        guard result.canRepairCompanions(on: status) else {
            throw OPDUpdaterSysError.stateInvalid("Repair requires the current signed stable release")
        }
        let state = try repairState(result.manifest)
        var home: URL?
        let kits = try result.manifest.companions.filter { app in
            if app.id == "OPDTouchControl" {
                return app.installPath == "/Applications/OPDTouchControl.app" && app.bundleId == OPDUpdaterConstants.trustedClientBundleID
            }
            guard optionalKits.contains(app.id) else { return false }
            let path = try installPath(kitFiles(app)[0].target, home: &home)
            return FileManager.default.fileExists(atPath: kitDestination(path).path)
        }
        guard !kits.isEmpty, Set(kits.map(\.id)).count == kits.count else {
            throw OPDUpdaterSysError.stateInvalid("No unambiguous set of installed companion kits to repair")
        }
        return (kits, state)
    }

    /// Explicit repair downloads only companion archives, even when a matching receipt exists.
    public static func repairCompanions(releaseTag: String, onProgress: ((OPDProgressEvent) -> Void)? = nil) throws -> OPDUpdaterStatus {
        guard OPDGitHubReleaseHelper.isValidReleaseTag(releaseTag) else {
            throw OPDUpdaterSysError.stateInvalid("Repair requires a stable release tag")
        }
        let awake = OPDSleepGuard.hold("OPD update: repairing installed companions")
        defer { OPDSleepGuard.release(awake) }
        let result = try check(channel: .stable, exactTag: releaseTag, ossOnly: true)
        guard result.releaseTag == releaseTag, let ids = result.repairCompanionIDs, !ids.isEmpty else {
            throw OPDUpdaterSysError.stateInvalid("No matching signed repair for this installation")
        }
        let kits = result.manifest.companions.filter { ids.contains($0.id) }
        var selected = result.manifest
        selected.companions = kits
        let plan = OPDDiffPlanner.plan(manifest: selected, installedEspHashes: [:],
                                       installedCompanionHashes: [:], ossOnly: true, includeComponents: false)
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("opd-repair-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
        defer { try? FileManager.default.removeItem(at: dir) }
        _ = try fetchAssets(plan, result: result, localPkg: nil, to: dir, onProgress: onProgress)
        let current = status()
        let candidate = try repairKits(result, on: current)
        guard candidate.kits == kits else {
            throw OPDUpdaterSysError.stateInvalid("The installed kits changed. Check again.")
        }
        var state = candidate.state
        onProgress?(OPDProgressEvent(stage: "stage_companions", message: OPDL10n.s(en: "Repairing companion apps…", zh: "正在修复随行组件…"), fraction: 0.92))
        let installed = try installCompanions(from: dir, companions: kits, repair: true)
        state.installedCompanionSha256.merge(installed) { _, new in new }
        try OPDSystemProbe.saveState(state)
        return current
    }

    public static func stageNext(
        channel: OPDOtaChannel,
        releaseTag: String?,
        localPath: String?,
        ossOnly: Bool = false,
        onProgress: ((OPDProgressEvent) -> Void)? = nil
    ) throws -> OPDUpdaterStatus {
        let awake = OPDSleepGuard.hold("OPD update: staging the next slot")
        defer { OPDSleepGuard.release(awake) }
        onProgress?(OPDProgressEvent(stage: "check", message: OPDL10n.s(en: "Verifying signatures and breaking-change gates…", zh: "校验签名与破坏性门禁…"), fraction: 0.05))

        let localPkg: OPDLocalPackage? = (localPath != nil && !localPath!.isEmpty) ? try OPDLocalPackage.load(from: localPath!) : nil
        let checkRes: OPDCheckResult
        if let pkg = localPkg {
            let st = status()
            let state = OPDSystemProbe.loadState()
            let blockers = OPDBreakingGate.evaluate(
                manifest: pkg.manifest,
                buildInfo: st.buildInfo,
                efiVersion: st.efiVersion,
                firmwareVerifier: verifyFirmware,
                rootContentDigestProvider: {
                    resolveLiveRootContentSha256(buildInfo: st.buildInfo, currentSlot: st.currentSlot)
                }
            )
            let diff = OPDDiffPlanner.plan(manifest: pkg.manifest, installedEspHashes: st.installedComponentSha256, installedCompanionHashes: state.installedCompanionSha256)
            checkRes = OPDCheckResult(source: pkg.source, releaseTag: pkg.manifest.release, signatureVerified: pkg.signatureVerified, updateAvailable: true, canInstall: blockers.isEmpty, manifest: pkg.manifest, blockers: blockers, diffPlan: diff)
        } else {
            checkRes = try check(channel: channel, localPath: nil, exactTag: releaseTag, ossOnly: ossOnly)
        }

        if !checkRes.blockers.isEmpty {
            throw OPDUpdaterSysError.blocked(checkRes.blockers)
        }

        let manifest = checkRes.manifest
        let dlDir = FileManager.default.temporaryDirectory.appendingPathComponent("opd-ota-dl-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dlDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dlDir) }

        var fetchedAssets = try fetchAssets(checkRes.diffPlan, result: checkRes, localPkg: localPkg,
                                            to: dlDir, onProgress: onProgress)

        let curSt = status()
        var effectiveComponents = (ossOnly && (curSt.buildInfo.boot != "esp" || !curSt.buildInfo.espFound)) ? [] : manifest.components
        var effectiveKernelArgs = manifest.kernelArgs

        // Compliant self-hosted local build mode: compile locally from Ed25519-verified open-source tarball
        if !ossOnly, let sb = manifest.sourceBuild {
            guard let srcTar = fetchedAssets[sb.sourceTarballAsset] else {
                throw OPDUpdaterSysError.invalidPackage("Source tarball \(sb.sourceTarballAsset) not downloaded")
            }
            onProgress?(OPDProgressEvent(stage: "local_build", message: OPDL10n.s(en: "Starting native compliant incremental compilation with native XnuPrelink…", zh: "开始本机合规增量编译与本地 XnuPrelink…"), fraction: 0.25))
            let buildOutDir = dlDir.appendingPathComponent("local-build-out")
            let built = try OPDLocalBuilderBridge.buildFromSourceTarball(
                rootContentSha256: resolveLiveRootContentSha256(buildInfo: curSt.buildInfo, currentSlot: curSt.currentSlot),
                tarballURL: srcTar,
                cameraKit: manifest.companions.first { $0.id == "OPDCamera" }.flatMap { fetchedAssets[$0.assetName] },
                unixnuCommit: sb.unixnuCommit,
                release: manifest.release,
                gitSha: manifest.gitSha,
                outDir: buildOutDir,
                onProgress: onProgress
            )
            effectiveComponents.append(contentsOf: built.components)
            for (k, v) in built.localURLs {
                fetchedAssets[k] = v
            }
            if !built.kernelArgs.isEmpty {
                effectiveKernelArgs = built.kernelArgs
            } else if !sb.kernelArgs.isEmpty {
                effectiveKernelArgs = sb.kernelArgs
            }
        }

        let hasKernelPayload = effectiveComponents.contains(where: { $0.espRelpath.contains("kernel-next.macho") })

        // Check the final arguments after local build overrides, before taking a writable ESP lease.
        if hasKernelPayload { try OPDUnixnuToml.validateUpgradeArgs(effectiveKernelArgs) }

        // The staged companions are recorded while the stable slot is the default: whatever a power loss leaves behind, a new
        // kernel that starts finds its companions, and an old one drops them.
        var state = OPDSystemProbe.loadState()
        let previousPending = state.pendingCommit
        let pendingBase = OPDSystemProbe.supportDirURL.appendingPathComponent(OPDUpdaterConstants.pendingDirName)
        let installNow = !hasKernelPayload && (manifest.otaMode == "oss_only" || ossOnly)
        if !installNow && !manifest.companions.isEmpty {
            onProgress?(OPDProgressEvent(stage: "stage_companions", message: OPDL10n.s(en: "Staging companion kit for atomic switch after rebooting into the new kernel…", zh: "暂存随行套件，待重启进新内核后原子切换…"), fraction: 0.64))
            // What an interrupted run left behind.
            for name in (try? FileManager.default.contentsOfDirectory(atPath: pendingBase.path)) ?? [] {
                let dir = pendingBase.appendingPathComponent(name)
                if dir.path != previousPending?.pendingDir { try? FileManager.default.removeItem(at: dir) }
            }
            let pendingRoot = pendingBase.appendingPathComponent(UUID().uuidString)
            try FileManager.default.createDirectory(at: pendingRoot, withIntermediateDirectories: true)
            var stagedList: [OPDOtaCompanion] = []
            for app in manifest.companions {
                if let dl = fetchedAssets[app.assetName] {
                    let copy = pendingRoot.appendingPathComponent(app.assetName)
                    try FileManager.default.copyItem(at: dl, to: copy)
                    try OPDDurableFile.flush(copy)
                    stagedList.append(app)
                }
            }
            state.pendingCommit = stagedList.isEmpty ? nil : OPDPendingCommitRecord(
                release: manifest.release,
                gitSha: manifest.gitSha,
                stagedAt: OPDSystemProbe.isoTimestampNow(),
                pendingDir: pendingRoot.path,
                companions: stagedList,
                stagedBootSession: OPDSystemProbe.readBootSession()
            )
        } else {
            state.pendingCommit = nil
        }
        var nextTouched = false  // a file of the next slot is about to change
        var nextSelected = false // the next slot is complete and starts at the next boot
        do {
            if !hasKernelPayload { try OPDSystemProbe.saveState(state) }
            // Write ONLY `next` slot (and/or open-source EFI) on p17 unixnu_esp under timed RW lease
            if !effectiveComponents.isEmpty {
                onProgress?(OPDProgressEvent(stage: "esp_write", message: OPDL10n.s(en: "Requesting a temporary write lease on p17 and writing update components…", zh: "申请 p17 临时写租约并写入更新组件…"), fraction: 0.65))
                try OPDEspMountSession.withMountedESP(writable: true) { mnt in
                    let uniDir = mnt.appendingPathComponent("EFI/UniXNU")
                    let tomlURL = uniDir.appendingPathComponent("unixnu.toml")
                    let existingToml = try String(contentsOf: tomlURL, encoding: .utf8)
                    // The release's arguments replace ours; the ones the user added stay. Worked out before anything is
                    // written, so arguments that do not fit stop the update here.
                    let nextArgs = hasKernelPayload
                        ? try OPDUnixnuToml.stageNextArgs(existingToml, release: effectiveKernelArgs,
                                                          managedKeys: Set(state.managedBootArgKeys ?? []))
                        : effectiveKernelArgs
                    removeUnfinishedCopies(in: uniDir)

                    // Guardrail: never allow any manifest component to overwrite stable slot or IDENTITY.BIN / scratch-data.img
                    for comp in effectiveComponents {
                        let rel = comp.espRelpath
                        if rel.contains("..") || rel.hasPrefix("/") ||
                            rel.localizedCaseInsensitiveContains("kernel-stable") ||
                            rel.localizedCaseInsensitiveContains("IDENTITY.BIN") ||
                            rel.localizedCaseInsensitiveContains("scratch-data.img") {
                            throw OPDUpdaterSysError.invalidPackage("Forbidden ESP write target in manifest: \(rel)")
                        }
                        let targetURL = uniDir.appendingPathComponent(rel)
                        let stableURL = uniDir.appendingPathComponent(comp.stableRelpath)

                        // Check if target already matches SHA-256
                        if FileManager.default.fileExists(atPath: targetURL.path),
                           let curSha = try? OPDOtaCrypto.sha256Hex(fileURL: targetURL),
                           curSha.lowercased() == comp.sha256.lowercased() {
                            continue
                        }
                        if rel.localizedCaseInsensitiveContains("kernel-next") && !nextTouched {
                            // Until every file of the next slot is in place, the tablet has to start the stable slot.
                            let stableKernel = uniDir.appendingPathComponent("Payloads/kernel-stable.macho")
                            if OPDUnixnuToml.parse(existingToml).startEntry != "macos-stable",
                               FileManager.default.fileExists(atPath: stableKernel.path) {
                                try writeBootConfig(OPDUnixnuToml.patchForRollback(existingToml), to: tomlURL)
                                sync()
                            }
                            nextTouched = true
                            state.nextWrittenBootSession = OPDSystemProbe.readBootSession()
                            try OPDSystemProbe.saveState(state)
                        }
                        if let downloaded = fetchedAssets[comp.assetName] {
                            try copyAtomicVerified(from: downloaded, to: targetURL, expectedSha: comp.sha256)
                            if comp.id == "UniXNU.efi" {
                                let bootFallback = mnt.appendingPathComponent("EFI/BOOT/BOOTAA64.EFI")
                                if FileManager.default.fileExists(atPath: bootFallback.path) {
                                    try copyAtomicVerified(from: downloaded, to: bootFallback, expectedSha: comp.sha256)
                                }
                            }
                        } else if FileManager.default.fileExists(atPath: stableURL.path),
                                  let stSha = try? OPDOtaCrypto.sha256Hex(fileURL: stableURL),
                                  stSha.lowercased() == comp.sha256.lowercased() {
                            try copyAtomicVerified(from: stableURL, to: targetURL, expectedSha: comp.sha256)
                        } else {
                            throw OPDUpdaterSysError.invalidPackage("Component \(comp.id) missing source and no matching local stable copy")
                        }
                    }

                    // Re-verify all target components on ESP before unmount + fsck_msdos -n + lease relock
                    onProgress?(OPDProgressEvent(stage: "esp_verify", message: OPDL10n.s(en: "Verifying p17 SHA-256 and restoring read-only mode…", zh: "复核 p17 SHA-256 并回锁只读…"), fraction: 0.85))
                    for comp in effectiveComponents {
                        let targetURL = uniDir.appendingPathComponent(comp.espRelpath)
                        let actual = try OPDOtaCrypto.sha256Hex(fileURL: targetURL)
                        guard actual.lowercased() == comp.sha256.lowercased() else {
                            throw OPDUpdaterSysError.hashMismatch(comp.espRelpath, expected: comp.sha256, actual: actual)
                        }
                    }

                    // Patch ONLY macos-next args + default="macos-next", after every payload is on the disk
                    if hasKernelPayload {
                        if !nextTouched { try OPDSystemProbe.saveState(state) }
                        sync()
                        let patchedToml = try OPDUnixnuToml.patchForStageNext(existingToml, nextArgs: nextArgs)
                        try writeBootConfig(patchedToml, to: tomlURL)
                        nextSelected = true
                    }
                }
            }
        } catch {
            // The new kernel starts at the next boot, so it keeps its companions.
            if nextSelected { throw error }
            // An update that waited for the reboot stays valid as long as its files in the next slot are untouched.
            if let failed = state.pendingCommit { try? FileManager.default.removeItem(atPath: failed.pendingDir) }
            state = OPDSystemProbe.loadState()
            state.pendingCommit = nextTouched ? nil : previousPending
            try? OPDSystemProbe.saveState(state)
            throw error
        }
        if let previousPending { try? FileManager.default.removeItem(atPath: previousPending.pendingDir) }
        state = OPDSystemProbe.loadState()
        if nextSelected {
            var keys = Set(state.managedBootArgKeys ?? [])
            for token in effectiveKernelArgs.split(whereSeparator: { $0 == " " || $0 == "\t" }) {
                keys.insert(String(OPDUnixnuToml.bootArgKey(token)))
            }
            state.managedBootArgKeys = keys.sorted()
        }
        // After failed starts Boot Guard keeps starting the stable slot, whatever the default is, until its record is cleared.
        if nextSelected && curSt.bootGuard.tripped {
            let rc = OPDSystemProbe.writeSysctlInt("kern.opd2515.boot_guard_confirm", value: 2)
            guard rc == 0 else {
                throw OPDUpdaterSysError.stateInvalid("Boot Guard still blocks the next slot: errno \(rc). Install the update again.")
            }
        }

        // Without a new kernel the companions are installed right away.
        if installNow && !manifest.companions.isEmpty {
            onProgress?(OPDProgressEvent(stage: "stage_companions", message: OPDL10n.s(en: "Atomically updating open-source companion kit…", zh: "原子更新开源随行套件…"), fraction: 0.92))
            let downloaded = manifest.companions.filter { fetchedAssets[$0.assetName] != nil }
            let installed = try installCompanions(from: dlDir, companions: downloaded, reloadProcesses: true)
            for (k, v) in installed {
                state.installedCompanionSha256[k] = v
            }
            state.lastCommittedRelease = manifest.release
            state.lastCommittedGitSha = manifest.gitSha
        }
        // Clear stale rollback notice once a new candidate is cleanly staged
        state.lastRollback = nil
        try OPDSystemProbe.saveState(state)

        let doneMsg = hasKernelPayload
            ? OPDL10n.s(en: "The next slot is ready, and the new version will be automatically tested after restarting.", zh: "next 槽位准备就绪，重启后将自动试飞新版本。")
            : OPDL10n.s(en: "Open source component updates have been completed.", zh: "开源组件更新已完成。")
        onProgress?(OPDProgressEvent(stage: "done", message: doneMsg, fraction: 1.0))
        return status()
    }

    public static func verifyBundleSignature(at bundleURL: URL, expectedTeamID: String, identifier: String) throws {
        if ProcessInfo.processInfo.environment["OPD_OTA_ALLOW_ADHOC_TEST"] == "1" {
            return
        }
        var staticCode: SecStaticCode?
        let st1 = SecStaticCodeCreateWithPath(bundleURL as CFURL, [], &staticCode)
        guard st1 == errSecSuccess, let code = staticCode else {
            throw OPDUpdaterSysError.codeSignFailed("SecStaticCodeCreateWithPath failed (\(st1)) for \(bundleURL.lastPathComponent)")
        }
        var req: SecRequirement?
        guard expectedTeamID.range(of: "^[A-Z0-9]{10}$", options: .regularExpression) != nil,
              identifier.range(of: "^[A-Za-z0-9._-]+$", options: .regularExpression) != nil else {
            throw OPDUpdaterSysError.invalidPackage("Invalid signing requirement")
        }
        let reqStr = "identifier \"\(identifier)\" and anchor apple generic and certificate leaf[subject.OU] = \"\(expectedTeamID)\""
        let stReq = SecRequirementCreateWithString(reqStr as CFString, [], &req)
        guard stReq == errSecSuccess, let requirement = req else {
            throw OPDUpdaterSysError.codeSignFailed("Failed to construct SecRequirement for team \(expectedTeamID)")
        }
        var cfErr: Unmanaged<CFError>?
        let st2 = SecStaticCodeCheckValidityWithErrors(code, SecCSFlags(rawValue: kSecCSCheckAllArchitectures), requirement, &cfErr)
        if st2 != errSecSuccess {
            let desc = cfErr?.takeRetainedValue().localizedDescription ?? "OSStatus \(st2)"
            throw OPDUpdaterSysError.codeSignFailed("\(bundleURL.lastPathComponent) failed Team \(expectedTeamID) check: \(desc)")
        }
    }

    private struct KitFile {
        let name: String
        let target: String
        let codeID: String?
        let mode: mode_t?

        init(_ target: String, codeID: String? = nil, mode: mode_t? = nil, name: String? = nil) {
            self.target = target
            self.name = name ?? URL(fileURLWithPath: target).lastPathComponent
            self.codeID = codeID
            self.mode = mode
        }
    }

    private static let unlockDir = "/Library/Application Support/org.unixnu.OPDUnlock"
    private static let exitPlist = "/Library/LaunchDaemons/org.unixnu.opd-exit.plist"

    /// The first file tells whether the kit is installed.
    private static func kitFiles(_ app: OPDOtaCompanion) -> [KitFile] {
        switch app.id {
        case "OPDUnlock":
            // Same places as tools/tablet/OPDUnlock/install.sh: the service is always there, the lock screen plugin and
            // opd-exit only when they were chosen. The packaged plugin is what the control center installs from.
            let plugin = "/Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle"
            var files = [
                KitFile("\(unlockDir)/opd-unlockd", codeID: "opd-unlockd", mode: 0o700),
                KitFile("/usr/local/bin/opd-unlock-ctl", codeID: "opd-unlock-ctl", mode: 0o755),
                KitFile("\(unlockDir)/restore_authdb.sh", mode: 0o700),
                KitFile("/Library/LaunchDaemons/org.unixnu.opd-unlockd.plist", mode: 0o644),
                KitFile("\(unlockDir)/plugin/OPDUnlockPlugin.bundle", codeID: "org.unixnu.OPDUnlockPlugin"),
            ]
            if FileManager.default.fileExists(atPath: kitDestination(plugin).path) {
                files.append(KitFile(plugin, codeID: "org.unixnu.OPDUnlockPlugin"))
            }
            if FileManager.default.fileExists(atPath: kitDestination(exitPlist).path) {
                files.append(KitFile("\(unlockDir)/opd-exit", codeID: "opd-exit", mode: 0o700))
                files.append(KitFile(exitPlist, mode: 0o644))
            }
            return files
        case "OPDPenBridge":
            return [
                KitFile("/Applications/OPDPenBridge.app", codeID: "org.unixnu.opd-pen-bridge"),
                KitFile("~/Library/LaunchAgents/org.unixnu.opd-pen-bridge.plist", mode: 0o644),
            ]
        case "OPDCamera":
            return [
                KitFile("~/Library/OPDCamera/OPDCamera.systemextension", codeID: "org.unixnu.opd-camera"),
                KitFile("~/Library/LaunchAgents/org.unixnu.opd-camera.plist", mode: 0o644,
                        name: "org.unixnu.opd-camera.user.plist"),
            ]
        case "opd-hw-check":
            return [KitFile("~/bin/opd-hw-check", codeID: "opd-hw-check", mode: 0o755)]
        default:
            return [KitFile(app.installPath, codeID: app.bundleId)]
        }
    }

    // The system daemon can commit before login. The tablet's primary account
    // keeps UID 501 even when its short name and home directory change.
    private static func primaryKitHome() throws -> URL {
        let env = ProcessInfo.processInfo.environment
        let users = URL(fileURLWithPath: "/", isDirectory: true).appendingPathComponent("Users", isDirectory: true)
        if env["OPD_OTA_MOCK_ESP_DIR"] != nil {
            let name = env["OPD_OTA_MOCK_HOME_NAME"] ?? "macos"
            guard !["", ".", ".."].contains(name), !name.contains("/") else {
                throw OPDUpdaterSysError.stateInvalid("Invalid mock home name")
            }
            return users.appendingPathComponent(name, isDirectory: true)
        }

        let uid: uid_t = 501
        var entry = passwd()
        var result: UnsafeMutablePointer<passwd>?
        var buffer = [CChar](repeating: 0, count: max(16_384, sysconf(_SC_GETPW_R_SIZE_MAX)))
        let path = buffer.withUnsafeMutableBufferPointer { bytes -> String? in
            guard getpwuid_r(uid, &entry, bytes.baseAddress, bytes.count, &result) == 0,
                  result != nil, entry.pw_uid == uid, let dir = entry.pw_dir else { return nil }
            return String(validatingCString: dir)
        }
        var attrs = stat()
        guard let path, path.hasPrefix("/"),
              URL(fileURLWithPath: path, isDirectory: true).deletingLastPathComponent().path == users.path,
              lstat(path, &attrs) == 0, attrs.st_mode & S_IFMT == S_IFDIR, attrs.st_uid == uid else {
            throw OPDUpdaterSysError.stateInvalid("Cannot locate the primary account's local home")
        }
        return URL(fileURLWithPath: path, isDirectory: true)
    }

    private static let optionalKits: Set<String> = ["OPDUnlock", "OPDCamera", "opd-hw-check", "OPDPenBridge"]

    private static func installPath(_ path: String, home: inout URL?) throws -> String {
        guard path.hasPrefix("~/") else { return path }
        let resolved = try home ?? primaryKitHome()
        home = resolved
        return resolved.appendingPathComponent(String(path.dropFirst(2)), isDirectory: false).path
    }

    private static func kitDestination(_ path: String) -> URL {
        if let esp = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"] {
            return URL(fileURLWithPath: esp).appendingPathComponent("installed").appendingPathComponent(path)
        }
        return URL(fileURLWithPath: path)
    }

    // launchd needs an absolute path inside the installed home, not the staging directory.
    private static func prepareCameraJob(at url: URL, bundlePath: String) throws {
        var format = PropertyListSerialization.PropertyListFormat.xml
        let value = try PropertyListSerialization.propertyList(from: Data(contentsOf: url), format: &format)
        guard var job = value as? [String: Any], job["Label"] as? String == "org.unixnu.opd-camera",
              job["Program"] == nil, let args = job["ProgramArguments"] as? [String], args.count == 1 else {
            throw OPDUpdaterSysError.invalidPackage("Invalid camera launch agent")
        }
        let executable = bundlePath + "/Contents/MacOS/OPDCamera"
        guard args[0] != executable else { return }
        job["ProgramArguments"] = [executable]
        let data = try PropertyListSerialization.data(fromPropertyList: job, format: format, options: 0)
        try data.write(to: url, options: .atomic)
    }

    /// Only loading a job again makes launchd read its plist. It refuses until the old process has ended.
    private static func reloadJob(_ label: String) {
        _ = try? OPDProcessRunner.run("/bin/launchctl", ["bootout", "system/\(label)"])
        for _ in 0..<40 {
            let out = try? OPDProcessRunner.run("/bin/launchctl", ["bootstrap", "system", "/Library/LaunchDaemons/\(label).plist"])
            if out?.exitCode == 0 { return }
            usleep(500_000)
        }
        fputs("[opd-updaterd] launchd did not load \(label); it starts at the next boot\n", stderr)
    }

    public static func installCompanions(from dir: URL, companions: [OPDOtaCompanion], reloadProcesses: Bool = false,
                                         repair: Bool = false) throws -> [String: String] {
        let awake = OPDSleepGuard.hold("OPD update: installing companion apps")
        defer { OPDSleepGuard.release(awake) }
        let fm = FileManager.default
        let isolated = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"] != nil
        let scratch = fm.temporaryDirectory.appendingPathComponent("opd-kits-\(UUID().uuidString)")
        try fm.createDirectory(at: scratch, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        var keepBackups = false
        defer { if !keepBackups { try? fm.removeItem(at: scratch) } }
        var installedHashes: [String: String] = [:]
        var toReload: [String] = []
        var daemonBinaryUpdated = false
        var files: [(source: URL, target: URL)] = []
        var primaryHome: URL?
        for app in companions {
            let archive = dir.appendingPathComponent(app.assetName)
            let sha = try OPDOtaCrypto.sha256Hex(fileURL: archive)
            guard sha.lowercased() == app.sha256.lowercased() else {
                throw OPDUpdaterSysError.hashMismatch(app.assetName, expected: app.sha256, actual: sha)
            }
            let members = kitFiles(app)
            let primaryPath = try installPath(members[0].target, home: &primaryHome)
            let targetURL = kitDestination(primaryPath)
            // Optional kits only update existing installations. In particular, never enable
            // the login plugin or install a camera agent on a machine without one.
            if optionalKits.contains(app.id) && !fm.fileExists(atPath: targetURL.path) {
                if repair { throw OPDUpdaterSysError.stateInvalid("Selected companion disappeared. Check again.") }
                continue
            }
            let stage = scratch.appendingPathComponent(UUID().uuidString)
            try fm.createDirectory(at: stage, withIntermediateDirectories: false)
            _ = try OPDProcessRunner.check("/usr/bin/tar", ["-xf", archive.path, "-C", stage.path])
            // The archive names the owner on the build machine, whose number may be that of a user here.
            func own(_ url: URL, like model: URL?) throws {
                guard geteuid() == 0 else { return }
                var st = stat()
                if let model, lstat(model.path, &st) != 0 { throw OPDUpdaterSysError.stateInvalid("stat \(model.path): errno \(errno)") }
                _ = try OPDProcessRunner.check("/usr/sbin/chown", ["-R", "-P", "\(st.st_uid):\(st.st_gid)", url.path])
                _ = try OPDProcessRunner.check("/bin/chmod", ["-R", "-P", "go-w", url.path])
            }
            let team = OPDUpdaterConstants.expectedTeamID
            guard app.teamId.isEmpty || app.teamId == team else {
                throw OPDUpdaterSysError.codeSignFailed("\(app.id) is signed by team \(app.teamId), this fork only installs \(team)")
            }
            var staged = Set<String>()
            for member in members {
                var source = stage.appendingPathComponent(member.name)
                let target = kitDestination(try installPath(member.target, home: &primaryHome))
                guard fm.fileExists(atPath: source.path),
                      try source.resourceValues(forKeys: [.isSymbolicLinkKey]).isSymbolicLink != true else {
                    throw OPDUpdaterSysError.invalidPackage("Missing or linked kit member: \(member.name)")
                }
                if let identifier = member.codeID {
                    try verifyBundleSignature(at: source, expectedTeamID: team, identifier: identifier)
                }
                if app.id == "OPDCamera" && member.name == "org.unixnu.opd-camera.user.plist" {
                    try prepareCameraJob(at: source, bundlePath: primaryPath)
                }
                if let mode = member.mode {
                    try fm.setAttributes([.posixPermissions: NSNumber(value: mode)], ofItemAtPath: source.path)
                }
                if !staged.insert(member.name).inserted {
                    // Each place gets its own copy, because the replaced file ends up where the new one was.
                    let copy = scratch.appendingPathComponent(UUID().uuidString)
                    try fm.copyItem(at: source, to: copy)
                    source = copy
                }
                if member.target.hasPrefix("~/") {
                    try own(source, like: target.deletingLastPathComponent())
                } else if member.target.hasPrefix("/Applications/") && fm.fileExists(atPath: target.path) {
                    try own(source, like: target)
                } else {
                    try own(source, like: nil)
                }
                files.append((source, target))
            }
            // Stage the installed daemon and its Python helpers in the same transaction.
            let helperDir = URL(fileURLWithPath: "/Library/Application Support/org.unixnu.OPDUpdater")
            if app.bundleId == OPDUpdaterConstants.trustedClientBundleID && geteuid() == 0 &&
                !isolated && fm.fileExists(atPath: helperDir.path) {
                let contents = stage.appendingPathComponent(members[0].name).appendingPathComponent("Contents")
                func stageHelper(_ bundled: URL) throws {
                    let copy = scratch.appendingPathComponent(UUID().uuidString)
                    try fm.copyItem(at: bundled, to: copy)
                    try own(copy, like: nil)
                    try fm.setAttributes([.posixPermissions: bundled.pathExtension == "py" ? 0o644 : 0o755], ofItemAtPath: copy.path)
                    files.append((copy, helperDir.appendingPathComponent(bundled.lastPathComponent)))
                }
                try stageHelper(contents.appendingPathComponent("Helpers/opd-updater"))
                for scriptName in ["firmware_pins.py", "ota_local_build.py", "prepare_esp_upgrade.py", "prepare_runtime_inputs.py", "adrenometal_patches.py"] {
                    try stageHelper(contents.appendingPathComponent("Resources/ota").appendingPathComponent(scriptName))
                }
                daemonBinaryUpdated = true
            }
            if app.id == "OPDUnlock" {
                let pluginDir = kitDestination("\(unlockDir)/plugin")
                if !fm.fileExists(atPath: pluginDir.path) {
                    try fm.createDirectory(at: pluginDir, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o755])
                }
            }
            installedHashes[app.id] = sha
            if ["OPDTouchControl", "OPDCamera", "OPDPenBridge"].contains(app.id) {
                toReload.append(targetURL.deletingPathExtension().lastPathComponent)
            }
        }

        // Move old inodes into the private staging directory. Roll back all earlier
        // members if a later replacement fails, before recording any receipts.
        var changed: [(source: URL, parent: Int32, name: String, existed: Bool)] = []
        defer { for item in changed { close(item.parent) } }
        let targets = Set(files.map { $0.target.standardizedFileURL })
        guard targets.count == files.count else {
            throw OPDUpdaterSysError.invalidPackage("Duplicate companion target")
        }
        try OPDDurableFile.flushTrees(files.map(\.source))
        do {
            for (source, target) in files {
                // Pin the parent through rollback, including in the user's writable home.
                let parent = target.deletingLastPathComponent().path
                // Darwin aliases /var and /tmp to their /private counterparts.
                let path = parent.hasPrefix("/var/") || parent.hasPrefix("/tmp/") ? "/private" + parent : parent
                let dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC)
                guard dir >= 0 else {
                    throw OPDUpdaterSysError.invalidPackage("Missing or linked parent for \(target.lastPathComponent)")
                }
                let name = target.lastPathComponent
                var attributes = stat()
                let existed = fstatat(dir, name, &attributes, AT_SYMLINK_NOFOLLOW) == 0
                let flags = existed ? RENAME_SWAP : RENAME_EXCL
                guard renameatx_np(AT_FDCWD, source.path, dir, name, UInt32(flags)) == 0 else {
                    let message = String(cString: strerror(errno))
                    close(dir)
                    throw OPDUpdaterSysError.stateInvalid("Cannot replace \(name): \(message)")
                }
                changed.append((source, dir, name, existed))
                OPDPowerLossTest.countWrite()
            }
        } catch {
            for item in changed.reversed() {
                let flags = item.existed ? RENAME_SWAP : RENAME_EXCL
                if renameatx_np(item.parent, item.name, AT_FDCWD, item.source.path, UInt32(flags)) != 0 {
                    keepBackups = true
                }
            }
            if keepBackups {
                throw OPDUpdaterSysError.stateInvalid("Incomplete rollback; backups retained at \(scratch.path)")
            }
            throw error
        }
        // A repair can replace the calling app and this service together. Both start from the new files on reboot.
        if !repair && !isolated && ProcessInfo.processInfo.environment["OPD_OTA_ALLOW_ADHOC_TEST"] != "1" &&
            (reloadProcesses || !installedHashes.isEmpty) {
            for procName in toReload {
                let delay: TimeInterval = (procName == "OPDTouchControl") ? 1.0 : 0.2
                DispatchQueue.global().asyncAfter(deadline: .now() + delay) {
                    _ = try? OPDProcessRunner.run("/usr/bin/pkill", ["-x", procName])
                }
            }
            if installedHashes["OPDUnlock"] != nil {
                reloadJob("org.unixnu.opd-unlockd")
                if fm.fileExists(atPath: exitPlist) { reloadJob("org.unixnu.opd-exit") }
            }
            if daemonBinaryUpdated {
                DispatchQueue.global().asyncAfter(deadline: .now() + 1.5) {
                    _ = try? OPDProcessRunner.run("/bin/launchctl", ["kickstart", "-k", "system/org.unixnu.opd-updaterd"])
                }
            }
        }
        return installedHashes
    }

    /// Installs or upgrades the root LaunchDaemon (`opd-updaterd`) and helper scripts from the current binary / app bundle.
    /// Strict L-21 order: atomically replace disk files FIRST, then reload launchd service so it maps the new inode.
    public static func installDaemon(fromAppBundle appPath: String? = nil) throws -> [String: String] {
        guard geteuid() == 0 else {
            throw OPDUpdaterSysError.rootRequired("install-daemon requires root (run via sudo)")
        }
        let appURL = URL(fileURLWithPath: appPath ?? "/Applications/OPDTouchControl.app")
        let bundledBin = appURL.appendingPathComponent("Contents/Helpers/opd-updater")
        let selfBin = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL
        let srcBin = FileManager.default.isExecutableFile(atPath: bundledBin.path) ? bundledBin : selfBin
        guard FileManager.default.isExecutableFile(atPath: srcBin.path) else {
            throw OPDUpdaterSysError.stateInvalid("opd-updater binary not found at \(srcBin.path)")
        }

        let installDir = URL(fileURLWithPath: "/Library/Application Support/org.unixnu.OPDUpdater")
        try FileManager.default.createDirectory(at: installDir, withIntermediateDirectories: true)
        let dstBin = installDir.appendingPathComponent("opd-updater")
        let tmpBin = installDir.appendingPathComponent(".opd-updater.install-tmp")
        try? FileManager.default.removeItem(at: tmpBin)
        try FileManager.default.copyItem(at: srcBin, to: tmpBin)
        _ = chmod(tmpBin.path, 0o755)
        _ = chown(tmpBin.path, 0, 0)
        if FileManager.default.fileExists(atPath: dstBin.path) {
            _ = try FileManager.default.replaceItemAt(dstBin, withItemAt: tmpBin)
        } else {
            try FileManager.default.moveItem(at: tmpBin, to: dstBin)
        }

        // Sync helper Python scripts alongside daemon binary
        let otaDirs = [
            appURL.appendingPathComponent("Contents/Resources/ota"),
            srcBin.deletingLastPathComponent().appendingPathComponent("../Resources/ota").standardizedFileURL,
        ]
        for scriptName in ["firmware_pins.py", "ota_local_build.py", "prepare_esp_upgrade.py", "prepare_runtime_inputs.py", "adrenometal_patches.py"] {
            if let dir = otaDirs.first(where: { FileManager.default.isReadableFile(atPath: $0.appendingPathComponent(scriptName).path) }) {
                let srcS = dir.appendingPathComponent(scriptName)
                let dstS = installDir.appendingPathComponent(scriptName)
                let tmpS = installDir.appendingPathComponent(".\(scriptName).install-tmp")
                try? FileManager.default.removeItem(at: tmpS)
                try FileManager.default.copyItem(at: srcS, to: tmpS)
                _ = chmod(tmpS.path, 0o644)
                _ = chown(tmpS.path, 0, 0)
                if FileManager.default.fileExists(atPath: dstS.path) {
                    _ = try FileManager.default.replaceItemAt(dstS, withItemAt: tmpS)
                } else {
                    try FileManager.default.moveItem(at: tmpS, to: dstS)
                }
            }
        }

        // Install /usr/local/bin/opd-updater symlink
        let usrLocalBin = URL(fileURLWithPath: "/usr/local/bin")
        try? FileManager.default.createDirectory(at: usrLocalBin, withIntermediateDirectories: true)
        let symlinkURL = usrLocalBin.appendingPathComponent("opd-updater")
        try? FileManager.default.removeItem(at: symlinkURL)
        try? FileManager.default.createSymbolicLink(at: symlinkURL, withDestinationURL: dstBin)

        // Install LaunchDaemon plist
        let plistDst = URL(fileURLWithPath: "/Library/LaunchDaemons/org.unixnu.opd-updaterd.plist")
        let bundledPlist = appURL.appendingPathComponent("Contents/Library/LaunchDaemons/org.unixnu.opd-updaterd.plist")
        let plistData: Data
        if FileManager.default.isReadableFile(atPath: bundledPlist.path), let d = try? Data(contentsOf: bundledPlist) {
            plistData = d
        } else {
            let fallbackPlist = """
            <?xml version="1.0" encoding="UTF-8"?>
            <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
            <plist version="1.0">
            <dict>
                <key>Label</key>
                <string>org.unixnu.opd-updaterd</string>
                <key>ProgramArguments</key>
                <array>
                    <string>/Library/Application Support/org.unixnu.OPDUpdater/opd-updater</string>
                    <string>daemon</string>
                </array>
                <key>RunAtLoad</key>
                <true/>
                <key>KeepAlive</key>
                <true/>
                <key>ProcessType</key>
                <string>Standard</string>
                <key>StandardErrorPath</key>
                <string>/var/log/opd-updaterd.err</string>
            </dict>
            </plist>
            """
            plistData = Data(fallbackPlist.utf8)
        }
        try plistData.write(to: plistDst, options: .atomic)
        _ = chmod(plistDst.path, 0o644)
        _ = chown(plistDst.path, 0, 0)

        // Reload LaunchDaemon AFTER disk files have been replaced
        _ = try? OPDProcessRunner.run("/bin/launchctl", ["bootout", "system/org.unixnu.opd-updaterd"])
        usleep(200_000)
        _ = try OPDProcessRunner.check("/bin/launchctl", ["bootstrap", "system", plistDst.path])
        _ = try? OPDProcessRunner.run("/bin/launchctl", ["kickstart", "-k", "system/org.unixnu.opd-updaterd"])

        let installedSha = (try? OPDOtaCrypto.sha256Hex(fileURL: dstBin)) ?? ""
        return [
            "binary": dstBin.path,
            "plist": plistDst.path,
            "version": OPDUpdaterConstants.updaterVersion,
            "sha256": installedSha,
        ]
    }

    public static func commitPending() throws -> (action: String, status: OPDUpdaterStatus) {
        let action = try applyPending()
        return (action, status())
    }

    /// Startup needs only the action. A status request also mounts the ESP and hashes its payloads.
    fileprivate static func applyPending() throws -> String {
        let buildInfo = OPDSystemProbe.readBuildInfo()
        let bootGuard = OPDSystemProbe.readBootGuardInfo()
        var state = OPDSystemProbe.loadState()

        let decision = OPDCommitDecision.evaluate(
            pending: state.pendingCommit,
            buildInfo: buildInfo,
            bootGuard: bootGuard,
            bootSession: OPDSystemProbe.readBootSession()
        )
        switch decision {
        case .noPending:
            return "no_pending"
        case .deferUntilTargetBoot:
            return "deferred"
        case .recordRollbackAndKeepOld(let reason):
            if let p = state.pendingCommit {
                state.lastRollback = OPDRollbackRecord(
                    failedRelease: p.release,
                    failedGitSha: p.gitSha,
                    detectedAt: OPDSystemProbe.isoTimestampNow(),
                    fails: bootGuard.fails,
                    tripped: bootGuard.tripped,
                    reason: reason
                )
                try forgetPending(&state)
            }
            return "rolled_back_kept_old"
        case .commitNow:
            guard let p = state.pendingCommit else { return "no_pending" }
            let hashes = try installCompanions(from: URL(fileURLWithPath: p.pendingDir), companions: p.companions)
            for (k, v) in hashes { state.installedCompanionSha256[k] = v }
            state.lastCommittedRelease = p.release
            state.lastCommittedGitSha = p.gitSha
            try forgetPending(&state)
            return "committed"
        }
    }

    public static func promoteStable() throws -> OPDUpdaterStatus {
        let st = status()
        guard st.canPromoteStable else {
            throw OPDUpdaterSysError.blocked([OPDGateBlocker(
                code: .noNextCanaryConfirmed,
                title: OPDL10n.s(en: "Current state does not meet the requirements to promote to stable", zh: "当前不满足升格稳定槽位条件"),
                detail: OPDL10n.s(en: "Upgrade is allowed only if the device is running next slot that has passed Boot Guard health confirmation (confirmed=1).", zh: "仅当设备正在运行已通过 Boot Guard 健康确认（confirmed=1）的 next 槽位时才允许升格。"),
                remediation: OPDL10n.s(en: "Please reboot into the next slot first and wait for the desktop to confirm its health before executing promote-stable.", zh: "请先重启进入 next 槽位并等待桌面确认健康后再执行 promote-stable。")
            )])
        }

        try OPDEspMountSession.withMountedESP(writable: true) { mnt in
            let uniDir = mnt.appendingPathComponent("EFI/UniXNU")
            let tomlURL = uniDir.appendingPathComponent("unixnu.toml")
            let existingToml = try String(contentsOf: tomlURL, encoding: .utf8)
            let parsed = OPDUnixnuToml.parse(existingToml)
            guard let nextArgs = parsed.entryArgs["macos-next"], !nextArgs.isEmpty else {
                throw OPDUnixnuTomlError.missingArgsLine("macos-next")
            }

            let patched = try OPDUnixnuToml.patchForPromoteStable(existingToml, stableArgs: nextArgs)
            removeUnfinishedCopies(in: uniDir)
            // The default can be the stable slot here, after a rollback for example. While its files change, the next slot starts.
            if parsed.startEntry != "macos-next" {
                try writeBootConfig(OPDUnixnuToml.patch(existingToml, defaultEntry: "macos-next"), to: tomlURL)
                sync()
            }
            let suffixes = ["", ".adt", ".vroot", ".trustcache", ".gpuaddon"]
            var copied: [(URL, String)] = []
            for suf in suffixes {
                let src = uniDir.appendingPathComponent("Payloads/kernel-next.macho\(suf)")
                let dst = uniDir.appendingPathComponent("Payloads/kernel-stable.macho\(suf)")
                guard FileManager.default.fileExists(atPath: src.path) else {
                    throw OPDUpdaterSysError.invalidPackage("Missing next payload on ESP: \(src.lastPathComponent)")
                }
                let srcSha = try OPDOtaCrypto.sha256Hex(fileURL: src)
                try copyAtomicVerified(from: src, to: dst, expectedSha: srcSha)
                copied.append((dst, srcSha))
            }

            for (dst, want) in copied {
                let actual = try OPDOtaCrypto.sha256Hex(fileURL: dst)
                guard actual == want else {
                    throw OPDUpdaterSysError.hashMismatch(dst.lastPathComponent, expected: want, actual: actual)
                }
            }
            sync()
            try writeBootConfig(patched, to: tomlURL)
        }
        // Reset Boot Guard cell cleanly to non-pending
        _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.boot_guard_confirm", value: 2)
        return status()
    }

    public static func rollback() throws -> OPDUpdaterStatus {
        try OPDEspMountSession.withMountedESP(writable: true) { mnt in
            let uniDir = mnt.appendingPathComponent("EFI/UniXNU")
            let tomlURL = uniDir.appendingPathComponent("unixnu.toml")
            let existingToml = try String(contentsOf: tomlURL, encoding: .utf8)
            let patched = try OPDUnixnuToml.patchForRollback(existingToml)
            try writeBootConfig(patched, to: tomlURL)
        }
        // Clear pending companions if any so stable stays intact
        var state = OPDSystemProbe.loadState()
        try? forgetPending(&state)
        _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.boot_guard_confirm", value: 2)
        return status()
    }
}

// MARK: - Root LaunchDaemon (`opd-updaterd`) Unix Socket Server + Peer CodeSign Verification

public final class OPDUpdaterDaemon {
    private static var running = true
    private static let opLock = NSLock()

    private static func verifyPeerAuthorized(_ fd: Int32) -> (isRoot: Bool, isTrustedApp: Bool) {
        var cred = xucred()
        var clen = socklen_t(MemoryLayout<xucred>.size)
        var isRoot = false
        if getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) == 0 && cred.cr_version == XUCRED_VERSION {
            isRoot = (cred.cr_uid == 0)
        }
        if isRoot { return (true, true) }

        // Verify peer audit token against Team ID MH8YJ23A45 + org.unixnu.OPDTouchControl
        var token = audit_token_t()
        var tlen = socklen_t(MemoryLayout<audit_token_t>.size)
        guard getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &tlen) == 0 else {
            return (false, false)
        }
        let tokenData = withUnsafeBytes(of: token) { Data($0) }
        let attrs: NSDictionary = [kSecGuestAttributeAudit: tokenData]
        var code: SecCode?
        guard SecCodeCopyGuestWithAttributes(nil, attrs, [], &code) == errSecSuccess, let guest = code else {
            return (false, false)
        }
        let reqStr = "identifier \"\(OPDUpdaterConstants.trustedClientBundleID)\" and certificate leaf[subject.OU] = \"\(OPDUpdaterConstants.expectedTeamID)\""
        var req: SecRequirement?
        guard SecRequirementCreateWithString(reqStr as CFString, [], &req) == errSecSuccess, let requirement = req else {
            return (false, false)
        }
        let valid = SecCodeCheckValidity(guest, [], requirement) == errSecSuccess
        return (false, valid)
    }

    private static func writeLine(_ fd: Int32, _ data: Data) {
        var payload = data
        payload.append(UInt8(ascii: "\n"))
        payload.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var off = 0
            while off < payload.count {
                let w = Darwin.write(fd, base.advanced(by: off), payload.count - off)
                if w <= 0 { break }
                off += w
            }
        }
    }

    private static func handleClient(_ fd: Int32) {
        defer { Darwin.close(fd) }
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: 300, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var reqData = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while reqData.count < 65536 {
            let n = Darwin.read(fd, &buf, buf.count)
            if n <= 0 { break }
            reqData.append(buf, count: n)
            if buf[0..<n].contains(UInt8(ascii: "\n")) { break }
        }

        guard let obj = (try? JSONSerialization.jsonObject(with: reqData)) as? [String: Any],
              let cmd = obj["cmd"] as? String else {
            let err = OPDCommandEnvelope<String>(ok: false, command: "unknown", error: "bad_request")
            if let d = try? JSONEncoder().encode(err) { writeLine(fd, d) }
            return
        }

        let peer = verifyPeerAuthorized(fd)
        let isMutating = OPDSystemProbe.mutatingCommands.contains(cmd)
        if isMutating && !peer.isRoot && !peer.isTrustedApp {
            let err = OPDCommandEnvelope<String>(ok: false, command: cmd, error: "unauthorized", detail: "Peer failed MH8YJ23A45 OPDTouchControl code-signature verification")
            if let d = try? JSONEncoder().encode(err) { writeLine(fd, d) }
            return
        }

        opLock.lock()
        defer { opLock.unlock() }

        let enc = JSONEncoder()
        do {
            let lock = try OPDSystemProbe.lockOperation(cmd)
            defer { if let lock { close(lock) } }
            switch cmd {
            case "status":
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "check":
                let ch = OPDOtaChannel(rawValue: (obj["channel"] as? String) ?? "stable") ?? .stable
                let localPath = obj["localPath"] as? String
                let ossOnly = (obj["ossOnly"] as? Bool) ?? false
                let res = try OPDUpdaterEngine.check(channel: ch, localPath: localPath, ossOnly: ossOnly)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: res)))
            case "repair-companions":
                guard let release = obj["release"] as? String, obj["localPath"] == nil,
                      obj["channel"] as? String == "stable" else {
                    throw OPDUpdaterSysError.stateInvalid("Repair requires an online stable release")
                }
                var st = try OPDUpdaterEngine.repairCompanions(releaseTag: release) { ev in
                    if let d = try? enc.encode(ev) { writeLine(fd, d) }
                }
                st.daemonReachable = true
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "stage-next":
                let ch = OPDOtaChannel(rawValue: (obj["channel"] as? String) ?? "stable") ?? .stable
                let rel = obj["release"] as? String
                let localPath = obj["localPath"] as? String
                let ossOnly = (obj["ossOnly"] as? Bool) ?? false
                _ = try OPDUpdaterEngine.stageNext(channel: ch, releaseTag: rel, localPath: localPath, ossOnly: ossOnly) { ev in
                    if let d = try? enc.encode(ev) { writeLine(fd, d) }
                }
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "promote-stable":
                _ = try OPDUpdaterEngine.promoteStable()
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "rollback":
                _ = try OPDUpdaterEngine.rollback()
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "commit-pending":
                _ = try OPDUpdaterEngine.applyPending()
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "init-builder":
                let ws = obj["workspace"] as? String
                let fwDir = obj["fwDir"] as? String
                let espDir = obj["espDir"] as? String
                let runtimeDir = obj["runtimeDir"] as? String
                let out = try OPDLocalBuilderBridge.initBuilder(workspace: ws, fwDir: fwDir, espDir: espDir, runtimeDir: runtimeDir)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: out)))
            case "reboot":
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: "rebooting")))
                DispatchQueue.global().asyncAfter(deadline: .now() + 0.4) {
                    _ = try? OPDProcessRunner.run("/sbin/reboot", [])
                }
            default:
                writeLine(fd, try enc.encode(OPDCommandEnvelope<String>(ok: false, command: cmd, error: "unknown_command")))
            }
        } catch {
            if let d = try? enc.encode(OPDCommandEnvelope<String>(ok: false, command: cmd, error: "operation_failed", detail: error.localizedDescription)) {
                writeLine(fd, d)
            }
        }
    }

    public static func runForever(socketPath: String = OPDUpdaterConstants.socketPath) throws -> Never {
        // Boot-time deferred atomic companion switch (or automatic rollback detection)
        do {
            let lock = try OPDSystemProbe.lockOperation("commit-pending")
            defer { if let lock { close(lock) } }
            let action = try OPDUpdaterEngine.applyPending()
            fputs("[opd-updaterd] startup commit-pending -> \(action)\n", stderr)
        } catch {
            fputs("[opd-updaterd] startup commit-pending failed: \(error.localizedDescription)\n", stderr)
        }

        signal(SIGPIPE, SIG_IGN)
        unlink(socketPath)

        let srv = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard srv >= 0 else {
            throw OPDUpdaterSysError.commandFailed("socket", errno, "AF_UNIX socket creation failed")
        }

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = socketPath.utf8CString
        let maxSunPath = MemoryLayout.size(ofValue: addr.sun_path)
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxSunPath) { dst in
                for i in 0..<min(pathBytes.count, maxSunPath - 1) {
                    dst[i] = pathBytes[i]
                }
            }
        }

        let bindRc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.bind(srv, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard bindRc == 0 else {
            Darwin.close(srv)
            throw OPDUpdaterSysError.commandFailed("bind", errno, "Failed to bind \(socketPath)")
        }
        chmod(socketPath, 0o666)
        guard Darwin.listen(srv, 16) == 0 else {
            Darwin.close(srv)
            throw OPDUpdaterSysError.commandFailed("listen", errno, "Failed to listen on \(socketPath)")
        }
        fputs("[opd-updaterd] listening on \(socketPath) (Team \(OPDUpdaterConstants.expectedTeamID) peer-verified)\n", stderr)

        while running {
            let cfd = Darwin.accept(srv, nil, nil)
            if cfd < 0 { continue }
            DispatchQueue.global(qos: .userInitiated).async {
                handleClient(cfd)
            }
        }
        Darwin.close(srv)
        exit(0)
    }
}
