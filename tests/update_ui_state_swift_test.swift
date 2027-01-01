// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C pure Swift unit test for OPDTouchControl "系统更新" UI state machine
// (`OPDUpdateStateCore.swift` + `OPDUpdaterCore.swift`).

import Darwin
import Foundation

private func expect(_ cond: @autoclosure () -> Bool, _ msg: String) {
    if !cond() {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

private func testBannerOrderingAndCanaryPromote() {
    let rb = OPDRollbackRecord(
        failedRelease: "v0.3.3",
        failedGitSha: "deadbeef",
        detectedAt: "2026-12-20T00:00:00Z",
        fails: 2,
        tripped: true,
        reason: "Boot Guard tripped"
    )
    let st = OPDUpdaterStatus(
        buildInfo: OPDBuildInfo(release: "v0.3.3", git: "cafe1234", abi: "v1", boot: "esp", espFound: true),
        bootGuard: OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "next", pending: false, fails: 0, tripped: false, confirmed: true),
        currentSlot: "next",
        defaultEntry: "macos-next",
        fallbackEntry: "macos-stable",
        maxFailures: 2,
        canPromoteStable: true,
        lastRollback: rb
    )
    let snap = OPDUpdateUIStateMachine.deriveSnapshot(status: st, checkResult: nil, phase: .idle)
    expect(snap.banners.count == 2, "must display rollback + canary promote banners (got \(snap.banners.count))")
    if case .autoRollbackDetected(let gotRb) = snap.banners[0] {
        expect(gotRb.failedRelease == "v0.3.3", "orange rollback warning must be first banner")
    } else {
        expect(false, "expected rollback banner first")
    }
    if case .canaryReadyToPromote(let rel, _) = snap.banners[1] {
        expect(rel == "v0.3.3", "canary promote banner must follow")
    } else {
        expect(false, "expected canary promote banner second")
    }
    expect(snap.slotBadgeText.contains("已验稳"), "confirmed next slot badge")
}

private func testPrimaryActionsAndBlockers() {
    let stEsp = OPDUpdaterStatus(
        buildInfo: OPDBuildInfo(release: "v0.3.2", git: "11111111", abi: "v1", boot: "esp", espFound: true),
        currentSlot: "stable",
        defaultEntry: "macos-stable",
        fallbackEntry: "macos-stable",
        maxFailures: 2
    )
    let plan = OPDDiffPlan(items: [], totalBytes: 145_000_000, downloadBytes: 38_000_000, reusedBytes: 107_000_000, skippedCount: 3)
    let manifest = OPDOtaManifest(release: "v0.3.3")

    // 1. Clean online update available
    let resOk = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.3.3",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: true,
        manifest: manifest,
        blockers: [],
        diffPlan: plan
    )
    let snapOk = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resOk, phase: .available)
    expect(snapOk.primaryAction == .installUpdate(release: "v0.3.3", downloadBytes: 38_000_000, isLocal: false),
           "clean check must yield installUpdate action")
    expect(snapOk.diffSummary.contains("已跳过 3 项"), "diff summary must report skipped count")

    // 2. Blocked by ramdisk + missing firmware + efi + root vroot
    let blockers = [
        OPDGateBlocker(code: .ramdiskBoot, title: "RAMDisk", detail: "d", remediation: "r"),
        OPDGateBlocker(code: .missingFirmware, title: "FW", detail: "d", remediation: "r"),
        OPDGateBlocker(code: .efiVersionTooOld, title: "EFI", detail: "d", remediation: "r"),
        OPDGateBlocker(code: .rootVrootMismatch, title: "VRoot", detail: "d", remediation: "r"),
    ]
    let resBlocked = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.3.3",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: false,
        manifest: manifest,
        blockers: blockers,
        diffPlan: plan
    )
    let snapBlk = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resBlocked, phase: .blocked)
    expect(snapBlk.blockerCards.count == 4, "all 4 blocker cards must map cleanly")
    if case .blocked(let why) = snapBlk.primaryAction {
        expect(why == "RAMDisk", "primary action must surface first blocker")
    } else {
        expect(false, "blocked check must produce .blocked action")
    }

    // 3. Staged ready to reboot
    let snapStaged = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resOk, phase: .stagedReadyToReboot(release: "v0.3.3"))
    expect(snapStaged.primaryAction == .rebootToTryCanary(release: "v0.3.3"), "staged state must show reboot CTA")
    expect(snapStaged.banners.contains(where: {
        if case .stagedAwaitingReboot(let r) = $0 { return r == "v0.3.3" }
        return false
    }), "staged awaiting reboot banner")

    // 4. Outdated v1.0.0 daemon banner + ossOnly fallback when source_build blocked by builder_not_ready
    let stOldDaemon = OPDUpdaterStatus(
        updaterVersion: "1.0.0",
        daemonReachable: true,
        buildInfo: OPDBuildInfo(release: "v0.5.0", git: "d5e45ff2", abi: "v1", boot: "esp", espFound: true),
        currentSlot: "stable",
        defaultEntry: "macos-stable",
        fallbackEntry: "macos-stable",
        maxFailures: 2
    )
    let manifestWithComp = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.1",
        companions: [OPDOtaCompanion(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "tc.tar.gz", size: 4_200_000, sha256: "aaaa")]
    )
    let resBuilderBlocked = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.5.1",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: false,
        manifest: manifestWithComp,
        blockers: [OPDGateBlocker(code: .builderNotReady, title: "Builder", detail: "d", remediation: "r")],
        diffPlan: plan
    )
    let snapFallback = OPDUpdateUIStateMachine.deriveSnapshot(status: stOldDaemon, checkResult: resBuilderBlocked, phase: .blocked)
    expect(snapFallback.daemonNeedsUpgrade, "v1.0.0 reachable daemon must trigger daemonNeedsUpgrade")
    expect(snapFallback.banners.contains(where: {
        if case .daemonNeedsUpgrade(let cur, _, _) = $0 { return cur == "1.0.0" }
        return false
    }), "daemonNeedsUpgrade banner must be present")
    expect(snapFallback.canInstallOssOnly && snapFallback.ossOnlyBytes == 4_200_000, "builder_not_ready with signed companions must enable ossOnly fallback")
}

private func testStableCompanionRepair() {
    let build = OPDBuildInfo(release: "v1.2.3", git: "abcd1234", abi: "v1", boot: "esp", espFound: true)
    let boot = "sdam=1 state=valid slot=stable pending=0 fails=0 tripped=0 confirmed=1"
    let st = OPDUpdaterStatus(daemonReachable: true, buildInfo: build, bootGuard: .parse(boot),
                              currentSlot: "stable", defaultEntry: "macos-stable")
    let app = OPDOtaCompanion(id: "OPDTouchControl", bundleId: OPDUpdaterConstants.trustedClientBundleID,
                              installPath: "/Applications/OPDTouchControl.app", assetName: "app.tar.gz", size: 37, sha256: "abcd")
    let manifest = OPDOtaManifest(release: build.release, gitSha: "ABCD1234" + String(repeating: "a", count: 32), companions: [app])
    let plan = OPDDiffPlanner.plan(manifest: manifest, installedEspHashes: [:], installedCompanionHashes: [app.id: app.sha256])
    expect(!manifest.hasUpdate(for: build, diff: plan, installedCompanionHashes: [app.id: app.sha256]), "same abbreviated commit")
    var result = OPDCheckResult(source: "github_releases", releaseTag: build.release, signatureVerified: true,
                                updateAvailable: false, canInstall: true, manifest: manifest, blockers: [], diffPlan: plan)
    func snapshot(_ status: OPDUpdaterStatus, _ phase: OPDUpdatePhase = .upToDate,
                  _ service: OPDUpdateServiceState = .running, channel: OPDOtaChannel = .stable, local: Bool = false) -> OPDUpdateUISnapshot {
        OPDUpdateUIStateMachine.deriveSnapshot(status: status, checkResult: result, phase: phase,
                                               service: service, channel: channel, localPackage: local)
    }
    expect(snapshot(st).repairBytes == nil, "no repair command advertised")
    result.repairCompanionIDs = [app.id]
    expect(snapshot(st).repairBytes == 37 && plan.downloadBytes == 0, "repair downloads a receipted kit")
    expect(snapshot(st, .checking).repairBytes == nil && snapshot(st, .idle).repairBytes == nil, "require a completed check")
    expect(snapshot(st, channel: .prerelease).repairBytes == nil && snapshot(st, local: true).repairBytes == nil, "stable online only")
    for service in [OPDUpdateServiceState.unknown, .busy, .notResponding] {
        expect(snapshot(st, .upToDate, service).repairBytes == nil, "require a running service")
    }
    var old = st
    old.updaterVersion = "2.1.0"
    expect(snapshot(old).repairBytes == nil, "older service")
    old = st
    old.daemonReachable = false
    expect(snapshot(old).repairBytes == nil, "local check cannot verify the service")
    var picker = st
    picker.defaultEntry = "picker"
    picker.startEntry = "macos-stable"
    picker.bootGuard = .parse("sdam=1 state=empty slot=none pending=0 fails=0 tripped=0")
    expect(snapshot(picker).repairBytes == 37, "stable picker default after promotion")
    picker.startEntry = "macos-next"
    expect(snapshot(picker).repairBytes == nil, "different picker destination")
    for raw in ["sdam=1 state=valid slot=stable pending=0 fails=0",
                "sdam=1 state=valid slot=next pending=0 fails=0 tripped=0",
                "sdam=1 state=valid slot=stable pending=1 fails=0 tripped=0"] {
        var invalid = st
        invalid.bootGuard = .parse(raw)
        expect(snapshot(invalid).repairBytes == nil, "incomplete or non-stable evidence")
    }
    result.blockers = [OPDGateBlocker(code: .builderNotReady, title: "", detail: "", remediation: "")]
    result.canInstall = false
    let blocked = snapshot(st, .blocked)
    expect(!blocked.canInstallOssOnly && blocked.repairBytes == 37, "repair never offers a regular write as fallback")
    result.signatureVerified = false
    expect(snapshot(st, .blocked).repairBytes == nil, "unsigned release")
    result.signatureVerified = true
    result.manifest.companions[0].teamId = "OTHER"
    expect(snapshot(st, .blocked).repairBytes == nil, "different team")
}

private func testLocalDropFilteringAndFormatting() {
    expect(OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/opd2515-v0.3.3.opdpkg")), ".opdpkg accepted")
    expect(OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/opd2515-macos-27.3-boot.img.zst")), ".img.zst accepted")
    expect(OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/boot.img")), ".img accepted")
    expect(!OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/readme.txt")), ".txt rejected")
    expect(!OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/foo.dmg")), ".dmg rejected")

    expect(OPDUpdateUIStateMachine.formatBytes(512) == "512 B", "bytes format")
    expect(OPDUpdateUIStateMachine.formatBytes(10 * 1024 * 1024) == "10.0 MiB", "MiB format")
}

private func testNothingPublishedYet() {
    let empty = "GitHub Releases request failed: \(OPDUpdaterConstants.noReleaseErrorPrefix) for channel stable"
    let missing = "GitHub Releases request failed: HTTP 404 for \(OPDUpdaterConstants.githubReleasesAPI)"
    for detail in [empty, missing] {
        if case .noRelease(let text) = OPDUpdateUIStateMachine.phaseForFailedOnlineCheck(detail: detail, channel: .stable) {
            expect(text.contains("还没有"), "says that nothing is published")
        } else {
            expect(false, "nothing published yet must not be shown as a failure: \(detail)")
        }
    }
    for detail in ["GitHub Releases request failed: The Internet connection appears to be offline.",
                   "GitHub Releases request failed: HTTP 404 for https://github.com/x/releases/download/v1/manifest.json",
                   "GitHub Releases request failed: HTTP 500 for \(OPDUpdaterConstants.githubReleasesAPI)"] {
        expect(OPDUpdateUIStateMachine.phaseForFailedOnlineCheck(detail: detail, channel: .stable) == .error(detail),
               "a real failure stays an error: \(detail)")
    }
    expect(OPDUpdateUIStateMachine.progressTitle(stage: "daemon") != OPDUpdateUIStateMachine.progressTitle(stage: "download"),
           "upgrading the service is not described as writing the slot")
    var res = OPDCheckResult(source: "github_releases", releaseTag: "v1", signatureVerified: true, updateAvailable: false,
                             canInstall: false, manifest: OPDOtaManifest(release: "v1"), blockers: [],
                             diffPlan: OPDDiffPlan(items: [], totalBytes: 0, downloadBytes: 0, reusedBytes: 0, skippedCount: 0))
    expect(!OPDUpdateUIStateMachine.releaseTitle(res).contains("发现"), "the installed release is not announced as found")
    res.updateAvailable = true
    expect(OPDUpdateUIStateMachine.releaseTitle(res).contains("发现"), "a new release is")
}

private func testUpdateServiceInstall() {
    expect(OPDUpdateServiceState.of(.answer(Data()), filesInstalled: false) == .running, "an answer means that it runs")
    expect(OPDUpdateServiceState.of(.unreachable, filesInstalled: true) == .notResponding, "installed but silent")
    expect(OPDUpdateServiceState.of(.unreachable, filesInstalled: false) == .notInstalled, "not installed")
    expect(OPDUpdateServiceState.of(.timedOut, filesInstalled: true) == .busy, "a service at work is not broken")
    expect(!OPDUpdateServiceState.busy.isMissing && !OPDUpdateServiceState.busy.takesWrites, "no second write meanwhile")
    expect(OPDUpdateServiceState.running.takesWrites && !OPDUpdateServiceState.notInstalled.takesWrites, "writes need it")
    expect(OPDUpdateUIStateMachine.noAnswerText(.timedOut).contains("不要重启"), "it can still be writing")

    func banners(_ service: OPDUpdateServiceState) -> [OPDUpdateBanner] {
        OPDUpdateUIStateMachine.deriveSnapshot(status: OPDUpdaterStatus(), checkResult: nil, phase: .idle, service: service).banners
    }
    expect(banners(.notInstalled) == [.serviceMissing(installed: false)], "offers to install the service")
    expect(banners(.notResponding) == [.serviceMissing(installed: true)], "offers to install it again")
    expect(banners(.busy).isEmpty, "a service at work is not to be installed again")
    expect(banners(.running).isEmpty && banners(.unknown).isEmpty, "no offer while it runs or before the first answer")
    expect(OPDUpdateUIStateMachine.progressTitle(stage: "daemon-install").contains("安装"), "installing is not called upgrading")
}

/// The client against a socket in a temporary directory.
private func testServiceReplies() {
    let path = NSTemporaryDirectory() + "opdupd-\(getpid()).sock"
    unlink(path)
    defer { unlink(path) }
    func ask() -> OPDUpdateServiceReply { OPDUpdaterDaemonClient.sendStreaming(["cmd": "status"], to: path, timeoutSec: 1) }
    expect(ask() == .unreachable, "no socket")

    let server = socket(AF_UNIX, SOCK_STREAM, 0)
    var addr = sockaddr_un()
    addr.sun_family = sa_family_t(AF_UNIX)
    withUnsafeMutableBytes(of: &addr.sun_path) { $0.copyBytes(from: path.utf8) }
    let bound = withUnsafePointer(to: &addr) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(server, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) }
    }
    expect(bound == 0 && listen(server, 4) == 0, "test socket")
    expect(ask() == .timedOut, "takes the request, but is busy")
    close(accept(server, nil, nil))

    func answer(_ text: String) {
        Thread.detachNewThread {
            let fd = accept(server, nil, nil)
            var buf = [UInt8](repeating: 0, count: 256)
            _ = read(fd, &buf, buf.count)
            _ = write(fd, text, text.utf8.count)
            close(fd)
        }
    }
    answer("{\"ok\":true}\n")
    expect(ask() == .answer(Data("{\"ok\":true}".utf8)), "answers")
    answer("")
    expect(ask() == .unreachable, "stopped before it answered")
    close(server)
    expect(ask() == .unreachable, "the socket outlives the service")
}

private func testRebootPrompt() {
    let prompt = OPDUpdateUIStateMachine.rebootPrompt(release: "v0.5.3")
    expect(prompt.title.hasSuffix("？") && prompt.detail.contains("没有保存的内容会丢失"), "asks and warns about unsaved work")
    expect(prompt.detail.contains("v0.5.3"), "names the version that starts next")
}

@main
struct UpdateUIStateSwiftTestMain {
    static func main() {
        testBannerOrderingAndCanaryPromote()
        testPrimaryActionsAndBlockers()
        testStableCompanionRepair()
        testLocalDropFilteringAndFormatting()
        testNothingPublishedYet()
        testUpdateServiceInstall()
        testServiceReplies()
        testRebootPrompt()
        print("PASS: update_ui_state_swift_test (8/8 suites, including stable companion repair)")
    }
}
