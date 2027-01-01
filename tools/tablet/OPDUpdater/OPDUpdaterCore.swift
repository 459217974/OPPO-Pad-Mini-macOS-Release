// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure zero-UI OTA Core Engine for OPPO Pad Mini (OPD2515) native macOS.
// Shared directly between:
//   - opd-updater / opd-updaterd CLI & root daemon
//   - OPDTouchControl.app ("系统更新" Liquid Glass UI)
//   - Gate C Mac host unit tests (tests/ota_updater_swift_test.swift)

import CryptoKit
import Foundation

public enum OPDUpdaterConstants {
    public static let githubRepo = "459217974/OPPO-Pad-Mini-macOS-Release"
    public static let githubReleasesAPI = "https://api.github.com/repos/459217974/OPPO-Pad-Mini-macOS-Release/releases"
    /// Start of the error for a release list without a signed release. The panel recognizes it.
    public static let noReleaseErrorPrefix = "No signed OTA release found on GitHub Releases"
    public static let updaterVersion = "2.1.1"
    public static let supportedSchemaVersion = 2
    public static let currentAbiEpoch = 1
    public static let expectedTeamID = "MH8YJ23A45"
    public static let trustedClientBundleID = "org.unixnu.OPDTouchControl"
    public static let socketPath = "/var/run/org.unixnu.opdupdater.sock"
    public static let supportDir = "/Library/Application Support/OPDUpdater"
    public static let pendingDirName = "pending"
    public static let stateFileName = "state.json"
    public static let efiVersionFileName = "efi_version.txt"
    public static let defaultLeaseSeconds: Int32 = 120
    public static let maxLeaseSeconds: Int32 = 180
    // Offline-generated Ed25519 public key (the private key stays on the maintainer machine, outside the repository)
    public static let defaultPublicKeyHex = "edce29880f10947dd756c423e48fb76bf67d899b3a4b0f9e76e9d85c5f8b76f6"
    // VROOTC01 content digests bind the local build to the running OS, independent of the owner's signing key.
    public static let pinned26C91RootContentSha256 = "dce81348735bc8441e9186f40dbc51211809a622ae489acdf997935f58158d95"
    public static let pinned26C5035rRootContentSha256 = "01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1"
    // Known maintainer-signed VROOTB01 bundle SHA-256 published in legacy v0.5.0/v0.5.1 manifests,
    // cryptographically proven to carry pinned26C5035rRootContentSha256
    public static let pinnedOfficial26C5035rVrootSha256 = "51a95d311f3d4174cb2aed739a45c3eb466b995d8d89a98d4fe26f65f3f1d620"
}

public enum OPDOtaChannel: String, Codable, CaseIterable, Sendable {
    case stable
    case prerelease
}

public enum OPDBreakingLevel: String, Codable, Sendable {
    case none
    case companion
    case efi
    case rootVroot = "root_vroot"
}

public struct OPDOtaFirmwareRequirement: Codable, Equatable, Sendable {
    public var path: String
    public var sha256: String
    public var label: String

    public init(path: String, sha256: String, label: String) {
        self.path = path
        self.sha256 = sha256
        self.label = label
    }
}

public struct OPDOtaComponent: Codable, Equatable, Sendable {
    public var id: String
    public var espRelpath: String
    public var stableRelpath: String
    public var assetName: String
    public var size: UInt64
    public var sha256: String
    public var required: Bool

    enum CodingKeys: String, CodingKey {
        case id
        case espRelpath = "esp_relpath"
        case stableRelpath = "stable_relpath"
        case assetName = "asset_name"
        case size
        case sha256
        case required
    }

    public init(id: String, espRelpath: String, stableRelpath: String, assetName: String, size: UInt64, sha256: String, required: Bool = true) {
        self.id = id
        self.espRelpath = espRelpath
        self.stableRelpath = stableRelpath
        self.assetName = assetName
        self.size = size
        self.sha256 = sha256
        self.required = required
    }
}

public struct OPDOtaCompanion: Codable, Equatable, Sendable {
    public var id: String
    public var bundleId: String
    public var installPath: String
    public var assetName: String
    public var size: UInt64
    public var sha256: String
    public var teamId: String

    enum CodingKeys: String, CodingKey {
        case id
        case bundleId = "bundle_id"
        case installPath = "install_path"
        case assetName = "asset_name"
        case size
        case sha256
        case teamId = "team_id"
    }

    public init(id: String, bundleId: String, installPath: String, assetName: String, size: UInt64, sha256: String, teamId: String = OPDUpdaterConstants.expectedTeamID) {
        self.id = id
        self.bundleId = bundleId
        self.installPath = installPath
        self.assetName = assetName
        self.size = size
        self.sha256 = sha256
        self.teamId = teamId
    }
}

public struct OPDOtaSourceBuild: Codable, Equatable, Sendable {
    public var repoUrl: String
    public var ref: String
    public var commit: String
    public var sourceTarballAsset: String
    public var sourceTarballSha256: String
    public var sourceTarballSize: UInt64
    public var unixnuForkUrl: String
    public var unixnuCommit: String
    public var kernelArgs: String
    public var requiresLocalFirmwarePins: [String]

    enum CodingKeys: String, CodingKey {
        case repoUrl = "repo_url"
        case ref
        case commit
        case sourceTarballAsset = "source_tarball_asset"
        case sourceTarballSha256 = "source_tarball_sha256"
        case sourceTarballSize = "source_tarball_size"
        case unixnuForkUrl = "unixnu_fork_url"
        case unixnuCommit = "unixnu_commit"
        case kernelArgs = "kernel_args"
        case requiresLocalFirmwarePins = "requires_local_firmware_pins"
    }

    public init(
        repoUrl: String = "",
        ref: String = "",
        commit: String = "",
        sourceTarballAsset: String,
        sourceTarballSha256: String,
        sourceTarballSize: UInt64,
        unixnuForkUrl: String = "",
        unixnuCommit: String = "",
        kernelArgs: String = "",
        requiresLocalFirmwarePins: [String] = []
    ) {
        self.repoUrl = repoUrl
        self.ref = ref
        self.commit = commit
        self.sourceTarballAsset = sourceTarballAsset
        self.sourceTarballSha256 = sourceTarballSha256
        self.sourceTarballSize = sourceTarballSize
        self.unixnuForkUrl = unixnuForkUrl
        self.unixnuCommit = unixnuCommit
        self.kernelArgs = kernelArgs
        self.requiresLocalFirmwarePins = requiresLocalFirmwarePins
    }
}

public struct OPDLocalBuilderCheck: Codable, Equatable, Sendable {
    public var ready: Bool
    public var detail: String
    public var remediation: String

    public init(ready: Bool, detail: String = "", remediation: String = "") {
        self.ready = ready
        self.detail = detail
        self.remediation = remediation
    }

    public static let offlinePackageHint = OPDL10n.s(en: "Create an .opdpkg file on a computer and drag it to Software Update for offline installation.", zh: "请改用离线包更新：在电脑上生成 .opdpkg 文件，再拖进「系统更新」页安装。")

    /// Without developer tools /usr/bin/python3 is only a stub that offers to install them, so it must not be run.
    public static func developerToolsMissing(fileExists: (String) -> Bool) -> OPDLocalBuilderCheck? {
        // The last one is the directory chosen with xcode-select, such as an Xcode under another name.
        let tools = ["/Library/Developer/CommandLineTools/usr/bin/python3", "/Applications/Xcode.app",
                     "/var/db/xcode_select_link/usr/bin/python3"]
        guard !tools.contains(where: fileExists) else { return nil }
        return OPDLocalBuilderCheck(ready: false, detail: OPDL10n.s(en: "Developer tools are missing. This tablet can’t build the selected version locally.", zh: "本机没有安装开发工具，无法在平板上编译这个版本。"),
                                    remediation: offlinePackageHint)
    }
}

public struct OPDOtaManifest: Codable, Equatable, Sendable {
    public var schemaVersion: Int
    public var otaMode: String?
    public var release: String
    public var channel: String
    public var publishedAt: String
    public var gitSha: String
    public var abiEpoch: Int
    public var breakingLevel: String
    public var minUpdaterVersion: String
    public var minEfiVersion: String
    public var requiredRootVrootSha256: String
    public var requiredRootContentSha256: String?
    public var requiredFirmware: [OPDOtaFirmwareRequirement]
    public var kernelArgs: String
    public var changelogMd: String
    public var components: [OPDOtaComponent]
    public var companions: [OPDOtaCompanion]
    public var sourceBuild: OPDOtaSourceBuild?

    enum CodingKeys: String, CodingKey {
        case schemaVersion = "schema_version"
        case otaMode = "ota_mode"
        case release
        case channel
        case publishedAt = "published_at"
        case gitSha = "git_sha"
        case abiEpoch = "abi_epoch"
        case breakingLevel = "breaking_level"
        case minUpdaterVersion = "min_updater_version"
        case minEfiVersion = "min_efi_version"
        case requiredRootVrootSha256 = "required_root_vroot_sha256"
        case requiredRootContentSha256 = "required_root_content_sha256"
        case requiredFirmware = "required_firmware"
        case kernelArgs = "kernel_args"
        case changelogMd = "changelog_md"
        case components
        case companions
        case sourceBuild = "source_build"
    }

    public init(
        schemaVersion: Int = 1,
        otaMode: String? = nil,
        release: String,
        channel: String = "stable",
        publishedAt: String = "",
        gitSha: String = "",
        abiEpoch: Int = 1,
        breakingLevel: String = "none",
        minUpdaterVersion: String = "1.0.0",
        minEfiVersion: String = "",
        requiredRootVrootSha256: String = "",
        requiredRootContentSha256: String? = nil,
        requiredFirmware: [OPDOtaFirmwareRequirement] = [],
        kernelArgs: String = "",
        changelogMd: String = "",
        components: [OPDOtaComponent] = [],
        companions: [OPDOtaCompanion] = [],
        sourceBuild: OPDOtaSourceBuild? = nil
    ) {
        self.schemaVersion = schemaVersion
        self.otaMode = otaMode
        self.release = release
        self.channel = channel
        self.publishedAt = publishedAt
        self.gitSha = gitSha
        self.abiEpoch = abiEpoch
        self.breakingLevel = breakingLevel
        self.minUpdaterVersion = minUpdaterVersion
        self.minEfiVersion = minEfiVersion
        self.requiredRootVrootSha256 = requiredRootVrootSha256
        self.requiredRootContentSha256 = requiredRootContentSha256
        self.requiredFirmware = requiredFirmware
        self.kernelArgs = kernelArgs
        self.changelogMd = changelogMd
        self.components = components
        self.companions = companions
        self.sourceBuild = sourceBuild
    }

    /// Kernel build info can use an abbreviated commit while the release carries the full hash.
    func matchesRevision(_ revision: String) -> Bool {
        let a = revision.lowercased(), b = gitSha.lowercased()
        guard [a, b].allSatisfy({ (8...40).contains($0.utf8.count) && $0.allSatisfy(\.isHexDigit) }) else { return false }
        return a.hasPrefix(b) || b.hasPrefix(a)
    }

    func hasUpdate(for build: OPDBuildInfo, diff: OPDDiffPlan, installedCompanionHashes: [String: String]) -> Bool {
        if build.release != "unknown" {
            // An older release is never an update, although its revision differs as well. "unknown" names no revision.
            let order = OPDSemVer.compare(release, build.release)
            return order > 0 || (order == 0 && !gitSha.isEmpty && gitSha != "unknown" && !matchesRevision(build.git))
        }

        // "unknown" has no version ordering. A signed release may still differ
        // by source revision or by an independently repackaged component.
        let target = gitSha.isEmpty || gitSha == "unknown" ? (sourceBuild?.commit ?? "") : gitSha
        if !target.isEmpty && target != "unknown" && !build.git.hasPrefix(target) && !target.hasPrefix(build.git) {
            return true
        }
        // The planner always downloads source. Neither that nor a required
        // re-download of an identical companion proves a change.
        return diff.items.contains { item in
            guard item.action == "download" else { return false }
            return item.kind == "component" ||
                (item.kind == "companion" && installedCompanionHashes[item.id]?.lowercased() != item.sha256)
        }
    }
}

public struct OPDBuildInfo: Codable, Equatable, Sendable {
    public var release: String
    public var git: String
    public var abi: String
    public var boot: String
    public var vroot: String
    public var vrootContent: String
    public var espFound: Bool
    public var espRw: Bool
    public var raw: String

    enum CodingKeys: String, CodingKey {
        case release, git, abi, boot, vroot, vrootContent, espFound, espRw, raw
    }

    public init(
        release: String = "unknown",
        git: String = "unknown",
        abi: String = "v1",
        boot: String = "ramdisk",
        vroot: String = "none",
        vrootContent: String = "none",
        espFound: Bool = false,
        espRw: Bool = false,
        raw: String = ""
    ) {
        self.release = release
        self.git = git
        self.abi = abi
        self.boot = boot
        self.vroot = vroot
        self.vrootContent = vrootContent
        self.espFound = espFound
        self.espRw = espRw
        self.raw = raw
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.release = try c.decodeIfPresent(String.self, forKey: .release) ?? "unknown"
        self.git = try c.decodeIfPresent(String.self, forKey: .git) ?? "unknown"
        self.abi = try c.decodeIfPresent(String.self, forKey: .abi) ?? "v1"
        self.boot = try c.decodeIfPresent(String.self, forKey: .boot) ?? "ramdisk"
        self.vroot = try c.decodeIfPresent(String.self, forKey: .vroot) ?? "none"
        self.vrootContent = try c.decodeIfPresent(String.self, forKey: .vrootContent) ?? "none"
        self.espFound = try c.decodeIfPresent(Bool.self, forKey: .espFound) ?? false
        self.espRw = try c.decodeIfPresent(Bool.self, forKey: .espRw) ?? false
        self.raw = try c.decodeIfPresent(String.self, forKey: .raw) ?? ""
    }

    public static func parse(_ raw: String) -> OPDBuildInfo {
        var info = OPDBuildInfo(raw: raw)
        let tokens = raw.split(whereSeparator: { $0.isWhitespace })
        for tok in tokens {
            let parts = tok.split(separator: "=", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let k = String(parts[0])
            let v = String(parts[1])
            switch k {
            case "release":       info.release = v
            case "git":           info.git = v
            case "sha":           if info.git == "unknown" { info.git = v }
            case "abi":           info.abi = v
            case "boot":          info.boot = v
            case "vroot":         info.vroot = v
            case "vroot_content": info.vrootContent = v
            case "esp_found":     info.espFound = (v == "1")
            case "esp_rw":        info.espRw = (v == "1")
            default: break
            }
        }
        return info
    }
}

public struct OPDBootGuardInfo: Codable, Equatable, Sendable {
    public var sdamOk: Bool
    public var state: String
    public var slot: String
    public var pending: Bool
    public var fails: Int
    public var tripped: Bool
    public var confirmed: Bool
    public var raw: String

    public init(
        sdamOk: Bool = false,
        state: String = "empty",
        slot: String = "none",
        pending: Bool = false,
        fails: Int = 0,
        tripped: Bool = false,
        confirmed: Bool = false,
        raw: String = ""
    ) {
        self.sdamOk = sdamOk
        self.state = state
        self.slot = slot
        self.pending = pending
        self.fails = fails
        self.tripped = tripped
        self.confirmed = confirmed
        self.raw = raw
    }

    public static func parse(_ raw: String) -> OPDBootGuardInfo {
        var info = OPDBootGuardInfo(raw: raw)
        for tok in raw.split(whereSeparator: { $0.isWhitespace }) {
            let parts = tok.split(separator: "=", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let k = String(parts[0])
            let v = String(parts[1])
            switch k {
            case "sdam":      info.sdamOk = (v == "1")
            case "state":     info.state = v
            case "slot":      info.slot = v
            case "pending":   info.pending = (v == "1")
            case "fails":     info.fails = Int(v) ?? 0
            case "tripped":   info.tripped = (v == "1")
            case "confirmed": info.confirmed = (v == "1")
            default: break
            }
        }
        return info
    }
}

public enum OPDBlockerCode: String, Codable, Sendable {
    case ramdiskBoot = "ramdisk_boot"
    case espNotFound = "esp_not_found"
    case schemaUnsupported = "schema_unsupported"
    case abiEpochMismatch = "abi_epoch_mismatch"
    case updaterTooOld = "updater_too_old"
    case efiVersionTooOld = "efi_version_too_old"
    case rootVrootMismatch = "root_vroot_mismatch"
    case missingFirmware = "missing_firmware"
    case breakingLevelUnsupported = "breaking_level_unsupported"
    case invalidSignature = "invalid_signature"
    case noNextCanaryConfirmed = "no_next_canary_confirmed"
    case builderNotReady = "builder_not_ready"
}

public struct OPDGateBlocker: Codable, Equatable, Sendable, Identifiable {
    public var id: String { "\(code.rawValue):\(title)" }
    public var code: OPDBlockerCode
    public var title: String
    public var detail: String
    public var remediation: String

    public init(code: OPDBlockerCode, title: String, detail: String, remediation: String) {
        self.code = code
        self.title = title
        self.detail = detail
        self.remediation = remediation
    }
}

public struct OPDDiffPlanItem: Codable, Equatable, Sendable, Identifiable {
    public var id: String
    public var kind: String // "component" | "companion"
    public var assetName: String
    public var espRelpath: String
    public var size: UInt64
    public var sha256: String
    public var action: String // "download" | "reuse_local" | "skip_installed"

    public init(id: String, kind: String, assetName: String, espRelpath: String, size: UInt64, sha256: String, action: String) {
        self.id = id
        self.kind = kind
        self.assetName = assetName
        self.espRelpath = espRelpath
        self.size = size
        self.sha256 = sha256
        self.action = action
    }
}

public struct OPDDiffPlan: Codable, Equatable, Sendable {
    public var items: [OPDDiffPlanItem]
    public var totalBytes: UInt64
    public var downloadBytes: UInt64
    public var reusedBytes: UInt64
    public var skippedCount: Int

    public init(items: [OPDDiffPlanItem], totalBytes: UInt64, downloadBytes: UInt64, reusedBytes: UInt64, skippedCount: Int) {
        self.items = items
        self.totalBytes = totalBytes
        self.downloadBytes = downloadBytes
        self.reusedBytes = reusedBytes
        self.skippedCount = skippedCount
    }
}

public struct OPDPendingCommitRecord: Codable, Equatable, Sendable {
    public var release: String
    public var gitSha: String
    public var stagedAt: String
    public var pendingDir: String
    public var companions: [OPDOtaCompanion]
    /// `kern.bootsessionuuid` of the boot that staged the update. Nil when unknown, as in state files without the field.
    public var stagedBootSession: String?

    public init(
        release: String,
        gitSha: String,
        stagedAt: String,
        pendingDir: String,
        companions: [OPDOtaCompanion],
        stagedBootSession: String? = nil
    ) {
        self.release = release
        self.gitSha = gitSha
        self.stagedAt = stagedAt
        self.pendingDir = pendingDir
        self.companions = companions
        self.stagedBootSession = stagedBootSession
    }
}

public struct OPDRollbackRecord: Codable, Equatable, Sendable {
    public var failedRelease: String
    public var failedGitSha: String
    public var detectedAt: String
    public var fails: Int
    public var tripped: Bool
    public var reason: String

    public init(failedRelease: String, failedGitSha: String, detectedAt: String, fails: Int, tripped: Bool, reason: String) {
        self.failedRelease = failedRelease
        self.failedGitSha = failedGitSha
        self.detectedAt = detectedAt
        self.fails = fails
        self.tripped = tripped
        self.reason = reason
    }
}

public struct OPDUpdaterPersistentState: Codable, Equatable, Sendable {
    public var pendingCommit: OPDPendingCommitRecord?
    public var lastRollback: OPDRollbackRecord?
    public var lastCommittedRelease: String?
    public var lastCommittedGitSha: String?
    public var installedCompanionSha256: [String: String]
    /// `kern.bootsessionuuid` of the boot that last wrote to the next slot. Nil when unknown, as in state files without the field.
    public var nextWrittenBootSession: String?
    /// Keys of every boot argument a release staged by this updater set. On the next update they count as the release's,
    /// so arguments a newer release drops go away while the ones the user added stay. Nil in state files without the field.
    public var managedBootArgKeys: [String]?

    public init(
        pendingCommit: OPDPendingCommitRecord? = nil,
        lastRollback: OPDRollbackRecord? = nil,
        lastCommittedRelease: String? = nil,
        lastCommittedGitSha: String? = nil,
        installedCompanionSha256: [String: String] = [:]
    ) {
        self.pendingCommit = pendingCommit
        self.lastRollback = lastRollback
        self.lastCommittedRelease = lastCommittedRelease
        self.lastCommittedGitSha = lastCommittedGitSha
        self.installedCompanionSha256 = installedCompanionSha256
    }
}

public struct OPDUpdaterStatus: Codable, Equatable, Sendable {
    public var updaterVersion: String
    public var daemonReachable: Bool
    public var buildInfo: OPDBuildInfo
    public var bootGuard: OPDBootGuardInfo
    public var efiVersion: String
    public var currentSlot: String // "stable" | "next" | "ramdisk" | "unknown"
    public var defaultEntry: String
    public var fallbackEntry: String
    public var maxFailures: Int
    public var espDevice: String
    public var canPromoteStable: Bool
    public var pendingCommit: OPDPendingCommitRecord?
    public var lastRollback: OPDRollbackRecord?
    public var installedComponentSha256: [String: String]
    /// Effective startup entry, including the choice inside the startup-disk picker.
    public var startEntry: String?

    public init(
        updaterVersion: String = OPDUpdaterConstants.updaterVersion,
        daemonReachable: Bool = false,
        buildInfo: OPDBuildInfo = OPDBuildInfo(),
        bootGuard: OPDBootGuardInfo = OPDBootGuardInfo(),
        efiVersion: String = "",
        currentSlot: String = "unknown",
        defaultEntry: String = "",
        fallbackEntry: String = "",
        maxFailures: Int = 0,
        espDevice: String = "",
        canPromoteStable: Bool = false,
        pendingCommit: OPDPendingCommitRecord? = nil,
        lastRollback: OPDRollbackRecord? = nil,
        installedComponentSha256: [String: String] = [:]
    ) {
        self.updaterVersion = updaterVersion
        self.daemonReachable = daemonReachable
        self.buildInfo = buildInfo
        self.bootGuard = bootGuard
        self.efiVersion = efiVersion
        self.currentSlot = currentSlot
        self.defaultEntry = defaultEntry
        self.fallbackEntry = fallbackEntry
        self.maxFailures = maxFailures
        self.espDevice = espDevice
        self.canPromoteStable = canPromoteStable
        self.pendingCommit = pendingCommit
        self.lastRollback = lastRollback
        self.installedComponentSha256 = installedComponentSha256
    }
}

public struct OPDCheckResult: Codable, Equatable, Sendable {
    public var source: String // "github_releases" | "local_opdpkg" | "local_bootimg"
    public var releaseTag: String
    public var signatureVerified: Bool
    public var updateAvailable: Bool
    public var canInstall: Bool
    public var manifest: OPDOtaManifest
    public var blockers: [OPDGateBlocker]
    public var diffPlan: OPDDiffPlan
    public var assetUrls: [String: String]
    /// Present only when the service found eligible kits and matching installation receipts.
    public var repairCompanionIDs: [String]?

    public func canRepairCompanions(on status: OPDUpdaterStatus) -> Bool {
        let build = status.buildInfo
        let boot = status.bootGuard
        let fields = Set(boot.raw.split(whereSeparator: { $0.isWhitespace }))
        let stable = (boot.state == "valid" && boot.slot == "stable") || (boot.state == "empty" && boot.slot == "none")
        let slots = build.raw.split(whereSeparator: { $0.isWhitespace }).filter { $0.hasPrefix("slot=") }
        guard source == "github_releases", signatureVerified, !updateAvailable,
              manifest.channel == "stable", releaseTag == manifest.release, manifest.release == build.release,
              let version = OPDSemVer.parse(manifest.release), version.prerelease == nil,
              !manifest.companions.isEmpty, manifest.companions.allSatisfy({ $0.teamId == OPDUpdaterConstants.expectedTeamID }),
              blockers.allSatisfy({ $0.code == .builderNotReady }),
              build.boot == "esp", build.espFound, status.currentSlot == "stable", slots.allSatisfy({ $0 == "slot=stable" }),
              (status.startEntry ?? status.defaultEntry) == "macos-stable", status.pendingCommit == nil,
              boot.sdamOk, stable, !boot.pending, !boot.tripped, boot.fails == 0,
              boot.state == "empty" || boot.confirmed,
              fields.contains("state=" + boot.state), fields.contains("slot=" + boot.slot),
              fields.contains("pending=0"), fields.contains("tripped=0"), fields.contains("fails=0"),
              manifest.matchesRevision(build.git) else { return false }
        return true
    }

    public init(
        source: String,
        releaseTag: String,
        signatureVerified: Bool,
        updateAvailable: Bool,
        canInstall: Bool,
        manifest: OPDOtaManifest,
        blockers: [OPDGateBlocker],
        diffPlan: OPDDiffPlan,
        assetUrls: [String: String] = [:]
    ) {
        self.source = source
        self.releaseTag = releaseTag
        self.signatureVerified = signatureVerified
        self.updateAvailable = updateAvailable
        self.canInstall = canInstall
        self.manifest = manifest
        self.blockers = blockers
        self.diffPlan = diffPlan
        self.assetUrls = assetUrls
    }
}

public struct OPDProgressEvent: Codable, Equatable, Sendable {
    public var type: String
    public var stage: String
    public var message: String
    public var fraction: Double
    public var bytesDone: UInt64
    public var bytesTotal: UInt64

    public init(stage: String, message: String, fraction: Double, bytesDone: UInt64 = 0, bytesTotal: UInt64 = 0) {
        self.type = "progress"
        self.stage = stage
        self.message = message
        self.fraction = min(max(fraction, 0.0), 1.0)
        self.bytesDone = bytesDone
        self.bytesTotal = bytesTotal
    }
}

public struct OPDCommandEnvelope<T: Codable>: Codable {
    public var ok: Bool
    public var command: String
    public var data: T?
    public var error: String?
    public var detail: String?

    public init(ok: Bool, command: String, data: T? = nil, error: String? = nil, detail: String? = nil) {
        self.ok = ok
        self.command = command
        self.data = data
        self.error = error
        self.detail = detail
    }
}

// MARK: - Cryptography (Native Apple CryptoKit Ed25519 + SHA-256)

public enum OPDOtaCrypto {
    public static func hexToData(_ hex: String) -> Data? {
        let clean = hex.trimmingCharacters(in: .whitespacesAndNewlines)
        guard clean.count % 2 == 0, !clean.isEmpty else { return nil }
        var out = Data()
        out.reserveCapacity(clean.count / 2)
        var idx = clean.startIndex
        while idx < clean.endIndex {
            let next = clean.index(idx, offsetBy: 2)
            guard let byte = UInt8(clean[idx..<next], radix: 16) else { return nil }
            out.append(byte)
            idx = next
        }
        return out
    }

    public static func dataToHex(_ data: Data) -> String {
        data.map { String(format: "%02x", $0) }.joined()
    }

    public static func decodeSignature(_ raw: Data) -> Data? {
        if raw.count == 64 { return raw }
        if let str = String(data: raw, encoding: .utf8) {
            let trimmed = str.trimmingCharacters(in: .whitespacesAndNewlines)
            if trimmed.count == 128, let hex = hexToData(trimmed), hex.count == 64 {
                return hex
            }
            if let b64 = Data(base64Encoded: trimmed, options: .ignoreUnknownCharacters), b64.count == 64 {
                return b64
            }
        }
        return nil
    }

    public static func verifyEd25519(
        manifestData: Data,
        signatureData: Data,
        publicKeyHex: String = OPDUpdaterConstants.defaultPublicKeyHex
    ) -> Bool {
        guard let keyData = hexToData(publicKeyHex), keyData.count == 32,
              let sig = decodeSignature(signatureData), sig.count == 64 else {
            return false
        }
        guard let pubKey = try? Curve25519.Signing.PublicKey(rawRepresentation: keyData) else {
            return false
        }
        return pubKey.isValidSignature(sig, for: manifestData)
    }

    public static func sha256Hex(data: Data) -> String {
        let digest = SHA256.hash(data: data)
        return digest.map { String(format: "%02x", $0) }.joined()
    }

    public static func sha256Hex(fileURL: URL) throws -> String {
        let fh = try FileHandle(forReadingFrom: fileURL)
        defer { try? fh.close() }
        var hasher = SHA256()
        // The daemon's threads drain no autorelease pool of their own, so each chunk would stay until the process ends.
        while try autoreleasepool(invoking: {
            let chunk = try fh.read(upToCount: 1 << 20) ?? Data()
            hasher.update(data: chunk)
            return !chunk.isEmpty
        }) {}
        let digest = hasher.finalize()
        return digest.map { String(format: "%02x", $0) }.joined()
    }
}

// MARK: - Canonical VerifiedRoot Content Digest (VROOTC01)

public enum OPDVrootBundle {
    public static let maxPolicies = 16
    public static let headerBytes = 160
    public static let signatureBytes = 384
    public static let signedHeaderBytes = headerBytes + signatureBytes // 544 B
    public static let contentPrefixBytes = 120
    public static let blockBytes: UInt64 = 4096
    public static let volumeUuidOffset = 40
    public static let volumeUuidBytes = 16

    /// Computes canonical VROOTC01 SHA-256 over a serialized VROOTB01 bundle (`kernel.macho.vroot`),
    /// excluding per-installation RSA-3072 `key_sha256`, `generation`, and `signature`.
    /// Must match `Opd2515RootPoliciesProto.h` and `prepare_runtime_inputs.py` byte-for-byte.
    public static func contentSha256Hex(bundleData: Data) -> String? {
        return bundleData.withUnsafeBytes { raw -> String? in
            let n = raw.count
            guard n >= 32 else { return nil }
            let buf = raw.bindMemory(to: UInt8.self)

            func read32Le(_ off: Int) -> UInt32 {
                UInt32(buf[off]) |
                (UInt32(buf[off + 1]) << 8) |
                (UInt32(buf[off + 2]) << 16) |
                (UInt32(buf[off + 3]) << 24)
            }
            func read64Le(_ off: Int) -> UInt64 {
                var v: UInt64 = 0
                for i in 0..<8 { v |= UInt64(buf[off + i]) << UInt64(i * 8) }
                return v
            }
            func matchesMagic(_ off: Int, _ expected: [UInt8]) -> Bool {
                for i in 0..<expected.count {
                    if buf[off + i] != expected[i] { return false }
                }
                return true
            }

            let bundleMagic: [UInt8] = [0x56, 0x52, 0x4f, 0x4f, 0x54, 0x42, 0x30, 0x31] // "VROOTB01"
            let policyMagic: [UInt8] = [0x56, 0x52, 0x4f, 0x4f, 0x54, 0x30, 0x31, 0x00] // "VROOT01\0"
            guard matchesMagic(0, bundleMagic),
                  read64Le(8) == 1,
                  read64Le(24) == UInt64(n) else {
                return nil
            }
            let count64 = read64Le(16)
            guard count64 >= 1, count64 <= UInt64(maxPolicies) else { return nil }
            let count = Int(count64)
            let tableEnd = 32 + count * 16
            guard tableEnd <= n else { return nil }

            var entries: [(uuid: Data, prefix: Data)] = []
            entries.reserveCapacity(count)
            var cursor = tableEnd
            for i in 0..<count {
                let off64 = read64Le(32 + i * 16)
                let sz64 = read64Le(40 + i * 16)
                guard off64 == UInt64(cursor),
                      sz64 >= UInt64(signedHeaderBytes),
                      sz64 <= UInt64(n - cursor) else {
                    return nil
                }
                let p = cursor
                guard matchesMagic(p, policyMagic),
                      read32Le(p + 8) == 1,
                      read32Le(p + 12) == UInt32(headerBytes),
                      read32Le(p + 16) == UInt32(blockBytes),
                      read32Le(p + 20) == 0 else {
                    return nil
                }
                let imageBytes = read64Le(p + 24)
                let blocks = read64Le(p + 32)
                guard imageBytes > 0 else { return nil }
                let expectedBlocks = (imageBytes / blockBytes) + (imageBytes % blockBytes != 0 ? 1 : 0)
                guard blocks == expectedBlocks else { return nil }
                if sz64 != UInt64(signedHeaderBytes) {
                    let maxFullBlocks = (UInt64.max - UInt64(signedHeaderBytes)) / 32
                    guard blocks <= maxFullBlocks, sz64 == UInt64(signedHeaderBytes) + blocks * 32 else {
                        return nil
                    }
                }
                let prefix = Data(bytes: raw.baseAddress!.advanced(by: p), count: contentPrefixBytes)
                let uuid = Data(bytes: raw.baseAddress!.advanced(by: p + volumeUuidOffset), count: volumeUuidBytes)
                entries.append((uuid: uuid, prefix: prefix))
                cursor += Int(sz64)
            }
            guard cursor == n else { return nil }

            entries.sort { $0.uuid.lexicographicallyPrecedes($1.uuid) }
            for i in 1..<entries.count {
                if entries[i - 1].uuid == entries[i].uuid { return nil }
            }

            var hasher = SHA256()
            hasher.update(data: Data("VROOTC01".utf8))
            var countLe = UInt32(count).littleEndian
            withUnsafeBytes(of: &countLe) { hasher.update(bufferPointer: $0) }
            for e in entries {
                hasher.update(data: e.prefix)
            }
            let digest = hasher.finalize()
            return digest.map { String(format: "%02x", $0) }.joined()
        }
    }

    public static func contentSha256Hex(fileURL: URL) -> String? {
        guard let attrs = try? FileManager.default.attributesOfItem(atPath: fileURL.path),
              let sz = (attrs[.size] as? NSNumber)?.uint64Value,
              sz >= 32, sz <= 128 * 1024 * 1024,
              let data = try? Data(contentsOf: fileURL) else {
            return nil
        }
        return contentSha256Hex(bundleData: data)
    }
}

// MARK: - SemVer & Version Comparison

public enum OPDSemVer {
    public struct Parsed: Comparable, Equatable {
        public let major: Int
        public let minor: Int
        public let patch: Int
        public let prerelease: String?

        public static func < (lhs: Parsed, rhs: Parsed) -> Bool {
            if lhs.major != rhs.major { return lhs.major < rhs.major }
            if lhs.minor != rhs.minor { return lhs.minor < rhs.minor }
            if lhs.patch != rhs.patch { return lhs.patch < rhs.patch }
            switch (lhs.prerelease, rhs.prerelease) {
            case (nil, nil): return false
            case (nil, .some): return false
            case (.some, nil): return true
            case (.some(let a), .some(let b)): return a.localizedStandardCompare(b) == .orderedAscending
            }
        }
    }

    public static func parse(_ raw: String) -> Parsed? {
        var s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.hasPrefix("v") || s.hasPrefix("V") {
            s.removeFirst()
        }
        let mainAndPre = s.split(separator: "-", maxSplits: 1)
        guard let head = mainAndPre.first else { return nil }   // "", "v", "-"
        let nums = head.split(separator: ".")
        guard !nums.isEmpty, let maj = Int(nums[0]) else { return nil }
        let min = nums.count > 1 ? (Int(nums[1]) ?? 0) : 0
        let pat = nums.count > 2 ? (Int(nums[2]) ?? 0) : 0
        let pre = mainAndPre.count > 1 ? String(mainAndPre[1]) : nil
        return Parsed(major: maj, minor: min, patch: pat, prerelease: pre)
    }

    /// Returns -1 if a < b, 0 if a == b, +1 if a > b.
    public static func compare(_ a: String, _ b: String) -> Int {
        if let pa = parse(a), let pb = parse(b) {
            if pa < pb { return -1 }
            if pb < pa { return 1 }
            return 0
        }
        let ord = a.localizedStandardCompare(b)
        switch ord {
        case .orderedAscending: return -1
        case .orderedDescending: return 1
        case .orderedSame: return 0
        }
    }
}

// MARK: - Breaking-Change Hard Gates

public enum OPDBreakingGate {
    public static func efiSatisfies(current: String, required: String) -> Bool {
        let req = required.trimmingCharacters(in: .whitespacesAndNewlines)
        if req.isEmpty { return true }
        let cur = current.trimmingCharacters(in: .whitespacesAndNewlines)
        if cur.isEmpty { return false }
        if cur == req { return true }
        // Support comma-separated capability tags like "0x3d,0x3e-74ed59f" or semver
        if let pCur = OPDSemVer.parse(cur), let pReq = OPDSemVer.parse(req) {
            return pCur >= pReq
        }
        return cur.contains(req)
    }

    public static func evaluate(
        manifest: OPDOtaManifest,
        buildInfo: OPDBuildInfo,
        efiVersion: String,
        updaterVersion: String = OPDUpdaterConstants.updaterVersion,
        currentAbiEpoch: Int = OPDUpdaterConstants.currentAbiEpoch,
        firmwareVerifier: (OPDOtaFirmwareRequirement) -> (exists: Bool, shaMatches: Bool),
        allowRamdiskCheckOnly: Bool = false,
        builderVerifier: ((OPDOtaSourceBuild) -> OPDLocalBuilderCheck)? = nil,
        ossOnly: Bool = false,
        rootContentDigestProvider: (() -> String?)? = nil
    ) -> [OPDGateBlocker] {
        var blockers: [OPDGateBlocker] = []

        if manifest.schemaVersion < 1 || manifest.schemaVersion > OPDUpdaterConstants.supportedSchemaVersion {
            blockers.append(OPDGateBlocker(
                code: .schemaUnsupported,
                title: OPDL10n.s(en: "Incompatible manifest protocol version (schema v\(manifest.schemaVersion))", zh: "清单协议版本不兼容 (schema v\(manifest.schemaVersion))"),
                detail: OPDL10n.s(en: "The current updater only supports schema_version 1..\(OPDUpdaterConstants.supportedSchemaVersion).", zh: "当前更新器仅支持 schema_version 1..\(OPDUpdaterConstants.supportedSchemaVersion)。"),
                remediation: OPDL10n.s(en: "Please upgrade OPPO Pad Control Center and opd-updater to the latest version first.", zh: "请先升级 OPPO Pad 控制中心与 opd-updater 至最新版本。")
            ))
        }

        if manifest.abiEpoch != currentAbiEpoch {
            blockers.append(OPDGateBlocker(
                code: .abiEpochMismatch,
                title: OPDL10n.s(en: "Kernel/user mode ABI generation mismatch (epoch \(manifest.abiEpoch) ≠ \(currentAbiEpoch))", zh: "内核/用户态 ABI 世代不匹配 (epoch \(manifest.abiEpoch) ≠ \(currentAbiEpoch))"),
                detail: OPDL10n.s(en: "The target version contains cross-generation ABI changes and cannot be directly switched in-place via incremental OTA.", zh: "目标版本包含跨代 ABI 变更，不可通过增量 OTA 直接原地切换。"),
                remediation: OPDL10n.s(en: "Please follow the upgrade guide to completely flash the boot and system image through the computer.", zh: "请按升级指南通过电脑端完整刷入引导与系统镜像。")
            ))
        }

        if OPDSemVer.compare(updaterVersion, manifest.minUpdaterVersion) < 0 {
            blockers.append(OPDGateBlocker(
                code: .updaterTooOld,
                title: OPDL10n.s(en: "The updater version is too low (requires >= \(manifest.minUpdaterVersion))", zh: "更新器版本过低 (需 >= \(manifest.minUpdaterVersion))"),
                detail: OPDL10n.s(en: "The current opd-updater is v\(updaterVersion) and cannot safely handle the target version format.", zh: "当前 opd-updater 为 v\(updaterVersion)，无法安全处理目标版本格式。"),
                remediation: OPDL10n.s(en: "Please install the new version of OPPO Pad Control Center (including opd-updater) and try again.", zh: "请先安装新版 OPPO Pad 控制中心（含 opd-updater）后再试。")
            ))
        }

        let isCompanionOnlyOss = (manifest.otaMode == "oss_only" && manifest.sourceBuild == nil && manifest.components.isEmpty)
        let skipEspGates = allowRamdiskCheckOnly || isCompanionOnlyOss || (ossOnly && (buildInfo.boot != "esp" || !buildInfo.espFound))
        if !skipEspGates {
            if buildInfo.boot != "esp" {
                blockers.append(OPDGateBlocker(
                    code: .ramdiskBoot,
                    title: OPDL10n.s(en: "Currently booted from fastboot RAMDisk while connected to a computer", zh: "当前为电脑联机 RAMDisk 启动"),
                    detail: OPDL10n.s(en: "The system is currently running from a fastboot boot ramdisk and is not booting offline from a physical p17 unixnu_esp.", zh: "系统当前通过 fastboot boot 内存盘运行，并非从物理 p17 unixnu_esp 脱线启动。"),
                    remediation: OPDL10n.s(en: "Please unplug the data cable and reboot into the offline dual system (p17 unixnu_esp) before performing the computer-free OTA update.", zh: "请拔掉数据线并重启进入脱线双系统（p17 unixnu_esp）后再执行免电脑 OTA 更新。")
                ))
            }
            if !buildInfo.espFound {
                blockers.append(OPDGateBlocker(
                    code: .espNotFound,
                    title: OPDL10n.s(en: "Controlled p17 unixnu_esp partition not detected", zh: "未检测到受控 p17 unixnu_esp 分区"),
                    detail: OPDL10n.s(en: "Kernel boot does not pass LUN0 unixnu_esp (requires 0700 Basic Data + 256MiB..1GiB + FAT32).", zh: "内核启动未校验通过 LUN0 unixnu_esp（需 0700 Basic Data + 256MiB..1GiB + FAT32）。"),
                    remediation: OPDL10n.s(en: "Please refer to docs/DUALBOOT_GUIDE.md first to create and initialize the p17 unixnu_esp dual-slot partition.", zh: "请先参照 docs/DUALBOOT_GUIDE.md 创建并初始化 p17 unixnu_esp 双槽分区。")
                ))
            }
        }

        if !skipEspGates && !efiSatisfies(current: efiVersion, required: manifest.minEfiVersion) {
            blockers.append(OPDGateBlocker(
                code: .efiVersionTooOld,
                title: OPDL10n.s(en: "UEFI / efisp boot version is too low (requires \(manifest.minEfiVersion))", zh: "UEFI / efisp 引导版本过低 (需 \(manifest.minEfiVersion))"),
                detail: OPDL10n.s(en: "The currently detected boot version is \(efiVersion.isEmpty ? "Unknown" : efiVersion).", zh: "当前检测到的引导版本为「\(efiVersion.isEmpty ? "未知" : efiVersion)」。"),
                remediation: OPDL10n.s(en: "Please update efisp / UniXNU.efi according to docs/UPGRADE_GUIDE.md before performing OTA.", zh: "请先按 docs/UPGRADE_GUIDE.md 更新 efisp / UniXNU.efi 后再进行 OTA。")
            ))
        }

        func normalizedDigest(_ s: String?) -> String {
            let t = (s ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            return (t.isEmpty || t == "none") ? "" : t
        }

        let explicitReqContent = normalizedDigest(manifest.requiredRootContentSha256)
        let reqVroot = normalizedDigest(manifest.requiredRootVrootSha256)
        // Legacy v0.5.0/v0.5.1 manifests omitted required_root_content_sha256; map ONLY the known
        // maintainer-signed 26C5035r VROOTB01 bundle hash to its proven VROOTC01 content digest.
        let mappedLegacyReqContent = (explicitReqContent.isEmpty && reqVroot == OPDUpdaterConstants.pinnedOfficial26C5035rVrootSha256)
            ? OPDUpdaterConstants.pinned26C5035rRootContentSha256
            : ""
        let reqContent = !explicitReqContent.isEmpty ? explicitReqContent : mappedLegacyReqContent
        if !ossOnly && (!reqContent.isEmpty || !reqVroot.isEmpty) {
            let curVroot = normalizedDigest(buildInfo.vroot)
            var liveContent = normalizedDigest(buildInfo.vrootContent)
            if liveContent.isEmpty, let provider = rootContentDigestProvider {
                liveContent = normalizedDigest(provider())
            }

            if !reqContent.isEmpty {
                // Prefer canonical content digest (VROOTC01): immune to per-installation RSA-3072 owner keys.
                let contentMatches = !liveContent.isEmpty && liveContent == reqContent
                let legacyExactMatches = liveContent.isEmpty && !reqVroot.isEmpty && !curVroot.isEmpty && curVroot == reqVroot
                if !contentMatches && !legacyExactMatches {
                    if liveContent.isEmpty && !curVroot.isEmpty {
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: OPDL10n.s(en: "Unable to read this device's p16 root disk content digest (vroot_content)", zh: "未能读取本机 p16 根盘内容摘要 (vroot_content)"),
                            detail: OPDL10n.s(en: "This update requires the p16 root disk content digest (vroot_content) to be \(String(reqContent.prefix(16)))…, but the current older kernel does not report vroot_content and this read-only check could not mount p17 to verify the active slot's .vroot (local signature fingerprint: \(String(curVroot.prefix(16)))…).", zh: "此更新要求 p16 根盘内容摘要 (vroot_content) 为 \(String(reqContent.prefix(16)))…，但当前旧版内核未上报 vroot_content，且本次只读检查未能挂载 p17 校验当前槽位 .vroot（本机签名指纹为 \(String(curVroot.prefix(16)))…）。"),
                            remediation: OPDL10n.s(en: "No need to reflash the p16 root disk! First click 'Upgrade Daemon' above to upgrade/connect the root background service opd-updaterd (or run sudo opd-updater check in Terminal) and try again.", zh: "无需重刷 p16 根盘！请先点击上方「一键升级守护进程」升级/连接 root 后台服务 opd-updaterd（或在终端运行 sudo opd-updater check）后再重试。")
                        ))
                    } else {
                        let detail: String
                        if liveContent.isEmpty {
                            detail = OPDL10n.s(en: "This update requires the p16 root disk content digest (vroot_content) to be \(String(reqContent.prefix(16)))…, but the current kernel does not provide vroot_content and the active slot's .vroot could not be verified from p17.", zh: "此更新要求 p16 根盘内容摘要 (vroot_content) 为 \(String(reqContent.prefix(16)))…，但当前内核未提供 vroot_content 且未能从 p17 校验当前槽位 .vroot。")
                        } else {
                            detail = OPDL10n.s(en: "This update requires the p16 root disk content digest (vroot_content) to be \(String(reqContent.prefix(16)))…, but this device is \(String(liveContent.prefix(16)))… (independent of the local RSA-3072 signing key; the p16 root disk image content differs).", zh: "此更新要求 p16 根盘内容摘要 (vroot_content) 为 \(String(reqContent.prefix(16)))…，当前设备为 \(String(liveContent.prefix(16)))…（与本机 RSA-3072 签名密钥无关，说明 p16 根盘镜像内容不同）。")
                        }
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: OPDL10n.s(en: "p16 root disk (VerifiedRoot) content version mismatch", zh: "p16 根盘 (VerifiedRoot) 内容版本不匹配"),
                            detail: detail,
                            remediation: OPDL10n.s(en: "Changes involve the first 20 GiB root disk image of p16; OTA is strictly prohibited from writing p16; please use a computer to flash the new root disk according to the installation guide.", zh: "涉及 p16 前 20 GiB 根盘镜像变更，OTA 严禁写 p16；请使用电脑端按安装指南刷入新版根盘。")
                        ))
                    }
                }
            } else {
                // Unknown legacy manifest without required_root_content_sha256: keep strict check, but clearly
                // distinguish local owner-key signature identity mismatch from an actual p16 content mismatch.
                if curVroot.isEmpty || curVroot != reqVroot {
                    if !liveContent.isEmpty && liveContent == OPDUpdaterConstants.pinned26C5035rRootContentSha256 {
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: OPDL10n.s(en: "Legacy release manifest only pins the official signature fingerprint (vroot)", zh: "旧版发布清单仅锁定官方签名指纹 (vroot)"),
                            detail: OPDL10n.s(en: "The current p16 root disk content digest (vroot_content=\(String(liveContent.prefix(16)))…) matches the macOS 27.3 (26C5035r) baseline, but this legacy manifest does not provide required_root_content_sha256 and only compares the signed vroot=\(String(reqVroot.prefix(16)))… (this device's self-signed fingerprint is \(curVroot.isEmpty ? "Unknown" : String(curVroot.prefix(16)) + "…")).", zh: "当前 p16 根盘内容摘要 (vroot_content=\(String(liveContent.prefix(16)))…) 与 macOS 27.3 (26C5035r) 基线一致，但该旧版清单未提供 required_root_content_sha256，仅比对签名后的 vroot=\(String(reqVroot.prefix(16)))…（本机自签为 \(curVroot.isEmpty ? "未知" : String(curVroot.prefix(16)) + "…")）。"),
                            remediation: OPDL10n.s(en: "No need to reflash the p16 root disk! Please upgrade to a newer Release containing required_root_content_sha256, or use a locally built image from a computer and upgrade via offline import.", zh: "无需重刷 p16 根盘！请升级至包含 required_root_content_sha256 的新版 Release，或使用电脑端本地构建镜像经离线导入升级。")
                        ))
                    } else {
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: OPDL10n.s(en: "p16 root disk (VerifiedRoot) version mismatch", zh: "p16 根盘 (VerifiedRoot) 版本不匹配"),
                            detail: OPDL10n.s(en: "This update requires the root disk vroot fingerprint to be \(String(reqVroot.prefix(16)))…, currently it is \(curVroot.isEmpty ? "Unknown" : String(curVroot.prefix(16)) + "…").", zh: "此更新要求根盘 vroot 指纹为 \(String(reqVroot.prefix(16)))…，当前为 \(curVroot.isEmpty ? "未知" : String(curVroot.prefix(16)) + "…")。"),
                            remediation: OPDL10n.s(en: "Changes involve the first 20 GiB root disk image of p16; OTA is strictly prohibited from writing p16; please use a computer to flash the new root disk according to the installation guide.", zh: "涉及 p16 前 20 GiB 根盘镜像变更，OTA 严禁写 p16；请使用电脑端按安装指南刷入新版根盘。")
                        ))
                    }
                }
            }
        }

        if manifest.breakingLevel == OPDBreakingLevel.rootVroot.rawValue && reqVroot.isEmpty && reqContent.isEmpty {
            blockers.append(OPDGateBlocker(
                code: .breakingLevelUnsupported,
                title: OPDL10n.s(en: "Target version is marked as a destructive root-disk upgrade (root_vroot)", zh: "目标版本标记为根盘破坏性升级 (root_vroot)"),
                detail: OPDL10n.s(en: "The p16 root disk image needs to be manually verified and updated, and cannot be automatically written by computer-free OTA.", zh: "需人工核验并更新 p16 根盘镜像，不能由免电脑 OTA 自动写入。"),
                remediation: OPDL10n.s(en: "Please check the Release Notes of this version and follow the computer upgrade steps.", zh: "请查看该版本 Release Notes，按电脑端升级步骤操作。")
            ))
        }

        for fw in manifest.requiredFirmware {
            let check = firmwareVerifier(fw)
            if !check.exists || !check.shaMatches {
                let why = check.exists ? OPDL10n.s(en: "SHA-256 checksum inconsistent", zh: "SHA-256 校验不一致") : OPDL10n.s(en: "Local files are missing", zh: "本地文件缺失")
                blockers.append(OPDGateBlocker(
                    code: .missingFirmware,
                    title: OPDL10n.s(en: "Missing original firmware: \(fw.label)", zh: "缺少原厂固件：\(fw.label)"),
                    detail: "\(fw.path)（\(why)）。",
                    remediation: OPDL10n.s(en: "Please follow docs/FIRST_TIME_INSTALL.md first to extract the original firmware from Android and place it in the corresponding path.", zh: "请先按 docs/FIRST_TIME_INSTALL.md 从本机 Android 提取原厂固件并放置到对应路径。")
                ))
            }
        }

        if !ossOnly, let sb = manifest.sourceBuild, let verifyBuilder = builderVerifier {
            let bCheck = verifyBuilder(sb)
            if !bCheck.ready {
                blockers.append(OPDGateBlocker(
                    code: .builderNotReady,
                    title: OPDL10n.s(en: "Native compliance build environment is not ready yet", zh: "本机合规构建环境尚未就绪"),
                    detail: bCheck.detail.isEmpty ? OPDL10n.s(en: "This version uses open-source code to build the OTA natively and incrementally; the local workspace must be initialized first.", zh: "本版本采用开源源码本机增量编译 OTA，需先初始化本机工作区。") : bCheck.detail,
                    remediation: bCheck.remediation.isEmpty
                        ? OPDLocalBuilderCheck.offlinePackageHint
                        : bCheck.remediation
                ))
            }
        }

        return blockers
    }
}

// MARK: - Component-Level Differential Planner

public enum OPDDiffPlanner {
    public static func plan(
        manifest: OPDOtaManifest,
        installedEspHashes: [String: String],
        installedCompanionHashes: [String: String],
        ossOnly: Bool = false,
        includeComponents: Bool = true
    ) -> OPDDiffPlan {
        var items: [OPDDiffPlanItem] = []
        var total: UInt64 = 0
        var download: UInt64 = 0
        var reused: UInt64 = 0
        var skipped = 0

        if !ossOnly, let sb = manifest.sourceBuild, !sb.sourceTarballAsset.isEmpty {
            total &+= sb.sourceTarballSize
            download &+= sb.sourceTarballSize
            items.append(OPDDiffPlanItem(
                id: "source-tarball",
                kind: "source",
                assetName: sb.sourceTarballAsset,
                espRelpath: "builder/src",
                size: sb.sourceTarballSize,
                sha256: sb.sourceTarballSha256.lowercased(),
                action: "download"
            ))
        }

        if includeComponents {
            for comp in manifest.components {
                total &+= comp.size
                let want = comp.sha256.lowercased()
                // Check if current `next` or `stable` slot on ESP already has an identical copy.
                let nextHash = installedEspHashes[comp.espRelpath]?.lowercased()
                let stableHash = installedEspHashes[comp.stableRelpath]?.lowercased()
                if nextHash == want || stableHash == want {
                    reused &+= comp.size
                    skipped += 1
                    items.append(OPDDiffPlanItem(
                        id: comp.id,
                        kind: "component",
                        assetName: comp.assetName,
                        espRelpath: comp.espRelpath,
                        size: comp.size,
                        sha256: want,
                        action: "reuse_local"
                    ))
                } else {
                    download &+= comp.size
                    items.append(OPDDiffPlanItem(
                        id: comp.id,
                        kind: "component",
                        assetName: comp.assetName,
                        espRelpath: comp.espRelpath,
                        size: comp.size,
                        sha256: want,
                        action: "download"
                    ))
                }
            }
        }

        for app in manifest.companions {
            total &+= app.size
            let want = app.sha256.lowercased()
            let cur = installedCompanionHashes[app.id]?.lowercased()
            if cur == want && (ossOnly || manifest.sourceBuild == nil || app.id != "OPDCamera") {
                reused &+= app.size
                skipped += 1
                items.append(OPDDiffPlanItem(
                    id: app.id,
                    kind: "companion",
                    assetName: app.assetName,
                    espRelpath: app.installPath,
                    size: app.size,
                    sha256: want,
                    action: "skip_installed"
                ))
            } else {
                download &+= app.size
                items.append(OPDDiffPlanItem(
                    id: app.id,
                    kind: "companion",
                    assetName: app.assetName,
                    espRelpath: app.installPath,
                    size: app.size,
                    sha256: want,
                    action: "download"
                ))
            }
        }

        return OPDDiffPlan(
            items: items,
            totalBytes: total,
            downloadBytes: download,
            reusedBytes: reused,
            skippedCount: skipped
        )
    }
}

// MARK: - Dual-Slot unixnu.toml Safe Surgical Patcher

public enum OPDUnixnuTomlError: Error, LocalizedError, Equatable {
    case missingBootSection
    case missingEntry(String)
    case missingArgsLine(String)
    case nonPlainBootArgs
    case dataReset
    case bootArgsTooLong(Int)

    public var errorDescription: String? {
        switch self {
        case .bootArgsTooLong(let n):
            return "Boot arguments take \(n) bytes. This board allows at most \(OPDUnixnuToml.maxBootArgsBytes) bytes."
        case .nonPlainBootArgs: return "Expected plain, unescaped XNU boot arguments for upgrade"
        case .dataReset: return "Refusing data-reset during upgrade: it can erase SHNGDATA. Use a non-install image."
        case .missingBootSection: return "unixnu.toml missing [boot] section"
        case .missingEntry(let id): return "unixnu.toml missing [[entry]] with id = \"\(id)\""
        case .missingArgsLine(let id): return "unixnu.toml entry \"\(id)\" missing args = \"...\""
        }
    }
}

public struct OPDParsedUnixnuToml: Equatable, Sendable {
    public var defaultEntry: String = ""
    public var fallbackEntry: String = ""
    public var maxFailures: Int = 0
    public var bootGuardPlatform: String = ""
    public var entryArgs: [String: String] = [:]
    public var entryPaths: [String: String] = [:]
    public var entryTypes: [String: String] = [:]
    /// Entry ids in file order.
    public var entryOrder: [String] = []

    /// The `[boot] default` entry when it is the startup-disk picker (`Picker/UniXNUPicker.efi`, an efi entry), else "".
    public var pickerDefaultEntry: String {
        guard entryTypes[defaultEntry] == "efi", let path = entryPaths[defaultEntry] else { return "" }
        let name = path.split(whereSeparator: { $0 == "/" || $0 == "\\" }).last.map { $0.lowercased() } ?? ""
        return name == "unixnupicker.efi" ? defaultEntry : ""
    }

    /// The entry that boots when nobody chooses one. With the picker as `[boot] default`, that is the picker's `default=`
    /// argument, else the first xnu entry that is not the fallback (UniXNU's PickerOptions()); otherwise `[boot] default`.
    public var startEntry: String {
        let picker = pickerDefaultEntry
        if picker.isEmpty { return defaultEntry }
        for token in (entryArgs[picker] ?? "").split(whereSeparator: { $0 == " " || $0 == "\t" }) where token.hasPrefix("default=") {
            return String(token.dropFirst("default=".count))
        }
        return entryOrder.first { entryTypes[$0] == "xnu" && $0 != fallbackEntry } ?? fallbackEntry
    }
}

public enum OPDUnixnuToml {
    /// Keys of boot arguments that earlier releases set and the current board.toml no longer has: armcpu-diagnostics
    /// (v0.2.5) and ca-free-wakeup (up to v0.5.2). They count as the release's, so an update removes them. vmm-hide, which
    /// v0.2.5 also set, is not one of them: an explicit vmm-hide=... is how a user replaces the built-in list.
    /// tests/test_prepare_esp_upgrade.py keeps this list equal to the one in scripts/prepare_esp_upgrade.py and apart
    /// from board.toml.
    public static let retiredBootArgKeys: Set<String> = ["armcpu-diagnostics", "ca-free-wakeup"]
    /// The board reserves space in DarwinBoot's command-line buffer for the loader.
    public static let maxBootArgsBytes = 1000

    /// "key=value" and "-flag" tokens are told apart by what comes before "=".
    public static func bootArgKey(_ token: Substring) -> Substring {
        token.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false).first ?? token
    }

    /// The release's boot arguments, followed by the ones the user added to `current`, in their order. A token of
    /// `current` is the user's when its key is neither in `release`, nor in `managedKeys` (keys that earlier releases
    /// installed by this updater set), nor in retiredBootArgKeys. `data-reset` is never carried over.
    public static func mergeBootArgs(current: String, release: String, managedKeys: Set<String> = []) throws -> String {
        try validateUpgradeArgs(release)
        let releaseTokens = release.split(whereSeparator: { $0 == " " || $0 == "\t" })
        var ours = managedKeys.union(retiredBootArgKeys)
        ours.insert("data-reset")
        for t in releaseTokens { ours.insert(String(bootArgKey(t))) }
        let userTokens = current.split(whereSeparator: { $0 == " " || $0 == "\t" })
            .filter { !ours.contains(String(bootArgKey($0))) }
        if userTokens.isEmpty { return release }
        let merged = ([release] + userTokens.map(String.init)).joined(separator: " ")
        try validateUpgradeArgs(merged)
        return merged
    }

    /// The arguments for the next slot: the release's, with what the user added to the entry that starts now (startEntry
    /// when it is an xnu entry, else the next one).
    public static func stageNextArgs(_ existing: String, release: String, managedKeys: Set<String> = []) throws -> String {
        let parsed = parse(existing)
        let start = parsed.startEntry
        let fromStart = (parsed.entryTypes[start] ?? "xnu") == "xnu" ? parsed.entryArgs[start] : nil
        let current = fromStart ?? parsed.entryArgs["macos-next"] ?? ""
        return try mergeBootArgs(current: current, release: release, managedKeys: managedKeys)
    }

    static func validateUpgradeArgs(_ args: String) throws {
        let bytes = args.utf8.count
        if bytes > maxBootArgsBytes { throw OPDUnixnuTomlError.bootArgsTooLong(bytes) }
        // UniXNU emits plain tokens but decodes TOML escapes before boot.
        let invalid = CharacterSet(charactersIn: "\"\\\0").union(.newlines)
        guard args.rangeOfCharacter(from: invalid) == nil else { throw OPDUnixnuTomlError.nonPlainBootArgs }
        // RamBlock discards Data for 1 and 2. XNU accepts bare keys and alternate radices.
        for token in args.components(separatedBy: .whitespaces) where token != "data-reset=0" {
            if token == "data-reset" || token.hasPrefix("data-reset=") {
                throw OPDUnixnuTomlError.dataReset
            }
        }
    }

    private static func unquote(_ raw: String) -> String {
        let s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.count >= 2 && s.hasPrefix("\"") && s.hasSuffix("\"") {
            return String(s.dropFirst().dropLast())
        }
        return s
    }

    private static func splitKeyVal(_ line: String) -> (String, String)? {
        let s = line.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.isEmpty || s.hasPrefix("#") || s.hasPrefix("[") { return nil }
        guard let eq = s.firstIndex(of: "=") else { return nil }
        let k = s[..<eq].trimmingCharacters(in: .whitespaces)
        let v = s[s.index(after: eq)...].trimmingCharacters(in: .whitespaces)
        return (k, v)
    }

    public static func parse(_ text: String) -> OPDParsedUnixnuToml {
        var res = OPDParsedUnixnuToml()
        var section = ""
        var curEntryId = ""
        var curArgs: String? = nil
        var curPath: String? = nil

        var curType: String? = nil

        func flushEntry() {
            if !curEntryId.isEmpty {
                if let a = curArgs { res.entryArgs[curEntryId] = a }
                if let p = curPath { res.entryPaths[curEntryId] = p }
                if let t = curType { res.entryTypes[curEntryId] = t }
                res.entryOrder.append(curEntryId)
            }
            curEntryId = ""
            curArgs = nil
            curPath = nil
            curType = nil
        }

        for rawLine in text.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline) {
            let s = rawLine.trimmingCharacters(in: .whitespaces)
            if s.hasPrefix("[") {
                if section == "[[entry]]" { flushEntry() }
                section = s
                continue
            }
            guard let (k, v) = splitKeyVal(s) else { continue }
            if section == "[boot]" {
                switch k {
                case "default":             res.defaultEntry = unquote(v)
                case "fallback":            res.fallbackEntry = unquote(v)
                case "max_failures":        res.maxFailures = Int(v) ?? 0
                case "boot_guard_platform": res.bootGuardPlatform = unquote(v)
                default: break
                }
            } else if section == "[[entry]]" {
                switch k {
                case "id":   curEntryId = unquote(v)
                case "args": curArgs = unquote(v)
                case "path": curPath = unquote(v)
                case "type": curType = unquote(v)
                default: break
                }
            }
        }
        if section == "[[entry]]" { flushEntry() }
        return res
    }

    /// The picker's arguments with `default=<entry>` first and every other `default=` removed.
    public static func pickerArgs(_ current: String, defaultEntry: String) -> String {
        let rest = current.split(whereSeparator: { $0 == " " || $0 == "\t" })
            .filter { !$0.hasPrefix("default=") }.map(String.init)
        return (["default=\(defaultEntry)"] + rest).joined(separator: " ")
    }

    /// Updates `[boot]` (`default`, enforcing `fallback = "macos-stable"` & `max_failures = 2`)
    /// and optionally updates ONLY `args = "..."` for `targetEntryId`.
    /// When `[boot] default` is the startup-disk picker (pickerDefaultEntry), `[boot] default` stays the picker and
    /// `defaultEntry` goes into the picker entry's `default=` argument instead, which is what the picker boots.
    /// Leaves every other `[[entry]]` (including `macos-stable` during stage-next) untouched.
    public static func patch(
        _ existing: String,
        defaultEntry: String,
        targetEntryId: String? = nil,
        newArgs: String? = nil,
        fallbackEntry: String = "macos-stable",
        maxFailures: Int = 2,
        bootGuardPlatform: String = "qcom-sm8845"
    ) throws -> String {
        if let newArgs { try validateUpgradeArgs(newArgs) }
        let eol = existing.contains("\r\n") ? "\r\n" : "\n"
        let rawLines = existing.components(separatedBy: eol)
        var out: [String] = []
        out.reserveCapacity(rawLines.count + 5)

        var inBoot = false
        var sawBoot = false
        var wroteDefault = false
        var wroteFallback = false
        var wroteMaxFail = false
        var wroteBgPlatform = bootGuardPlatform.isEmpty

        var inEntry = false
        var matchedTarget = false
        var sawTargetEntry = (targetEntryId == nil)
        var replacedArgs = (targetEntryId == nil || newArgs == nil)

        let pickerId = parse(existing).pickerDefaultEntry
        var entryIsPicker = false
        var entryIdIndex: Int? = nil
        var entryArgsIndex: Int? = nil

        // Called at the end of each [[entry]] block: puts defaultEntry into the picker's default= argument.
        func finishEntry() {
            defer { entryIsPicker = false; entryIdIndex = nil; entryArgsIndex = nil }
            guard entryIsPicker else { return }
            if let i = entryArgsIndex, let (_, v) = splitKeyVal(out[i]) {
                let indent = String(out[i].prefix(while: { $0 == " " || $0 == "\t" }))
                out[i] = indent + "args = \"\(pickerArgs(unquote(v), defaultEntry: defaultEntry))\""
            } else if let i = entryIdIndex {
                let indent = String(out[i].prefix(while: { $0 == " " || $0 == "\t" }))
                out.insert(indent + "args = \"\(pickerArgs("", defaultEntry: defaultEntry))\"", at: i + 1)
            }
        }

        func flushBootKeys() {
            if !wroteDefault {
                out.append("default = \"\(defaultEntry)\"")
                wroteDefault = true
            }
            if !wroteFallback {
                out.append("fallback = \"\(fallbackEntry)\"")
                wroteFallback = true
            }
            if !wroteMaxFail {
                out.append("max_failures = \(maxFailures)")
                wroteMaxFail = true
            }
            if !wroteBgPlatform {
                out.append("boot_guard_platform = \"\(bootGuardPlatform)\"")
                wroteBgPlatform = true
            }
        }

        for line in rawLines {
            let s = line.trimmingCharacters(in: .whitespaces)
            if s.hasPrefix("[") {
                if inBoot { flushBootKeys() }
                if inEntry { finishEntry() }
                inBoot = (s == "[boot]")
                if inBoot { sawBoot = true }
                inEntry = (s == "[[entry]]")
                matchedTarget = false
                out.append(line)
                continue
            }

            if inBoot, let (k, _) = splitKeyVal(s) {
                switch k {
                case "default":
                    out.append(pickerId.isEmpty ? "default = \"\(defaultEntry)\"" : line)
                    wroteDefault = true
                    continue
                case "fallback":
                    out.append("fallback = \"\(fallbackEntry)\"")
                    wroteFallback = true
                    continue
                case "max_failures":
                    out.append("max_failures = \(maxFailures)")
                    wroteMaxFail = true
                    continue
                case "boot_guard_platform":
                    if !bootGuardPlatform.isEmpty {
                        out.append("boot_guard_platform = \"\(bootGuardPlatform)\"")
                        wroteBgPlatform = true
                        continue
                    }
                default:
                    break
                }
            }

            if inEntry, !pickerId.isEmpty, let (k, v) = splitKeyVal(s) {
                if k == "id" {
                    entryIsPicker = (unquote(v) == pickerId)
                    entryIdIndex = out.count
                } else if k == "args" {
                    entryArgsIndex = out.count
                }
            }

            if inEntry, let wantId = targetEntryId, let (k, v) = splitKeyVal(s) {
                if k == "id" && unquote(v) == wantId {
                    matchedTarget = true
                    sawTargetEntry = true
                    out.append(line)
                    continue
                }
                if matchedTarget && k == "args", let argsVal = newArgs, !replacedArgs {
                    out.append("args = \"\(argsVal)\"")
                    replacedArgs = true
                    continue
                }
            }

            out.append(line)
        }

        if inBoot { flushBootKeys() }
        if inEntry { finishEntry() }
        if !sawBoot { throw OPDUnixnuTomlError.missingBootSection }
        if let wantId = targetEntryId {
            if !sawTargetEntry { throw OPDUnixnuTomlError.missingEntry(wantId) }
            if newArgs != nil && !replacedArgs { throw OPDUnixnuTomlError.missingArgsLine(wantId) }
        }
        return out.joined(separator: eol)
    }

    public static func patchForStageNext(_ existing: String, nextArgs: String) throws -> String {
        try patch(existing, defaultEntry: "macos-next", targetEntryId: "macos-next", newArgs: nextArgs)
    }

    public static func patchForPromoteStable(_ existing: String, stableArgs: String) throws -> String {
        try patch(existing, defaultEntry: "macos-stable", targetEntryId: "macos-stable", newArgs: stableArgs)
    }

    public static func patchForRollback(_ existing: String) throws -> String {
        try patch(existing, defaultEntry: "macos-stable", targetEntryId: nil, newArgs: nil)
    }
}

// MARK: - Deferred Two-Stage Companion Commit State Machine

public enum OPDCommitDecision: Equatable, Sendable {
    case noPending
    case commitNow
    case deferUntilTargetBoot
    case recordRollbackAndKeepOld(reason: String)

    public static func evaluate(
        pending: OPDPendingCommitRecord?,
        buildInfo: OPDBuildInfo,
        bootGuard: OPDBootGuardInfo,
        bootSession: String? = nil
    ) -> OPDCommitDecision {
        guard let p = pending else { return .noPending }
        let releaseMatch = !p.release.isEmpty && buildInfo.release == p.release
        let gitMatch = p.gitSha.isEmpty || buildInfo.git.hasPrefix(p.gitSha) || p.gitSha.hasPrefix(buildInfo.git)
        if releaseMatch && gitMatch {
            return .commitNow
        }
        // Until the tablet restarts, Boot Guard describes a boot that came before the staged kernel.
        if let staged = p.stagedBootSession, !staged.isEmpty, staged == bootSession {
            return .deferUntilTargetBoot
        }
        if bootGuard.tripped {
            return .recordRollbackAndKeepOld(
                reason: OPDL10n.s(en: "New kernel \(p.release) failed to boot \(bootGuard.fails) consecutive times; Boot Guard automatically rolled back to the stable slot and kept the previous companion suite.", zh: "新内核 \(p.release) 连续启动失败 \(bootGuard.fails) 次，Boot Guard 已自动回退至稳定槽位，旧版随行套件已保留。")
            )
        }
        if bootGuard.slot == "stable" && !bootGuard.pending {
            return .recordRollbackAndKeepOld(
                reason: OPDL10n.s(en: "Currently rolled back to the stable slot (\(buildInfo.release)); the target kernel \(p.release) was not selected, and the previous companion kit was kept.", zh: "当前已回退至稳定槽位（\(buildInfo.release)），未切换到目标内核 \(p.release)，旧版随行套件已保留。")
            )
        }
        return .deferUntilTargetBoot
    }
}

// MARK: - GitHub Releases Rate-Limit Diagnostics & Direct Download Helpers

public struct OPDGitHubRateLimitInfo: Equatable, Sendable {
    public let statusCode: Int
    public let limit: Int?
    public let remaining: Int?
    public let used: Int?
    public let resetEpoch: TimeInterval?
    public let retryAfterSeconds: Int?
    public let resource: String?
    public let url: String

    public init(
        statusCode: Int,
        limit: Int? = nil,
        remaining: Int? = nil,
        used: Int? = nil,
        resetEpoch: TimeInterval? = nil,
        retryAfterSeconds: Int? = nil,
        resource: String? = nil,
        url: String = ""
    ) {
        self.statusCode = statusCode
        self.limit = limit
        self.remaining = remaining
        self.used = used
        self.resetEpoch = resetEpoch
        self.retryAfterSeconds = retryAfterSeconds
        self.resource = resource
        self.url = url
    }

    public func formattedMessage(nowEpoch: TimeInterval = Date().timeIntervalSince1970) -> String {
        var quotaParts: [String] = []
        if let rem = remaining, let lim = limit {
            quotaParts.append(OPDL10n.s(en: "\(rem) of \(lim) requests remaining", zh: "剩余配额 \(rem)/\(lim)"))
        } else if let rem = remaining {
            quotaParts.append(OPDL10n.s(en: "\(rem) requests remaining", zh: "剩余配额 \(rem)"))
        }
        if let res = resource, !res.isEmpty {
            quotaParts.append("resource=\(res)")
        }
        if let reset = resetEpoch {
            let delta = max(0, Int(ceil(reset - nowEpoch)))
            let mins = max(1, (delta + 59) / 60)
            let fmt = DateFormatter()
            fmt.locale = Locale(identifier: "en_US_POSIX")
            fmt.timeZone = TimeZone(secondsFromGMT: 0)
            fmt.dateFormat = "HH:mm:ss'Z'"
            let utcStr = fmt.string(from: Date(timeIntervalSince1970: reset))
            quotaParts.append(OPDL10n.s(en: "Resets in about \(mins) minutes (\(utcStr) UTC)", zh: "约 \(mins) 分钟后重置（UTC \(utcStr)）"))
        } else if let retryAfter = retryAfterSeconds, retryAfter > 0 {
            quotaParts.append(OPDL10n.s(en: "Try again in \(retryAfter) seconds", zh: "建议等待 \(retryAfter) 秒后重试"))
        }

        let quotaSummary = quotaParts.isEmpty ? "" : OPDL10n.s(
            en: ", \(quotaParts.joined(separator: ", "))",
            zh: "（\(quotaParts.joined(separator: "，"))）")
        return OPDL10n.s(en: "GitHub API rate limit reached (HTTP \(statusCode)\(quotaSummary)).\n", zh: "GitHub API 匿名请求触发限流 HTTP \(statusCode)\(quotaSummary)。可选绕过方式：") +
            OPDL10n.s(en: "1) Set OPD_GITHUB_TOKEN or GITHUB_TOKEN to raise the limit.\n", zh: "1) 设置环境变量 OPD_GITHUB_TOKEN（或 GITHUB_TOKEN）提升限额；") +
            OPDL10n.s(en: "2) Use --release <tag> (for example, --release v0.5.2) to download a release directly.\n", zh: "2) 使用 --release <tag>（如 --release v0.5.2）直连 Release 下载地址跳过 API 查询；") +
            OPDL10n.s(en: "3) Use --local <boot.img|.opdpkg> to update both macOS slots offline.", zh: "3) 使用 --local <boot.img|.opdpkg> 离线写入双槽。")
    }
}

public enum OPDGitHubReleaseHelper {
    public static func apiHeaders(env: [String: String]) -> [String: String] {
        var headers: [String: String] = [
            "Accept": "application/vnd.github+json",
            "X-GitHub-Api-Version": "2022-11-28",
        ]
        let rawToken = env["OPD_GITHUB_TOKEN"] ?? env["GITHUB_TOKEN"] ?? ""
        let token = rawToken.trimmingCharacters(in: .whitespacesAndNewlines)
        if !token.isEmpty {
            headers["Authorization"] = "Bearer \(token)"
        }
        return headers
    }

    public static func parseRateLimit(
        statusCode: Int,
        headers: [String: String],
        body: Data?,
        url: String
    ) -> OPDGitHubRateLimitInfo? {
        guard statusCode == 403 || statusCode == 429 else { return nil }
        var lower: [String: String] = [:]
        lower.reserveCapacity(headers.count)
        for (k, v) in headers {
            lower[k.lowercased()] = v.trimmingCharacters(in: .whitespacesAndNewlines)
        }

        let limit = lower["x-ratelimit-limit"].flatMap(Int.init)
        let remaining = lower["x-ratelimit-remaining"].flatMap(Int.init)
        let used = lower["x-ratelimit-used"].flatMap(Int.init)
        let resetEpoch = lower["x-ratelimit-reset"].flatMap(Double.init)
        let retryAfter = lower["retry-after"].flatMap(Int.init)
        let resource = lower["x-ratelimit-resource"]
        let bodyLower = body.flatMap { String(data: $0, encoding: .utf8) }?.lowercased() ?? ""

        let isRateLimited =
            statusCode == 429 ||
            remaining == 0 ||
            bodyLower.contains("rate limit exceeded") ||
            bodyLower.contains("secondary rate limit")
        guard isRateLimited else { return nil }

        return OPDGitHubRateLimitInfo(
            statusCode: statusCode,
            limit: limit,
            remaining: remaining,
            used: used,
            resetEpoch: resetEpoch,
            retryAfterSeconds: retryAfter,
            resource: resource,
            url: url
        )
    }

    public static func isValidReleaseTag(_ tag: String) -> Bool {
        let trimmed = tag.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, trimmed == tag else { return false }
        if trimmed.contains("..") || trimmed.contains("/") || trimmed.contains("\\") ||
            trimmed.contains("?") || trimmed.contains("#") {
            return false
        }
        for scalar in trimmed.unicodeScalars {
            if CharacterSet.whitespacesAndNewlines.contains(scalar) || CharacterSet.controlCharacters.contains(scalar) {
                return false
            }
        }
        return true
    }

    public static func isValidAssetName(_ name: String) -> Bool {
        guard !name.isEmpty else { return false }
        if name.contains("..") || name.contains("/") || name.contains("\\") ||
            name.contains("?") || name.contains("#") {
            return false
        }
        return true
    }

    public static func directDownloadURL(
        repo: String = OPDUpdaterConstants.githubRepo,
        tag: String,
        assetName: String
    ) -> String? {
        guard isValidReleaseTag(tag), isValidAssetName(assetName) else { return nil }
        guard let encTag = tag.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed),
              let encAsset = assetName.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed) else {
            return nil
        }
        return "https://github.com/\(repo)/releases/download/\(encTag)/\(encAsset)"
    }

    public static func latestReleaseWebURL(repo: String = OPDUpdaterConstants.githubRepo) -> String {
        "https://github.com/\(repo)/releases/latest"
    }

    public static func parseTagFromReleaseWebURL(_ urlString: String) -> String? {
        guard let url = URL(string: urlString),
              let comps = URLComponents(url: url, resolvingAgainstBaseURL: false) else {
            return nil
        }
        let parts = comps.path.split(separator: "/").map(String.init)
        guard parts.count >= 5,
              parts[parts.count - 3] == "releases",
              parts[parts.count - 2] == "tag" else {
            return nil
        }
        let tag = parts[parts.count - 1]
        return isValidReleaseTag(tag) ? tag : nil
    }

    public static func buildDirectAssetURLs(
        repo: String = OPDUpdaterConstants.githubRepo,
        tag: String,
        manifest: OPDOtaManifest
    ) -> [String: String] {
        guard isValidReleaseTag(tag) else { return [:] }
        var urls: [String: String] = [:]
        var names: [String] = ["manifest.json", "manifest.json.sig"]
        names.append(contentsOf: manifest.components.map(\.assetName))
        names.append(contentsOf: manifest.companions.map(\.assetName))
        if let sb = manifest.sourceBuild, !sb.sourceTarballAsset.isEmpty {
            names.append(sb.sourceTarballAsset)
        }
        for name in names {
            if let u = directDownloadURL(repo: repo, tag: tag, assetName: name) {
                urls[name] = u
            }
        }
        return urls
    }
}
