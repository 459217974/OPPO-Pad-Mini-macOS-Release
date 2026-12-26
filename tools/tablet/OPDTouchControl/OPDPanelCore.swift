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
    case autoRefresh
    case wifiAutoRejoin
    case gpuRecover

    /// The kernel takes these from root only, so without opd-unlockd the control center cannot change them at all.
    var rootOnly: Bool {
        switch self {
        case .autoBrightness, .chargeLimit, .hallCover: return false
        case .autoRefresh, .wifiAutoRejoin, .gpuRecover: return true
        }
    }
}

enum OPDKernelSwitchPlan: Equatable, Sendable {
    /// In effect and kept across restarts.
    case saved
    /// The service could not store it: write the kernel directly, which lasts until the next restart.
    case writeUntilRestart(hint: String)
    case failed(String)
}

/// `error` is nil when `ok` is true or when the service gave no answer at all.
func opdPlanKernelSwitch(ok: Bool, error: String?, rootOnly: Bool = false) -> OPDKernelSwitchPlan {
    if ok { return .saved }
    if rootOnly {
        switch error {
        case nil: return .failed("设置失败：后台服务 opd-unlockd 未响应，请安装 OPDUnlock 组件。")
        case "unknown_cmd", "bad_request": return .failed("设置失败：后台服务 opd-unlockd 版本过旧，请更新 OPDUnlock 组件。")
        case "power_prefs_save_failed": return .failed("设置失败：设置文件写入失败，已恢复原来的设置。")
        default: break
        }
    }
    switch error {
    case nil:
        return .writeUntilRestart(hint: "已生效，但重启后不会保留：后台服务 opd-unlockd 未响应，请安装 OPDUnlock 组件。")
    case "unknown_cmd", "bad_request":
        return .writeUntilRestart(hint: "已生效，但重启后不会保留：后台服务 opd-unlockd 版本过旧，请更新 OPDUnlock 组件。")
    case "unauthorized":
        return .failed("设置失败：\(opdUnlockErrorText(error: error, detail: nil))。")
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

/// Whether a 0/1 switch is on, nil when the running kernel does not have it (-1). The automatic refresh rate also has 2,
/// which only measures and so counts as off.
func opdKernelSwitchState(_ value: Int32) -> Bool? {
    value < 0 ? nil : value == 1
}

/// The switches in the "savedSwitches" of opd-unlockd's status reply. Empty without a service that reports them.
func opdSavedSwitches(_ status: [String: Any]?) -> [OPDKernelSwitch: Bool] {
    var out: [OPDKernelSwitch: Bool] = [:]
    for (key, value) in status?["savedSwitches"] as? [String: Any] ?? [:] {
        if let sw = OPDKernelSwitch(rawValue: key), let on = value as? Bool { out[sw] = on }
    }
    return out
}

/// How a switch is shown. One that is stored as on but off in the kernel is shown as on, so that it can be turned off
/// before the next start of opd-unlockd applies it again.
func opdShownSwitch(kernelOn: Bool, savedOn: Bool?) -> (on: Bool, note: String?) {
    guard !kernelOn, savedOn == true else { return (kernelOn, nil) }
    return (true, "已保存为开启，但当前没有生效，可能是驱动未就绪。下次开机驱动就绪后会自动开启；不需要的话请在这里关闭。")
}

// MARK: - Charger sound

/// The power source macOS reports: 1 the charger, 0 the battery, -1 unknown.
/// The sound comes when it changes from the battery to the charger, from the instance whose session is on the screen
/// (macOS drops the sounds of the other one; locking this tablet switches to the login window).
func opdShouldChime(wasAC: Int, isAC: Int, onScreen: Bool) -> Bool {
    wasAC == 0 && isAC == 1 && onScreen
}

/// The switch from opd-unlockd's status reply; on without a service or without the field.
func opdChargeChimeOn(_ status: [String: Any]?) -> Bool {
    status?["chargeChime"] as? Bool ?? true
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

/// The PIN and pattern lock screen is an optional plugin; opd-unlockd is always there.
enum OPDTouchUnlockPage: Equatable, Sendable {
    /// A self-built control center that an administrator has not confirmed yet.
    case confirmControlCenter
    /// opd-unlockd was signed by someone else, so it takes no orders from this control center.
    case otherSigner
    case notInstalled(canInstall: Bool)
    case installed
}

/// `status` is an answer of opd-unlockd. A service without these fields comes from a package that always has the plugin.
func opdTouchUnlockPage(status: [String: Any]) -> OPDTouchUnlockPage {
    switch status["controlCenterTrust"] as? String {
    case "confirm": return .confirmControlCenter
    case "mismatch": return .otherSigner
    default: break
    }
    if opdTouchUnlockInstalled(status: status) { return .installed }
    return .notInstalled(canInstall: (status["pluginAvailable"] as? Bool) ?? false)
}

func opdTouchUnlockInstalled(status: [String: Any]?) -> Bool {
    guard let status, status["ok"] as? Bool == true else { return false }
    return (status["pluginInstalled"] as? Bool) ?? true
}

/// The account whose password unlocks the stored PIN. Without a stored PIN the service answers with a placeholder name,
/// and a stored name stops existing when the account is renamed; the panel then uses the account it runs under.
func opdUnlockAccount(reported: String?, vaultPresent: Bool, exists: (String) -> Bool, current: String) -> String {
    guard vaultPresent, let reported, !reported.isEmpty, exists(reported) else { return current }
    return reported
}

enum OPDAutoLoginState: Equatable, Sendable {
    case unknown
    case off
    case on
    /// Set up, but with a login password that has been changed since.
    case oldPassword

    var switchedOn: Bool { self == .on || self == .oldPassword }
}

/// `status` is an answer of opd-unlockd, nil when it gave none. The build can carry a job that turns automatic login on at
/// every boot, so what counts is the next boot, not what macOS has stored right now.
func opdAutoLoginState(status: [String: Any]?) -> OPDAutoLoginState {
    guard let status, status["ok"] as? Bool == true,
          let on = (status["autoLoginNextBoot"] as? Bool) ?? (status["autoLoginEnabled"] as? Bool) else { return .unknown }
    if status["autoLoginOldPassword"] as? Bool == true { return .oldPassword }
    return on ? .on : .off
}

/// `touchUnlock`: the PIN and pattern screen has replaced the login window of macOS.
private func opdBootEntryText(touchUnlock: Bool) -> String {
    touchUnlock ? "要输入 PIN 或手势，也可以用登录密码" : "要输入登录密码"
}

func opdAutoLoginTurnOffText(touchUnlock: Bool) -> String {
    "关闭后，下次开机\(opdBootEntryText(touchUnlock: touchUnlock))。请先确认你记得登录密码。"
}

func opdAutoLoginText(_ state: OPDAutoLoginState, touchUnlock: Bool) -> String {
    switch state {
    case .unknown:
        return "没有连上后台服务 opd-unlockd，不知道现在是否开启。请安装 OPDUnlock 组件。"
    case .off:
        return "开机后\(opdBootEntryText(touchUnlock: touchUnlock))。打开开关会进入「系统设置」，在「自动以此身份登录」里选择账户并输入密码；控制中心不读取也不保存这个密码。"
    case .on:
        return "开机不用密码，直接进入桌面，拿到平板的人也一样。锁屏后仍然需要解锁。"
    case .oldPassword:
        return "登录密码改过，自动登录里保存的还是旧密码，下次开机仍然\(opdBootEntryText(touchUnlock: touchUnlock))。点下面「触控解锁」里的「同步密码」更新。"
    }
}

/// What the user has to enter besides the new login password. The stored PIN and pattern open the old password, so each
/// has to be entered once more to be stored with the new one. nil when neither is in use.
func opdPasswordSyncHint(pin: Bool, pattern: Bool) -> String? {
    switch (pin, pattern) {
    case (true, true):
        return "PIN 和手势里存的还是旧密码，都要重新录入一次：输入现在使用的 PIN，再画一遍现在使用的手势。忘记了就点「改 PIN」或「改手势」重新设置。"
    case (false, true):
        return "手势里存的还是旧密码，需要重录一次：请画一遍现在使用的手势。忘记了就点「改手势」重新设置。"
    case (true, false):
        return "PIN 里存的还是旧密码，需要重新输入一次现在使用的 PIN。忘记了就点「改 PIN」重新设置。"
    case (false, false):
        return nil
    }
}

func opdPasswordSyncText(autoLogin: Bool, vault: Bool) -> String {
    switch (autoLogin, vault) {
    case (true, true): return "已更新自动登录和触控解锁"
    case (true, false): return "已更新自动登录"
    case (false, true): return "已更新触控解锁；自动登录未打开"
    case (false, false): return "密码正确；自动登录未打开，无需更新"
    }
}

/// Text for the code at the start of `detail` ("code: explanation for the log"), nil for codes this version does not know.
func opdUnlockReasonText(_ detail: String) -> String? {
    switch detail.prefix(while: { $0 != ":" }) {
    case "setup_busy": return "另一个安装、移除或更改正在进行，请稍后再试"
    case "setup_lock": return "后台服务的数据文件夹无法写入"
    case "not_packaged": return "后台服务的安装包里没有触控解锁，请更新 OPDUnlock 组件"
    case "copy_failed": return "复制文件失败，请检查剩余空间"
    case "not_saved": return "无法确认数据已写入磁盘，请稍后再试"
    case "bad_signature": return "安装包里的触控解锁已损坏，或签名和后台服务不同"
    case "place_failed": return "系统的登录插件文件夹无法写入"
    case "not_installed": return "触控解锁没有安装"
    case "damaged": return "已安装的触控解锁已损坏，请移除后重新安装"
    case "not_checked": return "暂时无法检查触控解锁的签名，请稍后再试"
    case "no_secret": return "请先设置 PIN 或手势"
    case "backup_failed": return "无法备份系统登录设置"
    case "backup_missing": return "系统登录设置的备份丢失，也无法从现有设置还原"
    case "rights_unreadable": return "读不到系统登录设置，请稍后再试"
    case "rights_write": return "系统没有接受登录设置的更改"
    case "rights_unchanged": return "系统登录设置没有变化"
    case "autologin_addon": return "系统没有停用开机时的自动登录任务"
    case "autologin_user": return "系统没有接受设置的更改"
    case "autologin_password": return "系统保存的自动登录密码没有删掉"
    case "secrets_left": return "保存的 PIN 和手势没有删掉"
    default: return nil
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
    case "turn_off_autologin_failed": text = "无法关闭自动登录"
    case "unknown_cmd": return "后台服务 opd-unlockd 版本过旧，请更新 OPDUnlock 组件"
    case "enable_authdb_failed": text = "无法修改系统登录设置"
    case "disable_authdb_failed": text = "无法还原系统登录设置"
    case "install_plugin_failed": text = "无法安装触控解锁"
    case "remove_plugin_failed": text = "无法移除触控解锁"
    case "plugin_missing": return "触控解锁没有安装"
    case "unauthorized": return "后台服务不认识这个控制中心，请在「触控解锁」里查看"
    case "control_center_mismatch": return "控制中心和后台服务的签名不同，请用同一份安装包更新两者"
    case "administrator_required": return "当前账户不是管理员"
    case "confirm_save_failed": return "无法保存确认结果"
    case let other?: return "后台服务报告了错误 \(other)"
    }
    guard let detail, let reason = opdUnlockReasonText(detail) else { return text }
    return "\(text)（\(reason)）"
}

/// opd-unlockd keeps automatic login off while the PIN or pattern screen replaces the login window, so that every start
/// ends at that screen, as FileVault does on a Mac (Apple 102316). A service that does not report it never blocks.
func opdAutoLoginBlocked(status: [String: Any]?) -> Bool {
    guard let status, status["ok"] as? Bool == true else { return false }
    return status["autoLoginBlocked"] as? Bool == true
}

let opdAutoLoginBlockedText = "已启用大按钮 PIN / 手势锁屏，每次开机都要先解锁，不能自动登录（和打开了 FileVault 的 Mac 一样）。要自动登录，先在「触控解锁」里关闭「启用大按钮 PIN / 手势锁屏」。"

// MARK: - Display sleep

/// The display sleep times of System Settings → Lock Screen, which `pmset displaysleep` also sets, in minutes. 0 is never,
/// nil a value that cannot be read.
struct OPDDisplaySleep: Equatable, Sendable {
    var battery: Int?
    var ac: Int?
}

/// `prefs` is what IOPMCopyActivePMPreferences returns: one profile per power source, each with "Display Sleep Timer".
/// Only whole numbers count, as for opd-unlockd, which turns the screen off by the same values.
func opdDisplaySleep(pmPreferences prefs: [String: Any]?) -> OPDDisplaySleep {
    func minutes(_ profile: String) -> Int? {
        guard let p = prefs?[profile] as? [String: Any], let v = p["Display Sleep Timer"] as? NSNumber,
              CFGetTypeID(v) == CFNumberGetTypeID(), !CFNumberIsFloatType(v as CFNumber), v.int64Value >= 0,
              v.int64Value <= Int64(Int32.max) else { return nil }
        return v.intValue
    }
    return OPDDisplaySleep(battery: minutes("Battery Power"), ac: minutes("AC Power"))
}

func opdDisplaySleepText(minutes: Int?) -> String {
    guard let minutes else { return "读不到" }
    if minutes == 0 { return "永不" }
    let h = minutes / 60, m = minutes % 60
    if h == 0 { return "\(m) 分钟" }
    return m == 0 ? "\(h) 小时" : "\(h) 小时 \(m) 分钟"
}

func opdDisplaySleepSummary(_ s: OPDDisplaySleep) -> String {
    "使用电池时 \(opdDisplaySleepText(minutes: s.battery))，接电源时 \(opdDisplaySleepText(minutes: s.ac))"
}
