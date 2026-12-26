// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for OPDPanelCore.swift, the pure decisions of the control center.

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, line: UInt = #line) {
    if !cond {
        fputs("FAIL [line \(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
struct PanelCoreSwiftTest {
    static func main() {
        testKernelSwitchPlan()
        testRootOnlySwitch()
        testChargeLimitPct()
        testOrientationHUD()
        testUnlock()
        testAutoLoginBlocked()
        testDisplaySleep()
        testChargeChime()
        if failures > 0 {
            fputs("PANEL CORE TEST FAILED: \(failures)\n", stderr)
            exit(1)
        }
        print("PASS: panel_core_swift_test")
    }

    static func testKernelSwitchPlan() {
        check(opdPlanKernelSwitch(ok: true, error: nil) == .saved, "stored by the service")
        for err in [nil, "unknown_cmd", "bad_request", "power_prefs_save_failed"] as [String?] {
            guard case .writeUntilRestart(let hint) = opdPlanKernelSwitch(ok: false, error: err) else {
                check(false, "\(err ?? "no answer") falls back to a direct write")
                continue
            }
            check(hint.contains("重启后不会保留"), "the hint says that the change is lost at restart")
        }
        for err in ["kernel_unsupported", "unauthorized"] {
            guard case .failed(let msg) = opdPlanKernelSwitch(ok: false, error: err) else {
                check(false, "\(err) is a failure")
                continue
            }
            check(msg.hasPrefix("设置失败"), "failure text")
        }
    }

    static func testRootOnlySwitch() {
        check(opdPlanKernelSwitch(ok: true, error: nil, rootOnly: true) == .saved, "stored by the service")
        for err in [nil, "unknown_cmd", "bad_request", "power_prefs_save_failed", "kernel_unsupported", "unauthorized", "x"] as [String?] {
            guard case .failed(let msg) = opdPlanKernelSwitch(ok: false, error: err, rootOnly: true) else {
                check(false, "\(err ?? "no answer"): the control center cannot write the kernel itself")
                continue
            }
            check(msg.hasPrefix("设置失败"), "failure text")
        }
        check(OPDKernelSwitch.allCases.filter(\.rootOnly) == [.autoRefresh, .wifiAutoRejoin, .gpuRecover], "root-only switches")
        check(opdKernelSwitchState(-1) == nil, "not in this kernel")
        check(opdKernelSwitchState(0) == false && opdKernelSwitchState(1) == true, "off and on")
        check(opdKernelSwitchState(2) == false, "measuring does not lower the rate")

        let reply = #"{"ok":true,"savedSwitches":{"gpuRecover":true,"autoRefresh":false,"later":true}}"#
        let status = try? JSONSerialization.jsonObject(with: Data(reply.utf8)) as? [String: Any]
        check(opdSavedSwitches(status) == [.gpuRecover: true, .autoRefresh: false], "stored switches by name")
        check(opdSavedSwitches(["ok": true]).isEmpty && opdSavedSwitches(nil).isEmpty, "service without the field, no service")
        let waiting = opdShownSwitch(kernelOn: false, savedOn: true)
        check(waiting.on && waiting.note != nil, "stored but not in effect: shown as on, can be turned off")
        for (kernelOn, savedOn) in [(false, nil), (false, false), (true, nil), (true, false), (true, true)] as [(Bool, Bool?)] {
            let shown = opdShownSwitch(kernelOn: kernelOn, savedOn: savedOn)
            check(shown.on == kernelOn && shown.note == nil, "otherwise the kernel's value")
        }
    }

    static func testChargeLimitPct() {
        check(opdChargeLimitPct(shown: 90, kernelOn: false, kernelPct: 80) == 90, "limit off keeps the user's 90 %")
        check(opdChargeLimitPct(shown: 80, kernelOn: true, kernelPct: 70) == 70, "limit on follows the kernel")
        check(opdChargeLimitPct(shown: 80, kernelOn: true, kernelPct: 0) == 80, "out-of-range kernel value ignored")
    }

    static func testOrientationHUD() {
        for lockOnly in [true, false] {
            let off = opdOrientationHUDSubtitle(label: "竖屏", locked: false, autoRotate: false, lockToggleOnly: lockOnly)
            check(off.contains("未开启"), "automatic rotation off is not announced as on")
            let on = opdOrientationHUDSubtitle(label: "竖屏", locked: false, autoRotate: true, lockToggleOnly: lockOnly)
            check(!on.contains("未开启"), "automatic rotation on")
        }
    }

    static func testAutoLoginBlocked() {
        check(!opdAutoLoginBlocked(status: nil), "no answer")
        check(!opdAutoLoginBlocked(status: ["ok": true, "authdbEnabled": true, "pinEnabled": true]),
              "a service that does not report it does not keep automatic login off")
        check(opdAutoLoginBlocked(status: ["ok": true, "autoLoginBlocked": true]), "the PIN screen is in use")
        check(!opdAutoLoginBlocked(status: ["ok": false, "autoLoginBlocked": true]), "a failed answer")
        check(opdAutoLoginBlockedText.contains("FileVault") && opdAutoLoginBlockedText.contains("启用大按钮 PIN / 手势锁屏"),
              "says why and which switch to turn off")
    }

    /// The profiles of IOPMCopyActivePMPreferences as `pmset -g custom` lists them: "Battery Power" and "AC Power" with
    /// "Display Sleep Timer" in minutes, 0 for never.
    static func testChargeChime() {
        check(opdShouldChime(wasAC: 0, isAC: 1, onScreen: true), "plugged in, this session on the screen")
        check(!opdShouldChime(wasAC: 0, isAC: 1, onScreen: false), "the other session plays it")
        check(!opdShouldChime(wasAC: 1, isAC: 1, onScreen: true), "another notification while on the charger")
        check(!opdShouldChime(wasAC: 1, isAC: 0, onScreen: true), "unplugged")
        check(!opdShouldChime(wasAC: -1, isAC: 1, onScreen: true), "nothing known before")
        let reply = #"{"ok":true,"chargeChime":false}"#
        let status = try? JSONSerialization.jsonObject(with: Data(reply.utf8)) as? [String: Any]
        check(!opdChargeChimeOn(status), "switched off in opd-unlockd")
        check(opdChargeChimeOn(["ok": true]) && opdChargeChimeOn(nil), "older service, no service: on")
    }

    static func testDisplaySleep() {
        let prefs: [String: Any] = [
            "Battery Power": ["Display Sleep Timer": NSNumber(value: 2), "System Sleep Timer": NSNumber(value: 1)],
            "AC Power": ["Display Sleep Timer": NSNumber(value: 10)],
        ]
        check(opdDisplaySleep(pmPreferences: prefs) == OPDDisplaySleep(battery: 2, ac: 10), "both power sources")
        check(opdDisplaySleep(pmPreferences: nil) == OPDDisplaySleep(), "nothing read")
        check(opdDisplaySleep(pmPreferences: ["AC Power": ["Display Sleep Timer": NSNumber(value: 0)]]) ==
              OPDDisplaySleep(battery: nil, ac: 0), "a tablet that only knows the adapter")
        for bad: Any in [NSNumber(value: 2.5), NSNumber(value: true), "5", NSNumber(value: -1)] {
            check(opdDisplaySleep(pmPreferences: ["AC Power": ["Display Sleep Timer": bad]]).ac == nil, "not minutes: \(bad)")
        }
        check(opdDisplaySleepText(minutes: 0) == "永不", "never")
        check(opdDisplaySleepText(minutes: 1) == "1 分钟", "one minute")
        check(opdDisplaySleepText(minutes: 60) == "1 小时", "one hour")
        check(opdDisplaySleepText(minutes: 90) == "1 小时 30 分钟", "an hour and a half")
        check(opdDisplaySleepText(minutes: nil) == "读不到", "missing")
        check(opdDisplaySleepSummary(OPDDisplaySleep(battery: 2, ac: 0)) == "使用电池时 2 分钟，接电源时 永不", "summary")
    }

    static func testUnlock() {
        let known: (String) -> Bool = { ["anna", "ben"].contains($0) }
        check(opdUnlockAccount(reported: "macos", vaultPresent: false, exists: known, current: "anna") == "anna",
              "placeholder name without a stored PIN")
        check(opdUnlockAccount(reported: "macos", vaultPresent: true, exists: known, current: "anna") == "anna",
              "stored name from before the account was renamed")
        check(opdUnlockAccount(reported: "ben", vaultPresent: true, exists: known, current: "anna") == "ben",
              "stored account that exists")
        let damaged = opdUnlockErrorText(error: "enable_authdb_failed", detail: "damaged: OPDUnlockPlugin.bundle is incomplete")
        check(damaged.contains("无法修改系统登录设置") && damaged.contains("已损坏"), "the cause is shown")
        check(!damaged.contains("OPDUnlockPlugin"), "the explanation for the log is not")
        check(opdUnlockErrorText(error: "remove_plugin_failed", detail: "some new reason") == "无法移除触控解锁",
              "a cause without a text")
        check(opdUnlockErrorText(error: "vault_missing", detail: nil) == "请先设置 PIN 或手势", "no PIN yet")
        check(opdUnlockErrorText(error: nil, detail: nil).contains("未响应"), "no answer")
        check(opdUnlockErrorText(error: "unknown_cmd", detail: "sync_login_password").contains("版本过旧"), "old service")
        check(opdUnlockErrorText(error: "remove_plugin_failed", detail: "backup_missing: x").contains("备份丢失"), "why it stays")

        let page = { (extra: [String: Any]) in opdTouchUnlockPage(status: extra.merging(["ok": true]) { a, _ in a }) }
        check(page(["pluginInstalled": false, "pluginAvailable": true]) == .notInstalled(canInstall: true), "offered")
        check(page(["pluginInstalled": false, "pluginAvailable": false]) == .notInstalled(canInstall: false), "not packaged")
        check(page(["pluginInstalled": true, "controlCenterTrust": "ok"]) == .installed, "installed")
        check(page([:]) == .installed, "a service that does not report it always has the plugin")
        check(page(["pluginInstalled": true, "controlCenterTrust": "confirm"]) == .confirmControlCenter, "self-built")
        check(page(["pluginInstalled": false, "controlCenterTrust": "mismatch"]) == .otherSigner, "other signer")
        check(!opdTouchUnlockInstalled(status: nil), "no service")
        check(!opdTouchUnlockInstalled(status: ["ok": true, "pluginInstalled": false]), "service without the plugin")

        check(opdAutoLoginState(status: nil) == .unknown && opdAutoLoginState(status: ["ok": false]) == .unknown, "no answer")
        check(opdAutoLoginState(status: ["ok": true, "autoLoginEnabled": false, "autoLoginNextBoot": true]) == .on,
              "off now, but turned on again at the next boot")
        check(opdAutoLoginState(status: ["ok": true, "autoLoginEnabled": false, "autoLoginNextBoot": false]) == .off, "off")
        check(opdAutoLoginState(status: ["ok": true, "autoLoginEnabled": true]) == .on, "an older service")
        check(opdAutoLoginState(status: ["ok": true, "autoLoginNextBoot": false, "autoLoginOldPassword": true]) == .oldPassword,
              "set up with a password that no longer works")
        check(OPDAutoLoginState.oldPassword.switchedOn && !OPDAutoLoginState.off.switchedOn, "the switch can turn it off")
        for touchUnlock in [true, false] {
            check(opdAutoLoginText(.on, touchUnlock: touchUnlock).contains("开机不用密码"), "starts without a password")
            let old = opdAutoLoginText(.oldPassword, touchUnlock: touchUnlock)
            check(!old.contains("不用密码") && old.contains("同步密码"), "says how to bring it up to date")
            for text in [old, opdAutoLoginText(.off, touchUnlock: touchUnlock), opdAutoLoginTurnOffText(touchUnlock: touchUnlock)] {
                check(text.contains("PIN 或手势") == touchUnlock && text.contains("登录密码"), "names the screen shown at boot")
            }
        }
        check(opdUnlockErrorText(error: "turn_off_autologin_failed", detail: "autologin_addon: x").contains("任务"), "why it stays on")

        check(opdPasswordSyncHint(pin: false, pattern: false) == nil, "only the password is asked for")
        for pin in [true, false] {
            let hint = opdPasswordSyncHint(pin: pin, pattern: true) ?? ""
            check(hint.contains("画一遍现在使用的手势") && hint.contains("改手势"), "the pattern has to be drawn again")
            check(hint.contains("PIN") == pin, "the PIN is only mentioned when there is one")
        }
        check(opdPasswordSyncHint(pin: true, pattern: false)?.contains("手势") == false, "no pattern set")

        check(opdPasswordSyncText(autoLogin: true, vault: false) == "已更新自动登录", "no PIN set")
        check(opdPasswordSyncText(autoLogin: false, vault: true).contains("自动登录未打开"), "automatic login is off")
        check(opdPasswordSyncText(autoLogin: false, vault: false).contains("无需更新"), "nothing to update")
    }
}
