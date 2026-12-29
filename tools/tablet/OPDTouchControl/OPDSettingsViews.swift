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
            Section(OPDL10n.s(en: "Interactive Mode", zh: "交互模式")) {
                Picker(OPDL10n.s(en: "Current mode", zh: "当前模式"), selection: Binding(
                    get: { store.mode },
                    set: { store.selectMode($0) }
                )) {
                    Text(OPDL10n.s(en: "Direct touch (multitouch)", zh: "直触（多点）")).tag(UInt32(1))
                    Text(OPDL10n.s(en: "Virtual Trackpad", zh: "虚拟触控板")).tag(UInt32(4))
                    Text(OPDL10n.s(en: "Mouse (compatibility)", zh: "鼠标（兼容）")).tag(UInt32(2))
                }
                .pickerStyle(.segmented)
            }

            Section(OPDL10n.s(en: "Pointer and Scroll Speed", zh: "指针与滚动速度")) {
                HStack {
                    Text(OPDL10n.s(en: "Tracking Speed", zh: "跟踪速度"))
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
                    Text(OPDL10n.s(en: "Scroll Speed", zh: "滚动速度"))
                    Slider(value: Binding(
                        get: { store.scrollScale },
                        set: { store.bridge.setScrollScaleValue($0) }
                    ), in: 0.0...1.0)
                    Text(store.scrollScale < 0.25 ? OPDL10n.s(en: "Fine", zh: "细腻") : (store.scrollScale < 0.65 ? OPDL10n.s(en: "Medium", zh: "适中") : OPDL10n.s(en: "Fast", zh: "快速")))
                        .foregroundStyle(.secondary)
                        .frame(width: 48, alignment: .trailing)
                }
            }

            Section(OPDL10n.s(en: "Basic Touch", zh: "基础触控开关")) {
                Toggle(OPDL10n.s(en: "Natural Scrolling", zh: "自然滚动"), isOn: Binding(get: { store.naturalScroll }, set: { store.bridge.setNaturalScrollValue($0) }))
                Toggle(OPDL10n.s(en: "Two-finger right click", zh: "双指右键"), isOn: Binding(get: { store.twoFingerRightClick }, set: { store.bridge.setTwoFingerRightClickValue($0) }))
                Toggle(OPDL10n.s(en: "Double click drag", zh: "双击拖移"), isOn: Binding(get: { store.tapDrag }, set: { store.bridge.setTapDragValue($0) }))
            }

            Section(OPDL10n.s(en: "Drag & Click Assist", zh: "拖移与辅助点按")) {
                Toggle(OPDL10n.s(en: "Drag with three fingers (the Mission Control automatically gives way to four fingers)", zh: "三指拖移（调度中心自动让位四指）"), isOn: Binding(get: { store.threeFingerDrag }, set: { store.bridge.setThreeFingerDragValue($0) }))
                Toggle(OPDL10n.s(en: "Double click drag lock (420ms relay)", zh: "双击拖移锁定（420ms 接力）"), isOn: Binding(get: { store.dragLock }, set: { store.bridge.setDragLockValue($0) }))
                Toggle(OPDL10n.s(en: "Three-finger tap to search (dictionary/preview)", zh: "三指轻点查询（词典 / 预览）"), isOn: Binding(get: { store.threeFingerLookup }, set: { store.bridge.setThreeFingerLookupValue($0) }))
                Picker(OPDL10n.s(en: "Right click on corner", zh: "角落点按右键"), selection: Binding(
                    get: { store.cornerSecondaryClick },
                    set: { store.bridge.setCornerSecondaryClickValue($0) }
                )) {
                    Text(OPDL10n.s(en: "Off", zh: "关")).tag(UInt8(0))
                    Text(OPDL10n.s(en: "Bottom Left", zh: "左下角")).tag(UInt8(1))
                    Text(OPDL10n.s(en: "Bottom Right", zh: "右下角")).tag(UInt8(2))
                }
            }

            Section(OPDL10n.s(en: "Zoom & Navigation", zh: "缩放与页面导航")) {
                Toggle(OPDL10n.s(en: "Two-finger pinch to zoom (Cmd +/-)", zh: "双指捏合缩放（Cmd +/-）"), isOn: Binding(get: { store.twoFingerPinch }, set: { store.bridge.setTwoFingerPinchValue($0) }))
                Toggle(OPDL10n.s(en: "Swipe forward/backward with two fingers", zh: "双指轻扫前进 / 后退"), isOn: Binding(get: { store.swipeNav }, set: { store.bridge.setSwipeNavValue($0) }))
                Toggle(OPDL10n.s(en: "Double-tap smart zoom with two fingers", zh: "双指轻点两下智能缩放"), isOn: Binding(get: { store.smartZoom }, set: { store.bridge.setSmartZoomValue($0) }))
                Toggle(OPDL10n.s(en: "Two-finger inertial scrolling", zh: "双指惯性滚动"), isOn: Binding(get: { store.inertiaScroll }, set: { store.bridge.setInertiaScrollValue($0) }))
            }

            Section(OPDL10n.s(en: "System Gestures", zh: "系统多指手势")) {
                Toggle(OPDL10n.s(en: "Swipe left with two fingers on the right edge · Notification Center", zh: "右边缘双指左滑 · 通知中心"), isOn: Binding(get: { store.rightEdgeNotif }, set: { store.bridge.setRightEdgeNotifValue($0) }))
                Toggle(OPDL10n.s(en: "Four to five fingers spread/pinch · Desktop/launch pad", zh: "四~五指张开/捏合 · 桌面/启动台"), isOn: Binding(get: { store.showDesktopPinch }, set: { store.bridge.setShowDesktopPinchValue($0) }))
                Toggle(OPDL10n.s(en: "Touchpad with three fingers up and down·Scheduling center", zh: "触控板三指上下 · 调度中心"), isOn: Binding(get: { store.threeFingerVert }, set: { store.bridge.setThreeFingerVertValue($0) }))
                Toggle(OPDL10n.s(en: "Use about three fingers on the trackpad to switch spaces", zh: "触控板三指左右 · 切换空间"), isOn: Binding(get: { store.threeFingerHoriz }, set: { store.bridge.setThreeFingerHorizValue($0) }))
                Toggle(OPDL10n.s(en: "Touchpad with four fingers up and down·Scheduling center", zh: "触控板四指上下 · 调度中心"), isOn: Binding(get: { store.fourFingerVert }, set: { store.bridge.setFourFingerVertValue($0) }))
                Toggle(OPDL10n.s(en: "Four fingers on the trackpad · Switch space", zh: "触控板四指左右 · 切换空间"), isOn: Binding(get: { store.fourFingerHoriz }, set: { store.bridge.setFourFingerHorizValue($0) }))
            }

            Section(OPDL10n.s(en: "Mode Switch & Palm Rejection", zh: "模式切换与防误触")) {
                Toggle(OPDL10n.s(en: "Four-finger gesture switching direct touch/trackpad", zh: "四指手势切换 直触 / 触控板"), isOn: Binding(get: { store.fourFingerToggle }, set: { store.bridge.setFourFingerToggleValue($0) }))
                Picker(OPDL10n.s(en: "Four-finger switching trigger mode", zh: "四指切换触发方式"), selection: Binding(
                    get: { store.fourFingerSingleTapToggle },
                    set: { store.bridge.setFourFingerSingleTapToggleValue($0) }
                )) {
                    Text(OPDL10n.s(en: "Double-click", zh: "双击")).tag(false)
                    Text(OPDL10n.s(en: "tap", zh: "轻点")).tag(true)
                }
                .pickerStyle(.segmented)
                Toggle(OPDL10n.s(en: "Anti-accidental touch on left and right edges", zh: "左右边缘防误触"), isOn: Binding(get: { store.edgeFilter }, set: { store.bridge.setEdgeFilterValue($0) }))
                Toggle(OPDL10n.s(en: "Direct touch and long press right button for fine point assistance (520ms)", zh: "直触长按右键精点辅助（520ms）"), isOn: $kbd.precisionLongPressRightClick)
            }

            Section {
                HStack {
                    Button(OPDL10n.s(en: "Open system touchpad settings…", zh: "打开系统触控板设置…")) {
                        store.openNativeTrackpadSettings()
                    }
                    Spacer()
                    Button(OPDL10n.s(en: "Restore Touch Defaults", zh: "恢复触控默认设置"), role: .destructive) {
                        store.bridge.resetTouchDefaults()
                        kbd.precisionLongPressRightClick = true
                    }
                }
                Text(OPDL10n.s(en: "Reset speed, gestures and accidental touch prevention on this page. Touch mode, screen rotation and volume key direction stay the same.", zh: "只重置本页的速度、手势和防误触开关。触控模式、屏幕旋转和音量键方向保持不变。"))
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
            Section(OPDL10n.s(en: "Status", zh: "状态")) {
                HStack {
                    Label(kbd.isVisible ? OPDL10n.s(en: "Virtual keyboard is visible", zh: "虚拟键盘当前已显示") : OPDL10n.s(en: "Virtual keyboard is hidden", zh: "虚拟键盘已收起"),
                          systemImage: kbd.isVisible ? "keyboard.fill" : "keyboard")
                    Spacer()
                    Button(kbd.isVisible ? OPDL10n.s(en: "Hide Keyboard", zh: "收起键盘") : OPDL10n.s(en: "Show Keyboard", zh: "呼出键盘")) {
                        kbd.toggle()
                    }
                }
                if store.hasExternalHardwareKeyboard {
                    Label(OPDL10n.s(en: "External hardware keyboard detected", zh: "检测到外接物理键盘在线"), systemImage: "keyboard.badge.ellipsis")
                        .foregroundStyle(.secondary)
                }
            }

            Section(OPDL10n.s(en: "Appearance & Layout", zh: "外观与形态")) {
                Picker(OPDL10n.s(en: "Keyboard appearance", zh: "键盘外观"), selection: $kbd.themeMode) {
                    ForEach(OPDKeyboardThemeMode.allCases, id: \.rawValue) { tm in
                        Label(tm.label, systemImage: tm.symbol).tag(tm)
                    }
                }
                .pickerStyle(.segmented)

                Picker(OPDL10n.s(en: "Keyboard Layout", zh: "键盘形态"), selection: $kbd.presentationMode) {
                    ForEach(OPDKeyboardPresentationMode.allCases, id: \.rawValue) { pm in
                        Label(pm.label, systemImage: pm.symbol).tag(pm)
                    }
                }
                .pickerStyle(.segmented)

                Picker(OPDL10n.s(en: "Landscape layout", zh: "横屏布局"), selection: $kbd.landscapeLayoutStyle) {
                    ForEach(OPDLandscapeLayoutStyle.allCases, id: \.rawValue) { ls in
                        Text(ls.label).tag(ls)
                    }
                }
                .pickerStyle(.segmented)
            }

            Section(OPDL10n.s(en: "Input & Auto-Popup", zh: "输入与弹出行为")) {
                Toggle(OPDL10n.s(en: "Keystroke sound effects", zh: "按键敲击音效"), isOn: $kbd.keySoundEnabled)
                Toggle(OPDL10n.s(en: "Dynamic adjacent hot zone offset (experimental)", zh: "动态相邻热区偏移（实验性）"), isOn: $kbd.dynamicHitBiasEnabled)
                Toggle(OPDL10n.s(en: "Swipe down to type the corner symbol", zh: "按键下滑输入角标符号"), isOn: $kbd.keyFlickEnabled)
                Toggle(OPDL10n.s(en: "Hold a key for alternate characters", zh: "长按按键选择变体字符"), isOn: $kbd.longPressVariantsEnabled)
                Toggle(OPDL10n.s(en: "Hold and slide on Space to move the cursor", zh: "按住空格滑动移动光标"), isOn: $kbd.spaceCursorEnabled)
                Toggle(OPDL10n.s(en: "Slide to another letter and pause to select it", zh: "滑到另一个字母上停住时换键"), isOn: $kbd.slideToChangeKeyEnabled)
                Toggle(OPDL10n.s(en: "Swipe left from Delete to erase one word at a time", zh: "从删除键向左滑，一次删一个词"), isOn: $kbd.backspaceSwipeEnabled)
                Text(OPDL10n.s(en: "Keys type on contact and repeat at the rate in System Settings. When you enable a swipe, hold or slide gesture, the affected keys type on release and no longer repeat.", zh: "按键在手指按下时输入，按住时按「系统设置」里的速度重复。打开下滑符号、长按变体、空格移动光标或滑动换键后，它涉及的键改为抬手时输入，按住不重复。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
                Toggle(OPDL10n.s(en: "Show edge capsule", zh: "屏幕边缘呼出胶囊"), isOn: $kbd.showEdgeCapsule)
                Toggle(OPDL10n.s(en: "Show Keyboard Automatically", zh: "输入框自动弹出"), isOn: $kbd.autoPopupEnabled)
                Toggle(OPDL10n.s(en: "Double-click the focused input box to bring up the keyboard", zh: "双击已聚焦输入框呼出键盘"), isOn: $kbd.doubleTapToShowEnabled)
                Toggle(OPDL10n.s(en: "Move the window if the keyboard covers the text field (requires device control)", zh: "键盘挡住输入框时移开窗口（需授权设备控制）"), isOn: $kbd.windowAvoidanceEnabled)
                Text(OPDL10n.s(en: "The docked and split keyboards cover the bottom of the screen. Windows move up or temporarily shrink to reveal the text field. They return to their original size and position when you hide the keyboard.", zh: "停靠和分离键盘会挡住屏幕底部。窗口向上移到输入框露出来为止，移不开时临时缩短，收起键盘后恢复原样。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
                Toggle(OPDL10n.s(en: "Silence keys when external keyboard is connected", zh: "外接物理键盘时自动静默"), isOn: $kbd.silenceOnExternalKeyboard)

                HStack {
                    Label(trusted ? OPDL10n.s(en: "Device control is allowed. Selecting a text field shows the keyboard.", zh: "设备控制已授权，点输入框会自动弹出") : OPDL10n.s(en: "Device control is off. You can still open the keyboard manually.", zh: "未授权设备控制，键盘可手动呼出"),
                          systemImage: trusted ? "checkmark.shield.fill" : "exclamationmark.shield")
                        .foregroundStyle(trusted ? .green : .orange)
                    Spacer()
                    if !trusted {
                        Button(OPDL10n.s(en: "Authorize…", zh: "去授权…")) {
                            kbd.requestAccessibilityIfMirroring()
                            store.openAccessibilitySettings()
                        }
                    }
                }
                if !trusted {
                    Toggle(OPDL10n.s(en: "Show automatically without device control (experimental)", zh: "不授权也自动弹出（实验性）"), isOn: $kbd.textSessionSignalEnabled)
                        .disabled(!OPDFocusHelperControl.isInstalled && !kbd.textSessionSignalEnabled)
                    Text(OPDFocusHelperControl.isInstalled
                         ? OPDL10n.s(en: "A background input component reports when editing starts and ends. It leaves text and your input method alone. Some apps may need device control to show the keyboard reliably.", zh: "由一个后台输入组件报告输入框何时开始和结束输入，不读取文字，也不改变当前输入法。部分应用可能不弹出；弹出不可靠时，请改用上面的授权。")
                         : OPDL10n.s(en: "The required background input component is missing. It’s included in the standalone keyboard installer.", zh: "需要的后台输入组件没有安装，它随独立键盘的安装包一起安装。"))
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }

            Section(OPDL10n.s(en: "Custom shortcut key combination (3 slots)", zh: "自定义快捷组合键（3 槽）")) {
                ForEach(0..<min(kbd.customShortcuts.count, 3), id: \.self) { idx in
                    let slot = kbd.customShortcuts[idx]
                    HStack {
                        Text(OPDL10n.s(en: "Slot \(idx + 1)", zh: "槽位 \(idx + 1)"))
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
                    .foregroundStyle(note.hasPrefix(OPDL10n.s(en: "Couldn’t Apply Setting", zh: "设置失败")) ? .red : .orange)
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

@available(macOS 26.0, *)
struct OPDDisplaySensorsSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    @State private var scaleStatus: String = ""
    @State private var availableScales: Set<Double> = []
    private static let scales: [Double] = [2.0, 2.5, 2.625]

    var body: some View {
        Form {
            Section(OPDL10n.s(en: "Screen Rotation", zh: "屏幕旋转")) {
                Picker(OPDL10n.s(en: "Manual rotation angle", zh: "手动旋转角度"), selection: Binding(
                    get: { store.displayRotationDeg },
                    set: { store.bridge.setDisplayRotationDeg($0, fromUser: true) }
                )) {
                    Text(OPDL10n.s(en: "0° Portrait", zh: "0° 竖屏")).tag(Int32(0))
                    Text(OPDL10n.s(en: "90° Landscape", zh: "90° 横屏")).tag(Int32(90))
                    Text(OPDL10n.s(en: "180° Upside Down", zh: "180° 倒置")).tag(Int32(180))
                    Text(OPDL10n.s(en: "270° Reverse Landscape", zh: "270° 反向")).tag(Int32(270))
                }
                .pickerStyle(.segmented)

                Toggle(OPDL10n.s(en: "Auto-rotate by IMU", zh: "IMU 重力自动旋转"), isOn: Binding(get: { store.autoRotateEnable }, set: { store.bridge.setAutoRotateEnableValue($0) }))
                Toggle(OPDL10n.s(en: "Landscape only (skip portrait during auto-rotation)", zh: "仅横屏（自动旋转时不转到竖屏）"), isOn: Binding(get: { store.autoRotateLandscapeOnly }, set: { store.bridge.setAutoRotateLandscapeOnlyValue($0) }))
                    .disabled(!store.autoRotateEnable)
                Toggle(OPDL10n.s(en: "Orientation lock", zh: "方向锁定"), isOn: Binding(get: { store.rotationLocked }, set: { store.bridge.setRotationLockedValue($0) }))
                Toggle(OPDL10n.s(en: "Dynamic volume keys (follow orientation)", zh: "动态音量键（随方向自动对齐）"), isOn: Binding(get: { store.dynamicVolumeKeys }, set: { store.bridge.setDynamicVolumeKeysValue($0) }))
                Toggle(OPDL10n.s(en: "Rotation fade animation", zh: "旋转过渡动画（淡入淡出）"), isOn: Binding(get: { store.rotationAnimation }, set: { store.bridge.setRotationAnimationValue($0) }))
                Toggle(OPDL10n.s(en: "Fit window to orientation after rotation", zh: "旋转后自动适应窗口大小"), isOn: $store.autoResizeWindowOnRotation)

                if store.hasExternalDisplay {
                    HStack {
                        Label(
                            store.externalDisplayRotationDeg == 0
                                ? OPDL10n.s(en: "External display orientation: 0° (landscape, isolated from tablet IMU)", zh: "外接显示器方向：0°（标准横屏，不受平板重力旋转影响）")
                                : OPDL10n.s(en: "External display is at \(store.externalDisplayRotationDeg)° (differs from landscape)", zh: "外接显示器当前为 \(store.externalDisplayRotationDeg)°（与标准横屏不一致）"),
                            systemImage: store.externalDisplayRotationDeg == 0 ? "display" : "exclamationmark.triangle"
                        )
                        .font(.caption)
                        .foregroundStyle(store.externalDisplayRotationDeg == 0 ? Color.secondary : Color.orange)
                        Spacer()
                        Button(OPDL10n.s(en: "Reset External to 0°", zh: "重置外接屏为 0°")) {
                            store.bridge.resetExternalDisplaysToUpright()
                        }
                        .disabled(store.externalDisplayRotationDeg == 0)
                    }
                }
            }

            Section(OPDL10n.s(en: "HiDPI Scaling (8.8\" 1680×2520)", zh: "HiDPI 缩放倍率（8.8\" 1680×2520）")) {
                HStack(spacing: 10) {
                    Button(OPDL10n.s(en: "2.0× Default", zh: "2.0× 默认")) { applyHiDpiScale(2.0) }
                        .disabled(!availableScales.contains(2.0))
                    Button(OPDL10n.s(en: "2.5× Larger Text", zh: "2.5× 大字体")) { applyHiDpiScale(2.5) }
                        .disabled(!availableScales.contains(2.5))
                    Button(OPDL10n.s(en: "2.625× Larger Text", zh: "2.625× 更大字体")) { applyHiDpiScale(2.625) }
                        .disabled(!availableScales.contains(2.625))
                }
                if availableScales.count < Self.scales.count {
                    Text(OPDL10n.s(en: "To use a dimmed scale, install the display scaling configuration and restart. See FAQ Q3.", zh: "灰色的倍率需要先安装显示缩放配置（见文档「常见问题」Q3），重启后才能选。"))
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                Text(OPDL10n.s(en: "At 2.0× the display uses native pixels for the sharpest text and lowest power use. Other scales use GPU scaling, which softens text and uses more power when the image changes.", zh: "2.0× 逐像素显示，最清晰、最省电。其他倍率由显卡放大画面，文字略软，画面变化时耗电更多。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
                if !scaleStatus.isEmpty {
                    Text(scaleStatus)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }

            Section(OPDL10n.s(en: "Hall sensor", zh: "霍尔传感器")) {
                Toggle(OPDL10n.s(en: "Hall sensor screen-off with flip case", zh: "霍尔磁吸皮套合盖息屏"), isOn: Binding(
                    get: { telemetry.hallEnable },
                    set: { telemetry.setHallEnable($0) }
                ))
                OPDKernelSwitchNote(telemetry: telemetry, switches: [.hallCover])
            }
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
        scaleStatus = String(format: OPDL10n.s(en: "Current: %zux%zu pt @ %.0f Hz (valid %.2f×)", zh: "当前：%zux%zu pt @ %.0f Hz（有效 %.2f×）"), w, h, cur.refreshRate, eff)
    }

    private func applyHiDpiScale(_ factor: Double) {
        guard let mode = OPDDisplayScale.mode(for: factor) else {
            scaleStatus = OPDL10n.s(en: "This system has no \(factor)× display mode.", zh: "当前系统没有 \(factor)× 显示模式")
            return
        }
        let err = OPDDisplayScale.apply(mode)
        scaleStatus = err == .success ? OPDL10n.s(en: "Switched to \(mode.width) × \(mode.height) pt (\(factor)×)", zh: "已切换至 \(mode.width)×\(mode.height) pt（\(factor)×）") : OPDL10n.s(en: "Switching failed err=\(err.rawValue)", zh: "切换失败 err=\(err.rawValue)")
    }
}

enum OPDDisplayScale {
    /// The HiDPI mode of the built-in 2520 x 1680 panel for a scale, in the current orientation, at the refresh rate in use
    /// and with the same ProMotion state. Each size has one mode per refresh rate, and a ProMotion mode.
    static func mode(for factor: Double) -> CGDisplayMode? {
        let d = opdResolveBuiltinDisplayID()
        guard let cur = CGDisplayCopyDisplayMode(d) else { return nil }
        let (tw, th) = OPDDisplayScaleCore.targetLogicalSize(factor: factor, landscape: cur.width > cur.height)
        let opts = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue as Any] as CFDictionary
        guard let modes = CGDisplayCopyAllDisplayModes(d, opts) as? [CGDisplayMode] else { return nil }
        return OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes.map {
                OPDDisplayModeCandidate(width: $0.width, height: $0.height, pixelWidth: $0.pixelWidth, refreshRate: $0.refreshRate,
                                        isVRR: isVRR(d, $0))
            },
            targetWidth: tw,
            targetHeight: th,
            preferredRefreshRate: cur.refreshRate,
            preferredVRR: isVRR(d, cur)
        ).map { modes[$0] }
    }

    private typealias IsModeVRRFn = @convention(c) (CGDirectDisplayID, Int32) -> Bool
    private static let isModeVRRFn: IsModeVRRFn? = {
        guard let h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY),
              let sym = dlsym(h, "SLSIsDisplayModeVRR") else { return nil }
        return unsafeBitCast(sym, to: IsModeVRRFn.self)
    }()

    /// SkyLight's IsVRR for a mode (the ProMotion mode); SkyLight's mode number is the mode's IODisplayModeID.
    static func isVRR(_ display: CGDirectDisplayID, _ mode: CGDisplayMode) -> Bool {
        isModeVRRFn?(display, mode.ioDisplayModeID) ?? false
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
        Toggle(OPDL10n.s(en: "Automatic login at startup", zh: "开机自动登录"), isOn: Binding(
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
        .confirmationDialog(OPDL10n.s(en: "Turn off automatic login?", zh: "关闭开机自动登录？"), isPresented: $asksToTurnOff) {
            Button(OPDL10n.s(en: "Close", zh: "关闭")) {
                openedSettings = false
                unlockStore.turnOffAutoLogin()
            }
            Button(OPDL10n.s(en: "Cancel", zh: "取消"), role: .cancel) {}
        } message: {
            Text(opdAutoLoginTurnOffText(touchUnlock: unlockStore.authdbEnabled))
        }

        Text(unlockStore.autoLoginBlocked ? opdAutoLoginBlockedText
                                          : opdAutoLoginText(unlockStore.autoLogin, touchUnlock: unlockStore.authdbEnabled))
            .font(.caption)
            .foregroundStyle(.secondary)
        if openedSettings && unlockStore.autoLogin == .off && !unlockStore.autoLoginBlocked {
            HStack {
                Text(OPDL10n.s(en: "After you enable automatic login in System Settings, the switch here will turn on.", zh: "在「系统设置」里设置好以后回到这里，开关会变成打开。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
                Spacer()
                Button(OPDL10n.s(en: "Open Users & Groups…", zh: "打开用户与群组设置…")) { openSystemSettings() }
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
            unlockStore.autoLoginError = OPDL10n.s(en: "Couldn’t open System Settings. Open Users & Groups manually.", zh: "没能打开系统设置，请手动打开「系统设置」里的「用户与群组」。")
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
            Section(OPDL10n.s(en: "Battery Health & Charge Limit", zh: "电池健康与限充")) {
                Toggle(OPDL10n.s(en: "Enable charge limit (hysteresis)", zh: "启用充电上限滞回保护"), isOn: Binding(
                    get: { telemetry.chargeLimitOn },
                    set: { telemetry.setChargeLimit(enabled: $0) }
                ))
                HStack {
                    Text(OPDL10n.s(en: "Charge limit", zh: "充电上限阈值"))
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

            Section(OPDL10n.s(en: "Charging Sound", zh: "充电提示音")) {
                Toggle(OPDL10n.s(en: "Play a sound when a charger connects", zh: "插入充电器时播放提示音"), isOn: Binding(
                    get: { telemetry.chargeChime },
                    set: { telemetry.setChargeChime($0) }
                ))
                Text(OPDL10n.s(en: "Uses the Mac power connection sound, including while the screen is locked.", zh: "和 Mac 插上电源时的声音相同，锁屏时也会播放。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
                if !telemetry.chargeChimeError.isEmpty {
                    Text(telemetry.chargeChimeError)
                        .font(.caption)
                        .foregroundStyle(.red)
                }
            }

            Section(OPDL10n.s(en: "Power Button", zh: "电源键")) {
                Toggle(OPDL10n.s(en: "Hold the power button for 2.5 seconds to shut down", zh: "长按电源键 2.5 秒关机"), isOn: Binding(
                    get: { telemetry.powerLongPress },
                    set: { telemetry.setPowerLongPress($0) }
                ))
                .disabled(!telemetry.powerLongPressAvailable)
                Text(telemetry.powerLongPressAvailable
                     ? OPDL10n.s(en: "Holding for 2.5 seconds shuts down immediately without confirmation, even while locked. Unsaved changes will be lost. Holding while the display is off or pressing to wake the tablet won’t shut it down.", zh: "按满 2.5 秒立即关机，不会询问，未保存的内容会丢失；锁屏时同样有效。息屏时按住不会关机，唤醒睡眠的那一次按键也不计入。")
                     : OPDL10n.s(en: "This kernel doesn’t support the setting. Install the latest image.", zh: "当前内核不支持，请升级至最新镜像。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
                if !telemetry.powerLongPressError.isEmpty {
                    Text(telemetry.powerLongPressError)
                        .font(.caption)
                        .foregroundStyle(.red)
                }
            }

            Section(OPDL10n.s(en: "USB-C Peripherals & OTG", zh: "USB-C 外设与 OTG 连接")) {
                Toggle(OPDL10n.s(en: "Enable USB-C OTG connection", zh: "启用 USB-C OTG 连接"), isOn: Binding(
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

                Toggle(OPDL10n.s(en: "Automatically shut down if no peripherals are idle for 10 minutes (original factory policy)", zh: "无外设闲置 10 分钟自动关闭（原厂策略）"), isOn: Binding(
                    get: { telemetry.usbIdleAutoOff },
                    set: { telemetry.setUsbIdleAutoOff($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Toggle(OPDL10n.s(en: "Automatically enable OTG after logging in", zh: "登录后自动启用 OTG"), isOn: $telemetry.usbAutoEnableOnLogin)
                    .disabled(!telemetry.usbStatus.available)

                Picker(OPDL10n.s(en: "5V reverse power current limit", zh: "5V 反向供电限流"), selection: Binding(
                    get: { telemetry.usbVbusMaPreset },
                    set: { telemetry.setUsbVbusMaPreset($0) }
                )) {
                    Text(OPDL10n.s(en: "500 mA (recommended · keyboard/mouse/hub)", zh: "500 mA（推荐 · 键鼠/Hub）")).tag(500)
                    Text(OPDL10n.s(en: "1000 mA (high-power peripherals)", zh: "1000 mA（大功率外设）")).tag(1000)
                }
                .disabled(!telemetry.usbStatus.available)

                Toggle(OPDL10n.s(en: "Enable USB 3.x High-Speed Mode (Experimental)", zh: "启用 USB 3.x 高速模式（实验性）"), isOn: Binding(
                    get: { telemetry.usbPreferUsb3 },
                    set: { telemetry.setUsbPreferUsb3($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Text(OPDL10n.s(en: "Refer to the original ColorOS policy: keep zero writes during cold start, use with keyboard, mouse or docking station plugged in for any length of time; automatically clamp 500 mA at low temperatures <10°C, automatically fuse at low power <15%, overtemperature or high discharge current; automatically maintain serial port and en1 network card mode when connected to a computer (DFP).", zh: "参考原厂 ColorOS 策略：冷启保持零写入，插着键鼠或扩展坞使用不限时长；低温 <10°C 自动钳位 500 mA，低电 <15%、超温或高放电电流自动熔断；连接电脑（DFP）时自动保持串口与 en1 网卡模式。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            OPDOptionalSwitchSection(
                telemetry: telemetry,
                title: "Wi-Fi",
                label: OPDL10n.s(en: "Reconnect automatically when the connection fails", zh: "连接失效时自动重新连接"),
                sw: .wifiAutoRejoin,
                explanation: OPDL10n.s(en: "On by default. The tablet briefly disconnects and reconnects if the router forgets the device or the tablet misses a new broadcast key. This can restore internet access when Wi-Fi still shows a connection. Router detection requires protected management frames, which are enabled on all WPA3 networks.", zh: "默认开启。如果路由器不再认得这台平板（例如路由器重启过），或者路由器换了广播用的密钥而平板没拿到（表现为 Wi-Fi 已连接却上不了网），平板会断开并重新连接，网络会中断几秒。前一种情况只对启用了管理帧保护的网络有效，WPA3 网络都已启用。")
            )

            OPDOptionalSwitchSection(
                telemetry: telemetry,
                title: OPDL10n.s(en: "Graphics", zh: "显卡"),
                label: OPDL10n.s(en: "Recover automatically if the GPU hangs", zh: "卡死后自动恢复"),
                sw: .gpuRecover,
                explanation: OPDL10n.s(en: "On by default. After about 10 seconds without a response, the GPU restarts. The display may freeze briefly. The app that triggered the hang may display incorrectly or quit. Up to three attempts are allowed in 10 minutes. If recovery fails or reaches this limit, the tablet restarts after at least five minutes of uptime. Unsaved changes will be lost. With recovery off, the display stays frozen.", zh: "默认开启。显卡卡住约 10 秒会自动重启，画面短暂停住后继续，造成卡死的应用可能显示异常或退出。10 分钟内最多恢复 3 次。恢复失败或次数用完时，画面停住，平板会自动重启（开机不到 5 分钟时等满 5 分钟），未保存的内容会丢失。关闭后，显卡卡死时画面一直停住。")
            )

            Section(OPDL10n.s(en: "Menu Bar Status", zh: "菜单栏状态指示")) {
                Toggle(OPDL10n.s(en: "Show power & temperature in menu bar", zh: "菜单栏显示精简功耗与温度"), isOn: $telemetry.showMenuBarMetrics)
                Text(OPDL10n.s(en: "Shows simplified power and temperature in the menu bar (samples every 3 s, paused when idle/locked).", zh: "开启后按 3 秒低频采样并在息屏/锁屏时自动暂停。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section(OPDL10n.s(en: "Diagnostics & Black Box Logs", zh: "诊断与黑匣子日志")) {
                Toggle(OPDL10n.s(en: "Enable lightweight background black-box recording", zh: "启用后台轻量黑匣子记录"), isOn: $telemetry.blackBoxEnabled)
                Text(OPDL10n.s(en: "When the window is closed, the frequency is reduced to 10 seconds of sampling (the screen is automatically paused, which does not affect the standby power consumption). The telemetry and kernel logs of the last three startups are retained in the ~/Library/Logs/OPD2515 ring (the upper limit is about 5 MiB), and the scene is automatically frozen when an SMMU failure or new crash is detected.", zh: "窗口关闭时降频至 10 秒采样（息屏自动暂停，不影响待机功耗），在 ~/Library/Logs/OPD2515 环形保留最近 3 次启动的遥测与内核日志（上限约 5 MiB），并在检测到 SMMU 故障或新崩溃时自动冻存现场。"))
                    .font(.caption)
                    .foregroundStyle(.secondary)
                HStack(spacing: 12) {
                    Text(telemetry.recorderStatus.klogAvailable ? OPDL10n.s(en: "Kernel klog: ready", zh: "内核 klog：已就绪") : OPDL10n.s(en: "Kernel klog: unavailable", zh: "内核 klog：当前内核未暴露"))
                        .font(.caption)
                        .foregroundStyle(telemetry.recorderStatus.klogAvailable ? .green : .orange)
                    Text("·")
                        .foregroundStyle(.secondary)
                    Text(telemetry.recorderStatus.hasPreviousBoot ? OPDL10n.s(en: "Previous boot log available", zh: "含上次启动日志") : OPDL10n.s(en: "No previous boot log", zh: "无上次启动日志"))
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    if telemetry.recorderStatus.autoEventCount > 0 {
                        Text("·")
                            .foregroundStyle(.secondary)
                        Text(OPDL10n.s(en: "Automatically freeze \(telemetry.recorderStatus.autoEventCount) copies", zh: "自动冻存 \(telemetry.recorderStatus.autoEventCount) 份"))
                            .font(.caption)
                            .foregroundStyle(.orange)
                    }
                }
                HStack(spacing: 10) {
                    Button {
                        telemetry.requestExportSheet = true
                    } label: {
                        Label(OPDL10n.s(en: "Export diagnostic log package…", zh: "导出诊断日志包…"), systemImage: "doc.zipper")
                    }
                    Button {
                        NSWorkspace.shared.open(OPDLogRecorder.shared.logsDirectoryURL)
                    } label: {
                        Label(OPDL10n.s(en: "Open log directory", zh: "打开日志目录"), systemImage: "folder")
                    }
                }
            }

            Section(OPDL10n.s(en: "Touch Unlock and Automatic Login", zh: "触控解锁与自动登录")) {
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

            Section(OPDL10n.s(en: "Setup Guide", zh: "初次使用引导")) {
                HStack {
                    Label(OPDL10n.s(en: "OPPO Pad companion guide", zh: "OPPO Pad 随行生态引导"), systemImage: "sparkles")
                    Spacer()
                    Button(OPDL10n.s(en: "Open Guide…", zh: "重新体验…")) {
                        OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.OpenOnboarding", object: nil)
                    }
                }
            }

            Section(OPDL10n.s(en: "Switch OS / Restart", zh: "双系统重启")) {
                HStack(spacing: 12) {
                    Button {
                        store.confirmAndReboot(toGbl: false)
                    } label: {
                        Label(OPDL10n.s(en: "Reboot to Android", zh: "重启到 Android"), systemImage: "arrow.triangle.2.circlepath")
                    }
                    Button {
                        store.confirmAndReboot(toGbl: true)
                    } label: {
                        Label("GBL Fastboot", systemImage: "bolt.horizontal.circle")
                    }
                }
                Text(OPDL10n.s(en: "A secondary confirmation window will pop up and Darwin.sync() will be executed first.", zh: "均会弹出二次确认窗口并先执行 Darwin.sync()。"))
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
