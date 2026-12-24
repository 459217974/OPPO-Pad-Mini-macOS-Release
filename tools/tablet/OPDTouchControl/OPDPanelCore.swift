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
