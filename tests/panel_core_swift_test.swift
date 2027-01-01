// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for OPDPanelCore.swift, the pure decisions of the control center.

import CoreGraphics
import Foundation

@MainActor private var failures = 0

@MainActor private func check(_ cond: Bool, _ msg: String, line: UInt = #line) {
    if !cond {
        fputs("FAIL [line \(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
@MainActor
struct PanelCoreSwiftTest {
    static func main() {
        testKernelSwitchPlan()
        testRootOnlySwitch()
        testBatteryDrain()
        testKeyboardFormInset()
        testChargeLimitPct()
        testOrientationHUD()
        testUnlock()
        testAutoLoginBlocked()
        testChargeChime()
        if failures > 0 {
            fputs("PANEL CORE TEST FAILED: \(failures)\n", stderr)
            exit(1)
        }
        print("PASS: panel_core_swift_test")
    }

    static func testKeyboardFormInset() {
        let page = CGRect(x: 340, y: 121, width: 750, height: 584)
        let keys = CGRect(x: 140, y: 6, width: 980, height: 281)
        check(opdKeyboardFormInset(page, docked: keys) == 174, "keyboard top 287, page bottom 121, gap 8")
        for center in [587, 632, 677] {
            let clear = 553 - center + Int(opdKeyboardFormInset(page, docked: keys))
            check(clear >= 8, "shortcut label above the keyboard")
        }
        check(opdKeyboardFormInset(page.offsetBy(dx: 0, dy: 60), docked: keys) == 114, "move above keyboard")
        check(opdKeyboardFormInset(page.offsetBy(dx: 810, dy: 0), docked: keys) == 0, "no horizontal overlap")
        check(opdKeyboardFormInset(page.offsetBy(dx: 0, dy: 166), docked: keys) == 0, "just touching")
        check(opdKeyboardFormInset(page, docked: nil) == 0, "no keyboard")
        check(opdKeyboardFormInset(.zero, docked: keys) == 0, "not laid out")
        check(opdKeyboardFormInset(page, docked: keys.offsetBy(dx: 0, dy: 220)) == 0, "interior overlay")
        let small = CGRect(x: 100, y: 0, width: 350, height: 300)
        check(opdKeyboardFormInset(small, docked: keys) == 256, "leave a usable row")
        check(opdKeyboardFormInset(page.offsetBy(dx: 0, dy: -121), docked: keys) == 295,
              "form touches the bottom of the display")
    }

    static func testBatteryDrain() {
        for sample in [Double.nan, .infinity, -.infinity, -1] {
            check(opdBatteryDrainText(sample, compact: true) == "—", "missing discharge measurement")
        }
        for (watts, gauge, detail) in [(0.0, "0.0W", "0.00 W"), (0.013, "13mW", "13 mW"),
                                       (0.099, "99mW", "99 mW"), (0.1, "0.1W", "0.10 W"),
                                       (4.375, "4.4W", "4.38 W")] {
            check(opdBatteryDrainText(watts, compact: true) == gauge, "compact \(watts)")
            check(opdBatteryDrainText(watts, compact: false) == detail, "detail \(watts)")
        }
        let runs = opdSparklineSegments([.nan, 0.0, 0.1, .nan, .infinity, 4.0, 2.0, .nan])
        check(runs.map(\.indices) == [1..<3, 5..<7], "keep time gaps and valid zero readings")
        check(opdSparklineSegments([.nan, .nan]).isEmpty, "no samples")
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
        check(OPDKernelSwitch.allCases.filter(\.rootOnly) == [.wifiAutoRejoin, .gpuRecover], "root-only switches")
        check(opdKernelSwitchState(-1) == nil, "not in this kernel")
        check(opdKernelSwitchState(0) == false && opdKernelSwitchState(1) == true, "off and on")

        let reply = #"{"ok":true,"savedSwitches":{"gpuRecover":true,"autoRefresh":false,"later":true}}"#
        let status = try? JSONSerialization.jsonObject(with: Data(reply.utf8)) as? [String: Any]
        check(opdSavedSwitches(status) == [.gpuRecover: true], "stored switches by name, autoRefresh is no switch")
        check(opdSavedSwitches(["ok": true]).isEmpty && opdSavedSwitches(nil).isEmpty, "service without the field, no service")
        let waiting = opdShownSwitch(kernelOn: false, savedOn: true)
        check(waiting.on && waiting.note != nil, "stored but not in effect: shown as on, can be turned off")
        for (kernelOn, savedOn) in [(false, nil), (false, false), (true, nil), (true, false), (true, true)] as [(Bool, Bool?)] {
            let shown = opdShownSwitch(kernelOn: kernelOn, savedOn: savedOn)
            check(shown.on == kernelOn && shown.note == nil, "otherwise the kernel's value")
        }
    }

    static func testChargeLimitPct() {
        var writes = OPDChargeLimitWrites()
        func read(_ shown: Int, _ reported: Int, on: Bool = true, editing: Bool = false) -> Int {
            writes.percentage(shown: shown, kernelOn: on, kernelPct: reported, editing: editing)
        }
        check(read(90, 80, on: false) == 90, "limit off keeps the user's 90 %")
        check(read(80, 70) == 70, "limit on follows the kernel")
        check(read(80, 0) == 80, "out-of-range kernel value ignored")
        check(read(95, 80, editing: true) == 95, "a drag owns the slider")
        writes.begin()
        let savedOnDisable = read(95, 80)
        check(savedOnDisable == 95, "turning the limit off after a drag saves the released value")
        writes.begin()
        writes.finish()
        check(read(savedOnDisable, 80) == 95, "an earlier completion cannot release the newer selection")
        writes.finish()
        check(read(savedOnDisable, 80, on: false) == 95, "an off reading keeps the selection")
        check(read(savedOnDisable, 65) == 65, "a settled reading can reflect an external change or a failed write")
    }

    static func testOrientationHUD() {
        for lockOnly in [true, false] {
            let off = opdOrientationHUDSubtitle(label: "竖屏", locked: false, autoRotate: false, lockToggleOnly: lockOnly, dynamicVolumeKeys: true)
            check(off.contains("未开启"), "automatic rotation off is not announced as on")
            let on = opdOrientationHUDSubtitle(label: "竖屏", locked: false, autoRotate: true, lockToggleOnly: lockOnly, dynamicVolumeKeys: true)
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

        var requests = OPDChargeChimeRequests()
        let initial = requests.revision
        let first = requests.beginWrite()
        let last = requests.beginWrite()
        check(!requests.accepts(first) && requests.accepts(last), "only the last save may report an error")
        check(requests.readback(opdChargeChimeOn(nil), for: initial) == nil, "a stale failed read cannot turn the switch on")
        check(requests.readback(false, for: first) == nil, "a stale read cannot turn it off")
        check(requests.readback(opdChargeChimeOn(status), for: last) == false, "a current reply can turn it off")
        check(requests.readback(opdChargeChimeOn(nil), for: last) == true, "a current missing reply defaults to on")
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
