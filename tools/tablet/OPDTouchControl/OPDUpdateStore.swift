// SPDX-License-Identifier: BSD-2-Clause-Patent
// Observable store for OPDTouchControl "系统更新" tab.
// Communicates directly with root LaunchDaemon `opd-updaterd` over
// `/var/run/org.unixnu.opdupdater.sock` (peer-verified via Team ID MH8YJ23A45,
// zero sudo popups), with automatic read-only CLI fallback for `status` / `check`.

import Combine
import Darwin
import Foundation

final class OPDUpdaterDaemonClient {
    static let sockPath = OPDUpdaterConstants.socketPath

    static func bundledCLIPath() -> String? {
        if let helper = Bundle.main.bundleURL
            .appendingPathComponent("Contents/Helpers/opd-updater").path as String?,
           FileManager.default.isExecutableFile(atPath: helper) {
            return helper
        }
        let installed = "/Library/Application Support/org.unixnu.OPDUpdater/opd-updater"
        if FileManager.default.isExecutableFile(atPath: installed) { return installed }
        let usrLocal = "/usr/local/bin/opd-updater"
        if FileManager.default.isExecutableFile(atPath: usrLocal) { return usrLocal }
        return nil
    }

    /// The files that `opd-updater install-daemon` puts in place.
    static func isDaemonInstalled() -> Bool {
        FileManager.default.fileExists(atPath: "/Library/LaunchDaemons/org.unixnu.opd-updaterd.plist") &&
            FileManager.default.isExecutableFile(atPath: "/Library/Application Support/org.unixnu.OPDUpdater/opd-updater")
    }

    static func sendStreaming(
        _ payload: [String: Any],
        to path: String = sockPath,
        timeoutSec: Int = 300,
        onProgress: ((OPDProgressEvent) -> Void)? = nil
    ) -> OPDUpdateServiceReply {
        guard let jsonData = try? JSONSerialization.data(withJSONObject: payload),
              var jsonStr = String(data: jsonData, encoding: .utf8) else {
            return .unreachable
        }
        jsonStr.append("\n")

        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        if fd < 0 { return .unreachable }
        defer { Darwin.close(fd) }

        var one: Int32 = 1
        Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: timeoutSec, tv_usec: 0)
        Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = path.utf8CString
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        if pathBytes.count > maxLen { return .unreachable }
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxLen) { dst in
                for i in 0..<pathBytes.count { dst[i] = pathBytes[i] }
            }
        }

        let rc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if rc != 0 { return .unreachable }

        let sendBytes = Array(jsonStr.utf8)
        var off = 0
        while off < sendBytes.count {
            let w = sendBytes.withUnsafeBytes { raw in
                Darwin.write(fd, raw.baseAddress!.advanced(by: off), sendBytes.count - off)
            }
            if w <= 0 { return w < 0 && errno == EAGAIN ? .timedOut : .unreachable }
            off += w
        }

        var lineBuf = Data()
        var finalLine: Data? = nil
        var timedOut = false
        var chunk = [UInt8](repeating: 0, count: 4096)
        let decoder = JSONDecoder()

        while true {
            let n = Darwin.read(fd, &chunk, chunk.count)
            if n < 0 && errno == EINTR { continue }
            if n <= 0 {
                timedOut = n < 0 && errno == EAGAIN
                break
            }
            lineBuf.append(chunk, count: n)
            while let nl = lineBuf.firstIndex(of: UInt8(ascii: "\n")) {
                let line = Data(lineBuf[..<nl])
                lineBuf.removeSubrange(...nl)
                if line.isEmpty { continue }
                if let prog = try? decoder.decode(OPDProgressEvent.self, from: line), prog.type == "progress" {
                    onProgress?(prog)
                } else {
                    finalLine = line
                }
            }
        }
        if !timedOut && finalLine == nil && !lineBuf.isEmpty {
            finalLine = lineBuf
        }
        if let finalLine { return .answer(finalLine) }
        return timedOut ? .timedOut : .unreachable
    }

    static func runCLI(_ args: [String]) -> Data? {
        guard let bin = bundledCLIPath() else { return nil }
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: bin)
        proc.arguments = args
        let out = Pipe()
        proc.standardOutput = out
        proc.standardError = FileHandle.nullDevice
        do {
            try proc.run()
            let data = out.fileHandleForReading.readDataToEndOfFile()
            proc.waitUntilExit()
            return data.isEmpty ? nil : data
        } catch {
            return nil
        }
    }
}

@MainActor
final class OPDUpdateStore: ObservableObject {
    private static let channelKey = "OPDUpdateChannel"

    @Published var channel: OPDOtaChannel {
        didSet {
            UserDefaults.standard.set(channel.rawValue, forKey: Self.channelKey)
        }
    }
    @Published var status: OPDUpdaterStatus = OPDUpdaterStatus()
    @Published var service: OPDUpdateServiceState = .unknown
    @Published var checkResult: OPDCheckResult? = nil
    @Published var localPackagePath: String? = nil
    @Published var phase: OPDUpdatePhase = .idle {
        didSet {
            if oldValue.isBusy && !phase.isBusy { refreshStatus() }
        }
    }
    @Published var lastCheckedAt: Date? = nil
    @Published var infoMessage: String? = nil

    var uiSnapshot: OPDUpdateUISnapshot {
        OPDUpdateUIStateMachine.deriveSnapshot(status: status, checkResult: checkResult, phase: phase,
                                              service: service, channel: channel, localPackage: localPackagePath != nil)
    }

    init() {
        if let saved = UserDefaults.standard.string(forKey: Self.channelKey),
           let ch = OPDOtaChannel(rawValue: saved) {
            self.channel = ch
        } else {
            self.channel = .stable
        }
    }

    private var refreshing = false
    private var refreshAgain = false

    /// While an operation of this page runs, the service is known to work and cannot answer; its end asks again.
    func refreshStatus() {
        guard !phase.isBusy else { return }
        if refreshing {
            refreshAgain = true
            return
        }
        refreshing = true
        Task.detached(priority: .userInitiated) {
            let reply = OPDUpdaterDaemonClient.sendStreaming(["cmd": "status"], timeoutSec: 15)
            let service = OPDUpdateServiceState.of(reply, filesInstalled: OPDUpdaterDaemonClient.isDaemonInstalled())
            let data = reply.data ?? OPDUpdaterDaemonClient.runCLI(["status", "--json"])
            var st = data
                .flatMap { try? JSONDecoder().decode(OPDCommandEnvelope<OPDUpdaterStatus>.self, from: $0) }
                .flatMap { $0.ok ? $0.data : nil }
            // The command line tool only looks whether the socket exists, and that outlives the service.
            if reply.data == nil { st?.daemonReachable = false }
            await MainActor.run { [st] in
                self.service = service
                if service == .busy && self.status.daemonReachable {
                    // What the service said last is still the best there is.
                } else if let st {
                    self.status = st
                } else if reply.data == nil {
                    self.status.daemonReachable = false
                }
                self.refreshing = false
                if self.refreshAgain {
                    self.refreshAgain = false
                    self.refreshStatus()
                }
            }
        }
    }

    func checkForUpdates() {
        guard !phase.isBusy else { return }
        localPackagePath = nil
        checkResult = nil
        infoMessage = nil
        phase = .checking
        let ch = channel.rawValue
        let daemonUpToDate = service != .busy && status.daemonReachable &&
            OPDSemVer.compare(status.updaterVersion, OPDUpdaterConstants.updaterVersion) >= 0

        Task.detached(priority: .userInitiated) {
            let data: Data?
            if daemonUpToDate {
                data = OPDUpdaterDaemonClient.sendStreaming(["cmd": "check", "channel": ch], timeoutSec: 45).data
                    ?? OPDUpdaterDaemonClient.runCLI(["check", "--channel", ch, "--json"])
            } else {
                // Outdated daemon (e.g. v1.0.0) cannot parse schema v2 manifests; use bundled v2.0.0 CLI for read-only check.
                data = OPDUpdaterDaemonClient.runCLI(["check", "--channel", ch, "--json"])
                    ?? OPDUpdaterDaemonClient.sendStreaming(["cmd": "check", "channel": ch], timeoutSec: 45).data
            }
            await self.handleCheckResponse(data, online: true)
        }
    }

    /// Installs the service, or replaces it with the version in this app. macOS asks for an administrator password.
    func installDaemon() {
        guard !phase.isBusy else { return }
        guard let bin = OPDUpdaterDaemonClient.bundledCLIPath() else {
            phase = .error(OPDL10n.s(en: "Built-in opd-updater executable not found", zh: "未找到内置 opd-updater 可执行文件"))
            return
        }
        infoMessage = nil
        let upgrade = !service.isMissing
        let verb = upgrade ? OPDL10n.s(en: "Upgrade", zh: "升级") : OPDL10n.s(en: "Install", zh: "安装")
        phase = .staging(stage: upgrade ? "daemon" : "daemon-install", message: OPDL10n.s(en: "\(verb) in progress for the opd-updaterd service…", zh: "正在\(verb)后台更新服务 opd-updaterd…"), fraction: 0.3, bytesDone: 0, bytesTotal: 0)
        let appPath = Bundle.main.bundlePath
        let escapedBin = bin.replacingOccurrences(of: "'", with: "'\\''")
        let escapedApp = appPath.replacingOccurrences(of: "'", with: "'\\''")
        let shellCmd = "'\(escapedBin)' install-daemon --app '\(escapedApp)' --json"
        let appleScript = "do shell script \"\(shellCmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\""))\" with administrator privileges"

        Task.detached(priority: .userInitiated) {
            // Installing restarts the service, which would cut off a write to the next slot.
            if OPDUpdaterDaemonClient.sendStreaming(["cmd": "status"], timeoutSec: 5) == .timedOut {
                await MainActor.run {
                    self.phase = .error(OPDL10n.s(en: "The update service is busy. Wait until its current task finishes before you select \(verb).", zh: "后台更新服务正在处理其他任务，现在\(verb)会打断它。请等它完成后再试。"))
                }
                return
            }
            let proc = Process()
            proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            proc.arguments = ["-e", appleScript]
            let errPipe = Pipe()
            proc.standardOutput = FileHandle.nullDevice
            proc.standardError = errPipe
            do {
                try proc.run()
                let errData = errPipe.fileHandleForReading.readDataToEndOfFile()
                proc.waitUntilExit()
                if proc.terminationStatus == 0 {
                    var answered = false
                    for _ in 0..<10 where !answered {
                        try? await Task.sleep(nanoseconds: 500_000_000)
                        answered = OPDUpdaterDaemonClient.sendStreaming(["cmd": "status"], timeoutSec: 5).data != nil
                    }
                    await MainActor.run { [answered] in
                        if answered {
                            self.phase = .idle
                            self.infoMessage = OPDL10n.s(en: "\(verb) complete for opd-updaterd v\(OPDUpdaterConstants.updaterVersion).", zh: "后台更新服务已\(verb)（opd-updaterd v\(OPDUpdaterConstants.updaterVersion)）。")
                        } else {
                            self.phase = .error(OPDL10n.s(en: "\(verb) complete. The update service is unresponsive. Restart the tablet and open this page again.", zh: "后台更新服务已\(verb)，但没有响应。请重启平板后再打开这里。"))
                        }
                    }
                } else {
                    let errStr = String(data: errData, encoding: .utf8) ?? ""
                    await MainActor.run {
                        // userCanceledErr: the administrator prompt was dismissed.
                        if errStr.contains("(-128)") {
                            self.phase = .idle
                            return
                        }
                        self.phase = .error(OPDL10n.s(en: "\(verb) failed for the update service. \(errStr.trimmingCharacters(in: .whitespacesAndNewlines))", zh: "\(verb)后台更新服务失败：\(errStr.trimmingCharacters(in: .whitespacesAndNewlines))"))
                    }
                }
            } catch {
                await MainActor.run {
                    self.phase = .error(OPDL10n.s(en: "Failed to start privilege escalation installation: \(error.localizedDescription)", zh: "启动提权安装失败：\(error.localizedDescription)"))
                }
            }
        }
    }

    func inspectLocalPackage(url: URL) {
        guard !phase.isBusy else { return }
        guard OPDUpdateUIStateMachine.isSupportedLocalPackageURL(url) else {
            phase = .error(OPDL10n.s(en: "Unsupported offline package format: \(url.lastPathComponent) (please drag in .opdpkg, boot.img.zst or boot.img)", zh: "不支持的离线包格式：\(url.lastPathComponent)（请拖入 .opdpkg、boot.img.zst 或 boot.img）"))
            return
        }
        localPackagePath = url.path
        checkResult = nil
        infoMessage = nil
        phase = .checking
        let path = url.path

        Task.detached(priority: .userInitiated) {
            let data = OPDUpdaterDaemonClient.sendStreaming(["cmd": "check", "localPath": path], timeoutSec: 90).data
                ?? OPDUpdaterDaemonClient.runCLI(["check", "--local", path, "--json"])
            await self.handleCheckResponse(data, online: false)
        }
    }

    private func handleCheckResponse(_ data: Data?, online: Bool) async {
        guard let data else {
            await MainActor.run {
                self.localPackagePath = nil
                self.phase = .error(OPDL10n.s(en: "Unable to connect to opd-updaterd or local opd-updater engine", zh: "无法连接 opd-updaterd 或本地 opd-updater 引擎"))
            }
            return
        }
        if let env = try? JSONDecoder().decode(OPDCommandEnvelope<OPDCheckResult>.self, from: data),
           env.ok, let res = env.data {
            await MainActor.run {
                self.checkResult = res
                self.lastCheckedAt = Date()
                if !res.blockers.isEmpty {
                    self.phase = .blocked
                } else if res.updateAvailable || res.source != "github_releases" {
                    self.phase = .available
                } else {
                    self.phase = .upToDate
                }
            }
        } else if let errEnv = try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: data) {
            await MainActor.run {
                self.localPackagePath = nil
                let detail = errEnv.detail ?? errEnv.error
                if online {
                    self.phase = OPDUpdateUIStateMachine.phaseForFailedOnlineCheck(detail: detail, channel: self.channel)
                    if case .noRelease = self.phase { self.lastCheckedAt = Date() }
                } else {
                    self.phase = .error(detail ?? OPDL10n.s(en: "Couldn’t read the offline package", zh: "无法读取离线包"))
                }
            }
        } else {
            await MainActor.run {
                self.localPackagePath = nil
                self.phase = .error(OPDL10n.s(en: "Invalid response from update engine", zh: "更新引擎返回格式异常"))
            }
        }
    }

    func stageUpdate(ossOnly: Bool = false, repair: Bool = false) {
        guard !phase.isBusy, let res = checkResult else { return }
        let initTotal: UInt64
        let message: String
        var req: [String: Any]
        if repair {
            // A distinct command makes an older daemon reject repair instead of staging an update.
            guard let bytes = uiSnapshot.repairBytes else { return }
            initTotal = bytes
            message = OPDL10n.s(en: "Checking installed companion apps…", zh: "正在核对已安装的随行组件…")
            req = ["cmd": "repair-companions", "channel": "stable", "release": res.releaseTag]
        } else {
            guard ossOnly ? uiSnapshot.canInstallOssOnly : res.canInstall else { return }
            initTotal = ossOnly ? uiSnapshot.ossOnlyBytes : res.diffPlan.downloadBytes
            message = ossOnly ? OPDL10n.s(en: "Getting ready to update the open source companion suite…", zh: "准备更新开源随行套件…")
                : OPDL10n.s(en: "Preparing for update tasks…", zh: "准备更新任务…")
            req = ["cmd": "stage-next", "channel": channel.rawValue]
            if ossOnly { req["ossOnly"] = true }
            if let lp = localPackagePath, !lp.isEmpty, !ossOnly {
                req["localPath"] = lp
            } else {
                req["release"] = res.releaseTag
            }
        }
        infoMessage = nil
        phase = .staging(stage: "init", message: message, fraction: 0.02, bytesDone: 0, bytesTotal: initTotal)
        let targetRel = res.manifest.release
        let isOssOnlyNoKernel = ossOnly || (res.manifest.otaMode == "oss_only" && res.manifest.sourceBuild == nil && !res.manifest.components.contains(where: { $0.espRelpath.contains("kernel-next.macho") }))

        Task.detached(priority: .userInitiated) {
            let reply = OPDUpdaterDaemonClient.sendStreaming(req, timeoutSec: 1200) { ev in
                Task { @MainActor in
                    guard case .staging = self.phase else { return }
                    self.phase = .staging(
                        stage: ev.stage,
                        message: ev.message,
                        fraction: ev.fraction,
                        bytesDone: ev.bytesDone,
                        bytesTotal: ev.bytesTotal
                    )
                }
            }
            guard let data = reply.data else {
                await MainActor.run {
                    self.phase = .error(OPDUpdateUIStateMachine.noAnswerText(reply))
                }
                return
            }
            if let env = try? JSONDecoder().decode(OPDCommandEnvelope<OPDUpdaterStatus>.self, from: data),
               env.ok, let st = env.data {
                await MainActor.run {
                    self.status = st
                    if repair {
                        self.checkResult = nil
                        self.phase = .upToDate
                        self.infoMessage = OPDL10n.s(en: "Companion apps repaired. Restart to use the installed files.", zh: "随行组件已修复，重新启动后生效。")
                    } else if isOssOnlyNoKernel {
                        self.phase = .upToDate
                        self.infoMessage = OPDL10n.s(en: "Open source components (EFI / Companion Kit) have been updated with SHA-256 verification and security.", zh: "开源组件（EFI / 随行套件）已完成 SHA-256 校验与安全更新。")
                    } else {
                        self.phase = .stagedReadyToReboot(release: targetRel)
                        self.infoMessage = OPDL10n.s(en: "The next slot has been written safely and passed SHA-256 and fsck_msdos verification. p17 has been automatically locked back to read-only.", zh: "已安全写入 next 槽位并通过 SHA-256 与 fsck_msdos 校验，p17 已自动回锁只读。")
                    }
                }
            } else if let errEnv = try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: data) {
                await MainActor.run {
                    let fallback = repair ? OPDL10n.s(en: "Companion repair failed", zh: "修复随行组件失败")
                        : OPDL10n.s(en: "Failed to write to next slot", zh: "写入 next 槽位失败")
                    self.phase = .error(errEnv.detail ?? errEnv.error ?? fallback)
                }
            } else {
                await MainActor.run {
                    self.phase = .error(OPDL10n.s(en: "Unexpected update service response", zh: "更新服务返回异常"))
                }
            }
        }
    }

    func promoteToStable() {
        guard !phase.isBusy else { return }
        phase = .promoting
        infoMessage = nil
        Task.detached(priority: .userInitiated) {
            let reply = OPDUpdaterDaemonClient.sendStreaming(["cmd": "promote-stable"], timeoutSec: 180)
            await MainActor.run {
                guard let data = reply.data else {
                    self.phase = .error(OPDUpdateUIStateMachine.noAnswerText(reply))
                    return
                }
                if let env = try? JSONDecoder().decode(OPDCommandEnvelope<OPDUpdaterStatus>.self, from: data),
                   env.ok, let st = env.data {
                    self.status = st
                    self.phase = .idle
                    self.infoMessage = OPDL10n.s(en: "Successfully upgraded \(st.buildInfo.release) to stable slot.", zh: "已成功将 \(st.buildInfo.release) 升格为稳定槽位 (stable)。")
                } else if let errEnv = try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: data) {
                    self.phase = .error(errEnv.detail ?? errEnv.error ?? OPDL10n.s(en: "Upgrade failed", zh: "升格失败"))
                } else {
                    self.phase = .error(OPDL10n.s(en: "Failed to upgrade stable slot", zh: "升格稳定槽位失败"))
                }
            }
        }
    }

    func rollbackToStable() {
        guard !phase.isBusy else { return }
        phase = .rollingBack
        infoMessage = nil
        Task.detached(priority: .userInitiated) {
            let reply = OPDUpdaterDaemonClient.sendStreaming(["cmd": "rollback"], timeoutSec: 60)
            await MainActor.run {
                guard let data = reply.data else {
                    self.phase = .error(OPDUpdateUIStateMachine.noAnswerText(reply))
                    return
                }
                if let env = try? JSONDecoder().decode(OPDCommandEnvelope<OPDUpdaterStatus>.self, from: data),
                   env.ok, let st = env.data {
                    self.status = st
                    self.phase = .idle
                    self.infoMessage = OPDL10n.s(en: "Default boot entry switched back to the stable slot (macos-stable); restart to return to the previous version.", zh: "已将默认启动项切回稳定槽位 (macos-stable)，重启后即可回到旧版。")
                } else if let errEnv = try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: data) {
                    self.phase = .error(errEnv.detail ?? errEnv.error ?? OPDL10n.s(en: "Rollback failed", zh: "回退失败"))
                } else {
                    self.phase = .error(OPDL10n.s(en: "Failed to switch back to stable slot", zh: "切回稳定槽位失败"))
                }
            }
        }
    }

    func rebootNow() {
        guard !phase.isBusy else { return }
        Task.detached(priority: .userInitiated) {
            let answer = OPDUpdaterDaemonClient.sendStreaming(["cmd": "reboot"], timeoutSec: 10)
            let reply = answer.data.flatMap { try? JSONDecoder().decode(OPDCommandEnvelope<String>.self, from: $0) }
            if reply?.ok == true { return }
            await MainActor.run {
                if answer == .timedOut {
                    self.infoMessage = OPDL10n.s(en: "The update service is busy. The tablet will restart when the task finishes.", zh: "后台更新服务正在处理其他任务，完成后会自动重启。")
                    return
                }
                self.phase = .error(OPDL10n.s(en: "Restart failed. \(reply?.detail ?? reply?.error ?? "The opd-updaterd service is unresponsive"). Choose Restart from the Apple menu.", zh: "重启失败：\(reply?.detail ?? reply?.error ?? "后台服务 opd-updaterd 未响应")。可从苹果菜单重新启动。"))
            }
        }
    }
}
