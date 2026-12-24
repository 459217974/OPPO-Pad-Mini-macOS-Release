// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure decisions of the control center (no AppKit, SwiftUI or IOKit), compiled into the app and into
// tests/panel_core_swift_test.swift.

import Foundation

// MARK: - Kernel switches kept by opd-unlockd

/// Switches that start from the kernel default at every boot. opd-unlockd stores them and applies them when it starts.
enum OPDKernelSwitch: String, CaseIterable, Sendable {
    case autoBrightness
    case chargeLimit
    case hallCover
}

enum OPDKernelSwitchPlan: Equatable, Sendable {
    /// In effect and kept across restarts.
    case saved
    /// The service could not store it: write the kernel directly, which lasts until the next restart.
    case writeUntilRestart(hint: String)
    case failed(String)
}

/// `error` is nil when `ok` is true or when the service gave no answer at all.
func opdPlanKernelSwitch(ok: Bool, error: String?) -> OPDKernelSwitchPlan {
    if ok { return .saved }
    switch error {
    case nil:
        return .writeUntilRestart(hint: "已生效，但重启后不会保留：后台服务 opd-unlockd 未响应，请安装 OPDUnlock 组件。")
    case "unknown_cmd", "bad_request":
        return .writeUntilRestart(hint: "已生效，但重启后不会保留：后台服务 opd-unlockd 版本过旧，请更新 OPDUnlock 组件。")
    case "power_prefs_save_failed":
        return .writeUntilRestart(hint: "已生效，但重启后不会保留：设置文件写入失败。")
    case "kernel_unsupported":
        return .failed("设置失败：驱动未就绪或当前内核不支持。")
    case let other?:
        return .failed("设置失败：\(other)")
    }
}

let opdChargeLimitRange = 60...95

/// The kernel reports 80 % whenever the limit is off, so the percentage the user picked is only taken from it while
/// the limit is on.
func opdChargeLimitPct(shown: Int, kernelOn: Bool, kernelPct: Int) -> Int {
    kernelOn && opdChargeLimitRange.contains(kernelPct) ? kernelPct : shown
}

// MARK: - Orientation HUD

func opdOrientationHUDSubtitle(label: String, locked: Bool, autoRotate: Bool, lockToggleOnly: Bool) -> String {
    if lockToggleOnly {
        if locked { return "保持当前 \(label)" }
        return autoRotate ? "已恢复随重力自动旋转" : "自动旋转未开启 · 方向保持不变"
    }
    if locked { return "方向已锁定 · 音量键已同步" }
    return autoRotate ? "自动旋转开启 · 触控与音量已对齐" : "自动旋转未开启 · 触控与音量已对齐"
}

// MARK: - Touch unlock

/// The account whose password unlocks the stored PIN. Without a stored PIN the service answers with a placeholder name,
/// and a stored name stops existing when the account is renamed; the panel then uses the account it runs under.
func opdUnlockAccount(reported: String?, vaultPresent: Bool, exists: (String) -> Bool, current: String) -> String {
    guard vaultPresent, let reported, !reported.isEmpty, exists(reported) else { return current }
    return reported
}

func opdPasswordSyncText(autoLogin: Bool, vault: Bool) -> String {
    switch (autoLogin, vault) {
    case (true, true): return "已更新自动登录和触控解锁"
    case (true, false): return "已更新自动登录"
    case (false, true): return "已更新触控解锁；自动登录未打开"
    case (false, false): return "密码正确；自动登录未打开，无需更新"
    }
}

/// `error` is nil when opd-unlockd did not answer.
func opdUnlockErrorText(error: String?, detail: String?) -> String {
    let text: String
    switch error {
    case nil: return "后台服务 opd-unlockd 未响应"
    case "invalid_macos_password": return "系统登录密码不正确"
    case "vault_missing": return "请先设置 PIN 或手势"
    case "vault_save_failed": text = "无法写入解锁数据"
    case "invalid_pin_format": return "PIN 需为 4–8 位纯数字"
    case "invalid_pattern_format": return "手势至少需连接 4 个节点"
    case "wrong_pin": return "PIN 不正确，请输入现在使用的 PIN"
    case "wrong_pattern": return "手势不正确，请画现在使用的手势"
    case "vault_user_mismatch": return "PIN 或手势属于另一个账户，请重新设置"
    case "kcpassword_save_failed": return "无法更新自动登录"
    case "unknown_cmd": return "后台服务 opd-unlockd 版本过旧，请更新 OPDUnlock 组件"
    case "enable_authdb_failed": text = "无法修改系统登录设置"
    case "disable_authdb_failed": text = "无法还原系统登录设置"
    case "unauthorized": return "后台服务拒绝了这个请求"
    case let other?: text = other
    }
    guard let detail, !detail.isEmpty else { return text }
    return "\(text)（\(detail)）"
}
