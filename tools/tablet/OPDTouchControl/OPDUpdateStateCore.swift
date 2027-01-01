// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure Swift UI State Machine for OPDTouchControl "系统更新" tab.
// Zero AppKit/SwiftUI dependencies so Gate C tests it directly on Mac host
// alongside tools/tablet/OPDUpdater/OPDUpdaterCore.swift.

import Foundation

public enum OPDUpdatePhase: Equatable, Sendable {
    case idle
    case checking
    case upToDate
    /// The source answered, but has nothing to install yet.
    case noRelease(String)
    case available
    case blocked
    case staging(stage: String, message: String, fraction: Double, bytesDone: UInt64, bytesTotal: UInt64)
    case stagedReadyToReboot(release: String)
    case promoting
    case rollingBack
    case error(String)

    public var isBusy: Bool {
        switch self {
        case .checking, .staging, .promoting, .rollingBack:
            return true
        default:
            return false
        }
    }
}

/// What came back for one request to opd-updaterd.
public enum OPDUpdateServiceReply: Equatable, Sendable {
    case answer(Data)
    /// It took the request but has not answered in time. It works on one request at a time, so it is still on another one.
    case timedOut
    /// Nothing takes requests, or the connection ended without an answer.
    case unreachable

    public var data: Data? {
        if case .answer(let data) = self { return data }
        return nil
    }
}

/// The root service that writes updates. Without it the page can only look for them.
public enum OPDUpdateServiceState: Equatable, Sendable {
    case unknown
    case running
    /// It runs, but is working on another request.
    case busy
    /// Its files are in place, but it does not answer.
    case notResponding
    case notInstalled

    public static func of(_ reply: OPDUpdateServiceReply, filesInstalled: Bool) -> OPDUpdateServiceState {
        switch reply {
        case .answer: return .running
        case .timedOut: return .busy
        case .unreachable: return filesInstalled ? .notResponding : .notInstalled
        }
    }

    public var isMissing: Bool { self == .notResponding || self == .notInstalled }

    /// A write sent to a busy service would start on its own once the other request is done.
    public var takesWrites: Bool { !isMissing && self != .busy }

    public var text: String {
        switch self {
        case .unknown: return OPDL10n.s(en: "Connecting…", zh: "正在连接…")
        case .running: return OPDL10n.s(en: "opd-updaterd online (password-free signature verification)", zh: "opd-updaterd 在线（免密签名校验）")
        case .busy: return OPDL10n.s(en: "opd-updaterd is busy", zh: "opd-updaterd 正在处理其他任务")
        case .notResponding: return OPDL10n.s(en: "Installed but unresponsive (update checks only)", zh: "已安装，没有响应（只能检查更新）")
        case .notInstalled: return OPDL10n.s(en: "Not installed (update checks only)", zh: "没有安装（只能检查更新）")
        }
    }
}

public enum OPDUpdateBanner: Equatable, Sendable, Identifiable {
    case autoRollbackDetected(OPDRollbackRecord)
    case daemonNeedsUpgrade(currentVersion: String, targetVersion: String, reachable: Bool)
    case serviceMissing(installed: Bool)
    case canaryReadyToPromote(release: String, gitSha: String)
    case stagedAwaitingReboot(release: String)

    public var id: String {
        switch self {
        case .autoRollbackDetected(let r): return "rollback:\(r.failedRelease):\(r.detectedAt)"
        case .daemonNeedsUpgrade(let cur, let tgt, let r): return "daemon:\(cur):\(tgt):\(r)"
        case .serviceMissing(let installed): return "service:\(installed)"
        case .canaryReadyToPromote(let rel, _): return "promote:\(rel)"
        case .stagedAwaitingReboot(let rel): return "reboot:\(rel)"
        }
    }
}

public struct OPDBlockerCardModel: Equatable, Sendable, Identifiable {
    public var id: String
    public var code: OPDBlockerCode
    public var icon: String
    public var title: String
    public var detail: String
    public var remediation: String
    public var suggestsDiagExport: Bool

    public init(code: OPDBlockerCode, icon: String, title: String, detail: String, remediation: String, suggestsDiagExport: Bool) {
        self.id = "\(code.rawValue):\(title)"
        self.code = code
        self.icon = icon
        self.title = title
        self.detail = detail
        self.remediation = remediation
        self.suggestsDiagExport = suggestsDiagExport
    }
}

public enum OPDUpdatePrimaryAction: Equatable, Sendable {
    case checkNow
    case installUpdate(release: String, downloadBytes: UInt64, isLocal: Bool)
    case rebootToTryCanary(release: String)
    case blocked(reason: String)
    case busy(label: String)
}

public struct OPDUpdateUISnapshot: Equatable, Sendable {
    public var banners: [OPDUpdateBanner]
    public var primaryAction: OPDUpdatePrimaryAction
    public var blockerCards: [OPDBlockerCardModel]
    public var diffSummary: String
    public var slotBadgeText: String
    public var bootModeText: String
    public var daemonNeedsUpgrade: Bool
    public var canInstallOssOnly: Bool
    public var ossOnlyBytes: UInt64
    public var repairBytes: UInt64?
}

public enum OPDUpdateUIStateMachine {
    public static func formatBytes(_ bytes: UInt64) -> String {
        if bytes < 1024 { return "\(bytes) B" }
        let kb = Double(bytes) / 1024.0
        if kb < 1024.0 { return String(format: "%.1f KiB", kb) }
        let mb = kb / 1024.0
        if mb < 1024.0 { return String(format: "%.1f MiB", mb) }
        return String(format: "%.2f GiB", mb / 1024.0)
    }

    public static func diffSummaryText(_ plan: OPDDiffPlan) -> String {
        if plan.downloadBytes == 0 && plan.reusedBytes > 0 {
            return OPDL10n.s(en: "All \(plan.items.count) components are consistent with local ones (reusable \(formatBytes(plan.reusedBytes)), no need to download)", zh: "全部 \(plan.items.count) 个组件均与本地一致（可复用 \(formatBytes(plan.reusedBytes))，无需下载）")
        }
        if plan.reusedBytes > 0 {
            return OPDL10n.s(en: "The difference needs to be downloaded \(formatBytes(plan.downloadBytes)) (\(plan.skippedCount) unchanged components have been skipped, saving \(formatBytes(plan.reusedBytes)))", zh: "差分需下载 \(formatBytes(plan.downloadBytes))（已跳过 \(plan.skippedCount) 项未变组件，节省 \(formatBytes(plan.reusedBytes))）")
        }
        return OPDL10n.s(en: "Complete download size \(formatBytes(plan.downloadBytes)) (Total \(plan.items.count) items)", zh: "完整下载体积 \(formatBytes(plan.downloadBytes))（共 \(plan.items.count) 项）")
    }

    /// The page for a failed check of the release list. An empty list, or a repository without a public release page
    /// (HTTP 404), means that nothing has been published yet; everything else is an error.
    public static func phaseForFailedOnlineCheck(detail: String?, channel: OPDOtaChannel) -> OPDUpdatePhase {
        let text = detail ?? OPDL10n.s(en: "Check for updates failed", zh: "检查更新失败")
        if text.contains("HTTP 404 for \(OPDUpdaterConstants.githubReleasesAPI)") {
            return .noRelease(OPDL10n.s(en: "The update source has no public releases yet.", zh: "更新源还没有公开发布任何版本。"))
        }
        if text.contains(OPDUpdaterConstants.noReleaseErrorPrefix) {
            return .noRelease(channel == .stable ? OPDL10n.s(en: "The stable channel has no releases yet.", zh: "稳定版通道还没有发布版本。") : OPDL10n.s(en: "The update source has no releases yet.", zh: "更新源还没有发布版本。"))
        }
        return .error(text)
    }

    public static func progressTitle(stage: String) -> String {
        switch stage {
        case "daemon": return OPDL10n.s(en: "Updating the background update service", zh: "正在升级后台更新服务")
        case "daemon-install": return OPDL10n.s(en: "Installing the background update service", zh: "正在安装后台更新服务")
        default: return OPDL10n.s(en: "Writing to next slot", zh: "正在写入 next 槽位")
        }
    }

    /// The error for an operation of the service that ended without an answer.
    public static func noAnswerText(_ reply: OPDUpdateServiceReply) -> String {
        reply == .timedOut
            ? OPDL10n.s(en: "This is taking longer than expected. The task may still be running. Keep the tablet on and check this page again later.", zh: "很久没有收到结果，后台可能还在进行。请先不要重启平板，稍后再回到这一页查看。")
            : OPDL10n.s(en: "The opd-updaterd service is unresponsive. The task may be incomplete.", zh: "后台服务 opd-updaterd 未响应，可能没有完成。")
    }

    public static func rebootPrompt(release: String?) -> (title: String, detail: String) {
        let next = release.map { OPDL10n.s(en: "After restart, the tablet will try \($0) and automatically return to Stable if startup fails.", zh: "重启后会试用新版本 \($0)；启动不正常时自动回到稳定版。") } ?? ""
        return (OPDL10n.s(en: "Restart the tablet now?", zh: "现在重启平板？"), OPDL10n.s(en: "Save your work first. The tablet will restart immediately without asking apps to save. Unsaved changes will be lost. \(next)", zh: "平板会立刻重启，不会提醒各个应用保存，没有保存的内容会丢失。请先保存。\(next)"))
    }

    public static func releaseTitle(_ res: OPDCheckResult) -> String {
        if res.source != "github_releases" { return OPDL10n.s(en: "Local offline package: \(res.manifest.release)", zh: "本地离线包：\(res.manifest.release)") }
        return res.updateAvailable ? OPDL10n.s(en: "Found version: \(res.manifest.release)", zh: "发现版本：\(res.manifest.release)") : OPDL10n.s(en: "Latest release \(res.manifest.release)", zh: "最新发布：\(res.manifest.release)")
    }

    public static func isSupportedLocalPackageURL(_ url: URL) -> Bool {
        let lower = url.lastPathComponent.lowercased()
        return lower.hasSuffix(".opdpkg") ||
            lower.hasSuffix(".img.zst") ||
            lower.hasSuffix(".img") ||
            lower.hasSuffix(".tar.gz") ||
            lower.hasSuffix(".tgz")
    }

    public static func mapBlocker(_ b: OPDGateBlocker) -> OPDBlockerCardModel {
        let icon: String
        let diag: Bool
        switch b.code {
        case .ramdiskBoot:
            icon = "cable.connector.horizontal"
            diag = false
        case .espNotFound:
            icon = "externaldrive.badge.xmark"
            diag = true
        case .missingFirmware:
            icon = "cpu.fill"
            diag = true
        case .efiVersionTooOld:
            icon = "memorychip"
            diag = false
        case .rootVrootMismatch, .breakingLevelUnsupported:
            icon = "lock.shield"
            diag = false
        case .abiEpochMismatch, .updaterTooOld, .schemaUnsupported:
            icon = "exclamationmark.octagon.fill"
            diag = false
        case .invalidSignature:
            icon = "xmark.seal.fill"
            diag = true
        case .noNextCanaryConfirmed:
            icon = "checkmark.shield"
            diag = false
        case .builderNotReady:
            icon = "hammer.circle.fill"
            diag = false
        }
        return OPDBlockerCardModel(
            code: b.code,
            icon: icon,
            title: b.title,
            detail: b.detail,
            remediation: b.remediation,
            suggestsDiagExport: diag
        )
    }

    public static func deriveSnapshot(
        status: OPDUpdaterStatus,
        checkResult: OPDCheckResult?,
        phase: OPDUpdatePhase,
        service: OPDUpdateServiceState = .unknown,
        channel: OPDOtaChannel = .stable,
        localPackage: Bool = false
    ) -> OPDUpdateUISnapshot {
        var banners: [OPDUpdateBanner] = []

        // 1. Highest priority: Boot Guard automatic rollback warning (orange)
        if let rb = status.lastRollback {
            banners.append(.autoRollbackDetected(rb))
        }

        // 1.5. Outdated root LaunchDaemon (e.g. v1.0.0 daemon after upgrading OPDTouchControl to v2.0.0)
        let daemonOutdated = status.daemonReachable &&
            OPDSemVer.compare(status.updaterVersion, OPDUpdaterConstants.updaterVersion) < 0
        if daemonOutdated {
            banners.append(.daemonNeedsUpgrade(
                currentVersion: status.updaterVersion,
                targetVersion: OPDUpdaterConstants.updaterVersion,
                reachable: status.daemonReachable
            ))
        }

        if service.isMissing {
            banners.append(.serviceMissing(installed: service == .notResponding))
        }

        // 2. Canary healthy on next slot -> promote/rollback banner (green)
        if status.canPromoteStable {
            banners.append(.canaryReadyToPromote(release: status.buildInfo.release, gitSha: status.buildInfo.git))
        }

        // 3. Staged next awaiting reboot
        if case .stagedReadyToReboot(let rel) = phase {
            banners.append(.stagedAwaitingReboot(release: rel))
        } else if status.buildInfo.boot == "esp" && status.defaultEntry == "macos-next" && status.currentSlot != "next" {
            let rel = status.pendingCommit?.release ?? OPDL10n.s(en: "new next-slot version", zh: "next 新版本")
            banners.append(.stagedAwaitingReboot(release: rel))
        }

        let blockerCards = (checkResult?.blockers ?? []).map(mapBlocker)
        let diffSummary = checkResult.map { diffSummaryText($0.diffPlan) } ?? ""

        let primary: OPDUpdatePrimaryAction
        switch phase {
        case .checking:
            primary = .busy(label: OPDL10n.s(en: "Checking GitHub Releases…", zh: "正在检查 GitHub Releases…"))
        case .staging(_, let msg, _, _, _):
            primary = .busy(label: msg)
        case .promoting:
            primary = .busy(label: OPDL10n.s(en: "Being upgraded to a stable slot...", zh: "正在升格为稳定槽位…"))
        case .rollingBack:
            primary = .busy(label: OPDL10n.s(en: "Switching back to stable slot...", zh: "正在切回稳定槽位…"))
        case .stagedReadyToReboot(let rel):
            primary = .rebootToTryCanary(release: rel)
        default:
            if let res = checkResult {
                if !res.blockers.isEmpty {
                    primary = .blocked(reason: res.blockers[0].title)
                } else if res.updateAvailable || res.source != "github_releases" {
                    primary = .installUpdate(
                        release: res.manifest.release,
                        downloadBytes: res.diffPlan.downloadBytes,
                        isLocal: res.source != "github_releases"
                    )
                } else {
                    primary = .checkNow
                }
            } else {
                primary = .checkNow
            }
        }

        let slotBadge: String
        switch status.currentSlot {
        case "stable":  slotBadge = OPDL10n.s(en: "Stable slot (stable)", zh: "稳定槽位 (stable)")
        case "next":    slotBadge = status.bootGuard.confirmed ? OPDL10n.s(en: "Canary slot (next · Verified stable)", zh: "试飞槽位 (next · 已验稳)") : OPDL10n.s(en: "Canary slot (next · Confirming)", zh: "试飞槽位 (next · 确认中)")
        case "ramdisk": slotBadge = OPDL10n.s(en: "RAMDisk", zh: "联机内存盘 (RAMDisk)")
        default:        slotBadge = OPDL10n.s(en: "Unknown slot", zh: "未知槽位")
        }

        let bootMode = (status.buildInfo.boot == "esp")
            ? OPDL10n.s(en: "Offline dual system (p17 unixnu_esp)", zh: "脱线双系统 (p17 unixnu_esp)")
            : OPDL10n.s(en: "Computer connection fastboot RAMDisk", zh: "电脑联机 fastboot RAMDisk")

        let ossFallbackAllowedCodes: Set<OPDBlockerCode> = [.builderNotReady, .ramdiskBoot, .espNotFound, .efiVersionTooOld]
        var canInstallOssOnly = false
        var ossOnlyBytes: UInt64 = 0
        if let res = checkResult, res.updateAvailable,
           !res.blockers.isEmpty,
           res.source == "github_releases",
           res.signatureVerified,
           !res.manifest.companions.isEmpty,
           res.blockers.allSatisfy({ ossFallbackAllowedCodes.contains($0.code) }) {
            canInstallOssOnly = true
            ossOnlyBytes = res.manifest.companions.reduce(0) { $0 &+ $1.size }
        }

        var repairBytes: UInt64?
        if channel == .stable, !localPackage, service == .running, status.daemonReachable, !daemonOutdated,
           phase == .upToDate || phase == .blocked,
           let result = checkResult, result.canRepairCompanions(on: status),
           let ids = result.repairCompanionIDs, !ids.isEmpty {
            let selected = result.manifest.companions.filter { ids.contains($0.id) }
            if selected.map(\.id) == ids {
                repairBytes = selected.reduce(0) { $0 &+ $1.size }
            }
        }

        return OPDUpdateUISnapshot(
            banners: banners,
            primaryAction: primary,
            blockerCards: blockerCards,
            diffSummary: diffSummary,
            slotBadgeText: slotBadge,
            bootModeText: bootMode,
            daemonNeedsUpgrade: daemonOutdated,
            canInstallOssOnly: canInstallOssOnly,
            ossOnlyBytes: ossOnlyBytes,
            repairBytes: repairBytes
        )
    }
}
