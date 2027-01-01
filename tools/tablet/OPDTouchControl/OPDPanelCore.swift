// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure decisions of the control center (no AppKit, SwiftUI or IOKit), compiled into the app and into
// tests/panel_core_swift_test.swift.

import CoreGraphics
import Foundation

// MARK: - Kernel switches kept by opd-unlockd

/// Switches that start from the kernel default at every boot. opd-unlockd stores them and applies them when it starts.
enum OPDKernelSwitch: String, CaseIterable, Sendable {
    case chargeLimit
    case hallCover
    case wifiAutoRejoin
    case gpuRecover

    /// The kernel takes these from root only, so without opd-unlockd the control center cannot change them at all.
    var rootOnly: Bool {
        switch self {
        case .chargeLimit, .hallCover: return false
        case .wifiAutoRejoin, .gpuRecover: return true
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
        case nil: return .failed(OPDL10n.s(en: "Couldn’t apply the setting. The opd-unlockd service is unresponsive. Install OPDUnlock.", zh: "设置失败：后台服务 opd-unlockd 未响应，请安装 OPDUnlock 组件。"))
        case "unknown_cmd", "bad_request": return .failed(OPDL10n.s(en: "Couldn’t apply the setting. Update OPDUnlock to use a newer opd-unlockd service.", zh: "设置失败：后台服务 opd-unlockd 版本过旧，请更新 OPDUnlock 组件。"))
        case "power_prefs_save_failed": return .failed(OPDL10n.s(en: "Couldn’t write the settings file. The previous settings have been restored.", zh: "设置失败：设置文件写入失败，已恢复原来的设置。"))
        default: break
        }
    }
    switch error {
    case nil:
        return .writeUntilRestart(hint: OPDL10n.s(en: "The change lasts until restart. The opd-unlockd service is unresponsive. Install OPDUnlock.", zh: "已生效，但重启后不会保留：后台服务 opd-unlockd 未响应，请安装 OPDUnlock 组件。"))
    case "unknown_cmd", "bad_request":
        return .writeUntilRestart(hint: OPDL10n.s(en: "The change lasts until restart. Update OPDUnlock to use a newer opd-unlockd service.", zh: "已生效，但重启后不会保留：后台服务 opd-unlockd 版本过旧，请更新 OPDUnlock 组件。"))
    case "unauthorized":
        return .failed(OPDL10n.s(en: "Couldn’t apply the setting. \(opdUnlockErrorText(error: error, detail: nil)).", zh: "设置失败：\(opdUnlockErrorText(error: error, detail: nil))。"))
    case "power_prefs_save_failed":
        return .writeUntilRestart(hint: OPDL10n.s(en: "The change lasts until restart because the settings file couldn’t be saved.", zh: "已生效，但重启后不会保留：设置文件写入失败。"))
    case "kernel_unsupported":
        return .failed(OPDL10n.s(en: "The driver is unavailable or this kernel doesn’t support the setting.", zh: "设置失败：驱动未就绪或当前内核不支持。"))
    case let other?:
        return .failed(OPDL10n.s(en: "Couldn’t apply the setting. \(other)", zh: "设置失败：\(other)"))
    }
}

let opdChargeLimitRange = 60...95

/// A slider release queues a write. Until all writes return, an older reading
/// could replace the percentage saved by the next toggle.
struct OPDChargeLimitWrites {
    private var pending = 0

    mutating func begin() { pending += 1 }
    mutating func finish() { pending -= 1 }

    func percentage(shown: Int, kernelOn: Bool, kernelPct: Int, editing: Bool) -> Int {
        // The kernel reports 80 % while the limit is off.
        guard !editing, pending == 0, kernelOn, opdChargeLimitRange.contains(kernelPct) else { return shown }
        return kernelPct
    }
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
    return (true, OPDL10n.s(en: "Saved as on. The driver may be unavailable. This will take effect at the next startup when the driver is ready. Turn it off here to cancel.", zh: "已保存为开启，但当前没有生效，可能是驱动未就绪。下次开机驱动就绪后会自动开启；不需要的话请在这里关闭。"))
}

/// The form and the docked keyboard use AppKit screen coordinates.
func opdKeyboardFormInset(_ form: CGRect, docked: CGRect?) -> CGFloat {
    let gap: CGFloat = 8
    let minimumViewport: CGFloat = 44
    guard let docked, !form.intersection(docked).isEmpty, docked.minY <= form.minY + gap,
          docked.maxY < form.maxY else { return 0 }
    return max(0, min(docked.maxY - form.minY + gap, form.height - minimumViewport))
}

// MARK: - Battery discharge

/// Zero is a valid reading while plugged in. A missing reading has no position on the power scale.
func opdBatteryDrainText(_ watts: Double, compact: Bool) -> String {
    guard watts.isFinite, watts >= 0 else { return "—" }
    if watts > 0 && watts < 0.1 {
        return String(format: compact ? "%.0fmW" : "%.0f mW", watts * 1000)
    }
    return String(format: compact ? "%.1fW" : "%.2f W", watts)
}

/// Keep the original time indices when a sensor reading is missing.
func opdSparklineSegments(_ values: [Double]) -> [ArraySlice<Double>] {
    values.split { !$0.isFinite }
}

// MARK: - Charger sound

/// A status read reflects the charging-sound choice only if no newer tap has queued a save.
struct OPDChargeChimeRequests {
    private(set) var revision: UInt64 = 0

    mutating func beginWrite() -> UInt64 {
        revision &+= 1
        return revision
    }

    func accepts(_ id: UInt64) -> Bool { id == revision }
    func readback(_ value: Bool, for id: UInt64) -> Bool? { accepts(id) ? value : nil }
}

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

// MARK: - Mode and orientation HUDs

func opdModeHUDSubtitle(mode: UInt32, fourFingerToggle: Bool, singleTap4f: Bool) -> String {
    if mode == 2 {
        return OPDL10n.s(en: "Tap to click · Hold and drag", zh: "轻点即单击 · 按住可拖动")
    }
    let trackpad = mode == 4
    let usage = trackpad
        ? OPDL10n.s(en: "1 finger to move · 2 fingers to scroll", zh: "单指移动 · 双指滚动")
        : OPDL10n.s(en: "Native multi-touch", zh: "原生多点触控")
    guard fourFingerToggle, trackpad || mode == 1 else { return usage }
    let gesture = singleTap4f
        ? OPDL10n.s(en: "4-finger tap", zh: "四指轻点")
        : OPDL10n.s(en: "4-finger double-tap", zh: "四指双击")
    let target = trackpad ? OPDL10n.s(en: "Direct Touch", zh: "直触") : OPDL10n.s(en: "Trackpad", zh: "触控板")
    return OPDL10n.s(en: "\(gesture) for \(target)", zh: "\(usage) · \(gesture)切到\(target)")
}

func opdOrientationHUDSubtitle(label: String, locked: Bool, autoRotate: Bool, lockToggleOnly: Bool,
                               dynamicVolumeKeys: Bool) -> String {
    if lockToggleOnly {
        if locked { return OPDL10n.s(en: "Keep current \(label)", zh: "保持当前 \(label)") }
        return autoRotate ? OPDL10n.s(en: "Automatic rotation with gravity has resumed", zh: "已恢复随重力自动旋转") : OPDL10n.s(en: "Auto-rotate off · Orientation unchanged", zh: "自动旋转未开启 · 方向保持不变")
    }
    if !dynamicVolumeKeys {
        if locked { return OPDL10n.s(en: "Orientation locked", zh: "方向已锁定") }
        return autoRotate ? OPDL10n.s(en: "Auto-rotation is on", zh: "自动旋转开启")
                          : OPDL10n.s(en: "Auto-rotate off", zh: "自动旋转未开启")
    }
    if locked { return OPDL10n.s(en: "Orientation locked · Volume keys synced", zh: "方向已锁定 · 音量键已同步") }
    return autoRotate ? OPDL10n.s(en: "Auto-rotation is on · Touch and volume are aligned", zh: "自动旋转开启 · 触控与音量已对齐") : OPDL10n.s(en: "Auto-rotate off · Touch and volume keys aligned", zh: "自动旋转未开启 · 触控与音量已对齐")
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
    touchUnlock ? OPDL10n.s(en: "sign in with a PIN, pattern or login password", zh: "要输入 PIN 或手势，也可以用登录密码") : OPDL10n.s(en: "enter your login password", zh: "要输入登录密码")
}

func opdAutoLoginTurnOffText(touchUnlock: Bool) -> String {
    OPDL10n.s(en: "At the next startup, you’ll need to \(opdBootEntryText(touchUnlock: touchUnlock)). Make sure you remember your login password before turning this off.", zh: "关闭后，下次开机\(opdBootEntryText(touchUnlock: touchUnlock))。请先确认你记得登录密码。")
}

func opdAutoLoginText(_ state: OPDAutoLoginState, touchUnlock: Bool) -> String {
    switch state {
    case .unknown:
        return OPDL10n.s(en: "Can’t check the setting because opd-unlockd is unavailable. Install OPDUnlock.", zh: "没有连上后台服务 opd-unlockd，不知道现在是否开启。请安装 OPDUnlock 组件。")
    case .off:
        return OPDL10n.s(en: "At startup, you need to \(opdBootEntryText(touchUnlock: touchUnlock)). Turn on the switch to open System Settings, select an account under “Automatically log in as” and enter your password. Control Center never reads or saves it.", zh: "开机后\(opdBootEntryText(touchUnlock: touchUnlock))。打开开关会进入「系统设置」，在「自动以此身份登录」里选择账户并输入密码；控制中心不读取也不保存这个密码。")
    case .on:
        return OPDL10n.s(en: "Anyone with the tablet can reach the desktop at startup. You still need to unlock the screen after locking it.", zh: "开机不用密码，直接进入桌面，拿到平板的人也一样。锁屏后仍然需要解锁。")
    case .oldPassword:
        return OPDL10n.s(en: "Automatic login still has the previous password. At the next startup, you’ll need to \(opdBootEntryText(touchUnlock: touchUnlock)). Choose Sync Password under Touch Unlock to update it.", zh: "登录密码改过，自动登录里保存的还是旧密码，下次开机仍然\(opdBootEntryText(touchUnlock: touchUnlock))。点下面「触控解锁」里的「同步密码」更新。")
    }
}

/// What the user has to enter besides the new login password. The stored PIN and pattern open the old password, so each
/// has to be entered once more to be stored with the new one. nil when neither is in use.
func opdPasswordSyncHint(pin: Bool, pattern: Bool) -> String? {
    switch (pin, pattern) {
    case (true, true):
        return OPDL10n.s(en: "Update both saved credentials by entering your current PIN and drawing your current pattern again. If you’ve forgotten either, choose Change PIN or Change Pattern.", zh: "PIN 和手势里存的还是旧密码，都要重新录入一次：输入现在使用的 PIN，再画一遍现在使用的手势。忘记了就点「改 PIN」或「改手势」重新设置。")
    case (false, true):
        return OPDL10n.s(en: "The saved pattern still uses your previous password. Draw your current pattern again, or choose Change Pattern if you’ve forgotten it.", zh: "手势里存的还是旧密码，需要重录一次：请画一遍现在使用的手势。忘记了就点「改手势」重新设置。")
    case (true, false):
        return OPDL10n.s(en: "The saved PIN still uses your previous password. Enter your current PIN again, or choose Change PIN if you’ve forgotten it.", zh: "PIN 里存的还是旧密码，需要重新输入一次现在使用的 PIN。忘记了就点「改 PIN」重新设置。")
    case (false, false):
        return nil
    }
}

func opdPasswordSyncText(autoLogin: Bool, vault: Bool) -> String {
    switch (autoLogin, vault) {
    case (true, true): return OPDL10n.s(en: "Automatic login and touch unlock updated", zh: "已更新自动登录和触控解锁")
    case (true, false): return OPDL10n.s(en: "Automatic login updated", zh: "已更新自动登录")
    case (false, true): return OPDL10n.s(en: "Touch unlock updated. Automatic login is off.", zh: "已更新触控解锁；自动登录未打开")
    case (false, false): return OPDL10n.s(en: "Password verified. Automatic login is off, so no update is needed.", zh: "密码正确；自动登录未打开，无需更新")
    }
}

/// Text for the code at the start of `detail` ("code: explanation for the log"), nil for codes this version does not know.
func opdUnlockReasonText(_ detail: String) -> String? {
    switch detail.prefix(while: { $0 != ":" }) {
    case "setup_busy": return OPDL10n.s(en: "Another change or installation is in progress. Try again later.", zh: "另一个安装、移除或更改正在进行，请稍后再试")
    case "setup_lock": return OPDL10n.s(en: "Can’t write to the background service’s data folder", zh: "后台服务的数据文件夹无法写入")
    case "not_packaged": return OPDL10n.s(en: "Touch unlock is missing from the service package. Update OPDUnlock.", zh: "后台服务的安装包里没有触控解锁，请更新 OPDUnlock 组件")
    case "copy_failed": return OPDL10n.s(en: "Couldn’t copy files. Check the available storage.", zh: "复制文件失败，请检查剩余空间")
    case "not_saved": return OPDL10n.s(en: "Couldn’t confirm that the data was saved to disk. Try again later.", zh: "无法确认数据已写入磁盘，请稍后再试")
    case "bad_signature": return OPDL10n.s(en: "The touch unlock package is damaged or its signature differs from the background service’s.", zh: "安装包里的触控解锁已损坏，或签名和后台服务不同")
    case "place_failed": return OPDL10n.s(en: "Can’t write to the system login plug-ins folder", zh: "系统的登录插件文件夹无法写入")
    case "not_installed": return OPDL10n.s(en: "Touch unlock isn’t installed", zh: "触控解锁没有安装")
    case "damaged": return OPDL10n.s(en: "Touch unlock is damaged. Remove and reinstall it.", zh: "已安装的触控解锁已损坏，请移除后重新安装")
    case "not_checked": return OPDL10n.s(en: "Couldn’t verify the touch unlock signature. Try again later.", zh: "暂时无法检查触控解锁的签名，请稍后再试")
    case "no_secret": return OPDL10n.s(en: "Set a PIN or pattern first", zh: "请先设置 PIN 或手势")
    case "backup_failed": return OPDL10n.s(en: "Couldn’t back up system login settings", zh: "无法备份系统登录设置")
    case "backup_missing": return OPDL10n.s(en: "The backup is missing and the current login settings can’t be used for recovery.", zh: "系统登录设置的备份丢失，也无法从现有设置还原")
    case "rights_unreadable": return OPDL10n.s(en: "Couldn’t read system login settings. Try again later.", zh: "读不到系统登录设置，请稍后再试")
    case "rights_write": return OPDL10n.s(en: "The system declined the change to login settings", zh: "系统没有接受登录设置的更改")
    case "rights_unchanged": return OPDL10n.s(en: "System login settings are unchanged", zh: "系统登录设置没有变化")
    case "autologin_addon": return OPDL10n.s(en: "The system didn’t turn off the automatic login task at startup", zh: "系统没有停用开机时的自动登录任务")
    case "autologin_user": return OPDL10n.s(en: "The system declined the change", zh: "系统没有接受设置的更改")
    case "autologin_password": return OPDL10n.s(en: "The system’s saved automatic login password is still present", zh: "系统保存的自动登录密码没有删掉")
    case "secrets_left": return OPDL10n.s(en: "The saved PIN and pattern are still present", zh: "保存的 PIN 和手势没有删掉")
    default: return nil
    }
}

/// `error` is nil when opd-unlockd did not answer.
func opdUnlockErrorText(error: String?, detail: String?) -> String {
    let text: String
    switch error {
    case nil: return OPDL10n.s(en: "The opd-unlockd service is unresponsive", zh: "后台服务 opd-unlockd 未响应")
    case "invalid_macos_password": return OPDL10n.s(en: "Incorrect macOS login password", zh: "系统登录密码不正确")
    case "vault_missing": return OPDL10n.s(en: "Set a PIN or pattern first", zh: "请先设置 PIN 或手势")
    case "vault_save_failed": text = OPDL10n.s(en: "Couldn’t save unlock data", zh: "无法写入解锁数据")
    case "invalid_pin_format": return OPDL10n.s(en: "PIN must be 4–8 digits", zh: "PIN 需为 4–8 位纯数字")
    case "invalid_pattern_format": return OPDL10n.s(en: "Gestures need to be connected to at least 4 nodes", zh: "手势至少需连接 4 个节点")
    case "wrong_pin": return OPDL10n.s(en: "Incorrect PIN. Enter your current PIN.", zh: "PIN 不正确，请输入现在使用的 PIN")
    case "wrong_pattern": return OPDL10n.s(en: "Incorrect pattern. Draw your current pattern.", zh: "手势不正确，请画现在使用的手势")
    case "vault_user_mismatch": return OPDL10n.s(en: "This PIN or pattern belongs to another account. Set it up again.", zh: "PIN 或手势属于另一个账户，请重新设置")
    case "kcpassword_save_failed": return OPDL10n.s(en: "Couldn’t update automatic login", zh: "无法更新自动登录")
    case "turn_off_autologin_failed": text = OPDL10n.s(en: "Couldn’t turn off automatic login", zh: "无法关闭自动登录")
    case "unknown_cmd": return OPDL10n.s(en: "Update OPDUnlock to use a newer opd-unlockd service", zh: "后台服务 opd-unlockd 版本过旧，请更新 OPDUnlock 组件")
    case "enable_authdb_failed": text = OPDL10n.s(en: "Couldn’t change system login settings", zh: "无法修改系统登录设置")
    case "disable_authdb_failed": text = OPDL10n.s(en: "Couldn’t restore system login settings", zh: "无法还原系统登录设置")
    case "install_plugin_failed": text = OPDL10n.s(en: "Couldn’t install touch unlock", zh: "无法安装触控解锁")
    case "remove_plugin_failed": text = OPDL10n.s(en: "Couldn’t remove touch unlock", zh: "无法移除触控解锁")
    case "plugin_missing": return OPDL10n.s(en: "Touch unlock isn’t installed", zh: "触控解锁没有安装")
    case "unauthorized": return OPDL10n.s(en: "The background service doesn’t recognize this Control Center. Check Touch Unlock.", zh: "后台服务不认识这个控制中心，请在「触控解锁」里查看")
    case "control_center_mismatch": return OPDL10n.s(en: "Control Center and the background service have different signatures. Update both with the same installer.", zh: "控制中心和后台服务的签名不同，请用同一份安装包更新两者")
    case "administrator_required": return OPDL10n.s(en: "The current account isn’t an administrator", zh: "当前账户不是管理员")
    case "confirm_save_failed": return OPDL10n.s(en: "Couldn’t save the confirmation", zh: "无法保存确认结果")
    case let other?: return OPDL10n.s(en: "The background service reported error \(other)", zh: "后台服务报告了错误 \(other)")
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

let opdAutoLoginBlockedText = OPDL10n.s(en: "The large-button PIN and pattern Lock Screen requires you to unlock at every startup. To use automatic login, first turn off the large-button PIN and pattern Lock Screen in Touch Unlock.", zh: "已启用大按钮 PIN / 手势锁屏，每次开机都要先解锁，不能自动登录（和打开了 FileVault 的 Mac 一样）。要自动登录，先在「触控解锁」里关闭「启用大按钮 PIN / 手势锁屏」。")
