// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDLiquidGlassUI — Native macOS 27 Liquid Glass Host App,
// Floating Clear-Glass Capsule HUD, Slim Menu Bar Hardware Popover (OPDPopoverView),
// Standalone Control Center Window (OPDMainWindow), and ControlWidget Sync.

import AppKit
import Combine
import Foundation
import SwiftUI

// A short power press can leave the macOS display awake behind a dark panel.
// Let the session transition finish, then check the same request just before
// invoking the system display-only command. Older drivers return no request.
private enum OPDButtonDisplay {
    private static func request() -> Int32 {
        var console = stat()
        guard geteuid() >= 500, lstat("/dev/console", &console) == 0, console.st_uid == geteuid() else { return 0 }
        var token: Int32 = 0
        var size = MemoryLayout<Int32>.size
        guard sysctlbyname("kern.opd2515.button_display", &token, &size, nil, 0) == 0,
              size == MemoryLayout<Int32>.size else { return 0 }
        return token
    }

    @MainActor private static var lastRequest: Int32 = 0

    @MainActor static func schedule() {
        let token = request()
        guard token > 0, token != lastRequest else { return }
        lastRequest = token
        DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + .milliseconds(750)) {
            let task = Process()
            task.executableURL = URL(fileURLWithPath: "/usr/bin/pmset")
            task.arguments = ["displaysleepnow"]
            task.standardInput = FileHandle.nullDevice
            task.standardOutput = FileHandle.nullDevice
            task.standardError = FileHandle.nullDevice
            guard request() == token else { return }
            try? task.run()
        }
    }
}

let kCCBlue = Color(red: 0.04, green: 0.52, blue: 1.0)
// Matches macOS 27 ControlCenter.app dark crystal-clear Liquid Glass.
let kCCGlassTint = Color.black.opacity(0.24)

// -----------------------------------------------------------------------------
// Observable ViewModel backed by OPDTouchBridge (IOKit HID + macOS Trackpad Sync)
// -----------------------------------------------------------------------------
@MainActor
final class TouchControlStore: ObservableObject {
    let bridge = OPDTouchBridge()

    @Published var mode: UInt32 = 1
    @Published var modeSeq: UInt32 = 0
    @Published var hidConnected: Bool = false
    @Published var hasExternalHardwareKeyboard: Bool = false
    let unlockStore = OPDUnlockSettingsStore()

    @Published var trackingScale: Double = 0.875
    @Published var gainMultiplier: Double = 0.94
    @Published var scrollScale: Double = 0.45
    @Published var scrollStepPx: Int32 = 22

    @Published var naturalScroll: Bool = true
    @Published var twoFingerRightClick: Bool = true
    @Published var tapDrag: Bool = true
    @Published var inertiaScroll: Bool = true
    @Published var threeFingerVert: Bool = true
    @Published var threeFingerHoriz: Bool = true
    @Published var fourFingerToggle: Bool = true
    @Published var edgeFilter: Bool = true
    @Published var threeFingerDrag: Bool = false
    @Published var threeFingerLookup: Bool = true
    @Published var twoFingerPinch: Bool = true
    @Published var dragLock: Bool = false
    @Published var cornerSecondaryClick: UInt8 = 0
    @Published var swipeNav: Bool = true
    @Published var fourFingerVert: Bool = true
    @Published var fourFingerHoriz: Bool = true
    @Published var rightEdgeNotif: Bool = true
    @Published var showDesktopPinch: Bool = true
    @Published var smartZoom: Bool = true
    @Published var fourFingerSingleTapToggle: Bool = false

    @Published var displayRotationDeg: Int32 = 0
    @Published var hasExternalDisplay: Bool = false
    @Published var externalDisplayRotationDeg: Int32 = 0
    @Published var autoRotateEnable: Bool = true
    @Published var autoRotateLandscapeOnly: Bool = false
    @Published var rotationLocked: Bool = false
    @Published var dynamicVolumeKeys: Bool = true
    @Published var rotationAnimation: Bool = true
    @Published var autoResizeWindowOnRotation: Bool = {
        let ud = UserDefaults.standard
        if ud.object(forKey: "AutoResizeWindowOnRotation") != nil {
            return ud.bool(forKey: "AutoResizeWindowOnRotation")
        }
        return true
    }() {
        didSet {
            onAutoResizeWindowChanged?(autoResizeWindowOnRotation)
        }
    }

    var onModeHUD: ((UInt32) -> Void)?
    var onOrientationHUD: ((Int32, Bool, Bool) -> Void)?
    var onRotationWillChange: ((Int32, @escaping () -> Void) -> Void)?
    var onAutoResizeWindowChanged: ((Bool) -> Void)?
    var onStatusBarUpdate: ((UInt32) -> Void)?
    var onTogglePanel: ((String?) -> Void)?
    var onToggleKeyboard: (() -> Void)?
    var onExternalKeyboardChanged: ((Bool) -> Void)?
    var onLockScreen: (() -> Void)?
    var onControlAction: ((String, String) -> Void)?
    var onBridgeStateSynced: (() -> Void)?

    func start() {
        bridge.onStateChanged = { [weak self] in
            Task { @MainActor in self?.syncFromBridge() }
        }
        bridge.onModeSwitched = { [weak self] newMode in
            Task { @MainActor in
                self?.syncFromBridge()
                self?.onModeHUD?(newMode)
            }
        }
        bridge.onTogglePanelRequested = { [weak self] in
            Task { @MainActor in self?.onTogglePanel?(nil) }
        }
        bridge.onToggleKeyboardRequested = { [weak self] in
            Task { @MainActor in self?.onToggleKeyboard?() }
        }
        bridge.onLockScreenRequested = { [weak self] in
            Task { @MainActor in self?.onLockScreen?() }
        }
        bridge.onExternalKeyboardChanged = { [weak self] connected in
            Task { @MainActor in
                self?.hasExternalHardwareKeyboard = connected
                self?.onExternalKeyboardChanged?(connected)
            }
        }
        bridge.onOrientationHUD = { [weak self] deg, locked, lockOnly in
            Task { @MainActor in
                self?.syncFromBridge()
                self?.onOrientationHUD?(deg, locked, lockOnly)
            }
        }
        bridge.onRotationWillChange = { [weak self] targetDeg, commit in
            Task { @MainActor in
                if let handler = self?.onRotationWillChange {
                    handler(targetDeg, commit)
                } else {
                    commit()
                }
            }
        }
        bridge.onControlAction = { [weak self] action, value in
            Task { @MainActor in
                self?.syncFromBridge()
                self?.onControlAction?(action, value)
            }
        }
        bridge.start()
        syncFromBridge()
    }

    func stop() {
        bridge.stop()
    }

    func syncFromBridge() {
        mode = bridge.mode
        modeSeq = bridge.modeSeq
        hidConnected = bridge.hidConnected
        hasExternalHardwareKeyboard = bridge.hasExternalHardwareKeyboard
        trackingScale = bridge.trackingScale
        gainMultiplier = bridge.gainMultiplier
        scrollScale = bridge.scrollScale
        scrollStepPx = bridge.scrollStepPx
        naturalScroll = bridge.naturalScroll
        twoFingerRightClick = bridge.twoFingerRightClick
        tapDrag = bridge.tapDrag
        inertiaScroll = bridge.inertiaScroll
        threeFingerVert = bridge.threeFingerVert
        threeFingerHoriz = bridge.threeFingerHoriz
        fourFingerToggle = bridge.fourFingerToggle
        edgeFilter = bridge.edgeFilter
        threeFingerDrag = bridge.threeFingerDrag
        threeFingerLookup = bridge.threeFingerLookup
        twoFingerPinch = bridge.twoFingerPinch
        dragLock = bridge.dragLock
        cornerSecondaryClick = bridge.cornerSecondaryClick
        swipeNav = bridge.swipeNav
        fourFingerVert = bridge.fourFingerVert
        fourFingerHoriz = bridge.fourFingerHoriz
        rightEdgeNotif = bridge.rightEdgeNotif
        showDesktopPinch = bridge.showDesktopPinch
        smartZoom = bridge.smartZoom
        fourFingerSingleTapToggle = bridge.fourFingerSingleTapToggle
        displayRotationDeg = bridge.displayRotationDeg
        hasExternalDisplay = bridge.hasExternalDisplay
        externalDisplayRotationDeg = bridge.externalDisplayRotationDeg
        autoRotateEnable = bridge.autoRotateEnable
        autoRotateLandscapeOnly = bridge.autoRotateLandscapeOnly
        rotationLocked = bridge.rotationLocked
        dynamicVolumeKeys = bridge.dynamicVolumeKeys
        rotationAnimation = bridge.rotationAnimation
        onStatusBarUpdate?(mode)
        onBridgeStateSynced?()
    }

    func selectMode(_ m: UInt32) {
        withAnimation(.snappy(duration: 0.24)) { mode = m }
        bridge.setTouchMode(m)
        if bridge.mode != m { mode = bridge.mode }
    }

    func toggleMode() {
        bridge.toggleTouchTrackpadMode()
    }

    func openNativeTrackpadSettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.Trackpad-Settings.extension") {
            NSWorkspace.shared.open(url)
        }
    }

    func openAccessibilitySettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility") {
            NSWorkspace.shared.open(url)
        }
    }

    func confirmAndReboot(toGbl: Bool) {
        let alert = NSAlert()
        alert.alertStyle = .warning
        if toGbl {
            alert.messageText = OPDL10n.s(en: "Reboot to GBL Fastboot?", zh: "重启到 GBL Fastboot？")
            alert.informativeText = OPDL10n.s(en: "Will sync the disk cache and write a one-time GBL tag (sdam@7148 = 0x3d), then reboot into GBL Fastboot. The next normal restart will automatically restore the default system.", zh: "将同步磁盘缓存并写入一次性 GBL 标记（sdam@7148 = 0x3d），随后重启进入 GBL Fastboot。下次正常重启会自动恢复默认系统。")
            alert.addButton(withTitle: OPDL10n.s(en: "Reboot to GBL", zh: "重启到 GBL"))
        } else {
            alert.messageText = OPDL10n.s(en: "Reboot to stock Android?", zh: "重启到原厂 Android？")
            alert.informativeText = OPDL10n.s(en: "This syncs the disk cache, sets a one-time Android flag (sdam@7148 = 0x3e) and restarts. UniXNU clears the flag and starts the factory Android system without a countdown. The next restart uses your default system. The [boot] android entry in unixnu.toml must point to Android. If macOS starts instead, hold Volume Up while the screen is black during restart to open the Boot Menu.", zh: "将同步磁盘缓存并写入一次性 Android 标记（sdam@7148 = 0x3e）后重启，UniXNU 读到标记后清除并直接启动原厂 Android，不倒计时；下次重启回到默认系统。需要 unixnu.toml 的 [boot] android 指向安卓启动项，否则会回到 macOS，这时请在重启黑屏时按住「音量上键」打开 Boot Menu。")
            alert.addButton(withTitle: OPDL10n.s(en: "Switch back to Android now", zh: "立即切回 Android"))
        }
        alert.addButton(withTitle: OPDL10n.s(en: "Cancel", zh: "取消"))
        NSApp.activate(ignoringOtherApps: true)
        guard alert.runModal() == .alertFirstButtonReturn else { return }

        let targetVal: Int32 = toGbl ? 1 : 2
        DispatchQueue.global(qos: .userInitiated).async {
            Darwin.sync()
            usleep(250_000)
            var v = targetVal
            let rc = sysctlbyname("kern.opd2515_reboot_gbl", nil, nil, &v, MemoryLayout<Int32>.size)
            if rc != 0 {
                let err = errno
                DispatchQueue.main.async {
                    let fail = NSAlert()
                    fail.alertStyle = .critical
                    fail.messageText = OPDL10n.s(en: "Failed to trigger restart", zh: "触发重启失败")
                    fail.informativeText = OPDL10n.s(en: "sysctl kern.opd2515_reboot_gbl=\(targetVal) Return errno=\(err)", zh: "sysctl kern.opd2515_reboot_gbl=\(targetVal) 返回 errno=\(err)")
                    fail.runModal()
                }
            }
        }
    }
}

// -----------------------------------------------------------------------------
// Floating Clear Liquid Glass Capsule HUD (ZERO Square Corner Lines!)
// -----------------------------------------------------------------------------
struct OPDHUDContent {
    let icon: String
    let title: String
    let subtitle: String
}

@available(macOS 26.0, *)
struct OPDGlassHUDView: View {
    let content: OPDHUDContent

    var body: some View {
        HStack(spacing: 12) {
            ZStack {
                Circle()
                    .fill(Color.white)
                    .frame(width: 40, height: 40)
                Image(systemName: content.icon)
                    .font(.system(size: 18, weight: .semibold))
                    .foregroundStyle(kCCBlue)
            }
            VStack(alignment: .leading, spacing: 2) {
                Text(content.title)
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(.white)
                    .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                Text(content.subtitle)
                    .font(.system(size: 11, weight: .medium))
                    .foregroundStyle(.white.opacity(0.86))
                    .shadow(color: .black.opacity(0.24), radius: 2, y: 0.5)
                    .lineLimit(1)
            }
            Spacer(minLength: 4)
        }
        .padding(.leading, 12)
        .padding(.trailing, 20)
        .frame(width: 304, height: 64)
        .glassEffect(.clear.tint(kCCGlassTint), in: .capsule)
        .padding(8)
        .environment(\.colorScheme, .dark)
    }
}

@available(macOS 26.0, *)
@MainActor
final class OPDGlassHUDController {
    private let panel: NSPanel
    private let hosting: NSHostingView<OPDGlassHUDView>
    private var hideTimer: Timer?

    init() {
        let rect = NSRect(x: 0, y: 0, width: 320, height: 80)
        panel = NSPanel(
            contentRect: rect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.appearance = NSAppearance(named: .darkAqua)
        panel.hasShadow = false
        panel.ignoresMouseEvents = true
        panel.level = NSWindow.Level(rawValue: NSWindow.Level.statusBar.rawValue + 3)
        panel.collectionBehavior = [.canJoinAllSpaces, .transient, .fullScreenAuxiliary, .ignoresCycle]

        let initContent = OPDHUDContent(icon: "hand.point.up.left.fill", title: OPDL10n.s(en: "Direct Touch Mode", zh: "直触模式"), subtitle: OPDL10n.s(en: "Native multi-touch", zh: "原生多点触控"))
        hosting = NSHostingView(rootView: OPDGlassHUDView(content: initContent))
        hosting.sizingOptions = []
        hosting.frame = rect
        hosting.wantsLayer = true
        hosting.layer?.backgroundColor = NSColor.clear.cgColor
        panel.contentView = hosting
    }

    func show(mode: UInt32, singleTap4f: Bool) {
        let hint = singleTap4f ? OPDL10n.s(en: "Tap with four fingers", zh: "四指轻点") : OPDL10n.s(en: "Four-finger double tap", zh: "四指双击")
        let c: OPDHUDContent
        switch mode {
        case 4:
            c = OPDHUDContent(icon: "rectangle.and.hand.point.up.left.filled", title: OPDL10n.s(en: "Virtual Trackpad", zh: "虚拟触控板"), subtitle: OPDL10n.s(en: "Move with one finger · Scroll with two fingers · \(hint)Switch back", zh: "单指移动 · 双指滚动 · \(hint)切回"))
        case 2:
            c = OPDHUDContent(icon: "cursorarrow", title: OPDL10n.s(en: "Absolute Mouse", zh: "绝对鼠标"), subtitle: OPDL10n.s(en: "Compatible with pointer mode · \(hint)Switch touchpad", zh: "兼容指针模式 · \(hint)切触控板"))
        default:
            c = OPDHUDContent(icon: "hand.point.up.left.fill", title: OPDL10n.s(en: "Direct Touch Mode", zh: "直触模式"), subtitle: OPDL10n.s(en: "Native multi-touch · \(hint)Switch touchpad", zh: "原生多点触控 · \(hint)切触控板"))
        }
        show(content: c)
    }

    func showOrientation(deg: Int32, locked: Bool, autoRotate: Bool, lockToggleOnly: Bool) {
        let label: String
        switch deg {
        case 90:  label = OPDL10n.s(en: "Horizontal screen (90°)", zh: "横屏（90°）")
        case 180: label = OPDL10n.s(en: "Inverted vertical screen (180°)", zh: "倒置竖屏（180°）")
        case 270: label = OPDL10n.s(en: "Reverse landscape (270°)", zh: "反向横屏（270°）")
        default:  label = OPDL10n.s(en: "Portrait screen (0°)", zh: "竖屏（0°）")
        }
        let c: OPDHUDContent
        if lockToggleOnly {
            c = OPDHUDContent(
                icon: locked ? "lock.rotation" : "lock.open.rotation",
                title: locked ? OPDL10n.s(en: "Orientation locked", zh: "方向已锁定") : OPDL10n.s(en: "Orientation lock is off", zh: "方向锁定已关闭"),
                subtitle: opdOrientationHUDSubtitle(label: label, locked: locked, autoRotate: autoRotate, lockToggleOnly: true)
            )
        } else {
            c = OPDHUDContent(
                icon: "rectangle.portrait.rotate",
                title: OPDL10n.s(en: "Rotated to \(label)", zh: "已旋转至 \(label)"),
                subtitle: opdOrientationHUDSubtitle(label: label, locked: locked, autoRotate: autoRotate, lockToggleOnly: false)
            )
        }
        show(content: c)
    }

    func show(content: OPDHUDContent) {
        hideTimer?.invalidate()
        hideTimer = nil
        hosting.rootView = OPDGlassHUDView(content: content)
        if let scr = opdBuiltinNSScreen() {
            let vf = scr.visibleFrame
            panel.setFrameOrigin(NSPoint(x: round(vf.midX - panel.frame.width * 0.5), y: round(vf.minY + 38)))
        }
        panel.alphaValue = 0
        panel.orderFrontRegardless()
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.16
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            panel.animator().alphaValue = 1.0
        }
        hideTimer = Timer.scheduledTimer(withTimeInterval: 1.45, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                NSAnimationContext.runAnimationGroup({ ctx in
                    ctx.duration = 0.28
                    ctx.timingFunction = CAMediaTimingFunction(name: .easeIn)
                    self.panel.animator().alphaValue = 0.0
                }, completionHandler: { [weak self] in
                    Task { @MainActor [weak self] in
                        if let self, self.panel.alphaValue < 0.05 { self.panel.orderOut(nil) }
                    }
                })
            }
        }
    }
}

// -----------------------------------------------------------------------------
// Smooth Full-Screen Rotation Transition Overlay (~220 ms fade)
// -----------------------------------------------------------------------------
@available(macOS 26.0, *)
@MainActor
final class OPDRotationTransitionController {
    private var overlayWindow: NSWindow?

    func performTransition(commit: @escaping () -> Void) {
        guard let scr = opdBuiltinNSScreen() else { commit(); return }
        let win = NSWindow(contentRect: scr.frame, styleMask: [.borderless], backing: .buffered, defer: false)
        win.isOpaque = false
        win.backgroundColor = NSColor.black.withAlphaComponent(0.01)
        win.hasShadow = false
        win.ignoresMouseEvents = true
        win.level = .screenSaver
        win.collectionBehavior = [.canJoinAllSpaces, .transient, .fullScreenAuxiliary, .ignoresCycle]

        let vev = NSVisualEffectView(frame: NSRect(origin: .zero, size: scr.frame.size))
        vev.material = .hudWindow
        vev.blendingMode = .behindWindow
        vev.state = .active
        vev.autoresizingMask = [.width, .height]
        win.contentView = vev
        win.alphaValue = 0.0
        win.orderFrontRegardless()
        overlayWindow = win

        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.075
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            win.animator().alphaValue = 0.72
        }, completionHandler: { [weak self] in
            Task { @MainActor [weak self] in
                commit()
                if let newScr = opdBuiltinNSScreen() {
                    win.setFrame(newScr.frame, display: true)
                }
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.03) {
                    NSAnimationContext.runAnimationGroup({ ctx in
                        ctx.duration = 0.145
                        ctx.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                        win.animator().alphaValue = 0.0
                    }, completionHandler: {
                        Task { @MainActor [weak self] in
                            win.orderOut(nil)
                            if self?.overlayWindow === win { self?.overlayWindow = nil }
                        }
                    })
                }
            }
        })
    }
}

// -----------------------------------------------------------------------------
// AppKit Completely Transparent Floating Popover Panel (ZERO Outer Box!)
// -----------------------------------------------------------------------------
@available(macOS 26.0, *)
final class KeyableGlassPanel: NSPanel {
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { false }
}

@available(macOS 26.0, *)
@MainActor
final class OPDGlassPanelController {
    private let panel: KeyableGlassPanel
    private let hosting: NSHostingView<OPDPopoverView>
    private var globalMonitor: Any?
    private var localMonitor: Any?
    private weak var anchorButton: NSStatusBarButton?
    private var measuredHeight: CGFloat = 282
    private let onVisibilityChanged: (Bool) -> Void

    /// False as soon as the panel starts to fade out.
    private(set) var isVisible = false

    init(store: TouchControlStore,
         telemetry: OPDTelemetryStore,
         onOpenMainWindow: @escaping (OPDControlCenterSection) -> Void,
         onDismiss: @escaping () -> Void,
         onVisibilityChanged: @escaping (Bool) -> Void) {
        self.onVisibilityChanged = onVisibilityChanged
        let initRect = NSRect(x: 0, y: 0, width: 348, height: 282)
        panel = KeyableGlassPanel(
            contentRect: initRect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.appearance = NSAppearance(named: .darkAqua)
        panel.hasShadow = false
        panel.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.assistiveTechHighWindow)) + 1)
        panel.collectionBehavior = [.canJoinAllSpaces, .transient, .fullScreenAuxiliary, .ignoresCycle]

        var onHeight: ((CGFloat) -> Void)?
        let root = OPDPopoverView(
            store: store,
            telemetry: telemetry,
            onDismiss: onDismiss,
            onOpenMainWindow: onOpenMainWindow,
            onHeightChange: { h in onHeight?(h) }
        )
        hosting = NSHostingView(rootView: root)
        hosting.sizingOptions = []
        hosting.wantsLayer = true
        hosting.layer?.backgroundColor = NSColor.clear.cgColor
        panel.contentView = hosting

        onHeight = { [weak self] newH in
            Task { @MainActor [weak self] in
                guard let self, newH > 120 else { return }
                let targetH = ceil(newH)
                if abs(targetH - self.measuredHeight) >= 1 {
                    self.measuredHeight = targetH
                    self.relayout()
                }
            }
        }
    }

    func show(relativeTo button: NSStatusBarButton?) {
        anchorButton = button
        isVisible = true
        relayout()
        panel.alphaValue = 0
        panel.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        onVisibilityChanged(true)
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.16
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            panel.animator().alphaValue = 1.0
        }
        installDismissMonitors()
    }

    func hide() {
        isVisible = false
        removeDismissMonitors()
        onVisibilityChanged(false)
        guard panel.isVisible else { return }
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.12
            panel.animator().alphaValue = 0.0
        }, completionHandler: { [weak self] in
            Task { @MainActor [weak self] in
                guard let self, !self.isVisible else { return }
                self.panel.orderOut(nil)
                self.anchorButton?.highlight(false)
            }
        })
    }

    private func relayout() {
        let w: CGFloat = 348
        let scr = anchorButton?.window?.screen ?? NSScreen.main ?? NSScreen.screens.first
        let maxH: CGFloat = scr.map { $0.visibleFrame.height - 16 } ?? 640
        let h: CGFloat = min(max(measuredHeight, 220), maxH)

        var x: CGFloat = 200
        var y: CGFloat = 300
        if let scr {
            let vf = scr.visibleFrame
            x = min(max(vf.maxX - w - 6, vf.minX + 6), vf.maxX - w - 6)
            y = max(vf.maxY - h - 4, vf.minY + 10)
        }
        panel.setFrame(NSRect(x: round(x), y: round(y), width: w, height: h), display: true)
        hosting.frame = NSRect(x: 0, y: 0, width: w, height: h)
    }

    private func installDismissMonitors() {
        removeDismissMonitors()
        globalMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown]) { [weak self] _ in
            let at = NSEvent.mouseLocation
            Task { @MainActor [weak self] in
                // A click on the menu bar icon is handled by the icon, which closes the panel on mouse up.
                guard let self, self.anchorButton?.window?.frame.contains(at) != true else { return }
                self.hide()
            }
        }
        localMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown]) { [weak self] ev in
            if ev.keyCode == 53 { self?.hide(); return nil }
            return ev
        }
    }

    private func removeDismissMonitors() {
        if let m = globalMonitor { NSEvent.removeMonitor(m); globalMonitor = nil }
        if let m = localMonitor  { NSEvent.removeMonitor(m); localMonitor = nil }
    }
}

// -----------------------------------------------------------------------------
// AppDelegate + Entry Point
// -----------------------------------------------------------------------------
@available(macOS 26.0, *)
@MainActor
final class OPDTouchAppDelegate: NSObject, NSApplicationDelegate {
    private let store = TouchControlStore()
    private let telemetry = OPDTelemetryStore()
    private var kbdController: OPDKeyboardController?
    private var focusMonitor: OPDFocusMonitor?
    private var statusItem: NSStatusItem?
    private var keyboardStatusItem: NSStatusItem?
    private var hudController: OPDGlassHUDController?
    private var panelController: OPDGlassPanelController?
    private var mainWindowController: OPDMainWindowController?
    private var onboardingController: OPDOnboardingWindowController?
    private var mainWindowVisible = false
    private var onboardingWindowVisible = false
    private var transitionController: OPDRotationTransitionController?
    private var windowAdapter: OPDRotationWindowAdapter?
    private var lockKeyMonitor: Any?
    private var pointerPingMonitor: Any?
    private var pointerPingGate = OPDInputPingGate()
    private var sessionActiveObserver: NSObjectProtocol?
    private let lockHandover = OPDLockHandoverController()
    private lazy var lockScreenTouchMode = OPDLockScreenTouchMode(bridge: store.bridge, isLoginWindow: Self.isLoginWindowSession)
    private var keyboardHost: OPDKeyboardHost?
    private let chargeChime = OPDChargeChime()

    private static var isLoginWindowSession: Bool {
        geteuid() < 500
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        chargeChime.start()
        let kbd = OPDKeyboardController(bridge: store.bridge)
        let focus = OPDFocusMonitor(keyboard: kbd, bridge: store.bridge)
        kbd.focusMonitor = focus
        kbdController = kbd
        focusMonitor = focus
        kbd.onManualDismiss = { [weak focus] in focus?.noteManualDismiss() }
        kbd.onManualShow = { [weak focus] in focus?.noteManualShow() }
        kbd.onAutoPopupSettingChanged = { [weak focus] _ in focus?.refreshSettingAndTrust() }
        // The control center draws the keyboard only while OPDKeyboard is not running. It starts the same way in
        // every session: the input focus alone shows and hides it, from the first moment.
        store.onToggleKeyboard = { [weak self] in
            // The standalone keyboard handles the gesture itself.
            guard let self, self.keyboardHost?.isDrawing == true else { return }
            self.kbdController?.toggle()
        }

        if Self.isLoginWindowSession {
            // Lightweight pre-login path: only virtual keyboard + focus monitor + HID bridge
            // (no NSStatusItem, telemetry polling, ControlWidgets, or user-session windows).
            opdKbdPerfLog("[kbd-session] LoginWindow lightweight launch (euid=\(geteuid()))")
            store.start()
            lockScreenTouchMode.start()
            startKeyboardHost(keyboard: kbd)
            return
        }
        OPDUnlockDaemonClient.primeCacheAsync {}
        installStandardEditMenuIfNeeded()
        kbd.onVisibilityChanged = { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.syncControlWidgets()
                self?.updateKeyboardStatusItem()
            }
        }

        hudController = OPDGlassHUDController()
        transitionController = OPDRotationTransitionController()
        let adapter = OPDRotationWindowAdapter()
        adapter.isEnabled = store.autoResizeWindowOnRotation
        windowAdapter = adapter
        mainWindowController = OPDMainWindowController(store: store, kbd: kbd, telemetry: telemetry) { [weak self] vis in
            self?.telemetry.setMainWindowVisible(vis)
            self?.mainWindowVisible = vis
            self?.reconcileActivationPolicy()
        }
        onboardingController = OPDOnboardingWindowController(
            store: store,
            kbd: kbd,
            telemetry: telemetry,
            onVisibilityChanged: { [weak self] vis in
                self?.onboardingWindowVisible = vis
                self?.reconcileActivationPolicy()
            },
            onCompleted: { [weak self] launchOPDMark in
                guard let self, !launchOPDMark else { return }
                self.hudController?.show(content: OPDHUDContent(
                    icon: "sparkles",
                    title: OPDL10n.s(en: "Welcome to \(opdMacOSName)", zh: "欢迎使用 \(opdMacOSName)"),
                    subtitle: OPDL10n.s(en: "OPPO Pad Control Center is ready in the top menu bar", zh: "OPPO Pad 控制中心已在顶部菜单栏就绪")
                ))
            }
        )
        adapter.localMainWindowProvider = { [weak self] in self?.mainWindowController?.currentWindow }
        store.onAutoResizeWindowChanged = { [weak adapter] enabled in
            adapter?.isEnabled = enabled
        }
        store.bridge.onBeforeDisplayRotation = { [weak adapter] _ in
            if Thread.isMainThread {
                MainActor.assumeIsolated {
                    adapter?.capturePreRotationSnapshot()
                }
            } else {
                Task { @MainActor [weak adapter] in
                    adapter?.capturePreRotationSnapshot()
                }
            }
        }
        panelController = OPDGlassPanelController(
            store: store,
            telemetry: telemetry,
            onOpenMainWindow: { [weak self] sec in self?.mainWindowController?.show(section: sec) },
            onDismiss: { [weak self] in self?.panelController?.hide() },
            onVisibilityChanged: { [weak self] vis in self?.telemetry.setPopoverVisible(vis) }
        )
        setupStatusItem()
        setupKeyboardStatusItem()

        telemetry.onMenuBarMetricsChanged = { [weak self] _ in
            guard let self else { return }
            self.updateStatusIcon(mode: self.store.mode)
        }
        telemetry.onControlSwitchesChanged = { [weak self] in
            self?.syncControlWidgets()
        }

        store.onModeHUD = { [weak self] mode in
            guard let self else { return }
            self.hudController?.show(mode: mode, singleTap4f: self.store.fourFingerSingleTapToggle)
        }
        store.onOrientationHUD = { [weak self] deg, locked, lockOnly in
            guard let self else { return }
            self.hudController?.showOrientation(deg: deg, locked: locked, autoRotate: self.store.autoRotateEnable, lockToggleOnly: lockOnly)
        }
        store.onRotationWillChange = { [weak self] _, commit in
            guard let self, let tc = self.transitionController else { commit(); return }
            self.panelController?.hide()
            tc.performTransition(commit: commit)
        }
        store.onStatusBarUpdate = { [weak self] mode in
            self?.updateStatusIcon(mode: mode)
        }
        store.onBridgeStateSynced = { [weak self] in
            self?.syncControlWidgets()
        }
        store.onTogglePanel = { [weak self] _ in self?.togglePanel() }
        // The driver turned the panel off (kGestKeyLockScreen).
        store.onLockScreen = { [weak self] in
            self?.panelController?.hide()
            OPDUnlockDaemonClient.triggerLockScreen(screenOff: true)
            OPDButtonDisplay.schedule()
        }
        store.onExternalKeyboardChanged = { [weak self] connected in
            guard let self, let kbd = self.kbdController else { return }
            self.updateKeyboardStatusItem()
            if connected && kbd.isRunning && kbd.silenceOnExternalKeyboard && kbd.isVisible {
                kbd.hide(animated: true, manual: false)
            } else if !connected && kbd.isRunning {
                // A field that has the focus gets the keyboard back at once.
                self.focusMonitor?.evaluateCurrentFocus(trigger: "ext_kbd_off")
            }
        }
        store.onControlAction = { [weak self] action, value in
            guard let self else { return }
            switch action {
            case "keyboard":
                let want = (value == "1")
                if want != (self.kbdController?.isVisible ?? false) {
                    self.kbdController?.toggle()
                }
            case "charge_limit":
                self.telemetry.setChargeLimit(enabled: value == "1")
            case "open_displays":
                if let url = URL(string: "x-apple.systempreferences:com.apple.Displays-Settings.extension") {
                    NSWorkspace.shared.open(url)
                }
            default:
                break
            }
            self.syncControlWidgets()
        }

        let dnc = DistributedNotificationCenter.default()
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.OpenWindow"), object: nil, queue: .main) { [weak self] note in
            let raw = (note.object as? String) ?? "overview"
            let sec = OPDControlCenterSection(rawValue: raw) ?? .overview
            Task { @MainActor [weak self] in
                self?.panelController?.hide()
                self?.mainWindowController?.show(section: sec)
            }
        }
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.HidePanel"), object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.panelController?.hide()
                self?.statusItem?.button?.highlight(false)
            }
        }
        // Use .deliverImmediately (NOT default .coalesce) so distnoted never holds
        // com.apple.screenIsLocked until the user wakes/taps the native lock screen!
        dnc.addObserver(
            self,
            selector: #selector(handleScreenIsLockedNotification(_:)),
            name: Notification.Name("com.apple.screenIsLocked"),
            object: nil,
            suspensionBehavior: .deliverImmediately
        )
        dnc.addObserver(
            self,
            selector: #selector(handleScreenIsUnlockedNotification(_:)),
            name: Notification.Name("com.apple.screenIsUnlocked"),
            object: nil,
            suspensionBehavior: .deliverImmediately
        )
        sessionActiveObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.sessionDidBecomeActiveNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            OPDUnlockDaemonClient.resetLockSwitchLatch(source: "session_active")
            MainActor.assumeIsolated { self?.lockHandover.returned() }
        }
        lockHandover.onLockSeen = { [weak self] in self?.handleScreenLocked(source: "secure_watch") }
        lockHandover.startWatching()
        // Best-effort instant intercept of Ctrl+Cmd+Q before macOS renders native LockScreen
        lockKeyMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.keyDown]) { [weak self] ev in
            let flags = ev.modifierFlags.intersection(.deviceIndependentFlagsMask)
            if ev.keyCode == 12 && flags == [.control, .command] {
                Task { @MainActor [weak self] in
                    self?.redirectNativeLockToOPDUnlock(source: "ctrl_cmd_q")
                }
            }
        }
        // A Bluetooth or USB pointer bypasses the touch driver, so the kernel learns about its activity from here.
        // Pointer events need no Accessibility or Input Monitoring grant.
        pointerPingMonitor = NSEvent.addGlobalMonitorForEvents(matching: [
            .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged, .scrollWheel,
        ]) { [weak self] ev in
            let timestamp = ev.timestamp
            MainActor.assumeIsolated {
                guard let self, self.pointerPingGate.shouldSend(at: timestamp) else { return }
                _ = self.store.bridge.sendUserInputPing()
            }
        }
        // Backward-compatible section-open shortcuts
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.SetExpanded"), object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor [weak self] in self?.mainWindowController?.show(section: .touch) }
        }
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.SetUnlockExpanded"), object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor [weak self] in self?.mainWindowController?.show(section: .power) }
        }
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.SetRotationExpanded"), object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor [weak self] in self?.mainWindowController?.show(section: .display) }
        }
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.SetAutoResizeWindow"), object: nil, queue: .main) { [weak self] note in
            let obj = (note.object as? String) ?? "1"
            let on = (obj == "1" || obj.lowercased() == "true" || obj.lowercased() == "on")
            Task { @MainActor [weak self] in
                self?.store.autoResizeWindowOnRotation = on
            }
        }
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.OpenOnboarding"), object: nil, queue: .main) { [weak self] note in
            let raw = note.object as? String
            let step = OPDOnboardingLaunchPolicy.parseStepArgument(raw)
            let includeAll = (raw?.lowercased() == "all")
            Task { @MainActor [weak self] in
                self?.panelController?.hide()
                self?.onboardingController?.present(initialStep: step, includeAllOptional: includeAll)
            }
        }
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.CloseOnboarding"), object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.onboardingController?.dismiss(markCompleted: true, launchOPDMark: false)
            }
        }

        store.start()
        adapter.start()
        lockScreenTouchMode.start()
        startKeyboardHost(keyboard: kbd)
        telemetry.reconcilePolling()
        syncControlWidgets()
        updateKeyboardStatusItem()

        if OPDOnboardingWindowController.shouldAutoPresentNow(isLoginWindow: Self.isLoginWindowSession) {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.85) { [weak self] in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    guard OPDOnboardingWindowController.shouldAutoPresentNow(isLoginWindow: Self.isLoginWindowSession) else { return }
                    self.onboardingController?.present()
                }
            }
        }
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        if !flag {
            mainWindowController?.show(section: .overview)
        }
        return true
    }

    @objc private func handleScreenIsLockedNotification(_ note: Notification) {
        Task { @MainActor [weak self] in
            self?.handleScreenLocked(source: "dist_screenIsLocked")
        }
    }

    @objc private func handleScreenIsUnlockedNotification(_ note: Notification) {
        Task { @MainActor [weak self] in
            self?.lockHandover.end()
            if let dict = CGSessionCopyCurrentDictionary() as? [String: Any],
               let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool,
               !onConsole {
                return
            }
            OPDUnlockDaemonClient.resetLockSwitchLatch(source: "dist_screenIsUnlocked")
        }
    }

    private func startKeyboardHost(keyboard: OPDKeyboardController) {
        let host = OPDKeyboardHost(
            keyboard: keyboard,
            startKeyboard: { [weak self] in
                self?.kbdController?.start()
                self?.focusMonitor?.start()
            },
            stopKeyboard: { [weak self] in
                self?.focusMonitor?.stop()
                self?.kbdController?.stop()
            }
        )
        keyboardHost = host
        host.start()
    }

    /// OPDUnlock takes over when the user enabled it and the session needs a password; otherwise the stock lock screen stays.
    private func handleScreenLocked(source: String) {
        panelController?.hide()
        lockHandover.begin(source: source)
    }

    private func redirectNativeLockToOPDUnlock(source: String) {
        panelController?.hide()
        OPDUnlockDaemonClient.switchToLoginWindowIfAuthDBEnabled(source: source)
    }

    func applicationWillTerminate(_ notification: Notification) {
        DistributedNotificationCenter.default().removeObserver(self)
        if let obs = sessionActiveObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
            sessionActiveObserver = nil
        }
        if let m = lockKeyMonitor {
            NSEvent.removeMonitor(m)
            lockKeyMonitor = nil
        }
        if let m = pointerPingMonitor {
            NSEvent.removeMonitor(m)
            pointerPingMonitor = nil
        }
        if let item = keyboardStatusItem {
            NSStatusBar.system.removeStatusItem(item)
            keyboardStatusItem = nil
        }
        telemetry.stop()
        keyboardHost?.stop()
        windowAdapter?.stop()
        store.stop()
    }

    private func installStandardEditMenuIfNeeded() {
        guard NSApp.mainMenu == nil else { return }
        let mainMenu = NSMenu()

        // Placeholder app menu item (deliberately omits Cmd+Q so the menu-bar daemon is never
        // accidentally terminated while typing shortcuts inside Control Center windows).
        let appItem = NSMenuItem()
        appItem.submenu = NSMenu(title: OPDL10n.s(en: "OPPO Pad Control Center", zh: "OPPO Pad 控制中心"))
        mainMenu.addItem(appItem)

        let editItem = NSMenuItem()
        let editMenu = NSMenu(title: OPDL10n.s(en: "Edit", zh: "编辑"))
        editMenu.addItem(withTitle: OPDL10n.s(en: "Undo", zh: "撤销"), action: Selector(("undo:")), keyEquivalent: "z")
        let redoItem = NSMenuItem(title: OPDL10n.s(en: "Redo", zh: "重做"), action: Selector(("redo:")), keyEquivalent: "z")
        redoItem.keyEquivalentModifierMask = [.command, .shift]
        editMenu.addItem(redoItem)
        editMenu.addItem(.separator())
        editMenu.addItem(withTitle: OPDL10n.s(en: "Cut", zh: "剪切"), action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        editMenu.addItem(withTitle: OPDL10n.s(en: "Copy", zh: "拷贝"), action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: OPDL10n.s(en: "Paste", zh: "粘贴"), action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        editMenu.addItem(withTitle: OPDL10n.s(en: "Select All", zh: "全选"), action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        editItem.submenu = editMenu
        mainMenu.addItem(editItem)

        let winItem = NSMenuItem()
        let winMenu = NSMenu(title: OPDL10n.s(en: "Window", zh: "窗口"))
        winMenu.addItem(withTitle: OPDL10n.s(en: "Close Window", zh: "关闭窗口"), action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        winItem.submenu = winMenu
        mainMenu.addItem(winItem)

        NSApp.mainMenu = mainMenu
    }

    private func reconcileActivationPolicy() {
        let anyVisible = mainWindowVisible || onboardingWindowVisible
        NSApp.setActivationPolicy(anyVisible ? .regular : .accessory)
        if anyVisible {
            NSApp.activate(ignoringOtherApps: true)
        }
    }

    private func syncControlWidgets() {
        store.bridge.syncControlWidgetState(
            withKeyboardVisible: kbdController?.isVisible ?? false,
            chargeLimitOn: telemetry.chargeLimitOn,
            chargeLimitPct: Int32(telemetry.chargeLimitPct)
        )
    }

    private func setupStatusItem() {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let btn = item.button {
            btn.target = self
            btn.action = #selector(onStatusBarClicked(_:))
            btn.sendAction(on: [.leftMouseUp, .rightMouseUp])
        }
        statusItem = item
        updateStatusIcon(mode: store.mode)
    }

    private func setupKeyboardStatusItem() {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        item.autosaveName = "OPDVirtualKeyboardStatusItem"
        item.isVisible = false // Revealed by updateKeyboardStatusItem() after store.start() to avoid flash when external keyboard is attached
        if let btn = item.button {
            btn.target = self
            btn.action = #selector(onKeyboardStatusBarClicked(_:))
            btn.sendAction(on: [.leftMouseUp])
            btn.imagePosition = .imageOnly
        }
        keyboardStatusItem = item
    }

    private func updateKeyboardStatusItem() {
        guard let item = keyboardStatusItem else { return }
        let hasExt = store.bridge.hasExternalHardwareKeyboard
        item.isVisible = !hasExt
        guard !hasExt, let btn = item.button else { return }
        let visible = kbdController?.isVisible ?? false
        let sym = visible ? "keyboard.chevron.compact.down" : "keyboard"
        let desc = visible ? OPDL10n.s(en: "Hide Virtual Keyboard", zh: "收起虚拟键盘") : OPDL10n.s(en: "Bring up the virtual keyboard", zh: "呼出虚拟键盘")
        let cfg = NSImage.SymbolConfiguration(pointSize: 14.5, weight: .medium)
        if let img = NSImage(systemSymbolName: sym, accessibilityDescription: desc)?.withSymbolConfiguration(cfg) {
            img.isTemplate = true
            btn.image = img
        }
        btn.toolTip = visible ? OPDL10n.s(en: "Click to close the virtual keyboard", zh: "点击收起虚拟键盘") : OPDL10n.s(en: "Click to bring up the virtual keyboard", zh: "点击呼出虚拟键盘")
    }

    @objc private func onKeyboardStatusBarClicked(_ sender: Any?) {
        guard !store.bridge.hasExternalHardwareKeyboard else {
            updateKeyboardStatusItem()
            return
        }
        panelController?.hide()
        kbdController?.toggle()
    }

    private func updateStatusIcon(mode: UInt32) {
        guard let btn = statusItem?.button else { return }
        let sym: String
        let desc: String
        switch mode {
        case 4:  sym = "rectangle.and.hand.point.up.left.filled"; desc = OPDL10n.s(en: "Virtual Trackpad", zh: "虚拟触控板")
        case 2:  sym = "cursorarrow"; desc = OPDL10n.s(en: "Absolute Mouse", zh: "绝对鼠标")
        default: sym = "hand.point.up.left.fill"; desc = OPDL10n.s(en: "Direct Touch Mode", zh: "直触模式")
        }
        let cfg = NSImage.SymbolConfiguration(pointSize: 14.0, weight: .medium)
        if let img = NSImage(systemSymbolName: sym, accessibilityDescription: desc)?.withSymbolConfiguration(cfg) {
            img.isTemplate = true
            btn.image = img
        }
        let metrics = telemetry.menuBarMetricsTitle
        if !metrics.isEmpty {
            btn.imagePosition = .imageLeading
            btn.title = " " + metrics
            btn.font = NSFont.monospacedDigitSystemFont(ofSize: 11.5, weight: .medium)
        } else {
            btn.imagePosition = .imageOnly
            btn.title = ""
        }
        btn.toolTip = OPDL10n.s(en: "OPPO Pad Control Center (Current: \(desc) · Left click for quick overview · Right click to switch modes)", zh: "OPPO Pad 控制中心（当前：\(desc) · 左键速览 · 右键切换模式）")
    }

    @objc private func onStatusBarClicked(_ sender: Any?) {
        if let ev = NSApp.currentEvent,
           ev.type == .rightMouseUp || ev.modifierFlags.contains(.option) {
            panelController?.hide()
            store.toggleMode()
            return
        }
        togglePanel()
    }

    private func togglePanel() {
        guard let panelController else { return }
        if panelController.isVisible {
            panelController.hide()
            statusItem?.button?.highlight(false)
        } else {
            store.bridge.refreshNow()
            statusItem?.button?.highlight(true)
            panelController.show(relativeTo: statusItem?.button)
        }
    }
}

@main
struct OPDTouchControlMain {
    static func main() {
        let args = CommandLine.arguments
        if args.count >= 3 && args[1] == "--set-mode" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.SetMode", object: args[2]); return
        }
        if args.count >= 2 && args[1] == "--toggle-panel" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.TogglePanel", object: nil); return
        }
        if args.count >= 2 && args[1] == "--hide-panel" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.HidePanel", object: nil); return
        }
        if args.count >= 2 && args[1] == "--open-window" {
            let sec = args.count >= 3 ? args[2] : "overview"
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.OpenWindow", object: sec); return
        }
        if args.count >= 2 && args[1] == "--onboarding" {
            let step = args.count >= 3 ? args[2] : nil
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.OpenOnboarding", object: step); return
        }
        if args.count >= 2 && args[1] == "--close-onboarding" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.CloseOnboarding", object: nil); return
        }
        if args.count >= 2 && args[1] == "--reset-onboarding" {
            UserDefaults.standard.removeObject(forKey: OPDOnboardingLaunchPolicy.completedVersionKey)
            return
        }
        if args.count >= 3 && args[1] == "--set-rotation" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.SetRotation", object: args[2]); return
        }
        if args.count >= 2 && args[1] == "--toggle-rotation-lock" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.ToggleRotationLock", object: args.count >= 3 ? args[2] : nil); return
        }
        if args.count >= 3 && args[1] == "--set-auto-rotate" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.SetAutoRotate", object: args[2]); return
        }
        if args.count >= 3 && args[1] == "--set-auto-resize-window" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.SetAutoResizeWindow", object: args[2]); return
        }
        if args.count >= 3 && args[1] == "--control-action" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.ControlAction", object: args[2]); return
        }
        if args.count >= 2 && args[1] == "--show-keyboard" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdkbd.Command", object: "show"); return
        }
        if args.count >= 2 && args[1] == "--hide-keyboard" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdkbd.Command", object: "hide"); return
        }
        if args.count >= 2 && args[1] == "--toggle-keyboard" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdkbd.Command", object: "toggle"); return
        }
        if args.count >= 3 && args[1] == "--kbd-cmd" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdkbd.Command", object: args[2]); return
        }
        if #available(macOS 26.0, *) {
            redirectLogsIfNeeded()
            MainActor.assumeIsolated {
                let app = NSApplication.shared
                app.setActivationPolicy(.accessory)
                let delegate = OPDTouchAppDelegate()
                app.delegate = delegate
                withExtendedLifetime(delegate) { app.run() }
            }
        }
    }

    /// Redirects stdout/stderr to a log file when launched without a tty or regular file redirection
    /// (e.g. via launchd). The login-window instance runs as root and logs where only root can create
    /// files; the user's instance logs to /tmp. Neither follows a symbolic link.
    private static func redirectLogsIfNeeded() {
        if isatty(STDOUT_FILENO) != 0 { return }
        var st = stat()
        if fstat(STDOUT_FILENO, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG {
            return
        }
        let flags = O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW
        let primary = geteuid() == 0 ? "/var/log/opd-touch-ui-login.log" : "/tmp/opd-touch-ui.log"
        var fd = open(primary, flags, mode_t(0o644))
        if fd < 0 && geteuid() != 0 {
            fd = open("/tmp/opd-touch-ui-\(geteuid()).log", flags, mode_t(0o644))
        }
        if fd >= 0 {
            _ = dup2(fd, STDOUT_FILENO)
            _ = dup2(fd, STDERR_FILENO)
            if fd > STDERR_FILENO {
                close(fd)
            }
        }
    }
}
