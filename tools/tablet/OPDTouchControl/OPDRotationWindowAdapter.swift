// SPDX-License-Identifier: BSD-2-Clause-Patent
// Automatically adapts the frontmost application's resizable standard window
// to fit the new visible screen frame after display rotation, and keeps
// overflowing secondary windows (AXSheet / AXDialog) inside the visible bounds
// in portrait mode by shrinking resizable panels or shifting their parent window.
//
// Design:
//   - Captures a lock-free CGWindowList snapshot immediately before rotation so
//     WindowServer's temporary clamping does not erase the pre-rotation window size.
//   - Debounces NSApplication.didChangeScreenParametersNotification (~220 ms) so
//     SLSSetDisplayRotation + preserveHiDPIScale + Dock relayout settle first.
//   - In portrait / narrow orientations, attaches a lightweight event-driven AXObserver
//     to the active regular app (kAXSheetCreatedNotification / kAXWindowCreatedNotification /
//     kAXFocusedWindowChangedNotification) with zero polling and ~140 ms animation settle.
//     An event that finds no sheet or dialog is checked once more ~220 ms later.
//   - Runs all cross-process AXUIElement IPC off @MainActor on a serial queue with
//     short messaging timeouts; stays completely idle (0% CPU, 0 prompts) if untrusted.

import AppKit
@preconcurrency import ApplicationServices
import CoreGraphics
import Foundation
import QuartzCore

private struct OPDSecondaryWindowMatch {
    let secondary: AXUIElement
    let kind: OPDSecondaryWindowKind
    let secondaryQuartz: CGRect
    let secSizeSettable: Bool
    let secPosSettable: Bool
    let parent: AXUIElement?
    let parentQuartz: CGRect?
    let parentSizeSettable: Bool
    let parentPosSettable: Bool
}

/// Whether the app answered every read of a search. A timeout must not pass for "there is no such window".
private final class OPDAXReadLog {
    var complete = true

    func note(_ err: AXError) {
        if err == .cannotComplete || err == .failure { complete = false }
    }
}

@available(macOS 26.0, *)
@MainActor
final class OPDRotationWindowAdapter {
    static let prefKeyEnabled = "AutoResizeWindowOnRotation"

    var isEnabled: Bool = true {
        didSet {
            UserDefaults.standard.set(isEnabled, forKey: Self.prefKeyEnabled)
            if isStarted {
                reconcileSecondaryObserver()
            }
        }
    }

    var localMainWindowProvider: (() -> NSWindow?)?

    private struct PreRotationSnapshot: Sendable {
        let timestamp: CFTimeInterval
        let deg: Int
        let visibleFrame: CGRect
        let frontPid: pid_t
        let windows: OPDWindowSnapshot
    }

    private let axQueue = DispatchQueue(label: "org.unixnu.opdtouch.winadapt", qos: .userInteractive)
    private var screenObserver: NSObjectProtocol?
    private var appActivateObserver: NSObjectProtocol?
    private var debounceWork: DispatchWorkItem?
    private var secondaryDebounceWork: DispatchWorkItem?
    private var secondaryRecheckWork: DispatchWorkItem?
    private var recheckGate = OPDSecondaryRecheckGate()
    /// Only touched on `axQueue`.
    private let seenSecondary = OPDSeenWindows<AXUIElement>(isSame: { CFEqual($0, $1) })
    private var secondaryObserver: AXObserver?
    private var observedSecondaryApp: AXUIElement?
    private var observedSecondaryPid: pid_t = 0
    private var isStarted: Bool = false

    private var lastSettledDeg: Int = 0
    private var lastSettledVisible: CGRect = .zero
    private var pendingOldDeg: Int?
    private var pendingOldVisible: CGRect?
    private var preSnapshot: PreRotationSnapshot?

    private static let ignoredBundleIDs: Set<String> = [
        "com.apple.loginwindow",
        "com.apple.dock",
        "com.apple.Spotlight",
        "com.apple.notificationcenterui",
        "com.apple.controlcenter",
        "com.apple.ScreenSaver.Engine",
        "com.apple.SecurityAgent",
        "com.apple.coreservices.uiagent",
        "com.apple.UserNotificationCenter",
        "com.apple.universalAccessAuthWarn",
    ]

    init() {
        let ud = UserDefaults.standard
        if ud.object(forKey: Self.prefKeyEnabled) != nil {
            isEnabled = ud.bool(forKey: Self.prefKeyEnabled)
        }
    }

    func start() {
        guard !isStarted else { return }
        isStarted = true
        refreshBaseline()

        screenObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.handleScreenParametersChanged()
            }
        }

        appActivateObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.reconcileSecondaryObserver()
            }
        }

        reconcileSecondaryObserver()
    }

    func stop() {
        guard isStarted else { return }
        isStarted = false
        debounceWork?.cancel()
        debounceWork = nil
        detachSecondaryObserver()
        if let obs = screenObserver {
            NotificationCenter.default.removeObserver(obs)
            screenObserver = nil
        }
        if let obs = appActivateObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
            appActivateObserver = nil
        }
    }

    /// Fast, non-blocking snapshot called right before SLSSetDisplayRotation runs.
    func capturePreRotationSnapshot() {
        guard isEnabled, Self.isSessionInteractive() else { return }
        let deg = Self.currentBuiltinRotationDeg()
        guard let scr = Self.builtinScreen() else { return }
        let vf = scr.visibleFrame
        let maxY = Self.quartzPrimaryMaxY()
        let frontPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? 0
        var wins: [OPDWindowRecord] = []
        if frontPid > 0 {
            wins = Self.snapshotWindowsForPid(frontPid, primaryScreenMaxY: maxY)
        }
        preSnapshot = PreRotationSnapshot(
            timestamp: CACurrentMediaTime(),
            deg: deg,
            visibleFrame: vf,
            frontPid: frontPid,
            windows: OPDWindowSnapshot(screens: Self.screenLayout(builtin: scr), windows: wins)
        )
        if pendingOldDeg == nil {
            pendingOldDeg = deg
            pendingOldVisible = vf
        }
    }

    private func refreshBaseline() {
        lastSettledDeg = Self.currentBuiltinRotationDeg()
        lastSettledVisible = Self.builtinScreen()?.visibleFrame ?? .zero
    }

    private func handleScreenParametersChanged() {
        if pendingOldDeg == nil {
            pendingOldDeg = lastSettledDeg
            pendingOldVisible = lastSettledVisible
        }
        debounceWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                self?.onScreenParametersSettled()
            }
        }
        debounceWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.22, execute: work)
    }

    private func onScreenParametersSettled() {
        debounceWork = nil
        guard let scr = Self.builtinScreen() else {
            pendingOldDeg = nil
            pendingOldVisible = nil
            preSnapshot = nil
            return
        }
        let newDeg = Self.currentBuiltinRotationDeg()
        let newVisible = scr.visibleFrame
        let screens = Self.screenLayout(builtin: scr)
        let primaryMaxY = Self.quartzPrimaryMaxY()

        let oldDeg = pendingOldDeg ?? lastSettledDeg
        let oldVisible = pendingOldVisible ?? lastSettledVisible
        let snap = preSnapshot

        pendingOldDeg = nil
        pendingOldVisible = nil
        preSnapshot = nil
        lastSettledDeg = newDeg
        lastSettledVisible = newVisible

        reconcileSecondaryObserver()

        guard opdShouldTriggerRotationAdapt(oldDeg: oldDeg, newDeg: newDeg, oldVisible: oldVisible, newVisible: newVisible) else {
            return
        }
        // Positions chosen for the previous orientation do not carry over, whichever app is in front.
        let seenSecondary = seenSecondary
        axQueue.async { seenSecondary.removeAll() }
        guard isEnabled, Self.isSessionInteractive() else { return }

        let effOldVisible: CGRect
        let validSnap: PreRotationSnapshot?
        if let snap, (CACurrentMediaTime() - snap.timestamp) < 2.5,
           snap.visibleFrame.width >= 200, snap.visibleFrame.height >= 200,
           opdNormalizeRotationDeg(snap.deg) == opdNormalizeRotationDeg(oldDeg) {
            effOldVisible = snap.visibleFrame
            validSnap = snap
        } else {
            effOldVisible = oldVisible
            validSnap = nil
        }

        adaptFrontmostWindow(
            oldDeg: oldDeg,
            newDeg: newDeg,
            oldVisible: effOldVisible,
            newVisible: newVisible,
            screens: screens,
            primaryMaxY: primaryMaxY,
            snapshot: validSnap
        )
    }

    private func adaptFrontmostWindow(
        oldDeg: Int,
        newDeg: Int,
        oldVisible: CGRect,
        newVisible: CGRect,
        screens: OPDScreenLayout,
        primaryMaxY: CGFloat,
        snapshot: PreRotationSnapshot?
    ) {
        guard let front = NSWorkspace.shared.frontmostApplication else { return }
        let pid = front.processIdentifier
        let myPid = ProcessInfo.processInfo.processIdentifier
        let bundleID = front.bundleIdentifier ?? ""
        let appName = front.localizedName ?? bundleID

        if Self.ignoredBundleIDs.contains(bundleID) { return }
        guard front.activationPolicy == .regular else { return }

        // Fast path for our own OPDTouchControl Control Center window (works even without AX trust).
        if pid == myPid {
            guard let win = localMainWindowProvider?(),
                  win.isVisible,
                  !win.isMiniaturized,
                  !win.styleMask.contains(.fullScreen),
                  win.styleMask.contains(.resizable) else {
                return
            }
            let base = opdWindowPlaceBeforeRotation(
                number: win.windowNumber > 0 ? CGWindowID(win.windowNumber) : nil,
                title: win.title,
                live: OPDWindowPlace(frame: win.frame, screens: screens),
                snapshot: snapshot?.frontPid == pid ? snapshot?.windows : nil
            )
            guard base.isOnBuiltin else { return }
            let baseFrame = base.frame
            guard let target = opdComputeAdaptedWindowFrame(
                current: baseFrame,
                oldVisible: oldVisible,
                newVisible: newVisible
            ) else { return }
            win.setFrame(target, display: true, animate: false)
            if let clampedOrigin = opdClampOriginAfterResize(actual: win.frame, targetVisible: newVisible) {
                win.setFrameOrigin(clampedOrigin)
            }
            let actual = win.frame
            if let sheet = win.attachedSheet, sheet.isVisible {
                let secResizable = sheet.styleMask.contains(.resizable)
                _ = opdApplySecondaryWindowFit(
                    kind: .sheet,
                    secondarySizeSettable: secResizable,
                    secondaryPosSettable: false,
                    parentSizeSettable: win.styleMask.contains(.resizable),
                    parentPosSettable: true,
                    visibleFrame: newVisible,
                    alignLeft: true,
                    readSecondary: { sheet.frame },
                    readParent: { win.frame }
                ) { adj, _ in
                    if let targetSheet = adj.targetSecondaryFrame, secResizable {
                        sheet.setFrame(targetSheet, display: true, animate: false)
                    }
                    if let targetParent = adj.targetParentFrame {
                        win.setFrame(targetParent, display: true, animate: false)
                    }
                }
            }
            opdKbdPerfLog(String(
                format: "[win-adapt] local app=%@ pid=%d rot=%d->%d base=(%.0f,%.0f,%.0f,%.0f) target=(%.0f,%.0f,%.0f,%.0f) actual=(%.0f,%.0f,%.0f,%.0f)",
                appName, pid, oldDeg, newDeg,
                baseFrame.minX, baseFrame.minY, baseFrame.width, baseFrame.height,
                target.minX, target.minY, target.width, target.height,
                actual.minX, actual.minY, actual.width, actual.height
            ))
            return
        }

        guard AXIsProcessTrusted() else { return }
        let ownSnapshot = snapshot?.frontPid == pid ? snapshot?.windows : nil

        let seenSecondary = seenSecondary
        axQueue.async {
            Self.adaptExternalWindowOffMain(
                pid: pid,
                appName: appName,
                oldDeg: oldDeg,
                newDeg: newDeg,
                oldVisible: oldVisible,
                newVisible: newVisible,
                screens: screens,
                primaryMaxY: primaryMaxY,
                snapshot: ownSnapshot
            )
            if opdShouldMonitorSecondaryOverflow(rotationDeg: newDeg, visibleFrame: newVisible) {
                Self.fitOverflowingSecondaryWindowOffMain(
                    pid: pid,
                    appName: appName,
                    visibleFrame: newVisible,
                    screens: screens,
                    primaryMaxY: primaryMaxY,
                    snapshot: ownSnapshot,
                    trigger: "rotation",
                    isRecheck: false,
                    seen: seenSecondary
                )
            }
        }
    }

    // MARK: - Portrait Secondary Window (AXSheet / AXDialog) Overflow Guard

    private func reconcileSecondaryObserver() {
        guard isStarted, isEnabled, Self.isSessionInteractive(), AXIsProcessTrusted(),
              let scr = Self.builtinScreen() else {
            detachSecondaryObserver()
            return
        }
        let deg = Self.currentBuiltinRotationDeg()
        let vf = scr.visibleFrame
        guard opdShouldMonitorSecondaryOverflow(rotationDeg: deg, visibleFrame: vf) else {
            detachSecondaryObserver()
            return
        }
        guard let front = NSWorkspace.shared.frontmostApplication,
              front.activationPolicy == .regular else {
            detachSecondaryObserver()
            return
        }
        let pid = front.processIdentifier
        let bundleID = front.bundleIdentifier ?? ""
        if pid <= 0 || pid == ProcessInfo.processInfo.processIdentifier || Self.ignoredBundleIDs.contains(bundleID) {
            detachSecondaryObserver()
            return
        }
        if observedSecondaryPid == pid && secondaryObserver != nil {
            return
        }
        attachSecondaryObserver(pid: pid)
        // A panel that is already open sends no event: it may have been left open while the screen turned to portrait.
        scheduleSecondaryWindowFit(trigger: "activate")
    }

    private func attachSecondaryObserver(pid: pid_t) {
        detachSecondaryObserver()
        var obs: AXObserver?
        let refcon = Unmanaged.passUnretained(self).toOpaque()
        let err = AXObserverCreate(pid, { _, _, notif, refcon in
            guard let refcon else { return }
            let adapter = Unmanaged<OPDRotationWindowAdapter>.fromOpaque(refcon).takeUnretainedValue()
            let notifName = notif as String
            MainActor.assumeIsolated {
                adapter.scheduleSecondaryWindowFit(trigger: notifName)
            }
        }, &obs)
        guard err == .success, let obs else { return }

        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)
        AXObserverAddNotification(obs, appElem, kAXSheetCreatedNotification as CFString, refcon)
        AXObserverAddNotification(obs, appElem, kAXWindowCreatedNotification as CFString, refcon)
        AXObserverAddNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString, refcon)
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)

        secondaryObserver = obs
        observedSecondaryApp = appElem
        observedSecondaryPid = pid
    }

    private func detachSecondaryObserver() {
        secondaryDebounceWork?.cancel()
        secondaryDebounceWork = nil
        secondaryRecheckWork?.cancel()
        secondaryRecheckWork = nil
        recheckGate.cancel()
        if let obs = secondaryObserver {
            if let appElem = observedSecondaryApp {
                AXObserverRemoveNotification(obs, appElem, kAXSheetCreatedNotification as CFString)
                AXObserverRemoveNotification(obs, appElem, kAXWindowCreatedNotification as CFString)
                AXObserverRemoveNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString)
            }
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)
            secondaryObserver = nil
        }
        observedSecondaryApp = nil
        observedSecondaryPid = 0
    }

    private func scheduleSecondaryWindowFit(trigger: String) {
        guard isStarted, isEnabled, Self.isSessionInteractive(), AXIsProcessTrusted() else { return }
        secondaryDebounceWork?.cancel()
        secondaryRecheckWork?.cancel()
        secondaryRecheckWork = nil
        let ticket = recheckGate.begin()
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                self?.runSecondaryWindowFit(trigger: trigger, ticket: ticket, isRecheck: false)
            }
        }
        secondaryDebounceWork = work
        // Wait ~140 ms for macOS sheet presentation animation to finish before measuring bounds.
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.14, execute: work)
    }

    private func scheduleSecondaryRecheck(trigger: String, ticket: Int) {
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                self?.runSecondaryWindowFit(trigger: "\(trigger)+recheck", ticket: ticket, isRecheck: true)
            }
        }
        secondaryRecheckWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + OPDSecondaryRecheckGate.delay, execute: work)
    }

    /// Does nothing if a newer window event, another app or landscape has made `ticket` void.
    private func runSecondaryWindowFit(trigger: String, ticket: Int, isRecheck: Bool) {
        guard recheckGate.isCurrent(ticket) else { return }
        guard isStarted, isEnabled, Self.isSessionInteractive(), AXIsProcessTrusted(),
              let scr = Self.builtinScreen() else { return }
        let deg = Self.currentBuiltinRotationDeg()
        let vf = scr.visibleFrame
        let screens = Self.screenLayout(builtin: scr)
        let primaryMaxY = Self.quartzPrimaryMaxY()
        guard opdShouldMonitorSecondaryOverflow(rotationDeg: deg, visibleFrame: vf) else { return }

        guard let front = NSWorkspace.shared.frontmostApplication,
              front.activationPolicy == .regular else { return }
        let pid = front.processIdentifier
        let bundleID = front.bundleIdentifier ?? ""
        let appName = front.localizedName ?? bundleID
        if pid <= 0 || pid != observedSecondaryPid || Self.ignoredBundleIDs.contains(bundleID) {
            return
        }

        let seenSecondary = seenSecondary
        axQueue.async { [weak self] in
            let found = Self.fitOverflowingSecondaryWindowOffMain(
                pid: pid,
                appName: appName,
                visibleFrame: vf,
                screens: screens,
                primaryMaxY: primaryMaxY,
                snapshot: nil,
                trigger: trigger,
                isRecheck: isRecheck,
                seen: seenSecondary
            )
            Task { @MainActor [weak self] in
                guard let self, self.recheckGate.shouldRecheck(ticket: ticket, found: found) else { return }
                self.scheduleSecondaryRecheck(trigger: trigger, ticket: ticket)
            }
        }
    }

    /// Returns whether the app has a sheet or dialog, adjusted or not. `snapshot` holds the app's windows from before the
    /// rotation that caused this call.
    @discardableResult
    private nonisolated static func fitOverflowingSecondaryWindowOffMain(
        pid: pid_t,
        appName: String,
        visibleFrame: CGRect,
        screens: OPDScreenLayout,
        primaryMaxY: CGFloat,
        snapshot: OPDWindowSnapshot?,
        trigger: String,
        isRecheck: Bool,
        seen: OPDSeenWindows<AXUIElement>
    ) -> Bool {
        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)

        let reads = OPDAXReadLog()
        guard let target = findSecondaryWindow(in: appElem, reads: reads) else {
            seen.foundNothing(app: pid, isRecheck: isRecheck, complete: reads.complete)
            return false
        }
        let secAppKit = opdQuartzToAppKitRect(target.secondaryQuartz, primaryScreenMaxY: primaryMaxY)
        let place = opdWindowPlaceBeforeRotation(
            number: snapshot == nil ? nil : windowNumber(target.secondary),
            title: "",
            live: OPDWindowPlace(frame: secAppKit, screens: screens),
            snapshot: snapshot
        )
        guard place.isOnBuiltin else { return true }
        // A panel too wide for the screen starts at its left edge. After that its position is the user's.
        let alignLeft = seen.isNew(target.secondary, app: pid)
        let parentAppKit = target.parentQuartz.map { opdQuartzToAppKitRect($0, primaryScreenMaxY: primaryMaxY) }

        guard opdComputeSecondaryWindowFit(
            secondary: secAppKit,
            kind: target.kind,
            secondarySizeSettable: target.secSizeSettable,
            secondaryPosSettable: target.secPosSettable,
            parent: parentAppKit,
            parentSizeSettable: target.parentSizeSettable,
            parentPosSettable: target.parentPosSettable,
            visibleFrame: visibleFrame,
            alignLeft: alignLeft
        ) != nil else { return true }

        let enhancedAttr = "AXEnhancedUserInterface" as CFString
        var hadEnhanced = false
        var enhRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElem, enhancedAttr, &enhRef) == .success,
           let n = enhRef as? NSNumber, n.boolValue {
            hadEnhanced = true
            AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanFalse)
        }
        defer {
            if hadEnhanced {
                AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanTrue)
            }
        }

        _ = opdApplySecondaryWindowFit(
            kind: target.kind,
            secondarySizeSettable: target.secSizeSettable,
            secondaryPosSettable: target.secPosSettable,
            parentSizeSettable: target.parentSizeSettable,
            parentPosSettable: target.parentPosSettable,
            visibleFrame: visibleFrame,
            alignLeft: alignLeft,
            readSecondary: { readRect(target.secondary).map { opdQuartzToAppKitRect($0, primaryScreenMaxY: primaryMaxY) } },
            readParent: { target.parent.flatMap(readRect).map { opdQuartzToAppKitRect($0, primaryScreenMaxY: primaryMaxY) } }
        ) { adj, parentFrame in
            if let targetSec = adj.targetSecondaryFrame {
                let qSec = opdAppKitToQuartzRect(targetSec, primaryScreenMaxY: primaryMaxY)
                if target.secSizeSettable {
                    setSizeAttr(target.secondary, attr: kAXSizeAttribute, value: qSec.size)
                }
                if target.secPosSettable {
                    setPointAttr(target.secondary, attr: kAXPositionAttribute, value: qSec.origin)
                }
            }

            if let targetParent = adj.targetParentFrame, let parentElem = target.parent {
                let qParent = opdAppKitToQuartzRect(targetParent, primaryScreenMaxY: primaryMaxY)
                if target.parentSizeSettable, let pAppKit = parentFrame,
                   abs(targetParent.width - pAppKit.width) >= 2.0 || abs(targetParent.height - pAppKit.height) >= 2.0 {
                    setSizeAttr(parentElem, attr: kAXSizeAttribute, value: qParent.size)
                }
                if target.parentPosSettable {
                    setPointAttr(parentElem, attr: kAXPositionAttribute, value: qParent.origin)
                }
            }
        }

        let secAfter = readRect(target.secondary).map { opdQuartzToAppKitRect($0, primaryScreenMaxY: primaryMaxY) } ?? secAppKit
        opdKbdPerfLog(String(
            format: "[win-adapt-sheet] app=%@ pid=%d trigger=%@ kind=%@ before=(%.0f,%.0f,%.0f,%.0f) after=(%.0f,%.0f,%.0f,%.0f)",
            appName, pid, trigger,
            target.kind == .sheet ? "sheet" : "dialog",
            secAppKit.minX, secAppKit.minY, secAppKit.width, secAppKit.height,
            secAfter.minX, secAfter.minY, secAfter.width, secAfter.height
        ))
        return true
    }

    private nonisolated static func findSecondaryWindow(in appElem: AXUIElement, reads: OPDAXReadLog) -> OPDSecondaryWindowMatch? {
        var windows: [AXUIElement] = []
        for attr in [kAXFocusedWindowAttribute, kAXMainWindowAttribute] {
            if let r = copyAttr(appElem, attr: attr, reads: reads), CFGetTypeID(r) == AXUIElementGetTypeID() {
                let el = r as! AXUIElement
                if !windows.contains(where: { CFEqual($0, el) }) {
                    windows.append(el)
                }
            }
        }
        if let arr = copyAttr(appElem, attr: kAXWindowsAttribute, reads: reads) as? [AXUIElement] {
            for el in arr.prefix(8) {
                if !windows.contains(where: { CFEqual($0, el) }) {
                    windows.append(el)
                }
            }
        }

        let fallbackParent = windows.first { win in
            let role = copyStringAttr(win, attr: kAXRoleAttribute) ?? ""
            let subrole = copyStringAttr(win, attr: kAXSubroleAttribute) ?? ""
            return role == "AXWindow" && (subrole.isEmpty || subrole == "AXStandardWindow")
        }

        // 1. Check for attached sheets exposed under each window's AXSheets / AXChildren attributes
        //    (macOS AppKit / System Settings sheets commonly live here rather than in app.AXWindows).
        var budget = opdSheetSearchBudget
        for win in windows {
            AXUIElementSetMessagingTimeout(win, 0.05)
            if let sheet = findAttachedSheet(in: win, budget: &budget, reads: reads) {
                guard let secRect = readRect(sheet) else {
                    reads.complete = false
                    continue
                }
                return buildSecondaryMatch(secondary: sheet, kind: .sheet, secRect: secRect, parent: win)
            }
        }
        if budget == 0 { reads.complete = false }

        // 2. Check top-level window list for AXSheet or AXDialog / AXSystemDialog elements.
        for win in windows {
            AXUIElementSetMessagingTimeout(win, 0.05)
            let role = copyStringAttr(win, attr: kAXRoleAttribute, reads: reads) ?? ""
            let subrole = copyStringAttr(win, attr: kAXSubroleAttribute, reads: reads) ?? ""
            let minimized = copyBoolAttr(win, attr: kAXMinimizedAttribute) ?? false
            let fullScreen = copyBoolAttr(win, attr: "AXFullScreen") ?? false
            let identifier = copyStringAttr(win, attr: kAXIdentifierAttribute) ?? ""
            guard let kind = opdClassifySecondaryWindow(
                role: role,
                subrole: subrole,
                identifier: identifier,
                isMinimized: minimized,
                isFullScreen: fullScreen
            ) else { continue }
            guard let secRect = readRect(win) else {
                reads.complete = false
                continue
            }
            if subrole != "AXDialog", opdIsFilePanel(identifier: identifier) { // belongs to the app, not to a window
                return buildSecondaryMatch(secondary: win, kind: kind, secRect: secRect, parent: nil)
            }

            var ownerWin: AXUIElement? = nil
            var parentRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(win, kAXParentAttribute as CFString, &parentRef) == .success,
               let pr = parentRef, CFGetTypeID(pr) == AXUIElementGetTypeID() {
                let pEl = pr as! AXUIElement
                let pRole = copyStringAttr(pEl, attr: kAXRoleAttribute) ?? ""
                if pRole == "AXWindow" && !CFEqual(pEl, win) {
                    ownerWin = pEl
                }
            }
            if ownerWin == nil, let fb = fallbackParent, !CFEqual(fb, win) {
                ownerWin = fb
            }
            return buildSecondaryMatch(secondary: win, kind: kind, secRect: secRect, parent: ownerWin)
        }
        return nil
    }

    private nonisolated static func findAttachedSheet(in win: AXUIElement, budget: inout Int, reads: OPDAXReadLog) -> AXUIElement? {
        func isSheet(_ el: AXUIElement) -> Bool {
            AXUIElementSetMessagingTimeout(el, 0.04)
            return copyStringAttr(el, attr: kAXRoleAttribute, reads: reads) == "AXSheet"
                || copyStringAttr(el, attr: kAXSubroleAttribute, reads: reads) == "AXSheet"
        }
        func children(_ attr: String) -> [AXUIElement] {
            copyAttr(win, attr: attr, reads: reads) as? [AXUIElement] ?? []
        }
        // AXSheets lists nothing but sheets, so its first entry settles it and the shared budget is left to AXChildren,
        // which holds every control of the window.
        var sheetsBudget = opdSheetSearchTail + opdSheetSearchHead
        return opdFindSheetChild(in: children("AXSheets"), budget: &sheetsBudget, isSheet: isSheet)
            ?? opdFindSheetChild(in: children(kAXChildrenAttribute), budget: &budget, isSheet: isSheet)
    }

    private nonisolated static func buildSecondaryMatch(
        secondary: AXUIElement,
        kind: OPDSecondaryWindowKind,
        secRect: CGRect,
        parent: AXUIElement?
    ) -> OPDSecondaryWindowMatch {
        var secSz = DarwinBoolean(false)
        var secPos = DarwinBoolean(false)
        let secSizeSettable = (AXUIElementIsAttributeSettable(secondary, kAXSizeAttribute as CFString, &secSz) == .success) && secSz.boolValue
        let secPosSettable = (AXUIElementIsAttributeSettable(secondary, kAXPositionAttribute as CFString, &secPos) == .success) && secPos.boolValue

        var parentRect: CGRect? = nil
        var parentSizeSettable = false
        var parentPosSettable = false
        if let parent {
            AXUIElementSetMessagingTimeout(parent, 0.05)
            parentRect = readRect(parent)
            var pSz = DarwinBoolean(false)
            var pPos = DarwinBoolean(false)
            parentSizeSettable = (AXUIElementIsAttributeSettable(parent, kAXSizeAttribute as CFString, &pSz) == .success) && pSz.boolValue
            parentPosSettable = (AXUIElementIsAttributeSettable(parent, kAXPositionAttribute as CFString, &pPos) == .success) && pPos.boolValue
        }

        return OPDSecondaryWindowMatch(
            secondary: secondary,
            kind: kind,
            secondaryQuartz: secRect,
            secSizeSettable: secSizeSettable,
            secPosSettable: secPosSettable,
            parent: parent,
            parentQuartz: parentRect,
            parentSizeSettable: parentSizeSettable,
            parentPosSettable: parentPosSettable
        )
    }

    private nonisolated static func adaptExternalWindowOffMain(
        pid: pid_t,
        appName: String,
        oldDeg: Int,
        newDeg: Int,
        oldVisible: CGRect,
        newVisible: CGRect,
        screens: OPDScreenLayout,
        primaryMaxY: CGFloat,
        snapshot: OPDWindowSnapshot?
    ) {
        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)

        guard let (winElem, posSettable, title, liveQuartz) = findAdaptableWindow(in: appElem) else {
            return
        }

        let liveAppKit = opdQuartzToAppKitRect(liveQuartz, primaryScreenMaxY: primaryMaxY)
        let base = opdWindowPlaceBeforeRotation(
            number: snapshot == nil ? nil : windowNumber(winElem),
            title: title,
            live: OPDWindowPlace(frame: liveAppKit, screens: screens),
            snapshot: snapshot
        )
        guard base.isOnBuiltin else { return }
        let baseFrame = base.frame

        guard let targetAppKit = opdComputeAdaptedWindowFrame(
            current: baseFrame,
            oldVisible: oldVisible,
            newVisible: newVisible
        ) else { return }

        // Skip if the live window is already at target (e.g. WindowServer already matched it).
        if abs(liveAppKit.minX - targetAppKit.minX) < 2.0
            && abs(liveAppKit.minY - targetAppKit.minY) < 2.0
            && abs(liveAppKit.width - targetAppKit.width) < 2.0
            && abs(liveAppKit.height - targetAppKit.height) < 2.0 {
            return
        }

        // Temporarily disable AXEnhancedUserInterface only if already enabled (prevents Electron/Chrome
        // from animating or dropping programmatic AXPosition/AXSize updates).
        let enhancedAttr = "AXEnhancedUserInterface" as CFString
        var hadEnhanced = false
        var enhRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElem, enhancedAttr, &enhRef) == .success,
           let n = enhRef as? NSNumber, n.boolValue {
            hadEnhanced = true
            AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanFalse)
        }
        defer {
            if hadEnhanced {
                AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanTrue)
            }
        }

        let targetQuartz = opdAppKitToQuartzRect(targetAppKit, primaryScreenMaxY: primaryMaxY)
        if posSettable {
            setPointAttr(winElem, attr: kAXPositionAttribute, value: targetQuartz.origin)
        }
        setSizeAttr(winElem, attr: kAXSizeAttribute, value: targetQuartz.size)

        // Read back actual frame and clamp origin if the app's minSize forced overflow.
        var actualQuartz = readRect(winElem) ?? targetQuartz
        var actualAppKit = opdQuartzToAppKitRect(actualQuartz, primaryScreenMaxY: primaryMaxY)
        if posSettable, let clampedOrigin = opdClampOriginAfterResize(actual: actualAppKit, targetVisible: newVisible) {
            let clampedAppKit = CGRect(origin: clampedOrigin, size: actualAppKit.size)
            let clampedQuartz = opdAppKitToQuartzRect(clampedAppKit, primaryScreenMaxY: primaryMaxY)
            setPointAttr(winElem, attr: kAXPositionAttribute, value: clampedQuartz.origin)
            actualQuartz = readRect(winElem) ?? clampedQuartz
            actualAppKit = opdQuartzToAppKitRect(actualQuartz, primaryScreenMaxY: primaryMaxY)
        }

        opdKbdPerfLog(String(
            format: "[win-adapt] app=%@ pid=%d rot=%d->%d base=(%.0f,%.0f,%.0f,%.0f) target=(%.0f,%.0f,%.0f,%.0f) actual=(%.0f,%.0f,%.0f,%.0f)",
            appName, pid, oldDeg, newDeg,
            baseFrame.minX, baseFrame.minY, baseFrame.width, baseFrame.height,
            targetAppKit.minX, targetAppKit.minY, targetAppKit.width, targetAppKit.height,
            actualAppKit.minX, actualAppKit.minY, actualAppKit.width, actualAppKit.height
        ))
    }

    private nonisolated static func findAdaptableWindow(in appElem: AXUIElement) -> (AXUIElement, Bool, String, CGRect)? {
        var candidates: [AXUIElement] = []
        for attr in [kAXFocusedWindowAttribute, kAXMainWindowAttribute] {
            var ref: CFTypeRef?
            if AXUIElementCopyAttributeValue(appElem, attr as CFString, &ref) == .success,
               let r = ref, CFGetTypeID(r) == AXUIElementGetTypeID() {
                let el = r as! AXUIElement
                if !candidates.contains(where: { CFEqual($0, el) }) {
                    candidates.append(el)
                }
            }
        }
        var listRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElem, kAXWindowsAttribute as CFString, &listRef) == .success,
           let arr = listRef as? [AXUIElement] {
            for el in arr.prefix(8) {
                if !candidates.contains(where: { CFEqual($0, el) }) {
                    candidates.append(el)
                }
            }
        }

        for win in candidates {
            AXUIElementSetMessagingTimeout(win, 0.05)
            let role = copyStringAttr(win, attr: kAXRoleAttribute) ?? ""
            let subrole = copyStringAttr(win, attr: kAXSubroleAttribute) ?? ""
            let minimized = copyBoolAttr(win, attr: kAXMinimizedAttribute) ?? false
            let fullScreen = copyBoolAttr(win, attr: "AXFullScreen") ?? false
            var szSet = DarwinBoolean(false)
            let szSettable = (AXUIElementIsAttributeSettable(win, kAXSizeAttribute as CFString, &szSet) == .success) && szSet.boolValue
            guard opdIsAdaptableWindow(
                role: role,
                subrole: subrole,
                isMinimized: minimized,
                isFullScreen: fullScreen,
                isSizeSettable: szSettable
            ) else { continue }
            guard let rect = readRect(win) else { continue }
            var posSet = DarwinBoolean(false)
            let posSettable = (AXUIElementIsAttributeSettable(win, kAXPositionAttribute as CFString, &posSet) == .success) && posSet.boolValue
            let title = copyStringAttr(win, attr: kAXTitleAttribute) ?? ""
            return (win, posSettable, title, rect)
        }
        return nil
    }

    /// The number CGWindowList gives the window. HIServices has no public call for it; nil without the symbol or an answer.
    private nonisolated static func windowNumber(_ el: AXUIElement) -> CGWindowID? {
        guard let getWindow = axGetWindow else { return nil }
        var number: CGWindowID = 0
        return getWindow(el, &number) == .success && number != 0 ? number : nil
    }

    private typealias AXGetWindowFn = @convention(c) (AXUIElement, UnsafeMutablePointer<CGWindowID>) -> AXError
    private nonisolated static let axGetWindow: AXGetWindowFn? = {
        let anyImage = UnsafeMutableRawPointer(bitPattern: -2) // RTLD_DEFAULT
        return dlsym(anyImage, "_AXUIElementGetWindow").map { unsafeBitCast($0, to: AXGetWindowFn.self) }
    }()

    private static func snapshotWindowsForPid(_ pid: pid_t, primaryScreenMaxY: CGFloat) -> [OPDWindowRecord] {
        guard let info = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] else {
            return []
        }
        return info.compactMap { entry in
            guard let owner = entry[kCGWindowOwnerPID as String] as? NSNumber, owner.int32Value == pid,
                  let number = (entry[kCGWindowNumber as String] as? NSNumber)?.uint32Value,
                  let boundsDict = entry[kCGWindowBounds as String] as? NSDictionary,
                  let qRect = CGRect(dictionaryRepresentation: boundsDict) else { return nil }
            return OPDWindowRecord(
                number: number,
                name: (entry[kCGWindowName as String] as? String) ?? "",
                layer: (entry[kCGWindowLayer as String] as? NSNumber)?.intValue ?? 0,
                frame: opdQuartzToAppKitRect(qRect, primaryScreenMaxY: primaryScreenMaxY)
            )
        }
    }

    private static func quartzPrimaryMaxY() -> CGFloat {
        (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
    }

    private static func builtinScreen() -> NSScreen? {
        opdBuiltinNSScreen()
    }

    private static func screenLayout(builtin: NSScreen) -> OPDScreenLayout {
        OPDScreenLayout(builtin: builtin.frame, others: NSScreen.screens.filter { $0 != builtin }.map(\.frame))
    }

    private static func currentBuiltinRotationDeg() -> Int {
        opdNormalizeRotationDeg(Int(CGDisplayRotation(opdResolveBuiltinDisplayID()).rounded()))
    }

    private static func isSessionInteractive() -> Bool {
        guard let dict = CGSessionCopyCurrentDictionary() as? [String: Any] else { return true }
        if let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool, !onConsole { return false }
        if let locked = dict["CGSSessionScreenIsLocked"] as? Bool, locked { return false }
        return true
    }

    private nonisolated static func copyAttr(_ el: AXUIElement, attr: String, reads: OPDAXReadLog? = nil) -> CFTypeRef? {
        var ref: CFTypeRef?
        let err = AXUIElementCopyAttributeValue(el, attr as CFString, &ref)
        reads?.note(err)
        return err == .success ? ref : nil
    }

    private nonisolated static func copyStringAttr(_ el: AXUIElement, attr: String, reads: OPDAXReadLog? = nil) -> String? {
        copyAttr(el, attr: attr, reads: reads) as? String
    }

    private nonisolated static func copyBoolAttr(_ el: AXUIElement, attr: String) -> Bool? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        return (ref as? NSNumber)?.boolValue
    }

    private nonisolated static func readRect(_ el: AXUIElement) -> CGRect? {
        var posRef: CFTypeRef?
        var sizeRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, kAXPositionAttribute as CFString, &posRef) == .success,
              AXUIElementCopyAttributeValue(el, kAXSizeAttribute as CFString, &sizeRef) == .success,
              let pr = posRef, let sr = sizeRef,
              CFGetTypeID(pr) == AXValueGetTypeID(), CFGetTypeID(sr) == AXValueGetTypeID() else {
            return nil
        }
        var pt = CGPoint.zero
        var sz = CGSize.zero
        guard AXValueGetValue(pr as! AXValue, .cgPoint, &pt),
              AXValueGetValue(sr as! AXValue, .cgSize, &sz) else {
            return nil
        }
        return CGRect(origin: pt, size: sz)
    }

    private nonisolated static func setPointAttr(_ el: AXUIElement, attr: String, value: CGPoint) {
        var pt = value
        if let axVal = AXValueCreate(.cgPoint, &pt) {
            AXUIElementSetAttributeValue(el, attr as CFString, axVal)
        }
    }

    private nonisolated static func setSizeAttr(_ el: AXUIElement, attr: String, value: CGSize) {
        var sz = value
        if let axVal = AXValueCreate(.cgSize, &sz) {
            AXUIElementSetAttributeValue(el, attr as CFString, axVal)
        }
    }
}
