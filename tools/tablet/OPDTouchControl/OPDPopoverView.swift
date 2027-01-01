// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase M3: Compact Clear Liquid Glass Menu Bar Popover (<= 295 pt, zero scroll in landscape)
// and shared demand-driven OPDTelemetryStore (0 Hz polling when closed).

import AppKit
import Combine
import Foundation
import SwiftUI

let kOPDSmmuCbs: [Int] = [0, 3, 7, 8, 9, 78, 79]
let kOPDSmmuLabels: [String] = ["CB0", "CB3", "CB7", "CB8", "CB9", "CB78", "CB79"]

enum OPDHistoryWindow: Int, CaseIterable, Identifiable {
    case oneMin = 60
    case fiveMin = 300
    case fifteenMin = 900

    var id: Int { rawValue }
    var label: String {
        switch self {
        case .oneMin: return "60s"
        case .fiveMin: return "5m"
        case .fifteenMin: return "15m"
        }
    }
}

struct OPDUsbOtgStatus: Equatable {
    var available: Bool = false
    var mode: Int = 0              // 0=off, 1=USB 2.0, 2=USB 3.x exp
    var hostActive: Bool = false
    var superSpeed: Bool = false
    var devCount: Int = 0
    var vbusOn: Bool = false
    var vbusMv: Int = 0
    var ibusMa: Int = 0
    var vbusMaLimit: Int = 500
    var idleTimeoutSec: Int = 600
    var idleRemainSec: Int = 0
    var cid: Int = -1
    var partner: String = "NONE"
    var isDfp: Bool = false
    var usbconLive: Bool = false
    var denyMask: UInt32 = 0

    var isEnabled: Bool { mode > 0 }

    static func parse(_ raw: String?, fallbackMode: Int32) -> OPDUsbOtgStatus {
        guard let raw, !raw.isEmpty else {
            var st = OPDUsbOtgStatus()
            if fallbackMode >= 0 {
                st.available = true
                st.mode = Int(fallbackMode)
            }
            return st
        }
        var st = OPDUsbOtgStatus()
        st.available = true
        for tok in raw.split(separator: " ") {
            let parts = tok.split(separator: "=", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let k = parts[0]
            let v = String(parts[1])
            switch k {
            case "mode": st.mode = Int(v) ?? 0
            case "host": st.hostActive = (Int(v) ?? 0) != 0
            case "ss": st.superSpeed = (Int(v) ?? 0) != 0
            case "devs": st.devCount = Int(v) ?? 0
            case "vbus": st.vbusOn = (Int(v) ?? 0) != 0
            case "vbus_mv": st.vbusMv = Int(v) ?? 0
            case "ibus_ma": st.ibusMa = Int(v) ?? 0
            case "vbus_ma": st.vbusMaLimit = Int(v) ?? 500
            case "idle_s": st.idleTimeoutSec = Int(v) ?? 600
            case "idle_rem": st.idleRemainSec = Int(v) ?? 0
            case "cid": st.cid = Int(v) ?? -1
            case "partner": st.partner = v
            case "dfp": st.isDfp = (Int(v) ?? 0) != 0
            case "con": st.usbconLive = (Int(v) ?? 0) != 0
            case "deny":
                if v.hasPrefix("0x") || v.hasPrefix("0X") {
                    st.denyMask = UInt32(v.dropFirst(2), radix: 16) ?? 0
                } else {
                    st.denyMask = UInt32(v) ?? 0
                }
            default: break
            }
        }
        return st
    }

    var shortStatusText: String {
        if !available { return OPDL10n.s(en: "Not supported by kernel", zh: "内核未支持") }
        if !isEnabled {
            return usbconLive ? OPDL10n.s(en: "Off · PC Debugging", zh: "已关闭 · 电脑调试") : OPDL10n.s(en: "Off", zh: "已关闭")
        }
        if hostActive {
            let vstr = vbusOn ? String(format: " · %.2fV %dmA", Double(vbusMv) / 1000.0, abs(ibusMa)) : ""
            return devCount > 0 ? OPDL10n.s(en: "\(devCount) device(s) connected\(vstr)", zh: "已连接 \(devCount) 台\(vstr)") : OPDL10n.s(en: "Host ready\(vstr)", zh: "主机已就绪\(vstr)")
        }
        if isDfp || usbconLive {
            return OPDL10n.s(en: "Connected to computer (debugging priority)", zh: "已连接电脑（调试优先）")
        }
        if idleTimeoutSec > 0 && idleRemainSec > 0 {
            let m = idleRemainSec / 60
            let s = idleRemainSec % 60
            return String(format: OPDL10n.s(en: "Waiting for peripherals · %d:%02d", zh: "等待外设 · %d:%02d"), m, s)
        }
        return OPDL10n.s(en: "Waiting for peripherals", zh: "等待外设（常开）")
    }

    var detailStatusText: String {
        if !available { return OPDL10n.s(en: "Current kernel does not expose kern.opd2515.usb_otg. Please update to the latest image.", zh: "当前内核未暴露 kern.opd2515.usb_otg，请升级至最新镜像。") }
        if !isEnabled {
            return usbconLive ? OPDL10n.s(en: "Off (USB-C PC debug / en1 mode active).", zh: "已关闭（当前处于 USB-C 电脑调试 / en1 网卡模式）。") : OPDL10n.s(en: "Off (zero-write cold boot; click to enable USB keyboard/mouse/dock).", zh: "已关闭（冷启零写入，点击即可启用外接键鼠/扩展坞）。")
        }
        let speed = superSpeed ? OPDL10n.s(en: "USB 3.x (experimental)", zh: "USB 3.x（实验）") : "USB 2.0"
        if hostActive {
            let pwr = vbusOn
                ? String(format: OPDL10n.s(en: "5V reverse power (%.2f V / %d mA, limit %d mA)", zh: "5V 反向供电中（%.2fV / %dmA，上限 %dmA）"), Double(vbusMv) / 1000.0, abs(ibusMa), vbusMaLimit)
                : OPDL10n.s(en: "Self-powered peripherals / use while charging", zh: "外设自供电 / 边充边用")
            return OPDL10n.s(en: "\(speed) Host online · \(devCount) device(s) enumerated · \(pwr)", zh: "\(speed) 主机在线 · 已枚举 \(devCount) 台设备 · \(pwr)")
        }
        if isDfp || usbconLive {
            return OPDL10n.s(en: "\(speed) Ready · PC host (DFP) detected; serial console and en1 network stay enabled.", zh: "\(speed) 已就绪 · 检测到电脑主机（DFP），自动保持串口与 en1 网卡模式。")
        }
        if idleTimeoutSec > 0 && idleRemainSec > 0 {
            let m = idleRemainSec / 60
            let s = idleRemainSec % 60
            return String(format: OPDL10n.s(en: "%@ Waiting for peripherals · Idle %d:%02d before auto-off (no limit while in use)", zh: "%@ 等待插入外设 · 无外设闲置 %d:%02d 后自动关闭（插着使用不限时）"), speed, m, s)
        }
        return OPDL10n.s(en: "\(speed) Waiting for peripherals · Always-on when in use", zh: "\(speed) 等待插入外设 · 常开模式（插着使用不限时）")
    }
}

@MainActor
final class OPDTelemetryStore: ObservableObject {
    let bridge = OPDTelemetryBridge()

    @Published var sample: OPDCoreTelemetrySample = OPDCoreTelemetrySample()
    @Published var subsystems: [OPDSubsysEntry] = []
    @Published var history: [OPDTelemetryHistoryPoint] = []
    @Published var historyWindow: OPDHistoryWindow = .oneMin {
        didSet { reloadHistory() }
    }

    // Safe kernel switch states mirrored from hw.opd2515.*
    @Published var chargeLimitOn: Bool = false
    @Published var chargeLimitPct: Int = 80
    @Published var kernelSwitchNotes: [OPDKernelSwitch: String] = [:]
    @Published var hallEnable: Bool = false
    /// Switches that not every kernel has. One without an entry is not shown.
    @Published var optionalSwitches: [OPDKernelSwitch: Bool] = [:]
    /// What opd-unlockd has stored for them; it can differ from the kernel while a driver is not up.
    @Published var savedSwitches: [OPDKernelSwitch: Bool] = [:]
    // Written and kept across restarts by opd-unlockd (power_prefs.json)
    @Published var powerLongPressAvailable: Bool = false
    @Published var powerLongPress: Bool = false
    @Published var powerLongPressError: String = ""
    // The sound of a charger being plugged in (opd-unlockd keeps the switch)
    @Published var chargeChime: Bool = true
    @Published var chargeChimeError: String = ""
    private var chimeRequests = OPDChargeChimeRequests()
    // USB-C OTG / Host status & user preferences (kernel cold-boot default OFF; login auto-restore opt-in)
    @Published var usbStatus = OPDUsbOtgStatus()
    @Published var torchAvailable: Bool = false
    @Published var torchLevel: Int = 0
    @Published var torchMa: Int = 0
    @Published var torchError: String = ""
    @Published var usbError: String = ""
    @Published var torchPreferredLevel: Int = 2
    @Published var usbAutoEnableOnLogin: Bool {
        didSet { UserDefaults.standard.set(usbAutoEnableOnLogin, forKey: "OPDUsbAutoEnableOnLogin") }
    }
    @Published var usbPreferUsb3: Bool {
        didSet { UserDefaults.standard.set(usbPreferUsb3, forKey: "OPDUsbPreferUsb3") }
    }
    @Published var usbIdleAutoOff: Bool {
        didSet { UserDefaults.standard.set(usbIdleAutoOff, forKey: "OPDUsbIdleAutoOff") }
    }
    @Published var usbVbusMaPreset: Int {
        didSet { UserDefaults.standard.set(usbVbusMaPreset, forKey: "OPDUsbVbusMaPreset") }
    }
    // On-demand 120Hz frame pacing depth (false = mode 1 light, true = mode 2 full)
    @Published var fbPerfDeep: Bool = false

    // Optional menu bar compact indicator (default OFF -> 0 Hz polling when windows closed)
    @Published var showMenuBarMetrics: Bool {
        didSet {
            UserDefaults.standard.set(showMenuBarMetrics, forKey: "OPDShowMenuBarMetrics")
            reconcilePolling()
            onMenuBarMetricsChanged?(self)
        }
    }

    // Low-power background flight recorder (10s interval when windows closed, pauses on sleep).
    @Published var blackBoxEnabled: Bool {
        didSet {
            UserDefaults.standard.set(blackBoxEnabled, forKey: "OPDBlackBoxEnabled")
            reconcilePolling()
        }
    }
    @Published var recorderStatus = OPDDiagRecorderStatus(hasPreviousBoot: false, autoEventCount: 0, klogAvailable: false)
    @Published var requestExportSheet: Bool = false

    var onMenuBarMetricsChanged: ((OPDTelemetryStore) -> Void)?
    var onControlSwitchesChanged: (() -> Void)?

    private let kernelSwitchQueue = DispatchQueue(label: "org.unixnu.opdtouch.kernelswitch", qos: .userInitiated)
    private static let chargeLimitPctKey = "OPDChargeLimitPct"
    /// The percentage slider is being dragged; samples leave `chargeLimitPct` alone.
    var chargeLimitEditing = false
    private var chargeLimitWrites = OPDChargeLimitWrites()
    private var popoverVisible = false
    private var mainWindowVisible = false
    private var mainWindowOverviewActive = true
    private var mainWindowPowerActive = false
    private var usbStatusTimer: Timer?
    private var currentMode: Int = 0 // 0=off, 1=blackbox(10s), 2=menubar(3s), 3=popover(1s), 4=window-overview(1s+subsys)
    private var fbPerfOwned = false
    private var fbPerfAppliedMode: Int32 = -1

    init() {
        self.showMenuBarMetrics = UserDefaults.standard.bool(forKey: "OPDShowMenuBarMetrics")
        if let stored = UserDefaults.standard.object(forKey: "OPDBlackBoxEnabled") as? Bool {
            self.blackBoxEnabled = stored
        } else {
            self.blackBoxEnabled = true
        }
        self.usbAutoEnableOnLogin = UserDefaults.standard.bool(forKey: "OPDUsbAutoEnableOnLogin")
        self.usbPreferUsb3 = UserDefaults.standard.bool(forKey: "OPDUsbPreferUsb3")
        if let storedIdle = UserDefaults.standard.object(forKey: "OPDUsbIdleAutoOff") as? Bool {
            self.usbIdleAutoOff = storedIdle
        } else {
            self.usbIdleAutoOff = true
        }
        let storedPct = UserDefaults.standard.integer(forKey: Self.chargeLimitPctKey)
        if opdChargeLimitRange.contains(storedPct) { self.chargeLimitPct = storedPct }
        let storedMa = UserDefaults.standard.integer(forKey: "OPDUsbVbusMaPreset")
        self.usbVbusMaPreset = (storedMa == 1000) ? 1000 : 500
        bridge.onSampleUpdated = { [weak self] s, subs in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.sample = s
                self.subsystems = subs
                self.reloadHistory()
                OPDLogRecorder.shared.recordTick(sample: s, bridge: self.bridge, enabled: self.blackBoxEnabled)
                if s.kernelAvailable {
                    var changed = false
                    if self.chargeLimitOn != s.chgLimitOn {
                        self.chargeLimitOn = s.chgLimitOn
                        changed = true
                    }
                    let pct = self.chargeLimitWrites.percentage(shown: self.chargeLimitPct, kernelOn: s.chgLimitOn,
                                                                kernelPct: Int(s.chgLimitPct), editing: self.chargeLimitEditing)
                    if self.chargeLimitPct != pct {
                        self.chargeLimitPct = pct
                        changed = true
                    }
                    if self.hallEnable != s.hallEnable {
                        self.hallEnable = s.hallEnable
                        changed = true
                    }
                    if self.popoverVisible || self.mainWindowVisible {
                        self.refreshUsbStatusFromKernel()
                        self.refreshTorchStatusFromKernel()
                    }
                    if changed {
                        self.onControlSwitchesChanged?()
                    }
                }
                if self.showMenuBarMetrics {
                    self.onMenuBarMetricsChanged?(self)
                }
            }
        }
        refreshSwitchesFromKernel()
        applyUsbAutoRestoreIfNeeded()
        refreshRecorderStatus()
        reconcilePolling()
    }

    func refreshRecorderStatus() {
        OPDLogRecorder.shared.fetchStatus(bridge: bridge) { [weak self] st in
            Task { @MainActor [weak self] in
                self?.recorderStatus = st
            }
        }
    }

    func refreshSwitchesFromKernel() {
        let cl = Int(bridge.readChargeLimit())
        chargeLimitOn = opdChargeLimitRange.contains(cl)
        let pct = chargeLimitWrites.percentage(shown: chargeLimitPct, kernelOn: chargeLimitOn,
                                               kernelPct: cl, editing: chargeLimitEditing)
        if chargeLimitPct != pct { chargeLimitPct = pct }
        hallEnable = bridge.readHallEnable()
        let optional: [OPDKernelSwitch: Bool] = [
            .wifiAutoRejoin: opdKernelSwitchState(bridge.readWifiAutoRejoin()),
            .gpuRecover: opdKernelSwitchState(bridge.readGpuRecover())
        ].compactMapValues { $0 }
        if optionalSwitches != optional { optionalSwitches = optional }
        refreshSavedSwitches()
        refreshPowerLongPressFromKernel()
        refreshUsbStatusFromKernel()
        refreshTorchStatusFromKernel()
    }

    private func refreshSavedSwitches() {
        let revision = chimeRequests.revision
        kernelSwitchQueue.async { [weak self] in
            let status = OPDUnlockDaemonClient.send(["cmd": "status"])
            let saved = opdSavedSwitches(status)
            let chime = opdChargeChimeOn(status)
            Task { @MainActor [weak self] in
                guard let self else { return }
                if let value = self.chimeRequests.readback(chime, for: revision), self.chargeChime != value {
                    self.chargeChime = value
                }
                if self.savedSwitches != saved { self.savedSwitches = saved }
            }
        }
    }

    func refreshTorchStatusFromKernel() {
        let lvl = Int(bridge.readTorchLevel())
        if lvl < 0 {
            torchAvailable = false
            torchLevel = 0
            torchMa = 0
            return
        }
        torchAvailable = true
        torchLevel = min(max(lvl, 0), 4)
        torchMa = Int(bridge.readTorchMa())
        if torchLevel > 0 {
            torchPreferredLevel = torchLevel
        }
    }

    func setTorchLevel(_ level: Int) {
        let clamped = min(max(level, 0), 4)
        torchError = ""
        if bridge.setTorchLevel(Int32(clamped)) {
            if clamped > 0 { torchPreferredLevel = clamped }
            refreshTorchStatusFromKernel()
            onControlSwitchesChanged?()
        } else {
            refreshTorchStatusFromKernel()
            torchError = OPDL10n.s(en: "Couldn’t Apply Setting", zh: "未能设置")
        }
    }

    func toggleTorch() {
        setTorchLevel(torchLevel > 0 ? 0 : max(torchPreferredLevel, 1))
    }

    func refreshUsbStatusFromKernel() {
        let mode = bridge.readUsbOtgMode()
        let raw = bridge.readUsbStatusString()
        let parsed = OPDUsbOtgStatus.parse(raw, fallbackMode: mode)
        if usbStatus != parsed {
            usbStatus = parsed
        }
    }

    private func applyUsbAutoRestoreIfNeeded() {
        guard usbAutoEnableOnLogin, usbStatus.available, !usbStatus.isEnabled else { return }
        setUsbOtgEnabled(true)
    }

    private func finishUsbChange(_ ok: Bool, _ what: String) {
        usbError = ok ? "" : OPDL10n.s(en: "Couldn’t complete “\(what)”. The driver declined the change. The current setting is shown.", zh: "\(what)失败：驱动拒绝了这次设置，已恢复显示实际状态。")
        refreshUsbStatusFromKernel()
    }

    func setUsbOtgEnabled(_ enabled: Bool) {
        var ok = true
        if enabled {
            ok = bridge.setUsbIdleTimeoutSec(usbIdleAutoOff ? 600 : 0)
            ok = bridge.setUsbVbusMa(Int32(usbVbusMaPreset)) && ok
            ok = bridge.setUsbOtgMode(usbPreferUsb3 ? 2 : 1) && ok
        } else {
            ok = bridge.setUsbOtgMode(0)
        }
        finishUsbChange(ok, enabled ? OPDL10n.s(en: "Enable OTG", zh: "启用 OTG") : OPDL10n.s(en: "Disable OTG", zh: "关闭 OTG"))
    }

    func setUsbPreferUsb3(_ usb3: Bool) {
        usbPreferUsb3 = usb3
        if usbStatus.isEnabled {
            finishUsbChange(bridge.setUsbOtgMode(usb3 ? 2 : 1), OPDL10n.s(en: "Change USB Speed", zh: "切换 USB 速度"))
        }
    }

    func setUsbIdleAutoOff(_ autoOff: Bool) {
        usbIdleAutoOff = autoOff
        if usbStatus.available {
            finishUsbChange(bridge.setUsbIdleTimeoutSec(autoOff ? 600 : 0), OPDL10n.s(en: "Set Automatic Shutoff", zh: "设置自动关闭"))
        }
    }

    func setUsbVbusMaPreset(_ ma: Int) {
        let clamped = (ma == 1000) ? 1000 : 500
        usbVbusMaPreset = clamped
        if usbStatus.available {
            finishUsbChange(bridge.setUsbVbusMa(Int32(clamped)), OPDL10n.s(en: "Set Output Current Limit", zh: "设置供电限流"))
        }
    }

    func setChargeLimit(enabled: Bool, pct: Int? = nil) {
        let targetPct = min(max(pct ?? chargeLimitPct, opdChargeLimitRange.lowerBound), opdChargeLimitRange.upperBound)
        let val = enabled ? targetPct : 0
        chargeLimitOn = enabled
        chargeLimitPct = targetPct
        UserDefaults.standard.set(targetPct, forKey: Self.chargeLimitPctKey)
        storeKernelSwitch(.chargeLimit, value: val) { $0.setChargeLimit(Int32(val)) }
    }

    func setHallEnable(_ on: Bool) {
        hallEnable = on
        storeKernelSwitch(.hallCover, value: on) { $0.setHallEnable(on) }
    }

    func setOptionalSwitch(_ sw: OPDKernelSwitch, _ on: Bool) {
        optionalSwitches[sw] = on
        savedSwitches[sw] = nil // read again once the service has answered
        storeKernelSwitch(sw, value: on)
    }

    /// Hands the value to opd-unlockd, which writes the kernel and keeps it across restarts. Without a service that can
    /// store it, `directWrite` sets the kernel until the next restart, except for switches that only root can write. The
    /// switch then shows what the kernel reports.
    private func storeKernelSwitch(
        _ sw: OPDKernelSwitch,
        value: Any,
        directWrite: @escaping (OPDTelemetryBridge) -> Bool = { _ in false }
    ) {
        if sw == .chargeLimit { chargeLimitWrites.begin() }
        kernelSwitchNotes[sw] = nil
        nonisolated(unsafe) let bridge = self.bridge
        let request: [String: Any] = ["cmd": "set_power_prefs", sw.rawValue: value]
        kernelSwitchQueue.async { [weak self] in
            let resp = OPDUnlockDaemonClient.send(request)
            let note: String?
            switch opdPlanKernelSwitch(ok: (resp?["ok"] as? Bool) == true, error: resp?["error"] as? String, rootOnly: sw.rootOnly) {
            case .saved:
                note = nil
            case .writeUntilRestart(let hint):
                note = directWrite(bridge) ? hint : OPDL10n.s(en: "The driver is unavailable or this kernel doesn’t support the setting.", zh: "设置失败：驱动未就绪或当前内核不支持。")
            case .failed(let message):
                note = message
            }
            Task { @MainActor [weak self] in
                guard let self else { return }
                if sw == .chargeLimit { self.chargeLimitWrites.finish() }
                self.kernelSwitchNotes[sw] = note
                self.refreshSwitchesFromKernel()
                self.onControlSwitchesChanged?()
            }
        }
    }

    func refreshPowerLongPressFromKernel() {
        let v = bridge.readPowerLongPress()
        powerLongPressAvailable = v >= 0
        powerLongPress = v == 1
    }

    func setPowerLongPress(_ on: Bool) {
        powerLongPress = on
        powerLongPressError = ""
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(["cmd": "set_power_prefs", "longPressShutdown": on])
            await MainActor.run {
                if (resp?["ok"] as? Bool) != true {
                    switch resp?["error"] as? String {
                    case nil: self.powerLongPressError = OPDL10n.s(en: "Couldn’t save the setting. Install OPDUnlock to run the opd-unlockd service.", zh: "设置失败：opd-unlockd 未响应，请先安装 OPDUnlock 组件。")
                    case "unknown_cmd": self.powerLongPressError = OPDL10n.s(en: "Couldn’t save the setting. Update OPDUnlock to use a newer opd-unlockd service.", zh: "设置失败：opd-unlockd 版本过旧，请更新 OPDUnlock 组件。")
                    case let err?: self.powerLongPressError = OPDL10n.s(en: "Couldn’t save the setting. \(opdUnlockErrorText(error: err, detail: nil)).", zh: "设置失败：\(opdUnlockErrorText(error: err, detail: nil))。")
                    }
                }
                self.refreshPowerLongPressFromKernel()
            }
        }
    }

    func setChargeChime(_ on: Bool) {
        // Save taps in order. Only the latest tap may change the displayed value or error.
        let revision = chimeRequests.beginWrite()
        chargeChime = on
        chargeChimeError = ""
        kernelSwitchQueue.async { [weak self] in
            let resp = OPDUnlockDaemonClient.send(["cmd": "set_power_prefs", "chargeChime": on])
            let saved = (resp?["ok"] as? Bool) == true
            let error = resp?["error"] as? String
            Task { @MainActor [weak self] in
                guard let self, self.chimeRequests.accepts(revision) else { return }
                if !saved {
                    switch error {
                    case nil: self.chargeChimeError = OPDL10n.s(en: "Couldn’t save the setting. Install OPDUnlock to run the opd-unlockd service.", zh: "设置失败：opd-unlockd 未响应，请先安装 OPDUnlock 组件。")
                    case "unknown_cmd", "bad_request": self.chargeChimeError = OPDL10n.s(en: "Couldn’t save the setting. Update OPDUnlock to use a newer opd-unlockd service.", zh: "设置失败：opd-unlockd 版本过旧，请更新 OPDUnlock 组件。")
                    case let err?: self.chargeChimeError = OPDL10n.s(en: "Couldn’t save the setting. \(opdUnlockErrorText(error: err, detail: nil)).", zh: "设置失败：\(opdUnlockErrorText(error: err, detail: nil))。")
                    }
                }
                self.refreshSavedSwitches()
            }
        }
    }

    func setFbPerfDeep(_ deep: Bool) {
        fbPerfDeep = deep
        reconcileFbPerf()
        let overviewLive = mainWindowVisible && mainWindowOverviewActive
        if overviewLive || popoverVisible {
            bridge.sampleNowIncludeSubsystems(overviewLive)
        }
    }

    private func reconcileFbPerf() {
        let shouldRun = (mainWindowVisible && mainWindowOverviewActive) || popoverVisible
        if shouldRun {
            let desired: Int32 = fbPerfDeep ? 2 : 1
            if !fbPerfOwned {
                let cur = bridge.readFbPerfMode()
                if cur == 0 {
                    if bridge.setFbPerfMode(desired) {
                        fbPerfOwned = true
                        fbPerfAppliedMode = desired
                    }
                }
                // If cur > 0, an external probe (e.g. serial `fb perf reset`) owns it; don't override or stop it.
            } else if fbPerfAppliedMode != desired {
                if bridge.setFbPerfMode(desired) {
                    fbPerfAppliedMode = desired
                }
            }
        } else if fbPerfOwned {
            _ = bridge.setFbPerfMode(0)
            fbPerfOwned = false
            fbPerfAppliedMode = 0
        }
    }

    func setPopoverVisible(_ visible: Bool) {
        popoverVisible = visible
        if visible { refreshUsbStatusFromKernel() }
        reconcilePolling()
    }

    func setMainWindowVisible(_ visible: Bool) {
        mainWindowVisible = visible
        if visible { refreshUsbStatusFromKernel() }
        reconcilePolling()
    }

    func setMainWindowOverviewActive(_ active: Bool) {
        guard mainWindowOverviewActive != active else { return }
        mainWindowOverviewActive = active
        reconcilePolling()
    }

    func setMainWindowPowerActive(_ active: Bool) {
        mainWindowPowerActive = active
        reconcileUsbStatusTimer()
    }

    /// The power page shows the live USB state and its countdown; background sampling is too slow or off for that.
    private func reconcileUsbStatusTimer() {
        let want = mainWindowVisible && mainWindowPowerActive
        guard want != (usbStatusTimer != nil) else { return }
        usbStatusTimer?.invalidate()
        usbStatusTimer = nil
        guard want else { return }
        let timer = Timer.scheduledTimer(withTimeInterval: 2.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, !self.bridge.samplingPaused else { return }
                self.refreshUsbStatusFromKernel()
            }
        }
        timer.tolerance = 0.5
        usbStatusTimer = timer
    }

    func reconcilePolling() {
        reconcileUsbStatusTimer()
        let desired: Int
        if mainWindowVisible && mainWindowOverviewActive { desired = 4 }
        else if popoverVisible { desired = 3 }
        else if showMenuBarMetrics { desired = 2 }
        else if blackBoxEnabled { desired = 1 }
        else { desired = 0 }

        reconcileFbPerf()
        guard desired != currentMode else { return }
        currentMode = desired
        switch desired {
        case 4:
            bridge.startPolling(withInterval: 1.0, includeSubsystems: true)
        case 3:
            bridge.startPolling(withInterval: 1.0, includeSubsystems: false)
        case 2:
            bridge.startPolling(withInterval: 3.0, includeSubsystems: false)
        case 1:
            bridge.startPolling(withInterval: 10.0, includeSubsystems: false)
        default:
            bridge.stopPolling()
        }
    }

    func stop() {
        mainWindowVisible = false
        popoverVisible = false
        currentMode = 0
        reconcileUsbStatusTimer()
        reconcileFbPerf()
        bridge.stopPolling()
    }

    func reloadHistory() {
        history = bridge.history(forWindowSeconds: historyWindow.rawValue)
    }

    func subsys(id: String) -> OPDSubsysEntry? {
        subsystems.first(where: { $0.subsysId == id })
    }

    var menuBarMetricsTitle: String {
        guard showMenuBarMetrics, sample.kernelAvailable else { return "" }
        let drain = OPDL10n.s(en: "Drain", zh: "放电") + " " + opdBatteryDrainText(sample.batteryDischargeW, compact: true)
        let t = sample.tsensMaxC
        return t > -50 ? drain + String(format: " · %.0f°C", t) : drain
    }
}

// MARK: - Compact Sparkline & Bar Primitives (Zero-Dependency Canvas)

struct OPDSparklineView: View {
    let values: [Double]
    let color: Color
    let minVal: Double?
    let maxVal: Double?
    var fillOpacity: Double = 0.24

    var body: some View {
        Canvas { ctx, size in
            guard values.count >= 2, size.width > 2, size.height > 2 else { return }
            let lo = minVal ?? (values.lazy.filter(\.isFinite).min() ?? 0)
            let rawHi = maxVal ?? (values.lazy.filter(\.isFinite).max() ?? 1)
            let hi = max(rawHi, lo + 0.001)
            let stepX = size.width / CGFloat(values.count - 1)

            for segment in opdSparklineSegments(values) where segment.count >= 2 {
                var line = Path()
                for i in segment.indices {
                        let v = segment[i]
                    let x = CGFloat(i) * stepX
                    let frac = min(max((v - lo) / (hi - lo), 0), 1)
                    let y = size.height - frac * (size.height - 2) - 1
                    if i == segment.startIndex { line.move(to: CGPoint(x: x, y: y)) }
                    else { line.addLine(to: CGPoint(x: x, y: y)) }
                }
                var area = line
                area.addLine(to: CGPoint(x: CGFloat(segment.endIndex - 1) * stepX, y: size.height))
                area.addLine(to: CGPoint(x: CGFloat(segment.startIndex) * stepX, y: size.height))
                area.closeSubpath()

                ctx.fill(area, with: .linearGradient(
                    Gradient(colors: [color.opacity(fillOpacity), color.opacity(0.02)]),
                    startPoint: CGPoint(x: 0, y: 0),
                    endPoint: CGPoint(x: 0, y: size.height)
                ))
                ctx.stroke(line, with: .color(color), lineWidth: 1.5)
            }
        }
    }
}

struct OPDDualSparklineView: View {
    let rx: [Double]
    let tx: [Double]

    var body: some View {
        let peak = max((rx.max() ?? 0), (tx.max() ?? 0), 10.0)
        ZStack {
            OPDSparklineView(values: rx, color: .blue, minVal: 0, maxVal: peak, fillOpacity: 0.25)
            OPDSparklineView(values: tx, color: .purple, minVal: 0, maxVal: peak, fillOpacity: 0.16)
        }
    }
}

struct OPDBatteryLimitBar: View {
    let socPct: Int
    let limitOn: Bool
    let limitPct: Int
    let charging: Bool

    var body: some View {
        GeometryReader { geo in
            let w = max(geo.size.width, 10)
            let socFrac = CGFloat(min(max(socPct, 0), 100)) / 100.0
            let limFrac = CGFloat(min(max(limitPct, 60), 95)) / 100.0
            let fillColor: Color = socPct <= 15 ? .red : (charging ? .green : .white)

            ZStack(alignment: .leading) {
                Capsule()
                    .fill(Color.white.opacity(0.22))
                    .frame(height: 5)
                Capsule()
                    .fill(fillColor.opacity(0.95))
                    .frame(width: max(w * socFrac, 4), height: 5)
                if limitOn {
                    Rectangle()
                        .fill(Color.yellow)
                        .frame(width: 2, height: 9)
                        .offset(x: max(0, min(w - 2, w * limFrac - 1)))
                }
            }
            .frame(height: 9)
        }
        .frame(height: 9)
    }
}

// MARK: - Main Slim Menu Bar Popover (<= 295 pt, Crystal-Clear Liquid Glass)

@available(macOS 26.0, *)
struct OPDPopoverView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    let onDismiss: () -> Void
    let onOpenMainWindow: (OPDControlCenterSection) -> Void
    let onHeightChange: (CGFloat) -> Void

    private var s: OPDCoreTelemetrySample { telemetry.sample }
    private var recent40: [OPDTelemetryHistoryPoint] { Array(telemetry.history.suffix(40)) }
    private var budgetMs: Double {
        let hz = Double(max(Int(s.dpuRefreshHz), 60))
        return 1000.0 / hz
    }

    var body: some View {
        GlassEffectContainer(spacing: 7) {
            VStack(spacing: 7) {
                // 1. Power & Battery
                powerCard
                // 2. SoC Clocks & Thermal
                socCard
                // 3. Frame Pacing & Wi-Fi
                frameAndWifiCard
                // 3.5. USB-C OTG Quick Toggle (ColorOS-style on-demand peripheral switch)
                if telemetry.usbStatus.available {
                    usbOtgStrip
                }
                // 3.6. Rear Torch Quick Toggle (PM8550 MVFlash 4-level safe torch)
                if telemetry.torchAvailable {
                    torchStrip
                }
                // 4. SMMU 7-LED Strip + Entry Capsules
                healthAndEntryRow
                // 5. Dual-OS Reboot Row (Confirmation-guarded)
                rebootRow
            }
        }
        .padding(8)
        .frame(width: 348)
        .fixedSize(horizontal: true, vertical: true)
        .onGeometryChange(for: CGFloat.self) { $0.size.height } action: { h in
            onHeightChange(h)
        }
        .environment(\.colorScheme, .dark)
    }

    private var powerCard: some View {
        let powerW = s.batteryDischargeW
        let charging = powerW.isFinite && s.ibatMa > 0
        let recentPower = recent40.map(\.powerW)
        return VStack(spacing: 5) {
            HStack(alignment: .center, spacing: 8) {
                VStack(alignment: .leading, spacing: 1) {
                    HStack(spacing: 4) {
                        Image(systemName: charging ? "bolt.batteryblock.fill" : "battery.75percent")
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(charging ? .green : .white.opacity(0.85))
                        Text(OPDL10n.s(en: "Drain", zh: "放电") + " " + opdBatteryDrainText(powerW, compact: false))
                            .lineLimit(1)
                            .minimumScaleFactor(0.8)
                            .font(.system(size: 16, weight: .bold, design: .rounded).monospacedDigit())
                            .foregroundStyle(.white)
                            .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                    }
                    Text(powerW.isFinite ? "\(s.socPct)% · \(s.ibatMa) mA · \(String(format: "%.2fV", Double(s.vbatMv) / 1000.0))"
                         : OPDL10n.s(en: "No battery reading", zh: "暂无电池读数"))
                        .font(.system(size: 10, weight: .medium).monospacedDigit())
                        .foregroundStyle(.white.opacity(0.78))
                        .lineLimit(1)
                }
                Spacer(minLength: 4)
                OPDSparklineView(
                    values: recentPower,
                    color: charging ? .green : (powerW > 5.0 ? .orange : .mint),
                    minVal: 0,
                    maxVal: max(recentPower.lazy.filter(\.isFinite).max() ?? 4.0, 4.0)
                )
                .frame(width: 112, height: 26)
            }
            OPDBatteryLimitBar(
                socPct: Int(s.socPct),
                limitOn: s.chgLimitOn,
                limitPct: Int(s.chgLimitPct),
                charging: charging
            )
            .opacity(powerW.isFinite ? 1 : 0)
            .accessibilityHidden(!powerW.isFinite)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private var socCard: some View {
        let tColor: Color = s.tsensMaxC >= 85 ? .red : (s.tsensMaxC >= 70 ? .orange : .green)
        return VStack(spacing: 4) {
            HStack {
                Label(OPDL10n.s(en: "SoC frequency", zh: "SoC 频率"), systemImage: "cpu")
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.88))
                Spacer()
                Text(s.tsensMaxC > -50 ? String(format: OPDL10n.s(en: "Peak %.1f°C", zh: "峰值 %.1f°C"), s.tsensMaxC) : "TSENS --")
                    .font(.system(size: 10, weight: .semibold, design: .rounded).monospacedDigit())
                    .foregroundStyle(tColor)
                    .padding(.horizontal, 6)
                    .padding(.vertical, 1.5)
                    .background(Color.black.opacity(0.26), in: Capsule())
            }
            HStack(spacing: 8) {
                miniFreqBar(label: "Perf", mhz: Int(s.cpuPerfMhz), maxMhz: 3321, color: .blue)
                miniFreqBar(label: "Prime", mhz: Int(s.cpuPrimeMhz), maxMhz: 3802, color: .purple)
                miniFreqBar(label: "GPU", mhz: Int(s.gpuMhz), maxMhz: 1225, color: .mint)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 7)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private func miniFreqBar(label: String, mhz: Int, maxMhz: Int, color: Color) -> some View {
        let frac = CGFloat(min(max(Double(mhz) / Double(maxMhz), 0), 1))
        return VStack(alignment: .leading, spacing: 2) {
            HStack {
                Text(label)
                    .font(.system(size: 9.5, weight: .medium))
                    .foregroundStyle(.white.opacity(0.75))
                Spacer()
                Text(mhz >= 1000 ? String(format: "%.2fG", Double(mhz) / 1000.0) : "\(mhz)M")
                    .font(.system(size: 9.5, weight: .semibold, design: .rounded).monospacedDigit())
                    .foregroundStyle(.white)
            }
            GeometryReader { geo in
                ZStack(alignment: .leading) {
                    Capsule().fill(Color.white.opacity(0.20)).frame(height: 4)
                    Capsule().fill(color).frame(width: max(geo.size.width * frac, 3), height: 4)
                }
            }
            .frame(height: 4)
        }
        .frame(maxWidth: .infinity)
    }

    private var frameAndWifiCard: some View {
        let p99s = recent40.suffix(24).map(\.frameP99Ms)
        let rxKB = s.wifiRxBps / 1024.0
        let txKB = s.wifiTxBps / 1024.0
        return HStack(spacing: 10) {
            // Frame pacing mini bar strip
            VStack(alignment: .leading, spacing: 3) {
                HStack {
                    Text("\(s.dpuRefreshHz)Hz")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.9))
                    Spacer()
                    Text(s.fbPerfActive ? String(format: "P99 %.1fms", s.frameP99Ms) : OPDL10n.s(en: "Not sampled", zh: "未采样"))
                        .font(.system(size: 9.5, weight: .medium, design: .rounded).monospacedDigit())
                        .foregroundStyle(!s.fbPerfActive ? .white.opacity(0.55) : (s.frameP99Ms > budgetMs * 1.15 ? .orange : .white.opacity(0.8)))
                }
                Canvas { ctx, size in
                    let maxMs = max(budgetMs * 2.0, 16.6)
                    let budgetY = size.height - CGFloat(budgetMs / maxMs) * size.height
                    var ref = Path()
                    ref.move(to: CGPoint(x: 0, y: budgetY))
                    ref.addLine(to: CGPoint(x: size.width, y: budgetY))
                    ctx.stroke(ref, with: .color(.red.opacity(0.65)), style: StrokeStyle(lineWidth: 1, dash: [3, 2]))

                    let n = max(p99s.count, 1)
                    let bw = max((size.width - CGFloat(n - 1) * 1.5) / CGFloat(n), 2)
                    for (i, v) in p99s.enumerated() {
                        let frac = min(max(v / maxMs, 0.04), 1.0)
                        let bh = CGFloat(frac) * size.height
                        let x = CGFloat(i) * (bw + 1.5)
                        let rect = CGRect(x: x, y: size.height - bh, width: bw, height: bh)
                        let col: Color = v > budgetMs * 1.3 ? .red : (v > budgetMs * 1.05 ? .orange : .green)
                        ctx.fill(Path(roundedRect: rect, cornerRadius: 1), with: .color(col.opacity(0.9)))
                    }
                }
                .frame(height: 20)
            }
            .frame(maxWidth: .infinity)

            Rectangle().fill(Color.white.opacity(0.18)).frame(width: 0.75, height: 32)

            // Wi-Fi RX/TX mini sparkline
            VStack(alignment: .leading, spacing: 3) {
                HStack {
                    Text("Wi-Fi")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.9))
                    Spacer()
                    Text("↓\(fmtRate(rxKB)) ↑\(fmtRate(txKB))")
                        .font(.system(size: 9, weight: .medium, design: .rounded).monospacedDigit())
                        .foregroundStyle(.white.opacity(0.8))
                        .lineLimit(1)
                }
                OPDDualSparklineView(
                    rx: recent40.map(\.wifiRxKBps),
                    tx: recent40.map(\.wifiTxKBps)
                )
                .frame(height: 20)
            }
            .frame(maxWidth: .infinity)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 7)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private var usbOtgStrip: some View {
        let st = telemetry.usbStatus
        let activeColor: Color = st.hostActive ? .green : (st.isEnabled ? .cyan : .white.opacity(0.75))
        return HStack(spacing: 8) {
            Image(systemName: st.hostActive ? "cable.connector.horizontal" : "cable.connector")
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(activeColor)
            Text("USB-C OTG")
                .font(.system(size: 10.5, weight: .semibold))
                .foregroundStyle(.white.opacity(0.92))
            Text(telemetry.usbError.isEmpty ? st.shortStatusText : OPDL10n.s(en: "Couldn’t apply the change. The current setting is shown.", zh: "设置失败，已恢复实际状态"))
                .font(.system(size: 9.5, weight: .medium).monospacedDigit())
                .foregroundStyle(st.isEnabled ? activeColor : .white.opacity(0.68))
                .lineLimit(1)
                .truncationMode(.tail)
            Spacer(minLength: 4)
            Button {
                telemetry.setUsbOtgEnabled(!st.isEnabled)
            } label: {
                Text(st.isEnabled ? OPDL10n.s(en: "Enabled", zh: "已开启") : OPDL10n.s(en: "On", zh: "开启"))
                    .font(.system(size: 10, weight: .semibold))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 10)
                    .frame(height: 22)
                    .background(
                        (st.isEnabled ? Color.accentColor.opacity(0.85) : Color.white.opacity(0.16)),
                        in: Capsule()
                    )
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 6)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
    }

    private var torchStrip: some View {
        let on = telemetry.torchLevel > 0
        let accent: Color = on ? .yellow : .white.opacity(0.75)
        return HStack(spacing: 6) {
            Image(systemName: on ? "flashlight.on.fill" : "flashlight.off.fill")
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(accent)
            Text(OPDL10n.s(en: "Flashlight", zh: "手电筒"))
                .font(.system(size: 10.5, weight: .semibold))
                .foregroundStyle(.white.opacity(0.92))
            if !telemetry.torchError.isEmpty {
                Text(telemetry.torchError)
                    .font(.system(size: 9.5, weight: .medium))
                    .foregroundStyle(.orange)
            } else if on {
                Text("\(telemetry.torchMa)mA")
                    .font(.system(size: 9.5, weight: .medium, design: .rounded).monospacedDigit())
                    .foregroundStyle(.yellow.opacity(0.95))
            }
            Spacer(minLength: 4)
            HStack(spacing: 3) {
                ForEach(1...4, id: \.self) { lvl in
                    let sel = telemetry.torchLevel == lvl
                    Button {
                        telemetry.setTorchLevel(sel ? 0 : lvl)
                    } label: {
                        Text("\(lvl)")
                            .font(.system(size: 9.5, weight: .semibold, design: .rounded).monospacedDigit())
                            .foregroundStyle(sel ? .black : .white.opacity(0.85))
                            .frame(width: 20, height: 20)
                            .background(
                                (sel ? Color.yellow : Color.white.opacity(0.14)),
                                in: Circle()
                            )
                            .contentShape(Circle())
                    }
                    .buttonStyle(.plain)
                    .help(OPDL10n.s(en: "Flashlight level \(lvl) (\(lvl * 50) mA)", zh: "手电筒档位 \(lvl) (\(lvl * 50) mA)"))
                }
            }
            Button {
                telemetry.toggleTorch()
            } label: {
                Text(on ? OPDL10n.s(en: "Close", zh: "关闭") : OPDL10n.s(en: "On", zh: "开启"))
                    .font(.system(size: 10, weight: .semibold))
                    .foregroundStyle(on ? .black : .white)
                    .padding(.horizontal, 9)
                    .frame(height: 22)
                    .background(
                        (on ? Color.yellow : Color.white.opacity(0.16)),
                        in: Capsule()
                    )
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 6)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
    }

    private var healthAndEntryRow: some View {
        HStack(spacing: 6) {
            // 7-channel SMMU LED strip
            HStack(spacing: 3.5) {
                ForEach(0..<kOPDSmmuCbs.count, id: \.self) { i in
                    let cb = kOPDSmmuCbs[i]
                    let fsr: UInt32 = i < s.smmuCbFsr.count ? s.smmuCbFsr[i].uint32Value : 0xFFFF_FFFF
                    let present = OPDTelemetryBridge.smmuFsrIsPresent(fsr)
                    let fault = OPDTelemetryBridge.smmuFsrIsFault(fsr, forCb: Int32(cb))
                    Circle()
                        .fill(!present ? Color.white.opacity(0.32) : (fault ? Color.red : Color.green))
                        .frame(width: fault ? 7.5 : 6, height: fault ? 7.5 : 6)
                        .help("\(kOPDSmmuLabels[i]): FSR=0x\(String(fsr, radix: 16))")
                }
                if s.smmuErrCount > 0 {
                    Text("ERR \(s.smmuErrCount)")
                        .font(.system(size: 9, weight: .bold).monospacedDigit())
                        .foregroundStyle(.red)
                        .lineLimit(1)
                        .fixedSize()
                } else {
                    Text("SMMU")
                        .font(.system(size: 9, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.82))
                        .lineLimit(1)
                        .fixedSize()
                }
            }
            .padding(.horizontal, 8)
            .frame(height: 28)
            .glassEffect(.clear.tint(kCCGlassTint), in: .capsule)

            Spacer(minLength: 2)

            Button {
                onDismiss()
                onOpenMainWindow(.overview)
            } label: {
                Label(OPDL10n.s(en: "Full panel…", zh: "完整面板…"), systemImage: "gauge.with.dots.needle.67percent")
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
                    .fixedSize()
                    .foregroundStyle(.white)
                    .padding(.horizontal, 9)
                    .frame(height: 28)
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)

            Button {
                telemetry.requestExportSheet = true
                onDismiss()
                onOpenMainWindow(.overview)
            } label: {
                Image(systemName: "doc.text.below.ecg")
                    .font(.system(size: 11, weight: .semibold))
                    .foregroundStyle(.white)
                    .frame(width: 28, height: 28)
                    .contentShape(Circle())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .circle)
            .help(OPDL10n.s(en: "Save sanitized diagnostics package (.zip)", zh: "保存脱敏诊断日志包 (.zip)"))

            Button {
                onDismiss()
                onOpenMainWindow(.touch)
            } label: {
                Label(OPDL10n.s(en: "Settings…", zh: "设置…"), systemImage: "gearshape.fill")
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
                    .fixedSize()
                    .foregroundStyle(.white)
                    .padding(.horizontal, 9)
                    .frame(height: 28)
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)
        }
    }

    private var rebootRow: some View {
        HStack(spacing: 8) {
            Button {
                onDismiss()
                store.confirmAndReboot(toGbl: false)
            } label: {
                HStack(spacing: 4) {
                    Image(systemName: "arrow.triangle.2.circlepath")
                        .font(.system(size: 10, weight: .semibold))
                    Text(OPDL10n.s(en: "Reboot to Android", zh: "重启到 Android"))
                        .font(.system(size: 11, weight: .semibold))
                }
                .foregroundStyle(.white)
                .shadow(color: .black.opacity(0.26), radius: 2, y: 0.5)
                .frame(maxWidth: .infinity, minHeight: 27)
                .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)

            Button {
                onDismiss()
                store.confirmAndReboot(toGbl: true)
            } label: {
                HStack(spacing: 4) {
                    Image(systemName: "bolt.horizontal.circle")
                        .font(.system(size: 10, weight: .semibold))
                    Text("GBL Fastboot")
                        .font(.system(size: 11, weight: .semibold))
                }
                .foregroundStyle(.white.opacity(0.92))
                .shadow(color: .black.opacity(0.26), radius: 2, y: 0.5)
                .frame(maxWidth: .infinity, minHeight: 27)
                .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)
        }
    }

    private func fmtRate(_ kbps: Double) -> String {
        if kbps >= 1024 { return String(format: "%.1fM", kbps / 1024.0) }
        return String(format: "%.0fK", kbps)
    }
}
