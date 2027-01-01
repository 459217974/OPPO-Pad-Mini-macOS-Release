// SPDX-License-Identifier: BSD-2-Clause-Patent
// iPadOS-style automatic showing and hiding of the virtual keyboard.
//
// The keyboard follows the input focus alone, like a hardware keyboard: the desktop, Spotlight, system
// password prompts, the lock screen and the login window are all handled the same way. Each look asks for
// the focused element of the whole system and decides through OPDKeyboardFocusPolicy
// (OPDKeyboardFocusCore.swift). Taps, lifts of a finger, focus notifications of the app in front, switches
// of the front app and changes of Secure Event Input only start a look. While Secure Event Input is on,
// global mouse events stop, so the focus is looked at every 0.5 s; those looks never hide the keyboard.
// A double tap on an input shows the keyboard as if by hand. To find an input that the system-wide focus
// does not report it alone also asks the app in front and hit-tests the point of the tap.
//
// Without Accessibility it asks for nothing and the keyboard can still be shown by hand. Password
// prompts of macOS are then found through the holder of Secure Event Input, and OPDFocusHelper reports
// text sessions when the user has switched it on.

import AppKit
@preconcurrency import ApplicationServices
import Carbon
import Foundation
import QuartzCore

@available(macOS 26.0, *)
struct OPDFocusPerfContext {
    let trigger: String
    let pid: pid_t
    let role: String
    let tTapDown: CFTimeInterval
    let tEventStart: CFTimeInterval
    let tAxFetchMs: Double
    let tEditableMs: Double
    var focusedFrameInScreen: NSRect = .zero
    var inputContextKind: OPDInputContextKind = .normal
}

/// Pure off-main-thread AX inspection result (Sendable across axQueue -> MainActor).
private struct OPDAXInspectionResult: @unchecked Sendable {
    let editable: Bool
    let role: String
    let pid: pid_t
    let elemHash: UInt
    let tAxMs: Double
    let tEditMs: Double
    let focusedFrameTopLeft: CGRect
    let inputContextKind: OPDInputContextKind
    /// The position and size of an editable element could be read.
    var frameKnown = false
    var owner: OPDInputOwner = .app
    var subrole = ""
}

@available(macOS 26.0, *)
@MainActor
final class OPDFocusMonitor {
    private weak var keyboard: OPDKeyboardController?
    private weak var bridge: (any OPDKeyboardHID)?

    private var activePID: pid_t = 0
    private var subscriptionGeneration: UInt64 = 0
    private var subscriptionRetry: DispatchWorkItem?
    private var observer: AXObserver?
    private var observedApp: AXUIElement?
    private let systemWideElement: AXUIElement = AXUIElementCreateSystemWide()
    // Stage 1 (P0): Dedicated high-priority serial background queue for all AXUIElement Mach IPC
    // so slow foreground apps (Electron/Safari/etc.) NEVER stall @MainActor / 120 Hz UI rendering!
    private let axQueue = DispatchQueue(label: "org.unixnu.opdtouch.axfocus", qos: .userInteractive)
    private var evalGeneration: UInt64 = 0
    // A new focus event invalidates a delayed hide even if its AX query cannot start.
    private var readOnlyGeneration: UInt64 = 0
    private var lastTapScreenLoc: NSPoint?
    private(set) var lastFocusedFrameInScreen: NSRect = .zero
    private(set) var lastInputContextKind: OPDInputContextKind = .normal
    /// The kind of process of the focused input (nil when nothing takes text): the window of a password prompt of macOS
    /// does not make room for the keyboard (OPDFocusPlacement).
    private(set) var lastFocusOwner: OPDInputOwner?
    /// A keyboard shown by hand or with a double tap: no look hides it until the focused element changes or it is put
    /// away by hand.
    private var manualShow = OPDFocusPin()
    /// A keyboard put away by hand: no look shows it until the focused element changes or the user taps the input.
    private var manualDismissal = OPDFocusPin()
    var onFocusedElementChanged: ((OPDInputContextKind) -> Void)?

    private var hideWork: DispatchWorkItem?
    private var mouseDownCheckWork: DispatchWorkItem?
    private var tapFollowupWork: DispatchWorkItem?
    private var doubleTapUpWork: DispatchWorkItem?
    private var doubleTapBurstWorks: [DispatchWorkItem] = []
    private var secureCheckWorks: [DispatchWorkItem] = []
    private var secureOffWorks: [DispatchWorkItem] = []
    private var typingRetryWork: DispatchWorkItem?
    private var secureWatchTimer: Timer?
    private var workspaceObservers: [NSObjectProtocol] = []
    private var textSessionObserver: NSObjectProtocol?
    private var mouseDownMonitor: Any?
    private var mouseUpMonitor: Any?
    private var localMouseDownMonitor: Any?
    private var directTouchMonitor: Any?
    private var lastTouchOrMouseDownTime: CFTimeInterval = -1.0
    private var lastHidTouchDownTime: CFTimeInterval = -1.0
    private var manualAxEnabledPIDs: Set<pid_t> = []
    var debugLogging: Bool = false
    private var doubleTapDetector = OPDDoubleTapDetector()
    private var pendingDoubleTapUpCheck: Bool = false
    private var pendingDoubleTapIsLocal: Bool = false
    private var doubleTapChecks = OPDDoubleTapChecks()
    private var touchGeneration: UInt64 = 0

    // The focused input of the last look that found one, 0 after a hide: a change gives a keyboard that is up the layout
    // and place of the new input.
    private var currentFocusedHash: UInt = 0 {
        didSet {
            if oldValue != currentFocusedHash {
                fieldActionRevision &+= 1
                keyboard?.releaseStaleBackspace()
            }
        }
    }
    private(set) var fieldActionRevision: UInt64 = 0
    // Only a hit in the cached frame gets the usual margin when checking the field at lift.
    private var dismissTapDown: (loc: NSPoint, time: CFTimeInterval, tolerance: CGFloat?)?
    private var lastDismissedTap: OPDDismissedTap?
    // The last press outside the keyboard (mouse-down or touch-down): whether it dragged or scrolled before it lifted.
    // The monitor runs from the press to its lift only.
    private var pressMoved = false
    private var pressMoveMonitor: Any?
    // The polling while Secure Event Input is on logs a decision only when it differs from the last line logged.
    private var pollLog = OPDPollLog()
    private var isStarted: Bool = false

    // Who held Secure Event Input when it was last read: each change starts a look at the focus.
    private var lastSecureHolder: OPDSecureInputHolder = .none
    // The keyboard was shown without Accessibility because a password prompt of macOS held Secure Event Input.
    private var openedBySecureInput: Bool = false

    // Latency measurement & deduplication timestamps (CACurrentMediaTime seconds)
    private var lastTapDownTime: CFTimeInterval = 0
    private var lastAutoShowTime: CFTimeInterval = 0

    nonisolated private static let editableRoles: Set<String> = [
        "AXTextField",
        "AXSecureTextField",
        "AXTextArea",
        "AXSearchField",
        "AXComboBox",
        "AXTextView",
    ]

    nonisolated private static let nonEditableControlRoles: Set<String> = [
        "AXApplication",
        "AXWindow",
        "AXSheet",
        "AXDrawer",
        "AXButton",
        "AXCheckBox",
        "AXRadioButton",
        "AXPopUpButton",
        "AXMenuButton",
        "AXMenuItem",
        "AXMenuBarItem",
        "AXSlider",
        "AXImage",
        "AXToolbar",
        "AXTabGroup",
        "AXProgressIndicator",
        "AXSplitter",
        "AXGrowArea",
        "AXColorWell",
    ]

    nonisolated private static let textContainerRoles: Set<String> = [
        "AXWebArea",
        "AXGroup",
        "AXGenericElement",
        "AXStaticText",
        "AXUnknown",
        "AXScrollArea",
        "AXDocument",
        "AXParagraph",
        "AXHeading",
        "AXCell",
        "AXLayoutArea",
        "",
    ]

    private static let batchAttributes: CFArray = [
        kAXEnabledAttribute as CFString,
        kAXRoleAttribute as CFString,
        "AXEditable" as CFString,
        kAXSubroleAttribute as CFString,
    ] as CFArray

    init(keyboard: OPDKeyboardController, bridge: any OPDKeyboardHID) {
        self.keyboard = keyboard
        self.bridge = bridge
        AXUIElementSetMessagingTimeout(systemWideElement, 0.08)
    }

    var isTrusted: Bool {
        AXIsProcessTrusted()
    }

    func start() {
        guard !isStarted else { return }
        isStarted = true

        let wsnc = NSWorkspace.shared.notificationCenter
        workspaceObservers.append(wsnc.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] note in
            let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
            let pid = app?.processIdentifier ?? 0
            Task { @MainActor [weak self] in
                self?.observeSecureInput(trigger: "activate_secure")
                self?.scheduleSecureInputBurst(trigger: "activate_secure")
                self?.handleFrontAppChanged(pid: pid)
            }
        })
        // SecurityAgent password prompts deactivate the foreground app without activating
        // a normal NSRunningApplication; Secure Event Input is checked here at once.
        workspaceObservers.append(wsnc.addObserver(
            forName: NSWorkspace.didDeactivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.scheduleSecureInputBurst(trigger: "deactivate_secure")
                // Non-activating overlays (Spotlight, XPC sheets) deactivate the front app
                // without firing didActivateApplicationNotification; probe system-wide focus!
                for delay in [0.08, 0.25, 0.50] {
                    DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
                        guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.isVisible, AXIsProcessTrusted() else { return }
                        self.lookAtFocus(trigger: "deactivate_focus", allowHide: false)
                    }
                }
            }
        })

        // A session that leaves the console has no input focus; one that comes back looks again.
        workspaceObservers.append(wsnc.addObserver(
            forName: NSWorkspace.sessionDidResignActiveNotification, object: nil, queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.cancelPendingDebounces()
                self?.cancelSecureOffLooks()
                self?.cancelSubscriptionRetry()
                self?.manualShow.end()
                self?.keyboard?.hide(animated: false, manual: false)
            }
        })
        for name in [NSWorkspace.sessionDidBecomeActiveNotification, NSWorkspace.screensDidWakeNotification] {
            workspaceObservers.append(wsnc.addObserver(forName: name, object: nil, queue: .main) { [weak self] note in
                let trigger = note.name == NSWorkspace.screensDidWakeNotification ? "wake" : "session_active"
                MainActor.assumeIsolated {
                    guard let self, self.isStarted else { return }
                    if self.activePID == 0 { self.refreshSettingAndTrust() }
                    self.evaluateCurrentFocus(trigger: trigger)
                }
            })
        }

        // Click monitors:
        // 1) leftMouseDown ends a manual dismissal on a tap into the input, detects double-tap on
        //    focused inputs (even when autoPopupEnabled == false), and fires an early probe so
        //    clicks into Spotlight, sheets, or already-focused fields pop BEFORE finger lift.
        mouseDownMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown]) { [weak self] ev in
            let loc = NSEvent.mouseLocation
            let tDown = CACurrentMediaTime()
            let clicks = ev.clickCount
            Task { @MainActor [weak self] in
                self?.handleMouseDown(at: loc, timestamp: tDown, clickCount: clicks, isLocal: false)
            }
        }
        localMouseDownMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDown]) { [weak self] ev in
            let loc = NSEvent.mouseLocation
            let tDown = CACurrentMediaTime()
            let clicks = ev.clickCount
            Task { @MainActor [weak self] in
                self?.handleMouseDown(at: loc, timestamp: tDown, clickCount: clicks, isLocal: true)
            }
            return ev
        }

        // 1b) Direct MultiTouch global monitor: in kModeTouch (native macOS 27 direct touch),
        //     some apps/sheets (TextEdit Save sheet, Safari, Electron/WebKit) consume direct
        //     touch without synthesizing a global .leftMouseDown event. Listen to .directTouch
        //     began/ended (deduplicated against .leftMouseDown within 40 ms) so double-tap works!
        directTouchMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.directTouch]) { [weak self] ev in
            let began = ev.touches(matching: .began, in: nil)
            let ended = ev.touches(matching: .ended, in: nil)
            let loc = NSEvent.mouseLocation
            let tNow = CACurrentMediaTime()
            if !began.isEmpty && ev.touches(matching: .touching, in: nil).count == 1 {
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    if self.debugLogging {
                        opdKbdPerfLog(String(format: "[kbd-focus] directTouch began loc=(%.0f,%.0f) dt=%.3f", loc.x, loc.y, tNow - self.lastTouchOrMouseDownTime))
                    }
                    // Deduplicate if .leftMouseDown already fired for this exact tap
                    if (tNow - self.lastTouchOrMouseDownTime) < 0.04 { return }
                    self.handleMouseDown(at: loc, timestamp: tNow, clickCount: 1, isLocal: false, fromHidTouch: true)
                }
            } else if !ended.isEmpty && ev.touches(matching: .touching, in: nil).isEmpty {
                Task { @MainActor [weak self] in
                    guard let self, let kbd = self.keyboard else { return }
                    if self.pendingDoubleTapUpCheck && kbd.doubleTapToShowEnabled && !kbd.isVisible {
                        let isLocal = self.pendingDoubleTapIsLocal
                        self.pendingDoubleTapUpCheck = false
                        self.scheduleDoubleTapUpFollowup(at: loc, allowSelfPid: isLocal)
                    }
                }
            }
        }

        // 1c) Zero-TCC kernel TouchScreen HID edge observer (0x27c6:0x9966): in macOS 27
        //     kModeTouch, global NSEvent monitors do NOT receive direct-touch events consumed
        //     by other apps/sheets. Observing 0->1 / 1->0 transitions straight from our driver
        //     guarantees reliable double-tap summoning across ALL apps (0 CPU while dragging).
        bridge?.onTouchScreenEdge = { [weak self] isDown, normX, normY, moved in
            let generation = self?.touchGeneration
            Task { @MainActor [weak self] in
                guard let self, self.touchGeneration == generation else { return }
                self.keyboard?.noteTouchScreenEdge(isDown: isDown)
                guard let scr = opdBuiltinNSScreen()?.frame else { return }
                // The driver reports 0...1 from the top left corner of the built-in display as it is turned now.
                let loc = NSPoint(x: scr.minX + normX * scr.width, y: scr.maxY - normY * scr.height)
                let tNow = CACurrentMediaTime()
                if isDown {
                    if self.debugLogging {
                        opdKbdPerfLog(String(format: "[kbd-focus] hidTouch down loc=(%.0f,%.0f) dt=%.3f", loc.x, loc.y, tNow - self.lastTouchOrMouseDownTime))
                    }
                    self.handleMouseDown(at: loc, timestamp: tNow, clickCount: 1, isLocal: false, fromHidTouch: true)
                } else {
                    if let kbd = self.keyboard, self.pendingDoubleTapUpCheck, kbd.doubleTapToShowEnabled, !kbd.isVisible {
                        let isLocal = self.pendingDoubleTapIsLocal
                        self.pendingDoubleTapUpCheck = false
                        self.scheduleDoubleTapUpFollowup(at: loc, allowSelfPid: isLocal)
                    }
                    // A direct-touch tap in an app reaches no global mouse-up monitor, global mouse monitors stay silent
                    // under Secure Event Input (password prompts, the lock screen), and the look on touch-down runs
                    // before the tapped field takes the focus. The lift of the finger stands in for the mouse-up: it
                    // ends a manual dismissal with a tap and looks at the focus again, with the keyboard up or down, so
                    // a field focused by touch gets the keyboard on the first tap. A drag or a scroll, as the touch
                    // screen or AppKit reports it, does not hide the keyboard, as on the mouse-up.
                    self.pressMoved = self.pressMoved || moved
                    let pressMoved = self.pressMoved
                    self.endPressMonitor()
                    let dismissedTap = self.finishDismissTap(at: nil, moved: pressMoved)
                    let secure = IsSecureEventInputEnabled()
                    if let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.containsScreenPoint(loc) {
                        if secure { self.scheduleSecureInputBurst(trigger: "tap_secure") }
                        self.reevaluateAfterExternalTap(at: loc, allowHide: OPDKeyboardFocusPolicy.liftMayHide(moved: pressMoved), dismissedTap: dismissedTap)
                    }
                }
            }
        }

        // 2) leftMouseUp catches focus changes finalized on release (e.g., web inputs or
        //    controls that focus on mouseUp), SecurityAgent password sheets, double-tap
        //    follow-up when focus settled on release, and auto-hide.
        mouseUpMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseUp]) { [weak self] _ in
            let mouseLoc = NSEvent.mouseLocation
            Task { @MainActor [weak self] in
                guard let self, let kbd = self.keyboard else { return }
                let moved = self.pressMoved
                self.endPressMonitor()
                let dismissedTap = self.finishDismissTap(at: mouseLoc, moved: moved)
                // In macOS 27 kModeTouch, NSEvent.mouseLocation can lag behind the actual finger
                // coordinate from hidTouch; prefer lastTapScreenLoc when recorded < 0.8s ago.
                let loc: NSPoint = {
                    if let tloc = self.lastTapScreenLoc, (CACurrentMediaTime() - self.lastTapDownTime) < 0.8 {
                        return tloc
                    }
                    return mouseLoc
                }()
                guard !kbd.containsScreenPoint(loc) else {
                    self.pendingDoubleTapUpCheck = false
                    return
                }
                if self.pendingDoubleTapUpCheck {
                    let isLocal = self.pendingDoubleTapIsLocal
                    self.pendingDoubleTapUpCheck = false
                    if kbd.doubleTapToShowEnabled && !kbd.isVisible {
                        self.scheduleDoubleTapUpFollowup(at: loc, allowSelfPid: isLocal)
                    }
                }
                guard kbd.autoPopupEnabled else { return }
                self.mouseDownCheckWork?.cancel()
                self.mouseDownCheckWork = nil
                self.scheduleSecureInputBurst(trigger: "tap_secure")
                // Avoid duplicate AX IPC if mouseDown/AXObserver already showed keyboard for this tap
                if kbd.isVisible && (CACurrentMediaTime() - self.lastAutoShowTime) < 0.14 {
                    return
                }
                // A press that dragged or scrolled moved no focus away: it may still show the keyboard for a field
                // that took the focus on release, and it never hides it, as on the touch screen.
                self.reevaluateAfterExternalTap(at: loc, allowHide: OPDKeyboardFocusPolicy.liftMayHide(moved: moved), dismissedTap: dismissedTap)
            }
        }

        lastSecureHolder = Self.currentSecureHolder()
        startSecureInputWatcher()
        // At start only a wish for the helper is applied: its switch leaves it off by itself.
        if keyboard?.textSessionSignalEnabled == true { refreshTextSessionSignal() }
        if let front = NSWorkspace.shared.frontmostApplication {
            handleFrontAppChanged(pid: front.processIdentifier)
        }
        // Started on the lock screen, in the login window or over an open prompt: the focus decides at once.
        evaluateCurrentFocus(trigger: "launch")
        opdKbdPerfLog("[kbd-focus] started trusted=\(isTrusted ? 1 : 0) activePID=\(activePID) secure=\(lastSecureHolder.logDescription)")
    }

    func stop() {
        guard isStarted else { return }
        isStarted = false
        stopSecureInputWatcher()
        cancelPendingDebounces()
        cancelSecureOffLooks()
        detachObserver()
        let wsnc = NSWorkspace.shared.notificationCenter
        for o in workspaceObservers { wsnc.removeObserver(o) }
        workspaceObservers.removeAll()
        if let m = mouseDownMonitor {
            NSEvent.removeMonitor(m)
            mouseDownMonitor = nil
        }
        if let m = localMouseDownMonitor {
            NSEvent.removeMonitor(m)
            localMouseDownMonitor = nil
        }
        if let m = mouseUpMonitor {
            NSEvent.removeMonitor(m)
            mouseUpMonitor = nil
        }
        endDismissTap()
        endPressMonitor()
        if let m = directTouchMonitor {
            NSEvent.removeMonitor(m)
            directTouchMonitor = nil
        }
        if let o = textSessionObserver {
            DistributedNotificationCenter.default().removeObserver(o)
            textSessionObserver = nil
        }
        bridge?.onTouchScreenEdge = nil
        doubleTapDetector.reset()
        pendingDoubleTapUpCheck = false
    }

    /// Display sleep can discard a lift. Leave the user's manual dismissal in effect.
    func forgetScreenPress() {
        touchGeneration &+= 1
        pendingDoubleTapUpCheck = false
        doubleTapDetector.reset()
        cancelDoubleTapBurst()
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        lastTapScreenLoc = nil
        endDismissTap()
        endPressMonitor()
    }

    private func endManualDismiss() {
        manualDismissal.end()
        endDismissTap()
    }

    private func beginDismissTap(at loc: NSPoint, timestamp: CFTimeInterval, tolerance: CGFloat? = nil) {
        dismissTapDown = (loc, timestamp, tolerance)
    }

    private func endDismissTap() {
        dismissTapDown = nil
        lastDismissedTap = nil
    }

    /// A press outside the keyboard went down: watch for a drag or a scroll until it lifts.
    private func beginPress() {
        pressMoved = false
        if pressMoveMonitor == nil {
            pressMoveMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDragged, .scrollWheel]) { [weak self] _ in
                Task { @MainActor [weak self] in self?.pressMoved = true }
            }
        }
    }

    private func endPressMonitor() {
        if let m = pressMoveMonitor {
            NSEvent.removeMonitor(m)
            pressMoveMonitor = nil
        }
    }

    /// The touch begun in beginDismissTap lifted. `loc` is the pointer position at release, nil when the touch screen
    /// reported the lift; `moved` tells that it dragged or scrolled.
    private func finishDismissTap(at loc: NSPoint?, moved: Bool) -> OPDDismissedTap? {
        let now = CACurrentMediaTime()
        guard let down = dismissTapDown else {
            defer { lastDismissedTap = nil }
            guard let tap = lastDismissedTap, tap.matchesLift(at: now, moved: moved) else { return nil }
            return tap
        }
        endDismissTap()
        guard opdTouchIsTap(down: down.loc, up: loc ?? down.loc, duration: now - down.time, movedEvents: moved) else { return nil }
        if let tolerance = down.tolerance {
            let tap = OPDDismissedTap(point: down.loc, tolerance: tolerance, liftedAt: now)
            lastDismissedTap = tap
            return tap
        }
        endManualDismiss()
        return nil
    }

    /// The keyboard was shown by hand: it ends a manual dismissal, and no look at the focus puts it away until the
    /// focused element changes. A look right after the show gives it the layout and place of the focus.
    func noteManualShow() {
        noteShown(by: .hand)
        DispatchQueue.main.async { [weak self] in
            self?.lookAtFocus(trigger: "manual_show", allowHide: false, relayout: true)
        }
    }

    /// The keyboard came up. One the user asked for, by hand or with a double tap, ends a manual dismissal, and no look
    /// at the focus puts it away until the focused element changes.
    private func noteShown(by request: OPDShowRequest) {
        guard request.pinsFocus else { return }
        manualShow.begin()
        endManualDismiss()
        hideWork?.cancel()
        hideWork = nil
        typingRetryWork?.cancel()
        typingRetryWork = nil
    }

    /// The keyboard was put away by hand: no look shows it again until the focused element changes or the user taps
    /// the input. A look right after the hide records the element it was put away from.
    func noteManualDismiss() {
        manualShow.end()
        manualDismissal.begin()
        openedBySecureInput = false
        cancelPendingDebounces()
        DispatchQueue.main.async { [weak self] in
            self?.lookAtFocus(trigger: "manual_hide", allowHide: false)
        }
    }

    /// Turns the helper and the listener for its reports on or off with the setting.
    func refreshTextSessionSignal() {
        guard isStarted, !OPDKeyboardRemote.isLoginWindowUser(geteuid()) else { return }
        let dnc = DistributedNotificationCenter.default()
        let wanted = keyboard?.textSessionSignalEnabled ?? false
        OPDFocusHelperControl.setActive(wanted)
        if wanted, textSessionObserver == nil {
            textSessionObserver = dnc.addObserver(forName: OPDTextSession.notification, object: nil, queue: .main) { [weak self] note in
                guard let event = (note.object as? String).flatMap(OPDTextSession.Event.init(rawValue:)) else { return }
                Task { @MainActor [weak self] in self?.handleTextSession(event) }
            }
        } else if !wanted, let o = textSessionObserver {
            dnc.removeObserver(o)
            textSessionObserver = nil
        }
    }

    private func handleTextSession(_ event: OPDTextSession.Event) {
        guard let kbd = keyboard else { return }
        let state = OPDTextSession.State(
            autoPopup: kbd.autoPopupEnabled,
            signalEnabled: kbd.textSessionSignalEnabled,
            accessibilityTrusted: AXIsProcessTrusted(),
            isSilenced: kbd.silenceOnExternalKeyboard && (bridge?.hasExternalHardwareKeyboard ?? false),
            isDismissed: manualDismissal.isActive
        )
        switch OPDTextSession.action(for: event, in: state) {
        case .none:
            break
        case .show:
            triggerImmediateAutoShow(perfContext: OPDFocusPerfContext(
                trigger: "text_session", pid: 0, role: "", tTapDown: lastTapDownTime,
                tEventStart: CACurrentMediaTime(), tAxFetchMs: 0, tEditableMs: 0))
        case .hide:
            // Moving between two fields ends one session and begins the next; the delay bridges them.
            scheduleSessionHide(since: CACurrentMediaTime())
        }
    }

    /// Event-driven burst (+120ms / +350ms / +750ms) for instant response after user tap or app switch.
    private func scheduleSecureInputBurst(trigger: String) {
        cancelSecureChecks()
        for delay in [0.12, 0.35, 0.75] {
            let work = DispatchWorkItem { [weak self] in
                self?.observeSecureInput(trigger: trigger)
            }
            secureCheckWorks.append(work)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    private func cancelSecureChecks() {
        for w in secureCheckWorks { w.cancel() }
        secureCheckWorks.removeAll()
    }

    /// Every 0.5 s (tolerance 0.25 s): reads who holds Secure Event Input, which needs no Accessibility, and while it is
    /// on looks at the focus. Secure Event Input stops global mouse events, and SecurityAgent prompts can appear without
    /// NSWorkspace.didActivateApplicationNotification.
    private func startSecureInputWatcher() {
        stopSecureInputWatcher()
        let t = Timer(timeInterval: 0.5, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                if !self.observeSecureInput(trigger: "secure_watch") { self.pollWhileSecureInput() }
            }
        }
        t.tolerance = 0.25
        RunLoop.main.add(t, forMode: .common)
        secureWatchTimer = t
    }

    private func stopSecureInputWatcher() {
        secureWatchTimer?.invalidate()
        secureWatchTimer = nil
    }

    /// While Secure Event Input is on, taps reach no global monitor, so the focus is looked at with every tick of the
    /// watcher. These looks show the keyboard, move it and change its layout; they never hide it. Nothing is polled
    /// while automatic showing is off and the keyboard is down, or for a session that is not on the console.
    private func pollWhileSecureInput() {
        guard isStarted, let kbd = keyboard, kbd.autoPopupEnabled || kbd.isVisible, lastSecureHolder.isOn,
              AXIsProcessTrusted(), OPDKeyboardRemote.isOnConsole(OPDKeyboardRemote.currentSession) else { return }
        lookAtFocus(trigger: "secure_poll", allowHide: false, isPoll: true)
    }

    /// Who holds Secure Event Input right now. Reads public session state only, no Accessibility.
    nonisolated static func currentSecureHolder() -> OPDSecureInputHolder {
        guard IsSecureEventInputEnabled() else { return .none }
        let session = CGSessionCopyCurrentDictionary() as? [String: Any]
        let pid = (session?["kCGSSessionSecureInputPID"] as? NSNumber)?.int32Value ?? 0
        return OPDSecureInputHolder(isSecureInput: true, holderPID: pid, holderPath: pid > 0 ? processPath(pid) : nil)
    }

    nonisolated static func processPath(_ pid: pid_t) -> String? {
        var path = [CChar](repeating: 0, count: Int(MAXPATHLEN))
        guard proc_pidpath(pid, &path, UInt32(path.count)) > 0 else { return nil }
        return String(cString: path)
    }

    /// Looks at the focus now: through Accessibility when it is granted, through Secure Event Input otherwise.
    func evaluateCurrentFocus(trigger: String) {
        lookAtFocus(trigger: trigger, allowHide: true)
    }

    /// Secure Event Input goes on when a password field takes the focus (any app, SecurityAgent, the lock screen, the
    /// login window) and off when it loses it. Each change, and each change of its holder, starts a look at the focus.
    /// Only the looks after it goes off may hide the keyboard: the one at once and those of
    /// OPDKeyboardFocusPolicy.secureOffLooks. Returns true when it started a look.
    @discardableResult
    private func observeSecureInput(trigger: String) -> Bool {
        let holder = Self.currentSecureHolder()
        let prev = lastSecureHolder
        guard holder != prev else { return false }
        lastSecureHolder = holder
        opdKbdPerfLog("[kbd-focus] Secure Event Input \(prev.logDescription) -> \(holder.logDescription) trigger=\(trigger)")
        cancelSecureOffLooks()
        if holder.isOn { cancelSecureChecks() }
        let edge = !holder.isOn ? "_off" : prev.isOn ? "_holder" : ""
        lookAtFocus(trigger: trigger + edge, allowHide: !holder.isOn)
        if !holder.isOn { scheduleSecureOffLooks() }
        return true
    }

    /// The looks after Secure Event Input went off, at the delays of OPDKeyboardFocusPolicy.secureOffLooks: the system-wide
    /// focus may still name the password field, or fail, at the moment it goes off, and with it off nothing polls.
    private func scheduleSecureOffLooks() {
        for delay in OPDKeyboardFocusPolicy.secureOffLooks {
            let work = DispatchWorkItem { [weak self] in
                self?.lookAtFocus(trigger: String(format: "secure_off_%.1fs", delay), allowHide: true)
            }
            secureOffWorks.append(work)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    private func cancelSecureOffLooks() {
        for w in secureOffWorks { w.cancel() }
        secureOffWorks.removeAll()
    }

    func refreshSettingAndTrust() {
        guard isStarted else { return }
        if !(keyboard?.autoPopupEnabled ?? false) {
            cancelPendingDebounces()
            detachObserver()
            return
        }
        if let front = NSWorkspace.shared.frontmostApplication {
            handleFrontAppChanged(pid: front.processIdentifier)
        }
    }

    private func handleFrontAppChanged(pid: pid_t) {
        guard isStarted else { return }
        let myPID = ProcessInfo.processInfo.processIdentifier
        if pid == 0 || pid == myPID { return }
        keyboard?.releaseStaleBackspace()

        guard let kbd = keyboard, kbd.autoPopupEnabled else {
            detachObserver()
            return
        }
        guard AXIsProcessTrusted() else {
            detachObserver()
            return
        }

        // A field that the click of the switch has not reached yet is found by the short follow-up.
        lookAtFocus(trigger: "activate", allowHide: true, tapCheck: .initial)
        if pid != activePID {
            attachObserver(to: pid)
        }
    }

    private func cancelSubscriptionRetry() {
        subscriptionGeneration &+= 1
        subscriptionRetry?.cancel()
        subscriptionRetry = nil
    }

    private func observerFailed(_ error: AXError, pid: pid_t, attempt: Int) {
        activePID = 0
        opdKbdPerfLog("[kbd-focus] observer pid=\(pid) not attached rc=\(error.rawValue) attempt=\(attempt)")
        let retry = OPDFocusSubscriptionRetry(pid: pid, generation: subscriptionGeneration, attempt: attempt)
        guard let delay = retry.delay(cannotComplete: error == .cannotComplete) else { return }
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.isStarted,
                  retry.stillNeeded(generation: self.subscriptionGeneration,
                                    front: NSWorkspace.shared.frontmostApplication?.processIdentifier,
                                    active: self.activePID, enabled: self.keyboard?.autoPopupEnabled == true),
                  OPDKeyboardRemote.isOnConsole(OPDKeyboardRemote.currentSession), AXIsProcessTrusted() else { return }
            self.subscriptionRetry = nil
            self.attachObserver(to: pid, attempt: attempt + 1)
        }
        subscriptionRetry = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    private func attachObserver(to pid: pid_t, attempt: Int = 0) {
        detachObserver()
        activePID = pid
        var obs: AXObserver?
        let refcon = Unmanaged.passUnretained(self).toOpaque()
        let err = AXObserverCreate(pid, { _, _, notif, refcon in
            guard let refcon else { return }
            let monitor = Unmanaged<OPDFocusMonitor>.fromOpaque(refcon).takeUnretainedValue()
            let notifName = notif as String
            // AXObserver source is scheduled on CFRunLoopGetMain(), so invoke directly
            // on the main thread with zero Task deferral hops.
            MainActor.assumeIsolated {
                monitor.handleAXNotification(name: notifName)
            }
        }, &obs)

        guard err == .success, let obs else {
            observerFailed(err, pid: pid, attempt: attempt)
            return
        }
        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)
        let focusErr = AXObserverAddNotification(obs, appElem, kAXFocusedUIElementChangedNotification as CFString, refcon)
        guard focusErr == .success || focusErr == .notificationAlreadyRegistered else {
            observerFailed(focusErr, pid: pid, attempt: attempt)
            return
        }
        AXObserverAddNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString, refcon)
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)

        observer = obs
        observedApp = appElem
        if attempt > 0 {
            opdKbdPerfLog("[kbd-focus] observer pid=\(pid) attached attempt=\(attempt)")
            // A field can take focus before registration succeeds. Do not interrupt a newer tap.
            lookAtFocus(trigger: "observer_ready", allowHide: false, isPoll: true)
        }
    }

    private func detachObserver() {
        cancelSubscriptionRetry()
        if let obs = observer {
            if let appElem = observedApp {
                AXObserverRemoveNotification(obs, appElem, kAXFocusedUIElementChangedNotification as CFString)
                AXObserverRemoveNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString)
            }
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)
            observer = nil
        }
        observedApp = nil
        activePID = 0
    }

    /// A focus notification of the app in front starts a look at the system-wide focus.
    private func handleAXNotification(name: String) {
        guard let kbd = keyboard, kbd.autoPopupEnabled, AXIsProcessTrusted() else { return }
        // A window notification can replace a pending tap check before the field takes focus.
        let fieldChanged = name == (kAXFocusedUIElementChangedNotification as String)
        lookAtFocus(trigger: fieldChanged ? "ax_focus" : "ax_win", allowHide: true,
                    tapCheck: fieldChanged ? .notification : .window)
    }

    private func handleMouseDown(at loc: NSPoint, timestamp: CFTimeInterval, clickCount: Int, isLocal: Bool, fromHidTouch: Bool = false) {
        if debugLogging {
            opdKbdPerfLog(String(format: "[kbd-focus] mouseDown loc=(%.0f,%.0f) cc=%d local=%d hid=%d vis=%d dt=%.3f", loc.x, loc.y, clickCount, isLocal ? 1 : 0, fromHidTouch ? 1 : 0, (keyboard?.isVisible ?? false) ? 1 : 0, timestamp - lastTouchOrMouseDownTime))
        }
        // When GT9966 direct-touch HID just fired, suppress macOS's delayed/synthesized
        // leftMouseDown / directTouch (including clickCount==2) so stale NSEvent.mouseLocation
        // cannot poison doubleTapDetector or cancel the in-flight AX double-tap query.
        if !fromHidTouch && !isLocal && (timestamp - lastHidTouchDownTime) < 0.14 {
            return
        }
        if (timestamp - lastTouchOrMouseDownTime) < 0.035 && clickCount == 1 {
            return
        }
        lastTouchOrMouseDownTime = timestamp
        if fromHidTouch {
            lastHidTouchDownTime = timestamp
        }
        guard let kbd = keyboard else { return }
        cancelDoubleTapBurst()
        pendingDoubleTapUpCheck = false
        endDismissTap()
        if kbd.containsScreenPoint(loc) {
            doubleTapDetector.reset()
            return
        }
        lastTapDownTime = timestamp
        lastTapScreenLoc = loc
        beginPress()
        if manualDismissal.isActive {
            let margin: CGFloat = 16
            switch opdDismissTouchEffect(touchDown: loc, focusedFrame: lastFocusedFrameInScreen, tolerance: margin) {
            case .end where manualDismissal.confirmsRetap: beginDismissTap(at: loc, timestamp: timestamp, tolerance: margin)
            case .end: endManualDismiss()
            case .keep: beginDismissTap(at: loc, timestamp: timestamp, tolerance: 0)
            case .endIfTap: beginDismissTap(at: loc, timestamp: timestamp)
            }
        }

        let maxInterval = min(max(NSEvent.doubleClickInterval, 0.25), 0.60)
        let isDoubleTap = kbd.doubleTapToShowEnabled && doubleTapDetector.recordMouseDown(
            timestamp: timestamp,
            location: loc,
            clickCount: clickCount,
            maxInterval: maxInterval,
            maxDistance: 52.0
        )
        if isDoubleTap && !kbd.isVisible {
            hideWork?.cancel()
            hideWork = nil
            mouseDownCheckWork?.cancel()
            mouseDownCheckWork = nil
            tapFollowupWork?.cancel()
            tapFollowupWork = nil
            pendingDoubleTapUpCheck = !isLocal
            pendingDoubleTapIsLocal = isLocal
            evaluateDoubleTapShowAsync(at: loc, allowSelfPid: isLocal, isFollowup: false)
            // Safety-net staggered burst: catches cross-app / WebKit / Electron / SwiftUI focus
            // shifts (and lazy AXManualAccessibility activation) that finalize after mouseDown.
            scheduleDoubleTapBurst(at: loc, allowSelfPid: isLocal, delays: [0.055, 0.16, 0.32, 0.52])
            return
        }

        guard !isLocal, kbd.autoPopupEnabled, !kbd.isVisible else { return }
        scheduleEarlyMouseDownCheck(at: loc)
    }

    private func cancelDoubleTapBurst() {
        doubleTapChecks.cancel()
        doubleTapUpWork?.cancel()
        doubleTapUpWork = nil
        for w in doubleTapBurstWorks { w.cancel() }
        doubleTapBurstWorks.removeAll()
    }

    private func scheduleDoubleTapBurst(at loc: NSPoint, allowSelfPid: Bool, delays: [TimeInterval]) {
        for delay in delays {
            let work = DispatchWorkItem { [weak self] in
                guard let self, let kbd = self.keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else { return }
                self.evaluateDoubleTapShowAsync(at: loc, allowSelfPid: allowSelfPid, isFollowup: true)
            }
            doubleTapBurstWorks.append(work)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    private func scheduleDoubleTapUpFollowup(at loc: NSPoint, allowSelfPid: Bool) {
        doubleTapUpWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else { return }
            self.evaluateDoubleTapShowAsync(at: loc, allowSelfPid: allowSelfPid, isFollowup: true)
        }
        doubleTapUpWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.035, execute: work)
    }

    /// Returns the visible interactive window belonging to OPDTouchControl that contains `pt`
    /// (AppKit screen coordinates), if any. Calling AXUIElement* against our own PID from
    /// a background queue causes HIServices to short-circuit in-process and invoke AppKit/SwiftUI
    /// hit-testing off the main thread (data race / SIGSEGV / _MovableLock deadlock).
    private func ownWindowContaining(_ pt: NSPoint) -> NSWindow? {
        for win in NSApp.windows where win.isVisible && !win.ignoresMouseEvents {
            if win.frame.contains(pt) {
                return win
            }
        }
        return nil
    }

    private func handleLocalOwnWindowDoubleTap(at clickLoc: NSPoint, window: NSWindow, isFollowup: Bool) {
        guard let kbd = keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else { return }
        guard let textView = window.firstResponder as? NSTextView else {
            return
        }
        let rectInWin = textView.convert(textView.bounds, to: nil)
        let rectOnScreen = window.convertToScreen(rectInWin)
        guard opdPointMatchesFocusedInput(clickPoint: clickLoc, focusedFrame: rectOnScreen, tolerance: 48.0) else {
            return
        }
        pendingDoubleTapUpCheck = false
        cancelDoubleTapBurst()
        lastFocusedFrameInScreen = rectOnScreen
        lastInputContextKind = .normal
        lastFocusOwner = .app
        let now = CACurrentMediaTime()
        let ctx = OPDFocusPerfContext(
            trigger: isFollowup ? "doubleTap_local_up" : "doubleTap_local",
            pid: ProcessInfo.processInfo.processIdentifier,
            role: "AXTextField",
            tTapDown: lastTapDownTime,
            tEventStart: now,
            tAxFetchMs: 0.0,
            tEditableMs: 0.0,
            focusedFrameInScreen: rectOnScreen,
            inputContextKind: .normal
        )
        lastAutoShowTime = now
        kbd.show(animated: true, perfContext: ctx)
        noteShown(by: .doubleTap)
    }

    /// A double tap on an input shows the keyboard as if by hand (noteShown): the lift of the finger and later looks do
    /// not put it away until the system-wide focused element changes. Only this path asks the app in front when the
    /// system-wide query fails and hit-tests the point of the tap: a double tap is how the user brings the keyboard up
    /// for an input that the system-wide focus does not report. Every other look goes by the system-wide focus alone.
    private func evaluateDoubleTapShowAsync(at clickLoc: NSPoint, allowSelfPid: Bool,
                                            isFollowup: Bool, mayRecheck: Bool = true) {
        guard let kbd = keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else {
            pendingDoubleTapUpCheck = false
            return
        }
        if kbd.silenceOnExternalKeyboard && (bridge?.hasExternalHardwareKeyboard ?? false) {
            pendingDoubleTapUpCheck = false
            opdKbdPerfLog("[kbd-focus] dbltap skip: external keyboard")
            return
        }
        if IsSecureEventInputEnabled() {
            pendingDoubleTapUpCheck = false
            openedBySecureInput = false
            let now = CACurrentMediaTime()
            let ctx = OPDFocusPerfContext(
                trigger: isFollowup ? "doubleTap_secure_up" : "doubleTap_secure",
                pid: 0,
                role: "SecureEventInput",
                tTapDown: lastTapDownTime,
                tEventStart: now,
                tAxFetchMs: 0.0,
                tEditableMs: 0.0,
                focusedFrameInScreen: lastFocusedFrameInScreen,
                inputContextKind: lastInputContextKind
            )
            lastAutoShowTime = now
            kbd.show(animated: true, perfContext: ctx)
            noteShown(by: .doubleTap)
            lookAtFocus(trigger: ctx.trigger, allowHide: false, relayout: true)
            return
        }
        let selfPid = ProcessInfo.processInfo.processIdentifier
        if let ownWin = ownWindowContaining(clickLoc) {
            handleLocalOwnWindowDoubleTap(at: clickLoc, window: ownWin, isFollowup: isFollowup)
            return
        }
        if NSWorkspace.shared.frontmostApplication?.processIdentifier == selfPid {
            if let keyWin = NSApp.keyWindow {
                handleLocalOwnWindowDoubleTap(at: clickLoc, window: keyWin, isFollowup: isFollowup)
            }
            return
        }
        guard AXIsProcessTrusted() else {
            pendingDoubleTapUpCheck = false
            opdKbdPerfLog("[kbd-focus] dbltap skip: not trusted")
            return
        }

        let gen = doubleTapChecks.begin()
        let t0 = CACurrentMediaTime()
        let sysElem = systemWideElement
        let fallbackPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? activePID
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
        let shouldTryManualAx = !isFollowup && fallbackPid != 0 && fallbackPid != selfPid && !manualAxEnabledPIDs.contains(fallbackPid)

        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            let axTimeout: Float = 0.12
            var focusedRef: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(sysElem, kAXFocusedUIElementAttribute as CFString, &focusedRef)
            let tAxMs = (CACurrentMediaTime() - tAx0) * 1000.0
            var targetElem: AXUIElement?
            var elemPid: pid_t = fallbackPid
            if rc == .success, let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                let el = focusedRef as! AXUIElement
                AXUIElementGetPid(el, &elemPid)
                if allowSelfPid || elemPid != selfPid {
                    targetElem = el
                }
            } else if fallbackPid != 0 && (allowSelfPid || fallbackPid != selfPid) {
                // For the double tap only: the system-wide query failed, the app in front is asked.
                let appElem = AXUIElementCreateApplication(fallbackPid)
                AXUIElementSetMessagingTimeout(appElem, axTimeout)
                var f2: CFTypeRef?
                if AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &f2) == .success,
                   let f2, CFGetTypeID(f2) == AXUIElementGetTypeID() {
                    targetElem = (f2 as! AXUIElement)
                    elemPid = fallbackPid
                }
            }

            // Walk up to 8 ancestors on the focused element too: WebKit/Electron/Notes/SwiftUI
            // frequently report a leaf AXStaticText or inline wrapper as AXFocusedUIElement.
            var res = Self.inspectElementWithAncestorsOffMain(targetElem, pid: elemPid, tAxMs: tAxMs, timeout: axTimeout, maxDepth: 8)
            var matchedByHitTest = false
            var hitRoleForLog = ""
            let focusedMatchesPoint: Bool = {
                guard res.editable else { return false }
                let focusedAppKit: NSRect = (!res.focusedFrameTopLeft.isEmpty && primaryMaxY > 0)
                    ? opdQuartzToAppKitRect(res.focusedFrameTopLeft, primaryScreenMaxY: primaryMaxY)
                    : .zero
                return opdPointMatchesFocusedInput(clickPoint: clickLoc, focusedFrame: focusedAppKit, tolerance: 40.0)
            }()

            // For the double tap only: when focus switches between fields or apps (WebKit, Electron, Notes,
            // System Settings), kAXFocusedUIElementAttribute can lag behind or still report the previous
            // field. The element under the finger is hit-tested, walking up to 10 parents to step out of
            // deeply nested DOM and SwiftUI leaves.
            if (!res.editable || !focusedMatchesPoint) && primaryMaxY > 0 {
                let qx = Float(clickLoc.x)
                let qy = Float(primaryMaxY - clickLoc.y)
                var hitRef: AXUIElement?
                if AXUIElementCopyElementAtPosition(sysElem, qx, qy, &hitRef) == .success, let hitEl = hitRef {
                    var cur: AXUIElement? = hitEl
                    for depth in 0..<10 {
                        guard let el = cur else { break }
                        var hPid: pid_t = 0
                        AXUIElementGetPid(el, &hPid)
                        if allowSelfPid || hPid != selfPid {
                            let hRes = Self.inspectElementOffMain(el, pid: hPid, tAxMs: tAxMs, timeout: axTimeout)
                            if depth == 0 { hitRoleForLog = hRes.role }
                            if hRes.editable {
                                res = hRes
                                matchedByHitTest = true
                                break
                            }
                            if hRes.role == "AXWindow" || hRes.role == "AXApplication" {
                                break
                            }
                        }
                        var pRef: CFTypeRef?
                        if AXUIElementCopyAttributeValue(el, kAXParentAttribute as CFString, &pRef) == .success,
                           let pRef, CFGetTypeID(pRef) == AXUIElementGetTypeID() {
                            cur = (pRef as! AXUIElement)
                        } else {
                            break
                        }
                    }
                }
            }

            // Lazily activate Chromium/Electron accessibility trees once per PID on initial miss
            // so the staggered follow-up burst (+55/+160/+320/+520 ms) can see editable DOM nodes.
            var didEnableManualAx = false
            if !res.editable && shouldTryManualAx {
                let appElem = AXUIElementCreateApplication(fallbackPid)
                AXUIElementSetMessagingTimeout(appElem, 0.05)
                let setRC = AXUIElementSetAttributeValue(appElem, "AXManualAccessibility" as CFString, kCFBooleanTrue)
                if setRC == .success || setRC == .attributeUnsupported || setRC == .cannotComplete {
                    didEnableManualAx = true
                }
            }

            Task { @MainActor [weak self] in
                guard let self else { return }
                if didEnableManualAx {
                    self.manualAxEnabledPIDs.insert(fallbackPid)
                }
                let silenced = self.keyboard?.silenceOnExternalKeyboard == true
                    && self.bridge?.hasExternalHardwareKeyboard == true
                switch self.doubleTapChecks.decision(gen, startedIn: fallbackPid,
                                                     front: NSWorkspace.shared.frontmostApplication?.processIdentifier,
                                                     target: res.pid, silenced: silenced,
                                                     mayRecheck: mayRecheck && res.editable) {
                case .drop: return
                case .recheck:
                    self.evaluateDoubleTapShowAsync(at: clickLoc, allowSelfPid: allowSelfPid,
                                                    isFollowup: true, mayRecheck: false)
                    return
                case .accept: break
                }
                guard let kbd = self.keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else {
                    self.pendingDoubleTapUpCheck = false
                    self.cancelDoubleTapBurst()
                    return
                }
                guard res.editable else {
                    if isFollowup || self.debugLogging {
                        opdKbdPerfLog(String(
                            format: "[kbd-focus] dbltap miss editable=0 pid=%d role=%@ hit=%@ pt=(%.0f,%.0f)",
                            res.pid, res.role.isEmpty ? "none" : res.role,
                            hitRoleForLog.isEmpty ? "none" : hitRoleForLog,
                            clickLoc.x, clickLoc.y
                        ))
                    }
                    return
                }
                let focusedAppKit: NSRect = (!res.focusedFrameTopLeft.isEmpty && primaryMaxY > 0)
                    ? opdQuartzToAppKitRect(res.focusedFrameTopLeft, primaryScreenMaxY: primaryMaxY)
                    : .zero
                let inRect = matchedByHitTest || opdPointMatchesFocusedInput(clickPoint: clickLoc, focusedFrame: focusedAppKit, tolerance: 40.0)
                guard inRect else {
                    // Do NOT clear pendingDoubleTapUpCheck on the initial mouseDown probe:
                    // AXFocusedUIElement may still point to the previous field until mouseUp!
                    if isFollowup {
                        opdKbdPerfLog(String(
                            format: "[kbd-focus] dbltap miss outside role=%@ pt=(%.0f,%.0f) rect=(%.0f,%.0f,%.0f,%.0f)",
                            res.role, clickLoc.x, clickLoc.y,
                            focusedAppKit.minX, focusedAppKit.minY, focusedAppKit.width, focusedAppKit.height
                        ))
                    }
                    return
                }

                self.pendingDoubleTapUpCheck = false
                self.cancelDoubleTapBurst()
                self.currentFocusedHash = res.elemHash
                self.lastFocusedFrameInScreen = focusedAppKit
                self.lastInputContextKind = res.inputContextKind
                self.lastFocusOwner = res.owner

                let ctx = OPDFocusPerfContext(
                    trigger: isFollowup ? "doubleTap_up" : "doubleTap",
                    pid: res.pid,
                    role: res.role,
                    tTapDown: self.lastTapDownTime,
                    tEventStart: t0,
                    tAxFetchMs: res.tAxMs,
                    tEditableMs: res.tEditMs,
                    focusedFrameInScreen: focusedAppKit,
                    inputContextKind: res.inputContextKind
                )
                self.lastAutoShowTime = CACurrentMediaTime()
                kbd.show(animated: true, perfContext: ctx)
                self.noteShown(by: .doubleTap)
            }
        }
    }

    private func scheduleEarlyMouseDownCheck(at loc: NSPoint? = nil) {
        mouseDownCheckWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.isVisible else { return }
            self.lookAtFocus(trigger: "mouseDown", allowHide: false, clickLoc: loc)
        }
        mouseDownCheckWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.006, execute: work)
    }

    private func reevaluateAfterExternalTap(at loc: NSPoint?, allowHide: Bool, dismissedTap: OPDDismissedTap?) {
        guard let kbd = keyboard, kbd.autoPopupEnabled else { return }
        lookAtFocus(trigger: "mouseUp", allowHide: allowHide, tapCheck: .initial, clickLoc: loc, dismissedTap: dismissedTap)
        guard AXIsProcessTrusted(), let front = NSWorkspace.shared.frontmostApplication else { return }
        let pid = front.processIdentifier
        if pid != 0 && pid != ProcessInfo.processInfo.processIdentifier && pid != activePID {
            attachObserver(to: pid)
        }
    }

    func externalKeyboardDisconnected() {
        guard let kbd = keyboard else { return }
        let check = OPDTapFocusCheck.afterDisconnect(autoPopup: kbd.autoPopupEnabled,
                                                    silenceOnExternal: kbd.silenceOnExternalKeyboard,
                                                    isVisible: kbd.isVisible)
        lookAtFocus(trigger: "ext_kbd_off", allowHide: true, tapCheck: check)
    }

    private func scheduleTapFocusCheck(_ check: OPDTapFocusCheck, generation: UInt64, frontPID: pid_t?,
                                       dismissedTap: OPDDismissedTap?) {
        tapFollowupWork?.cancel()
        let tap = lastTapDownTime
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.evalGeneration == generation, self.lastTapDownTime == tap,
                  let kbd = self.keyboard, kbd.autoPopupEnabled,
                  OPDTapFocusCheck.needsRecheck(isVisible: kbd.isVisible, hidePending: self.hideWork != nil),
                  NSWorkspace.shared.frontmostApplication?.processIdentifier == frontPID,
                  AXIsProcessTrusted() else { return }
            self.lookAtFocus(trigger: check == .retry ? "tap_retry" : "followup", allowHide: false,
                             tapCheck: check, dismissedTap: dismissedTap)
        }
        tapFollowupWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + check.delay, execute: work)
    }

    /// Asks for the focused element of the whole system and decides from it (applyFocus). Every trigger comes here: a
    /// tap, the lift of a finger, a focus notification of the app in front, a switch of the front app, a change of
    /// Secure Event Input and the polling while it is on.
    /// - `allowHide`: false for looks that may only show the keyboard or move it.
    /// - `relayout`: a keyboard that is up takes the layout and place of this look even if the element is unchanged.
    /// - `isPoll`: a look of the polling. It does not cancel a look in flight, and it is dropped when another look begins
    ///   before it ends.
    /// - `looksAgainAfterTyping`: a hide of this look that is given up because the user typed during its debounce looks at
    ///   the focus once more after the typing (scheduleAutoHide); false for that second look.
    private func lookAtFocus(trigger: String, allowHide: Bool, tapCheck: OPDTapFocusCheck? = nil, clickLoc: NSPoint? = nil,
                             relayout: Bool = false, isPoll: Bool = false, looksAgainAfterTyping: Bool = true,
                             readOnlyID: UInt? = nil, dismissedTap: OPDDismissedTap? = nil) {
        guard isStarted else { return }
        if !isPoll { readOnlyGeneration &+= 1 }
        let readOnlyCheck = readOnlyGeneration
        let tStart = CACurrentMediaTime()
        guard AXIsProcessTrusted() else {
            if !isPoll {
                applyFocus(.unavailable, inspection: nil, trigger: trigger, tStart: tStart, allowHide: allowHide, relayout: relayout,
                           looksAgainAfterTyping: looksAgainAfterTyping, readOnlyID: readOnlyID)
            }
            return
        }
        let selfPid = ProcessInfo.processInfo.processIdentifier
        // Accessibility calls into this process would run AppKit off the main thread: over its own windows the
        // system-wide focus is not asked, and Secure Event Input stands in for it, so that a prompt that opens over
        // them still gets the keyboard.
        if NSWorkspace.shared.frontmostApplication?.processIdentifier == selfPid || clickLoc.map({ ownWindowContaining($0) != nil }) == true {
            if !isPoll {
                applyFocus(.unavailable, inspection: nil, trigger: trigger, tStart: tStart, allowHide: false, relayout: relayout,
                           looksAgainAfterTyping: looksAgainAfterTyping, readOnlyID: readOnlyID)
            }
            return
        }
        if !isPoll { evalGeneration &+= 1 }
        let gen = evalGeneration
        let checksTap = tapCheck != nil || readOnlyID != nil
        let frontPID = checksTap ? NSWorkspace.shared.frontmostApplication?.processIdentifier : nil
        let tap = lastTapDownTime
        let sysElem = systemWideElement
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            var focusedRef: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(sysElem, kAXFocusedUIElementAttribute as CFString, &focusedRef)
            let tAxMs = (CACurrentMediaTime() - tAx0) * 1000.0
            var focus = OPDSystemFocus.unknown
            var inspection: OPDAXInspectionResult?
            var note = "(rc=\(rc.rawValue))"
            if rc == .success, let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                let el = focusedRef as! AXUIElement
                var pid: pid_t = 0
                AXUIElementGetPid(el, &pid)
                if pid > 0 && pid != selfPid {
                    let res = Self.inspectElementOffMain(el, pid: pid, tAxMs: tAxMs, timeout: 0.08)
                    let path = Self.processPath(pid)
                    let frame: CGRect? = res.frameKnown && primaryMaxY > 0
                        ? opdQuartzToAppKitRect(res.focusedFrameTopLeft, primaryScreenMaxY: primaryMaxY) : nil
                    focus = .element(OPDFocusElement(
                        owner: path.map(OPDInputOwner.init(path:)),
                        processName: path.map { ($0 as NSString).lastPathComponent } ?? "pid\(pid)",
                        role: res.role, subrole: res.subrole, isEditable: res.editable, kind: res.inputContextKind,
                        frame: frame, identity: res.elemHash))
                    inspection = res
                    note = ""
                } else {
                    note = "(self)"
                }
            }
            let result = focus
            let found = inspection
            let detail = note
            Task { @MainActor [weak self] in
                guard let self, self.evalGeneration == gen else { return }
                if readOnlyID != nil && self.readOnlyGeneration != readOnlyCheck { return }
                if checksTap {
                    guard self.lastTapDownTime == tap,
                          NSWorkspace.shared.frontmostApplication?.processIdentifier == frontPID else { return }
                }
                let takesText = self.applyFocus(result, inspection: found, trigger: trigger, tStart: tStart, allowHide: allowHide,
                                                relayout: relayout, isPoll: isPoll, looksAgainAfterTyping: looksAgainAfterTyping,
                                                readOnlyID: readOnlyID, dismissedTap: dismissedTap, note: detail)
                if let next = tapCheck?.next(takesText: takesText, cannotComplete: rc == .cannotComplete),
                   let kbd = self.keyboard,
                   OPDTapFocusCheck.needsRecheck(isVisible: kbd.isVisible, hidePending: self.hideWork != nil) {
                    self.scheduleTapFocusCheck(next, generation: gen, frontPID: frontPID, dismissedTap: dismissedTap)
                }
            }
        }
    }

    /// Turns one look at the focus into showing, hiding or leaving the keyboard, and keeps the focus it found for the
    /// layout and the place of the keyboard. Returns true when something takes text.
    @discardableResult
    private func applyFocus(
        _ focus: OPDSystemFocus,
        inspection: OPDAXInspectionResult?,
        trigger: String,
        tStart: CFTimeInterval,
        allowHide: Bool,
        relayout: Bool = false,
        isPoll: Bool = false,
        looksAgainAfterTyping: Bool = true,
        readOnlyID: UInt? = nil,
        dismissedTap: OPDDismissedTap? = nil,
        note: String = ""
    ) -> Bool {
        guard let kbd = keyboard else { return false }
        // The holder counts only when the system-wide focus cannot be asked (.unavailable); it is read for the log too.
        let secure = Self.currentSecureHolder()
        if let readOnlyID {
            guard !secure.isOn, kbd.isVisible, kbd.autoPopupEnabled,
                  OPDKeyboardFocusPolicy.readOnlyAreaID(focus) == readOnlyID else { return false }
        }
        let verdict = OPDKeyboardFocusPolicy.verdict(focus, secure: secure)
        var element: OPDFocusElement?
        if case .element(let found) = focus { element = found }
        // A keyboard shown by hand or with a double tap, or put away by hand, stays so until the focused element changes.
        if let dismissedTap, !secure.isOn, kbd.autoPopupEnabled, !kbd.isVisible,
           !(kbd.silenceOnExternalKeyboard && (bridge?.hasExternalHardwareKeyboard ?? false)),
           manualDismissal.containsRetap(focus, at: dismissedTap.point, tolerance: dismissedTap.tolerance) {
            endManualDismiss()
        }
        var held = manualShow.isActive
        var suppressed = manualDismissal.isActive
        if let element {
            held = manualShow.observe(element.identity)
            suppressed = manualDismissal.observeDismissedField(element)
        }
        let isSilenced = kbd.silenceOnExternalKeyboard && (bridge?.hasExternalHardwareKeyboard ?? false)
        if isSilenced { cancelPendingDebounces() }
        let mayHide = allowHide && !held
        let isTyping = kbd.isTypingRecently
        let action = OPDKeyboardFocusPolicy.action(
            for: verdict, autoPopup: kbd.autoPopupEnabled, isSilenced: isSilenced, isSuppressed: suppressed,
            isTyping: isTyping, mayHide: mayHide)
        logDecision(trigger: trigger, focus: focus, note: note, secure: secure, verdict: verdict, held: held,
                    suppressed: suppressed, mayHide: mayHide, action: action, isPoll: isPoll)

        switch verdict {
        case .focused(let kind):
            let identity = element?.identity ?? 0
            lastFocusOwner = element.map { $0.owner ?? .app } ?? secure.owner
            lastInputContextKind = kind
            lastFocusedFrameInScreen = element.flatMap { $0.hasArea ? $0.frame : nil } ?? .zero
            if identity != currentFocusedHash || relayout && kbd.isVisible {
                currentFocusedHash = identity
                onFocusedElementChanged?(kind)
            }
            if case .show = action {
                if element == nil, !kbd.isVisible { openedBySecureInput = true }
                let ctx = OPDFocusPerfContext(
                    trigger: trigger,
                    pid: inspection?.pid ?? 0,
                    role: inspection?.role ?? "SecureEventInput",
                    tTapDown: lastTapDownTime,
                    tEventStart: tStart,
                    tAxFetchMs: inspection?.tAxMs ?? 0,
                    tEditableMs: inspection?.tEditMs ?? 0,
                    focusedFrameInScreen: lastFocusedFrameInScreen,
                    inputContextKind: kind
                )
                triggerImmediateAutoShow(perfContext: ctx)
            } else {
                kbd.refreshPlacement()
            }
            return true
        case .notFocused:
            lastFocusedFrameInScreen = .zero
            lastInputContextKind = .normal
            lastFocusOwner = nil
            let dropsPrompt = OPDKeyboardFocusPolicy.dropsPromptLayout(
                verdict, isPoll: isPoll, isVisible: kbd.isVisible, layout: kbd.contextKind, isLifted: kbd.isLiftedClearOfPrompt)
            if action == .hide || relayout && kbd.isVisible || dropsPrompt {
                currentFocusedHash = 0
                openedBySecureInput = false
                onFocusedElementChanged?(.normal)
            }
            if action == .hide {
                scheduleAutoHide(looksAgainAfterTyping: looksAgainAfterTyping, readOnly: readOnlyID != nil)
            } else if looksAgainAfterTyping, isTyping, mayHide, hideWork == nil,
                      kbd.isVisible, kbd.autoPopupEnabled, !isSilenced, !suppressed, !secure.isOn,
                      let id = OPDKeyboardFocusPolicy.readOnlyAreaID(focus) {
                scheduleTypingRetry(readOnlyID: id)
            }
            return false
        case .unknown:
            // Without Accessibility, the end of Secure Event Input closes a keyboard that it opened.
            if case .unavailable = focus, !secure.isOn, openedBySecureInput, mayHide, kbd.autoPopupEnabled {
                openedBySecureInput = false
                if kbd.isVisible && currentFocusedHash == 0 { scheduleAutoHide() }
            }
            return false
        }
    }

    /// One line per look at the focus: its trigger, what the system-wide query found, who holds Secure Event Input and
    /// the decision. The polling logs a line only when it differs from the last line logged (OPDPollLog).
    private func logDecision(trigger: String, focus: OPDSystemFocus, note: String, secure: OPDSecureInputHolder,
                             verdict: OPDFocusVerdict, held: Bool, suppressed: Bool, mayHide: Bool, action: OPDKeyboardFocusAction,
                             isPoll: Bool) {
        let holder: String
        if let pid = secure.pid {
            holder = "\(Self.processPath(pid).map { ($0 as NSString).lastPathComponent } ?? "?")(\(pid))"
        } else {
            holder = secure.logDescription
        }
        let detail = "sw=\(focus.logDescription)\(note) holder=\(holder) verdict=\(verdict) manualShow=\(held ? 1 : 0) "
            + "dismissed=\(suppressed ? 1 : 0) mayHide=\(mayHide ? 1 : 0) action=\(action)"
        guard pollLog.shouldLog(detail, isPoll: isPoll) else { return }
        opdKbdPerfLog("[kbd-focus] decide trigger=\(trigger) \(detail)")
    }

    private nonisolated static func inspectElementWithAncestorsOffMain(
        _ element: AXUIElement?,
        pid: pid_t,
        tAxMs: Double,
        timeout: Float,
        maxDepth: Int
    ) -> OPDAXInspectionResult {
        let first = inspectElementOffMain(element, pid: pid, tAxMs: tAxMs, timeout: timeout)
        if first.editable || element == nil || first.role == "AXWindow" || first.role == "AXApplication" {
            return first
        }
        var cur = element
        for _ in 1..<maxDepth {
            guard let el = cur else { break }
            var pRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(el, kAXParentAttribute as CFString, &pRef) == .success,
                  let pRef, CFGetTypeID(pRef) == AXUIElementGetTypeID() else {
                break
            }
            let parent = pRef as! AXUIElement
            var pPid: pid_t = pid
            AXUIElementGetPid(parent, &pPid)
            let pRes = inspectElementOffMain(parent, pid: pPid, tAxMs: tAxMs, timeout: timeout)
            if pRes.editable {
                return pRes
            }
            if pRes.role == "AXWindow" || pRes.role == "AXApplication" {
                break
            }
            cur = parent
        }
        return first
    }

    /// Ultra-fast off-main-thread AX inspection: checks kAXRoleAttribute FIRST (1 single ~0.4ms IPC
    /// for standard AXTextField/AXTextArea instead of 4-6 fallback calls that caused 277ms stalls!).
    private nonisolated static func inspectElementOffMain(_ element: AXUIElement?, pid: pid_t, tAxMs: Double, timeout: Float = 0.025) -> OPDAXInspectionResult {
        guard let element else {
            return OPDAXInspectionResult(editable: false, role: "", pid: pid, elemHash: 0, tAxMs: tAxMs, tEditMs: 0, focusedFrameTopLeft: .zero, inputContextKind: .normal)
        }
        let tEditStart = CACurrentMediaTime()
        AXUIElementSetMessagingTimeout(element, timeout)
        let elemHash = (CFHash(element) &* 31) ^ UInt(bitPattern: Int(pid))

        let role = copyStringAttrStatic(element, attr: kAXRoleAttribute) ?? ""
        var subroleRef: CFTypeRef?
        let subroleStatus = AXUIElementCopyAttributeValue(element, kAXSubroleAttribute as CFString, &subroleRef)
        let subrole = subroleRef as? String ?? ""
        var isEditable = false
        var enabledKnown = false

        if editableRoles.contains(role) || subrole == "AXSearchField" || subrole == "AXSecureTextField" {
            var enabledRef: CFTypeRef?
            let status = AXUIElementCopyAttributeValue(element, kAXEnabledAttribute as CFString, &enabledRef)
            let enabled = (enabledRef as? NSNumber)?.boolValue
            isEditable = status != .success || enabled != false
            // A missing AXEnabled is normal for selectable text. An interrupted query is inconclusive.
            enabledKnown = (status == .success && enabled != nil) || status == .attributeUnsupported || status == .noValue
        } else if !nonEditableControlRoles.contains(role) {
            if let en = copyBoolAttrStatic(element, attr: kAXEnabledAttribute), !en {
                isEditable = false
            } else if copyBoolAttrStatic(element, attr: "AXEditable") == true {
                isEditable = true
            } else if textContainerRoles.contains(role) {
                var settable = DarwinBoolean(false)
                if AXUIElementIsAttributeSettable(element, kAXSelectedTextRangeAttribute as CFString, &settable) == .success,
                   settable.boolValue {
                    var valSettable = DarwinBoolean(false)
                    if AXUIElementIsAttributeSettable(element, kAXValueAttribute as CFString, &valSettable) == .success,
                       valSettable.boolValue {
                        isEditable = true
                    }
                }
            }
        }

        var frameTopLeft = CGRect.zero
        var frameKnown = false
        let owner = processPath(pid).map(OPDInputOwner.init(path:)) ?? .app
        var kind: OPDInputContextKind = .normal
        if isEditable {
            let bundleID = NSRunningApplication(processIdentifier: pid)?.bundleIdentifier?.lowercased() ?? ""
            let terminalBundles: Set<String> = [
                "com.apple.terminal", "com.googlecode.iterm2", "com.mitchellh.ghostty",
                "org.alacritty", "net.kovidgoyal.kitty", "com.github.wez.wezterm",
                "dev.warp.warp-stable", "com.microsoft.vscode", "com.todesktop.230313mzl4w4u92",
                "com.apple.dt.xcode", "dev.zed.zed", "com.sublimetext.4",
            ]
            let messagingBundles: Set<String> = [
                "com.apple.mobilesms", "com.tencent.xinwechat", "com.tinyspeck.slackmacgap",
                "com.hnc.discord", "ru.keepcoder.telegram", "com.apple.mail",
            ]
            if role == "AXSecureTextField" || subrole == "AXSecureTextField" {
                kind = .password
            } else if role == "AXSearchField" || subrole == "AXSearchField" {
                kind = .search
            } else {
                let desc = ((copyStringAttrStatic(element, attr: kAXDescriptionAttribute) ?? "") + " " +
                            (copyStringAttrStatic(element, attr: kAXPlaceholderValueAttribute) ?? "") + " " +
                            (copyStringAttrStatic(element, attr: kAXTitleAttribute) ?? "")).lowercased()
                if desc.contains("url") || desc.contains("address") || desc.contains("地址") || desc.contains("网址") || desc.contains("http") || desc.contains("website") {
                    kind = .url
                } else if desc.contains("email") || desc.contains("e-mail") || desc.contains("邮箱") {
                    kind = .email
                } else if desc.contains("search") || desc.contains("搜索") || desc.contains("查找") {
                    kind = .search
                } else if terminalBundles.contains(bundleID) || role == "AXTextArea" && (desc.contains("terminal") || desc.contains("shell") || desc.contains("editor")) {
                    kind = .terminal
                } else if messagingBundles.contains(bundleID) || desc.contains("message") || desc.contains("发送") || desc.contains("回复") {
                    kind = .messaging
                }
            }
            // Read element position & size for Stage 3 Viewport Avoidance
            var posRef: CFTypeRef?
            var sizeRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(element, kAXPositionAttribute as CFString, &posRef) == .success,
               AXUIElementCopyAttributeValue(element, kAXSizeAttribute as CFString, &sizeRef) == .success,
               let pr = posRef, let sr = sizeRef,
               CFGetTypeID(pr) == AXValueGetTypeID(), CFGetTypeID(sr) == AXValueGetTypeID() {
                var pt = CGPoint.zero
                var sz = CGSize.zero
                if AXValueGetValue(pr as! AXValue, .cgPoint, &pt),
                   AXValueGetValue(sr as! AXValue, .cgSize, &sz) {
                    frameTopLeft = CGRect(origin: pt, size: sz)
                    frameKnown = true
                }
            }
            // Only ask about write access. Do not retrieve any text from the control.
            let hasSubroleInfo = (subroleStatus == .success && subroleRef is String)
                || subroleStatus == .attributeUnsupported || subroleStatus == .noValue
            if OPDKeyboardFocusPolicy.isReadOnlyTextArea(
                role: role, subrole: hasSubroleInfo ? subrole : nil, owner: owner, kind: kind,
                frame: frameKnown ? frameTopLeft : nil, enabledKnown: enabledKnown,
                canSet: { attr in
                    var allowed = DarwinBoolean(false)
                    guard AXUIElementIsAttributeSettable(element, attr as CFString, &allowed) == .success else {
                        return nil
                    }
                    return allowed.boolValue
                },
                noEditFlag: {
                    var flag: CFTypeRef?
                    switch AXUIElementCopyAttributeValue(element, "AXEditable" as CFString, &flag) {
                    case .success: return (flag as? NSNumber)?.boolValue == false
                    case .attributeUnsupported, .noValue: return true
                    default: return false
                    }
                }
            ) {
                isEditable = false
            }
        }

        let tEditMs = (CACurrentMediaTime() - tEditStart) * 1000.0
        return OPDAXInspectionResult(
            editable: isEditable,
            role: role.isEmpty ? subrole : role,
            pid: pid,
            elemHash: elemHash,
            tAxMs: tAxMs,
            tEditMs: tEditMs,
            focusedFrameTopLeft: frameTopLeft,
            inputContextKind: kind,
            frameKnown: frameKnown,
            owner: owner,
            subrole: subrole
        )
    }

    private nonisolated static func copyStringAttrStatic(_ el: AXUIElement, attr: String) -> String? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        return ref as? String
    }

    private nonisolated static func copyBoolAttrStatic(_ el: AXUIElement, attr: String) -> Bool? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        if let n = ref as? NSNumber { return n.boolValue }
        return nil
    }

    /// Zero-delay show once an editable text input is confirmed. A keyboard that is up moves to its place for the
    /// field that has the focus now, such as the lock screen's password field after the desktop's.
    private func triggerImmediateAutoShow(perfContext: OPDFocusPerfContext) {
        hideWork?.cancel()
        hideWork = nil
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        tapFollowupWork?.cancel()
        tapFollowupWork = nil
        guard let kbd = keyboard, kbd.autoPopupEnabled else { return }
        if kbd.silenceOnExternalKeyboard && (bridge?.hasExternalHardwareKeyboard ?? false) { return }
        if kbd.isVisible {
            kbd.refreshPlacement()
            return
        }
        lastAutoShowTime = CACurrentMediaTime()
        kbd.show(animated: true, perfContext: perfContext)
    }

    /// Hides the keyboard after a 160 ms debounce, unless the user showed it by hand in the meantime. When the user typed
    /// in the meantime it looks at the focus once more after the typing (scheduleTypingRetry), unless
    /// `looksAgainAfterTyping` is false.
    private func scheduleAutoHide(looksAgainAfterTyping: Bool = true, readOnly: Bool = false) {
        let generation = readOnlyGeneration
        let tap = lastTapDownTime
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        tapFollowupWork?.cancel()
        tapFollowupWork = nil
        if keyboard?.isVisible == false { return }
        hideWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.hideWork = nil
            guard let kbd = self.keyboard, kbd.autoPopupEnabled else { return }
            if readOnly {
                guard self.readOnlyGeneration == generation, self.lastTapDownTime == tap,
                      kbd.isVisible, !Self.currentSecureHolder().isOn else { return }
            }
            switch OPDKeyboardFocusPolicy.autoHideStep(isTyping: kbd.isTypingRecently, isPinned: self.manualShow.isActive,
                                                       mayLookAgain: looksAgainAfterTyping) {
            case .keep: return
            case .lookAgain:
                self.scheduleTypingRetry()
                return
            case .hide: break
            }
            opdKbdPerfLog("[kbd-focus] autoHide firing activePID=\(self.activePID)")
            kbd.hide(animated: true, manual: false)
        }
        hideWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.16, execute: work) // 160 ms anti-flicker debounce
    }

    /// A hide given up because the user typed: the focus is looked at once more when the typing has been quiet for
    /// OPDKeyboardFocusPolicy.typingQuiet, and that look may hide the keyboard.
    private func scheduleTypingRetry(readOnlyID: UInt? = nil) {
        let generation = readOnlyGeneration
        let tap = lastTapDownTime
        typingRetryWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.typingRetryWork = nil
            if readOnlyID != nil {
                guard self.readOnlyGeneration == generation, self.lastTapDownTime == tap,
                      let kbd = self.keyboard, kbd.isVisible, kbd.autoPopupEnabled else { return }
            }
            self.lookAtFocus(trigger: "typing_quiet", allowHide: true, looksAgainAfterTyping: false, readOnlyID: readOnlyID)
        }
        typingRetryWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + OPDKeyboardFocusPolicy.typingQuiet + 0.05, execute: work)
    }

    /// Hides the keyboard after the end of a text session. The start of the next one cancels it, and a keyboard shown
    /// by hand stays.
    private func scheduleSessionHide(since end: CFTimeInterval) {
        if keyboard?.isVisible == false || manualShow.isActive { return }
        hideWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.hideWork = nil
            guard let kbd = self.keyboard, kbd.autoPopupEnabled, kbd.isVisible, !self.manualShow.isActive else { return }
            switch OPDTextSession.hideStep(isTyping: kbd.isTypingRecently, isSecureInput: IsSecureEventInputEnabled(),
                                           waited: CACurrentMediaTime() - end) {
            case .hide: kbd.hide(animated: true, manual: false)
            case .wait: self.scheduleSessionHide(since: end)
            case .keep: break
            }
        }
        hideWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.16, execute: work)
    }

    private func cancelPendingDebounces() {
        endDismissTap()
        hideWork?.cancel()
        hideWork = nil
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        tapFollowupWork?.cancel()
        tapFollowupWork = nil
        typingRetryWork?.cancel()
        typingRetryWork = nil
        cancelDoubleTapBurst()
        pendingDoubleTapUpCheck = false
        cancelSecureChecks()
    }
}
