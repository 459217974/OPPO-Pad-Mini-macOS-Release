// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase M4.4: Native macOS 27 grouped Form settings pages (migrated from bloated popover):
//   1. OPDTouchSettingsView
//   2. OPDKeyboardSettingsView
//   3. OPDDisplaySensorsSettingsView (with integrated HiDPI scale switcher)
//   4. OPDPowerSystemSettingsView (charge limit, unlock/autologin, menu bar metrics, dual-OS reboot)

import AppKit
import CoreGraphics
import SwiftUI

// MARK: - 1. Touch & Gestures

@available(macOS 26.0, *)
struct OPDTouchSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController

    var body: some View {
        Form {
            Section("交互模式") {
                Picker("当前模式", selection: Binding(
                    get: { store.mode },
                    set: { store.selectMode($0) }
                )) {
                    Text("直触（多点）").tag(UInt32(1))
                    Text("虚拟触控板").tag(UInt32(4))
                    Text("鼠标（兼容）").tag(UInt32(2))
                }
                .pickerStyle(.segmented)
            }

            Section("指针与滚动速度") {
                HStack {
                    Text("跟踪速度")
                    Slider(value: Binding(
                        get: { store.trackingScale },
                        set: { store.bridge.setTrackingScaleValue($0) }
                    ), in: 0.0...3.0)
                    Text(String(format: "%.2fx", store.gainMultiplier))
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                        .frame(width: 48, alignment: .trailing)
                }
                HStack {
                    Text("滚动速度")
                    Slider(value: Binding(
                        get: { store.scrollScale },
                        set: { store.bridge.setScrollScaleValue($0) }
                    ), in: 0.0...1.0)
                    Text(store.scrollScale < 0.25 ? "细腻" : (store.scrollScale < 0.65 ? "适中" : "快速"))
                        .foregroundStyle(.secondary)
                        .frame(width: 48, alignment: .trailing)
                }
            }

            Section("基础触控开关") {
                Toggle("自然滚动", isOn: Binding(get: { store.naturalScroll }, set: { store.bridge.setNaturalScrollValue($0) }))
                Toggle("双指右键", isOn: Binding(get: { store.twoFingerRightClick }, set: { store.bridge.setTwoFingerRightClickValue($0) }))
                Toggle("双击拖移", isOn: Binding(get: { store.tapDrag }, set: { store.bridge.setTapDragValue($0) }))
            }

            Section("拖移与辅助点按") {
                Toggle("三指拖移（调度中心自动让位四指）", isOn: Binding(get: { store.threeFingerDrag }, set: { store.bridge.setThreeFingerDragValue($0) }))
                Toggle("双击拖移锁定（420ms 接力）", isOn: Binding(get: { store.dragLock }, set: { store.bridge.setDragLockValue($0) }))
                Toggle("三指轻点查询（词典 / 预览）", isOn: Binding(get: { store.threeFingerLookup }, set: { store.bridge.setThreeFingerLookupValue($0) }))
                Picker("角落点按右键", selection: Binding(
                    get: { store.cornerSecondaryClick },
                    set: { store.bridge.setCornerSecondaryClickValue($0) }
                )) {
                    Text("关").tag(UInt8(0))
                    Text("左下角").tag(UInt8(1))
                    Text("右下角").tag(UInt8(2))
                }
            }

            Section("缩放与页面导航") {
                Toggle("双指捏合缩放（Cmd +/-）", isOn: Binding(get: { store.twoFingerPinch }, set: { store.bridge.setTwoFingerPinchValue($0) }))
                Toggle("双指轻扫前进 / 后退", isOn: Binding(get: { store.swipeNav }, set: { store.bridge.setSwipeNavValue($0) }))
                Toggle("双指轻点两下智能缩放", isOn: Binding(get: { store.smartZoom }, set: { store.bridge.setSmartZoomValue($0) }))
                Toggle("双指惯性滚动", isOn: Binding(get: { store.inertiaScroll }, set: { store.bridge.setInertiaScrollValue($0) }))
            }

            Section("系统多指手势") {
                Toggle("右边缘双指左滑 · 通知中心", isOn: Binding(get: { store.rightEdgeNotif }, set: { store.bridge.setRightEdgeNotifValue($0) }))
                Toggle("四~五指张开/捏合 · 桌面/启动台", isOn: Binding(get: { store.showDesktopPinch }, set: { store.bridge.setShowDesktopPinchValue($0) }))
                Toggle("触控板三指上下 · 调度中心", isOn: Binding(get: { store.threeFingerVert }, set: { store.bridge.setThreeFingerVertValue($0) }))
                Toggle("触控板三指左右 · 切换空间", isOn: Binding(get: { store.threeFingerHoriz }, set: { store.bridge.setThreeFingerHorizValue($0) }))
                Toggle("触控板四指上下 · 调度中心", isOn: Binding(get: { store.fourFingerVert }, set: { store.bridge.setFourFingerVertValue($0) }))
                Toggle("触控板四指左右 · 切换空间", isOn: Binding(get: { store.fourFingerHoriz }, set: { store.bridge.setFourFingerHorizValue($0) }))
            }

            Section("模式切换与防误触") {
                Toggle("四指手势切换 直触 / 触控板", isOn: Binding(get: { store.fourFingerToggle }, set: { store.bridge.setFourFingerToggleValue($0) }))
                Picker("四指切换触发方式", selection: Binding(
                    get: { store.fourFingerSingleTapToggle },
                    set: { store.bridge.setFourFingerSingleTapToggleValue($0) }
                )) {
                    Text("双击").tag(false)
                    Text("轻点").tag(true)
                }
                .pickerStyle(.segmented)
                Toggle("左右边缘防误触", isOn: Binding(get: { store.edgeFilter }, set: { store.bridge.setEdgeFilterValue($0) }))
                Toggle("直触长按右键精点辅助（520ms）", isOn: $kbd.precisionLongPressRightClick)
            }

            Section {
                HStack {
                    Button("打开系统触控板设置…") {
                        store.openNativeTrackpadSettings()
                    }
                    Spacer()
                    Button("恢复触控默认设置", role: .destructive) {
                        store.bridge.resetTouchDefaults()
                        kbd.precisionLongPressRightClick = true
                    }
                }
                Text("只重置本页的速度、手势和防误触开关。触控模式、屏幕旋转和音量键方向保持不变。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
    }
}

// MARK: - 2. Virtual Keyboard

@available(macOS 26.0, *)
struct OPDKeyboardSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController
    @State private var trusted = false

    var body: some View {
        Form {
            Section("状态") {
                HStack {
                    Label(kbd.isVisible ? "虚拟键盘当前已显示" : "虚拟键盘已收起",
                          systemImage: kbd.isVisible ? "keyboard.fill" : "keyboard")
                    Spacer()
                    Button(kbd.isVisible ? "收起键盘" : "呼出键盘") {
                        kbd.toggle()
                    }
                }
                if store.hasExternalHardwareKeyboard {
                    Label("检测到外接物理键盘在线", systemImage: "keyboard.badge.ellipsis")
                        .foregroundStyle(.secondary)
                }
            }

            Section("外观与形态") {
                Picker("键盘外观", selection: $kbd.themeMode) {
                    ForEach(OPDKeyboardThemeMode.allCases, id: \.rawValue) { tm in
                        Label(tm.label, systemImage: tm.symbol).tag(tm)
                    }
                }
                .pickerStyle(.segmented)

                Picker("键盘形态", selection: $kbd.presentationMode) {
                    ForEach(OPDKeyboardPresentationMode.allCases, id: \.rawValue) { pm in
                        Label(pm.label, systemImage: pm.symbol).tag(pm)
                    }
                }
                .pickerStyle(.segmented)

                Picker("横屏布局", selection: $kbd.landscapeLayoutStyle) {
                    ForEach(OPDLandscapeLayoutStyle.allCases, id: \.rawValue) { ls in
                        Text(ls.label).tag(ls)
                    }
                }
                .pickerStyle(.segmented)
            }

            Section("输入与弹出行为") {
                Toggle("按键敲击音效", isOn: $kbd.keySoundEnabled)
                Toggle("动态相邻热区偏移（实验性）", isOn: $kbd.dynamicHitBiasEnabled)
                Toggle("按键下滑输入角标符号", isOn: $kbd.keyFlickEnabled)
                Toggle("长按按键选择变体字符", isOn: $kbd.longPressVariantsEnabled)
                Toggle("按住空格滑动移动光标", isOn: $kbd.spaceCursorEnabled)
                Toggle("滑到另一个字母上停住时换键", isOn: $kbd.slideToChangeKeyEnabled)
                Toggle("从删除键向左滑，一次删一个词", isOn: $kbd.backspaceSwipeEnabled)
                Text("按键在手指按下时输入，按住时按「系统设置」里的速度重复。打开下滑符号、长按变体、空格移动光标或滑动换键后，它涉及的键改为抬手时输入，按住不重复。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                Toggle("屏幕边缘呼出胶囊", isOn: $kbd.showEdgeCapsule)
                Toggle("输入框自动弹出", isOn: $kbd.autoPopupEnabled)
                Toggle("双击已聚焦输入框呼出键盘", isOn: $kbd.doubleTapToShowEnabled)
                Toggle("键盘挡住输入框时移开窗口（需授权设备控制）", isOn: $kbd.windowAvoidanceEnabled)
                Text("停靠和分离键盘会挡住屏幕底部。窗口向上移到输入框露出来为止，移不开时临时缩短，收起键盘后恢复原样。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                Toggle("外接物理键盘时自动静默", isOn: $kbd.silenceOnExternalKeyboard)

                HStack {
                    Label(trusted ? "设备控制已授权，点输入框会自动弹出" : "未授权设备控制，键盘可手动呼出",
                          systemImage: trusted ? "checkmark.shield.fill" : "exclamationmark.shield")
                        .foregroundStyle(trusted ? .green : .orange)
                    Spacer()
                    if !trusted {
                        Button("去授权…") {
                            kbd.requestAccessibilityIfMirroring()
                            store.openAccessibilitySettings()
                        }
                    }
                }
                if !trusted {
                    Toggle("不授权也自动弹出（实验性）", isOn: $kbd.textSessionSignalEnabled)
                        .disabled(!OPDFocusHelperControl.isInstalled && !kbd.textSessionSignalEnabled)
                    Text(OPDFocusHelperControl.isInstalled
                         ? "由一个后台输入组件报告输入框何时开始和结束输入，不读取文字，也不改变当前输入法。部分应用可能不弹出；弹出不可靠时，请改用上面的授权。"
                         : "需要的后台输入组件没有安装，它随独立键盘的安装包一起安装。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }

            Section("自定义快捷组合键（3 槽）") {
                ForEach(0..<min(kbd.customShortcuts.count, 3), id: \.self) { idx in
                    let slot = kbd.customShortcuts[idx]
                    HStack {
                        Text("槽位 \(idx + 1)")
                        Spacer()
                        Button {
                            let presets = OPDCustomShortcut.presets
                            let curIdx = presets.firstIndex(where: { $0.id == slot.id }) ?? 0
                            var next = kbd.customShortcuts
                            next[idx] = presets[(curIdx + 1) % presets.count]
                            kbd.customShortcuts = next
                        } label: {
                            HStack(spacing: 4) {
                                if let sym = slot.symbol {
                                    Image(systemName: sym)
                                }
                                Text(slot.label)
                            }
                        }
                    }
                }
            }
        }
        .formStyle(.grouped)
        .onAppear { trusted = kbd.isAccessibilityTrusted }
        .onChange(of: kbd.isAccessibilityTrusted) { _, now in trusted = now }
        // System Settings is in front while the permission is granted.
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didBecomeKeyNotification)) { _ in
            trusted = kbd.isAccessibilityTrusted
        }
    }
}

/// What became of the last change when it was not both applied and stored.
@available(macOS 26.0, *)
private struct OPDKernelSwitchNote: View {
    @ObservedObject var telemetry: OPDTelemetryStore
    let switches: [OPDKernelSwitch]

    var body: some View {
        ForEach(switches, id: \.self) { sw in
            if let note = telemetry.kernelSwitchNotes[sw] {
                Text(note)
                    .font(.caption)
                    .foregroundStyle(note.hasPrefix("设置失败") ? .red : .orange)
            }
        }
    }
}

/// A section for one switch that is off by default. It is left out when the running kernel does not have the switch.
@available(macOS 26.0, *)
private struct OPDOptionalSwitchSection: View {
    @ObservedObject var telemetry: OPDTelemetryStore
    let title: String
    let label: String
    let sw: OPDKernelSwitch
    let explanation: String

    var body: some View {
        if let kernelOn = telemetry.optionalSwitches[sw] {
            let shown = opdShownSwitch(kernelOn: kernelOn, savedOn: telemetry.savedSwitches[sw])
            Section(title) {
                Toggle(label, isOn: Binding(
                    get: { shown.on },
                    set: { telemetry.setOptionalSwitch(sw, $0) }
                ))
                Text(explanation)
                    .font(.caption)
                    .foregroundStyle(.secondary)
                if let note = shown.note {
                    Text(note)
                        .font(.caption)
                        .foregroundStyle(.orange)
                }
                OPDKernelSwitchNote(telemetry: telemetry, switches: [sw])
            }
        }
    }
}

// MARK: - 3. Display & Sensors

extension Notification.Name {
    static let opdRefreshIdleDisplay = Notification.Name("org.unixnu.OPDTouchControl.refreshIdleDisplay")
}

/// Reads the display sleep times that System Settings and `pmset displaysleep` keep. The panel only shows them.
enum OPDDisplaySleepReader {
    static func read() -> OPDDisplaySleep {
        typealias Copy = @convention(c) () -> Unmanaged<CFDictionary>?
        // RTLD_DEFAULT; IOKit, which has the function, is linked into the app.
        guard let sym = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "IOPMCopyActivePMPreferences") else {
            return OPDDisplaySleep()
        }
        let prefs = unsafeBitCast(sym, to: Copy.self)()?.takeRetainedValue() as? [String: Any]
        return opdDisplaySleep(pmPreferences: prefs)
    }
}

@available(macOS 26.0, *)
private struct OPDIdleDisplaySection: View {
    @State private var mode: Int?
    @State private var busy = false
    @State private var refreshPending = false
    @State private var feedback: String?
    @State private var sleep = OPDDisplaySleep()
    @State private var settingsError: String?

    var body: some View {
        Section("显示休眠") {
            Toggle("闲置自动息屏（跟随系统锁定屏幕）", isOn: Binding(
                get: { mode == 2 },
                set: { update(enabled: $0) }
            ))
            .disabled(busy || mode == nil)

            LabeledContent("系统设置的息屏时间", value: opdDisplaySleepSummary(sleep))
            HStack {
                Text("时间在「系统设置 → 锁定屏幕」里改，控制中心不另存。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                Spacer()
                Button("打开锁定屏幕设置…") { openLockScreenSettings() }
            }
            if let settingsError {
                Text(settingsError).font(.caption).foregroundStyle(.red)
            }

            Text("默认关闭。开启后，屏幕按上面的时间进入 OLED 5-lane ULPS 息屏；时间是「永不」时不息屏。远控或视频播放要求保持亮屏、外接显示器或使用摄像头时会自动延后。按电源键即可唤醒。")
                .font(.caption)
                .foregroundStyle(.secondary)
            if mode == 1 {
                Text("当前为观察模式，只记录闲置事件，不会自动息屏。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
            if let feedback {
                HStack {
                    Text(feedback).font(.caption).foregroundStyle(.red)
                    Spacer()
                    Button("重新读取") { update() }.disabled(busy)
                }
            }
        }
        .onAppear {
            sleep = OPDDisplaySleepReader.read()
            update()
        }
        .onReceive(NotificationCenter.default.publisher(for: .opdRefreshIdleDisplay)) { _ in
            sleep = OPDDisplaySleepReader.read()
            if busy { refreshPending = true } else { update() }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            sleep = OPDDisplaySleepReader.read()
        }
    }

    private func openLockScreenSettings() {
        settingsError = nil
        guard let url = URL(string: "x-apple.systempreferences:com.apple.Lock-Screen-Settings.extension"),
              NSWorkspace.shared.open(url) else {
            settingsError = "没能打开系统设置，请手动打开「系统设置」里的「锁定屏幕」。"
            return
        }
    }

    private func update(enabled: Bool? = nil) {
        guard !busy else { return }
        let previous = mode
        if let enabled { mode = enabled ? 2 : 0 }
        busy = true
        feedback = nil
        Task.detached(priority: .userInitiated) {
            let request: [String: Any] = enabled.map {
                ["cmd": "set_idle_display_enable", "enabled": $0]
            } ?? ["cmd": "status"]
            let reply = OPDUnlockDaemonClient.send(request)
            let actual = reply?["idleDisplayMode"] as? Int
            let ready = reply?["ok"] as? Bool == true &&
                reply?["idleDisplayAvailable"] as? Bool != false
            let error = reply?["error"] as? String
            await MainActor.run {
                busy = false
                defer {
                    if refreshPending {
                        refreshPending = false
                        update()
                    }
                }
                guard ready, let actual, (0...2).contains(actual),
                      enabled == nil || actual == (enabled == true ? 2 : 0) else {
                    mode = previous
                    switch error {
                    case "unauthorized": feedback = "请从当前登录用户的「应用程序」打开控制面板后重试；仍不行时，在「触控解锁」里查看后台服务是否认识这个控制中心。"
                    case "idle_display_save_failed": feedback = "无法保存息屏偏好，已恢复原设置。"
                    case "idle_display_restore_pending": feedback = "无法保存息屏偏好，正在重试恢复原设置。请稍后重新读取。"
                    case "idle_display_write_failed": feedback = "无法更改内核息屏设置，请稍后重试。"
                    default: feedback = enabled == nil ? "无法读取息屏状态，请检查 OPD 解锁服务和内核版本。"
                                                       : "未能确认更改，请重新读取息屏状态。"
                    }
                    return
                }
                mode = actual
            }
        }
    }
}

@available(macOS 26.0, *)
struct OPDDisplaySensorsSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    @State private var scaleStatus: String = ""
    @State private var availableScales: Set<Double> = []
    private static let scales: [Double] = [2.0, 2.5, 2.625]

    var body: some View {
        Form {
            Section("屏幕旋转") {
                Picker("手动旋转角度", selection: Binding(
                    get: { store.displayRotationDeg },
                    set: { store.bridge.setDisplayRotationDeg($0, fromUser: true) }
                )) {
                    Text("0° 竖屏").tag(Int32(0))
                    Text("90° 横屏").tag(Int32(90))
                    Text("180° 倒置").tag(Int32(180))
                    Text("270° 反向").tag(Int32(270))
                }
                .pickerStyle(.segmented)

                Toggle("IMU 重力自动旋转", isOn: Binding(get: { store.autoRotateEnable }, set: { store.bridge.setAutoRotateEnableValue($0) }))
                Toggle("仅横屏（自动旋转时不转到竖屏）", isOn: Binding(get: { store.autoRotateLandscapeOnly }, set: { store.bridge.setAutoRotateLandscapeOnlyValue($0) }))
                    .disabled(!store.autoRotateEnable)
                Toggle("方向锁定", isOn: Binding(get: { store.rotationLocked }, set: { store.bridge.setRotationLockedValue($0) }))
                Toggle("动态音量键（随方向自动对齐）", isOn: Binding(get: { store.dynamicVolumeKeys }, set: { store.bridge.setDynamicVolumeKeysValue($0) }))
                Toggle("旋转过渡动画（淡入淡出）", isOn: Binding(get: { store.rotationAnimation }, set: { store.bridge.setRotationAnimationValue($0) }))
                Toggle("旋转后自动适应窗口大小", isOn: $store.autoResizeWindowOnRotation)

                if store.hasExternalDisplay {
                    HStack {
                        Label(
                            store.externalDisplayRotationDeg == 0
                                ? "外接显示器方向：0°（标准横屏，不受平板重力旋转影响）"
                                : "外接显示器当前为 \(store.externalDisplayRotationDeg)°（与标准横屏不一致）",
                            systemImage: store.externalDisplayRotationDeg == 0 ? "display" : "exclamationmark.triangle"
                        )
                        .font(.caption)
                        .foregroundStyle(store.externalDisplayRotationDeg == 0 ? Color.secondary : Color.orange)
                        Spacer()
                        Button("重置外接屏为 0°") {
                            store.bridge.resetExternalDisplaysToUpright()
                        }
                        .disabled(store.externalDisplayRotationDeg == 0)
                    }
                }
            }

            Section("HiDPI 缩放倍率（8.8\" 1680×2520）") {
                HStack(spacing: 10) {
                    Button("2.0× 默认") { applyHiDpiScale(2.0) }
                        .disabled(!availableScales.contains(2.0))
                    Button("2.5× 大字体") { applyHiDpiScale(2.5) }
                        .disabled(!availableScales.contains(2.5))
                    Button("2.625× 更大字体") { applyHiDpiScale(2.625) }
                        .disabled(!availableScales.contains(2.625))
                }
                if availableScales.count < Self.scales.count {
                    Text("灰色的倍率需要先安装显示缩放配置（见文档「常见问题」Q3），重启后才能选。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                Text("2.0× 逐像素显示，最清晰、最省电。其他倍率由显卡放大画面，文字略软，画面变化时耗电更多。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                if !scaleStatus.isEmpty {
                    Text(scaleStatus)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }

            Section("环境光与霍尔传感器") {
                Toggle("tcs3720 自动亮度", isOn: Binding(
                    get: { telemetry.alsEnable },
                    set: { telemetry.setAlsEnable($0) }
                ))
                Toggle("霍尔磁吸皮套合盖息屏", isOn: Binding(
                    get: { telemetry.hallEnable },
                    set: { telemetry.setHallEnable($0) }
                ))
                OPDKernelSwitchNote(telemetry: telemetry, switches: [.autoBrightness, .hallCover])
            }

            OPDOptionalSwitchSection(
                telemetry: telemetry,
                title: "刷新率",
                label: "自动降低刷新率",
                sw: .autoRefresh,
                explanation: "默认开启。画面静止时降到 60 Hz 省电：静止约 1 秒后降低，触摸、按键或播放动画时恢复到「系统设置」里选的刷新率。「系统设置」里显示的刷新率不会变。觉得画面闪烁可以关掉。"
            )

            OPDIdleDisplaySection()
        }
        .formStyle(.grouped)
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
            refreshScaleStatus()
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didChangeScreenParametersNotification)) { _ in
            refreshScaleStatus()
        }
    }

    private func refreshScaleStatus() {
        availableScales = Set(Self.scales.filter { OPDDisplayScale.mode(for: $0) != nil })
        guard let cur = CGDisplayCopyDisplayMode(opdResolveBuiltinDisplayID()) else { return }
        let w = cur.width, h = cur.height
        let eff = w > 0 ? 1680.0 / Double(min(w, h)) : 0
        scaleStatus = String(format: "当前：%zux%zu pt @ %.0f Hz（有效 %.2f×）", w, h, cur.refreshRate, eff)
    }

    private func applyHiDpiScale(_ factor: Double) {
        guard let mode = OPDDisplayScale.mode(for: factor) else {
            scaleStatus = "当前系统没有 \(factor)× 显示模式"
            return
        }
        let err = OPDDisplayScale.apply(mode)
        scaleStatus = err == .success ? "已切换至 \(mode.width)×\(mode.height) pt（\(factor)×）" : "切换失败 err=\(err.rawValue)"
    }
}

enum OPDDisplayScale {
    /// The HiDPI mode of the built-in 2520 x 1680 panel for a scale, in the current orientation and at the refresh rate
    /// in use. Each size has one mode per refresh rate.
    static func mode(for factor: Double) -> CGDisplayMode? {
        let d = opdResolveBuiltinDisplayID()
        guard let cur = CGDisplayCopyDisplayMode(d) else { return nil }
        let (tw, th) = OPDDisplayScaleCore.targetLogicalSize(factor: factor, landscape: cur.width > cur.height)
        let opts = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue as Any] as CFDictionary
        guard let modes = CGDisplayCopyAllDisplayModes(d, opts) as? [CGDisplayMode] else { return nil }
        return OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes.map {
                OPDDisplayModeCandidate(width: $0.width, height: $0.height, pixelWidth: $0.pixelWidth, refreshRate: $0.refreshRate)
            },
            targetWidth: tw,
            targetHeight: th,
            preferredRefreshRate: cur.refreshRate
        ).map { modes[$0] }
    }

    static func apply(_ mode: CGDisplayMode) -> CGError {
        var cfg: CGDisplayConfigRef?
        let err = CGBeginDisplayConfiguration(&cfg)
        guard err == .success else { return err }
        let modeErr = CGConfigureDisplayWithDisplayMode(cfg, opdResolveBuiltinDisplayID(), mode, nil)
        guard modeErr == .success else {
            CGCancelDisplayConfiguration(cfg)
            return modeErr
        }
        return CGCompleteDisplayConfiguration(cfg, .permanently)
    }
}

// MARK: - 4. Power & System

/// macOS keeps the login password for this, so turning it on happens in System Settings, where the user enters it.
@available(macOS 26.0, *)
private struct OPDAutoLoginRow: View {
    @ObservedObject var unlockStore: OPDUnlockSettingsStore
    @State private var asksToTurnOff = false
    @State private var openedSettings = false

    var body: some View {
        Toggle("开机自动登录", isOn: Binding(
            get: { unlockStore.autoLogin.switchedOn },
            set: { wantOn in
                if wantOn {
                    openSystemSettings()
                } else {
                    asksToTurnOff = true
                }
            }
        ))
        .disabled(unlockStore.autoLogin == .unknown || unlockStore.busy ||
                  (unlockStore.autoLoginBlocked && !unlockStore.autoLogin.switchedOn))
        .confirmationDialog("关闭开机自动登录？", isPresented: $asksToTurnOff) {
            Button("关闭") {
                openedSettings = false
                unlockStore.turnOffAutoLogin()
            }
            Button("取消", role: .cancel) {}
        } message: {
            Text(opdAutoLoginTurnOffText(touchUnlock: unlockStore.authdbEnabled))
        }

        Text(unlockStore.autoLoginBlocked ? opdAutoLoginBlockedText
                                          : opdAutoLoginText(unlockStore.autoLogin, touchUnlock: unlockStore.authdbEnabled))
            .font(.caption)
            .foregroundStyle(.secondary)
        if openedSettings && unlockStore.autoLogin == .off && !unlockStore.autoLoginBlocked {
            HStack {
                Text("在「系统设置」里设置好以后回到这里，开关会变成打开。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                Spacer()
                Button("打开用户与群组设置…") { openSystemSettings() }
            }
        }
        if !unlockStore.autoLoginError.isEmpty {
            Text(unlockStore.autoLoginError)
                .font(.caption)
                .foregroundStyle(.red)
        }
    }

    private func openSystemSettings() {
        unlockStore.autoLoginError = ""
        guard let url = URL(string: "x-apple.systempreferences:com.apple.Users-Groups-Settings.extension"),
              NSWorkspace.shared.open(url) else {
            unlockStore.autoLoginError = "没能打开系统设置，请手动打开「系统设置」里的「用户与群组」。"
            return
        }
        openedSettings = true
    }
}

@available(macOS 26.0, *)
struct OPDPowerSystemSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController
    @ObservedObject var telemetry: OPDTelemetryStore
    @State private var unlockExpanded = true

    var body: some View {
        Form {
            Section("电池健康与限充") {
                Toggle("启用充电上限滞回保护", isOn: Binding(
                    get: { telemetry.chargeLimitOn },
                    set: { telemetry.setChargeLimit(enabled: $0) }
                ))
                HStack {
                    Text("充电上限阈值")
                    Slider(
                        value: Binding(
                            get: { Double(telemetry.chargeLimitPct) },
                            set: { telemetry.chargeLimitPct = Int($0.rounded()) }
                        ),
                        in: 60...95,
                        step: 5
                    ) { editing in
                        telemetry.chargeLimitEditing = editing
                        if !editing && telemetry.chargeLimitOn {
                            telemetry.setChargeLimit(enabled: true, pct: telemetry.chargeLimitPct)
                        }
                    }
                    .disabled(!telemetry.chargeLimitOn)
                    Text("\(telemetry.chargeLimitPct)%")
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                        .frame(width: 40, alignment: .trailing)
                }
                OPDKernelSwitchNote(telemetry: telemetry, switches: [.chargeLimit])
            }

            Section("充电提示音") {
                Toggle("插入充电器时播放提示音", isOn: Binding(
                    get: { telemetry.chargeChime },
                    set: { telemetry.setChargeChime($0) }
                ))
                Text("和 Mac 插上电源时的声音相同，锁屏时也会播放。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                if !telemetry.chargeChimeError.isEmpty {
                    Text(telemetry.chargeChimeError)
                        .font(.caption)
                        .foregroundStyle(.red)
                }
            }

            Section("电源键") {
                Toggle("长按电源键 2.5 秒关机", isOn: Binding(
                    get: { telemetry.powerLongPress },
                    set: { telemetry.setPowerLongPress($0) }
                ))
                .disabled(!telemetry.powerLongPressAvailable)
                Text(telemetry.powerLongPressAvailable
                     ? "按满 2.5 秒立即关机，不会询问，未保存的内容会丢失；锁屏时同样有效。息屏时按住不会关机，唤醒睡眠的那一次按键也不计入。"
                     : "当前内核不支持，请升级至最新镜像。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                if !telemetry.powerLongPressError.isEmpty {
                    Text(telemetry.powerLongPressError)
                        .font(.caption)
                        .foregroundStyle(.red)
                }
            }

            Section("USB-C 外设与 OTG 连接") {
                Toggle("启用 USB-C OTG 连接", isOn: Binding(
                    get: { telemetry.usbStatus.isEnabled },
                    set: { telemetry.setUsbOtgEnabled($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Text(telemetry.usbStatus.detailStatusText)
                    .font(.caption)
                    .foregroundStyle(telemetry.usbStatus.hostActive ? .green : .secondary)
                if !telemetry.usbError.isEmpty {
                    Text(telemetry.usbError)
                        .font(.caption)
                        .foregroundStyle(.red)
                }

                Toggle("无外设闲置 10 分钟自动关闭（原厂策略）", isOn: Binding(
                    get: { telemetry.usbIdleAutoOff },
                    set: { telemetry.setUsbIdleAutoOff($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Toggle("登录后自动启用 OTG", isOn: $telemetry.usbAutoEnableOnLogin)
                    .disabled(!telemetry.usbStatus.available)

                Picker("5V 反向供电限流", selection: Binding(
                    get: { telemetry.usbVbusMaPreset },
                    set: { telemetry.setUsbVbusMaPreset($0) }
                )) {
                    Text("500 mA（推荐 · 键鼠/Hub）").tag(500)
                    Text("1000 mA（大功率外设）").tag(1000)
                }
                .disabled(!telemetry.usbStatus.available)

                Toggle("启用 USB 3.x 高速模式（实验性）", isOn: Binding(
                    get: { telemetry.usbPreferUsb3 },
                    set: { telemetry.setUsbPreferUsb3($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Text("参考原厂 ColorOS 策略：冷启保持零写入，插着键鼠或扩展坞使用不限时长；低温 <10°C 自动钳位 500 mA，低电 <15%、超温或高放电电流自动熔断；连接电脑（DFP）时自动保持串口与 en1 网卡模式。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            OPDOptionalSwitchSection(
                telemetry: telemetry,
                title: "Wi-Fi",
                label: "连接失效时自动重新连接",
                sw: .wifiAutoRejoin,
                explanation: "默认开启。如果路由器不再认得这台平板（例如路由器重启过），平板会断开并重新连接，网络会中断几秒。只对启用了管理帧保护的网络有效，WPA3 网络都已启用。"
            )

            OPDOptionalSwitchSection(
                telemetry: telemetry,
                title: "显卡",
                label: "卡死后自动恢复",
                sw: .gpuRecover,
                explanation: "默认开启。显卡卡住约 10 秒会自动重启，画面短暂停住后继续，造成卡死的应用可能显示异常或退出。10 分钟内最多恢复 3 次。恢复失败或次数用完时，画面停住，平板会自动重启（开机不到 5 分钟时等满 5 分钟），未保存的内容会丢失。关闭后，显卡卡死时画面一直停住。"
            )

            Section("菜单栏状态指示") {
                Toggle("菜单栏显示精简功耗与温度", isOn: $telemetry.showMenuBarMetrics)
                Text("开启后按 3 秒低频采样并在息屏/锁屏时自动暂停。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section("诊断与黑匣子日志") {
                Toggle("启用后台轻量黑匣子记录", isOn: $telemetry.blackBoxEnabled)
                Text("窗口关闭时降频至 10 秒采样（息屏自动暂停，不影响待机功耗），在 ~/Library/Logs/OPD2515 环形保留最近 3 次启动的遥测与内核日志（上限约 5 MiB），并在检测到 SMMU 故障或新崩溃时自动冻存现场。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                HStack(spacing: 12) {
                    Text(telemetry.recorderStatus.klogAvailable ? "内核 klog：已就绪" : "内核 klog：当前内核未暴露")
                        .font(.caption)
                        .foregroundStyle(telemetry.recorderStatus.klogAvailable ? .green : .orange)
                    Text("·")
                        .foregroundStyle(.secondary)
                    Text(telemetry.recorderStatus.hasPreviousBoot ? "含上次启动日志" : "无上次启动日志")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    if telemetry.recorderStatus.autoEventCount > 0 {
                        Text("·")
                            .foregroundStyle(.secondary)
                        Text("自动冻存 \(telemetry.recorderStatus.autoEventCount) 份")
                            .font(.caption)
                            .foregroundStyle(.orange)
                    }
                }
                HStack(spacing: 10) {
                    Button {
                        telemetry.requestExportSheet = true
                    } label: {
                        Label("导出诊断日志包…", systemImage: "doc.zipper")
                    }
                    Button {
                        NSWorkspace.shared.open(OPDLogRecorder.shared.logsDirectoryURL)
                    } label: {
                        Label("打开日志目录", systemImage: "folder")
                    }
                }
            }

            Section("触控解锁与自动登录") {
                OPDAutoLoginRow(unlockStore: store.unlockStore)

                OPDUnlockControlCard(
                    unlockStore: store.unlockStore,
                    expanded: $unlockExpanded,
                    onDismissPanel: {},
                    onRequestKeyboard: { explicit in
                        if explicit {
                            kbd.toggle()
                        } else if !kbd.isVisible && !(kbd.silenceOnExternalKeyboard && store.hasExternalHardwareKeyboard) {
                            kbd.show(animated: true)
                        }
                    }
                )
                .background(Color.black.opacity(0.62), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
                .environment(\.colorScheme, .dark)
                .padding(.vertical, 4)
            }

            Section("初次使用引导") {
                HStack {
                    Label("OPPO Pad 随行生态引导", systemImage: "sparkles")
                    Spacer()
                    Button("重新体验…") {
                        OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.OpenOnboarding", object: nil)
                    }
                }
            }

            Section("双系统重启") {
                HStack(spacing: 12) {
                    Button {
                        store.confirmAndReboot(toGbl: false)
                    } label: {
                        Label("重启到 Android", systemImage: "arrow.triangle.2.circlepath")
                    }
                    Button {
                        store.confirmAndReboot(toGbl: true)
                    } label: {
                        Label("GBL Fastboot", systemImage: "bolt.horizontal.circle")
                    }
                }
                Text("均会弹出二次确认窗口并先执行 Darwin.sync()。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
            telemetry.refreshRecorderStatus()
            store.unlockStore.refresh()
        }
    }
}
