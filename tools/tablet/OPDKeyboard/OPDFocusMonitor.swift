// SPDX-License-Identifier: BSD-2-Clause-Patent
// Layer 1 iPadOS-style Auto-Popup / Auto-Dismiss Focus Monitor powered by
// event-driven AXObserver + NSWorkspace + early mouseDown/mouseUp monitors (ZERO polling!).
//
// The keyboard follows the input focus alone, like a hardware keyboard: the desktop, Spotlight, system
// password prompts, the lock screen and the login window are all handled the same way. Every look at the
// focus goes through OPDKeyboardFocusPolicy (OPDKeyboardFocusCore.swift).
//
// Without Accessibility it asks for nothing and the keyboard can still be shown by hand. Password
// prompts are found through Secure Event Input, and OPDFocusHelper reports text sessions when the
// user has switched it on.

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
    /// Accessibility answered: an element, or that nothing has the focus. False when the query failed.
    var answered = true
    /// The answer is the system-wide focused element, not the focus of one app or a hit test.
    var isSystemWide = false
    /// What the query for the system-wide focused element found, whichever element the answer is.
    var systemWide: OPDSystemWideAnswer = .notAsked
}

@available(macOS 26.0, *)
@MainActor
final class OPDFocusMonitor {
    private weak var keyboard: OPDKeyboardController?
    private weak var bridge: (any OPDKeyboardHID)?

    private var activePID: pid_t = 0
    private var observer: AXObserver?
    private var observedApp: AXUIElement?
    private let systemWideElement: AXUIElement = AXUIElementCreateSystemWide()
    // Stage 1 (P0): Dedicated high-priority serial background queue for all AXUIElement Mach IPC
    // so slow foreground apps (Electron/Safari/etc.) NEVER stall @MainActor / 120 Hz UI rendering!
    private let axQueue = DispatchQueue(label: "org.unixnu.opdtouch.axfocus", qos: .userInteractive)
    private var evalGeneration: UInt64 = 0
    private var lastFocusedPID: pid_t = 0
    private var lastTapScreenLoc: NSPoint?
    private(set) var lastFocusedFrameInScreen: NSRect = .zero
    private(set) var lastInputContextKind: OPDInputContextKind = .normal
    /// The focused field belongs to a password prompt of macOS, whose window does not make room for the keyboard.
    private(set) var lastFocusIsSystemPrompt = false
    /// The pid of loginwindow while its hold of Secure Event Input is stale (OPDKeyboardFocusPolicy.loginwindowHoldIsStale), else 0.
    private var staleHoldPID: pid_t = 0
    /// When the keyboard was last shown by hand (CACurrentMediaTime seconds).
    private var lastManualShowTime: CFTimeInterval = -1000
    var onFocusedElementChanged: ((OPDInputContextKind) -> Void)?

    private var hideWork: DispatchWorkItem?
    private var mouseDownCheckWork: DispatchWorkItem?
    private var tapFollowupWork: DispatchWorkItem?
    private var doubleTapUpWork: DispatchWorkItem?
    private var doubleTapBurstWorks: [DispatchWorkItem] = []
    private var secureCheckWorks: [DispatchWorkItem] = []
    private var secureWatchTimer: Timer?
    private var workspaceObservers: [NSObjectProtocol] = []
    private var textSessionObserver: NSObjectProtocol?
    private var textSessionDismissed: Bool = false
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
    private var doubleTapGeneration: UInt64 = 0

    // Tracks manual dismissal on the current focused element so keyboard doesn't
    // fight the user until focus changes or user explicitly taps back in the field.
    private var currentFocusedHash: UInt = 0
    private var suppressedElementHash: UInt = 0
    // A touch that went down while the keyboard was hidden by hand and the input's frame was unknown
    // (OPDDismissTouchEffect.endIfTap): where and when it went down.
    private var dismissTapDown: (loc: NSPoint, time: CFTimeInterval)?
    // The last press outside the keyboard (mouse-down or touch-down): whether it dragged or scrolled before it lifted.
    // The monitor runs from the press to its lift only.
    private var pressMoved = false
    private var pressMoveMonitor: Any?
    // The last decision logged for the polling of a loginwindow hold, so that an unchanged one is not repeated.
    private var lastPollLog = ""
    private var isStarted: Bool = false

    // Zero-TCC Secure Event Input rising-edge detector (catches SecurityAgent password
    // sheets & NSSecureTextField dialogs automatically even without Accessibility!).
    private var wasSecureInputActive: Bool = false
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
                self?.checkSecureInputTransition(trigger: "activate_secure")
                self?.scheduleSecureInputBurst(trigger: "activate_secure")
                self?.handleFrontAppChanged(pid: pid)
            }
        })
        // SecurityAgent password prompts deactivate the foreground app without activating
        // a normal NSRunningApplication; checking Secure Event Input here catches them with 0 polling!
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
                        self.evaluateSystemFocusedElementAsync(trigger: "deactivate_focus", allowHide: false)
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
                self?.keyboard?.hide(animated: false, manual: false)
            }
        })
        for name in [NSWorkspace.sessionDidBecomeActiveNotification, NSWorkspace.screensDidWakeNotification] {
            workspaceObservers.append(wsnc.addObserver(forName: name, object: nil, queue: .main) { [weak self] note in
                let trigger = note.name == NSWorkspace.screensDidWakeNotification ? "wake" : "session_active"
                MainActor.assumeIsolated { self?.evaluateCurrentFocus(trigger: trigger) }
            })
        }

        // Event-driven click monitors (ZERO polling):
        // 1) leftMouseDown clears manual-dismiss suppression immediately, detects double-tap on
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
            Task { @MainActor [weak self] in
                guard let self else { return }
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
                    // Global mouse monitors stay silent under Secure Event Input (password prompts, the lock screen)
                    // and miss touches that system interfaces such as Notification Center and Mission Control take,
                    // so the lift of the finger stands in for the mouse-up there: it ends a manual dismissal with a
                    // tap and looks at the focus again.
                    self.pressMoved = self.pressMoved || moved
                    self.endPressMonitor()
                    self.finishDismissTap(at: nil, moved: self.pressMoved)
                    let secure = IsSecureEventInputEnabled()
                    if let kbd = self.keyboard, kbd.autoPopupEnabled, secure || kbd.isVisible, !kbd.containsScreenPoint(loc),
                       OPDKeyboardFocusPolicy.looksAgainAfterLift(moved: moved, sinceManualShow: tNow - self.lastManualShowTime) {
                        if secure { self.scheduleSecureInputBurst(trigger: "tap_secure") }
                        self.reevaluateAfterExternalTap(at: loc)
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
                self.finishDismissTap(at: mouseLoc, moved: moved)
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
                guard kbd.autoPopupEnabled,
                      !OPDKeyboardFocusPolicy.manualShowHolds(sinceManualShow: CACurrentMediaTime() - self.lastManualShowTime) else { return }
                self.mouseDownCheckWork?.cancel()
                self.mouseDownCheckWork = nil
                self.scheduleSecureInputBurst(trigger: "tap_secure")
                // Avoid duplicate AX IPC if mouseDown/AXObserver already showed keyboard for this tap
                if kbd.isVisible && (CACurrentMediaTime() - self.lastAutoShowTime) < 0.14 {
                    return
                }
                // A press that dragged or scrolled moved no focus away: it may still show the keyboard for a field
                // that took the focus on release, and it never hides it, as on the touch screen
                // (OPDKeyboardFocusPolicy.looksAgainAfterLift).
                self.reevaluateAfterExternalTap(at: loc, allowHide: !moved)
            }
        }

        wasSecureInputActive = IsSecureEventInputEnabled()
        startSecureInputWatcher()
        // At start only a wish for the helper is applied: its switch leaves it off by itself.
        if keyboard?.textSessionSignalEnabled == true { refreshTextSessionSignal() }
        if let front = NSWorkspace.shared.frontmostApplication {
            handleFrontAppChanged(pid: front.processIdentifier)
        }
        // Started on the lock screen, in the login window or over an open prompt: the focus decides at once.
        evaluateCurrentFocus(trigger: "launch")
        opdKbdPerfLog("[kbd-focus] started trusted=\(isTrusted ? 1 : 0) activePID=\(activePID) secure=\(wasSecureInputActive ? 1 : 0)")
    }

    func stop() {
        guard isStarted else { return }
        isStarted = false
        stopSecureInputWatcher()
        cancelPendingDebounces()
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

    private func endManualDismiss() {
        suppressedElementHash = 0
        textSessionDismissed = false
        endDismissTap()
    }

    private func beginDismissTap(at loc: NSPoint, timestamp: CFTimeInterval) {
        dismissTapDown = (loc, timestamp)
    }

    private func endDismissTap() {
        dismissTapDown = nil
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
    private func finishDismissTap(at loc: NSPoint?, moved: Bool) {
        guard let down = dismissTapDown else { return }
        let tap = opdTouchIsTap(down: down.loc, up: loc ?? down.loc, duration: CACurrentMediaTime() - down.time, movedEvents: moved)
        if tap {
            endManualDismiss()
        } else {
            endDismissTap()
        }
    }

    /// The keyboard was shown by hand: it ends a manual dismissal, and no look at the focus puts it away for
    /// OPDKeyboardFocusPolicy.manualShowGrace.
    func noteManualShow() {
        lastManualShowTime = CACurrentMediaTime()
        endManualDismiss()
        hideWork?.cancel()
        hideWork = nil
    }

    func noteManualDismiss() {
        suppressedElementHash = currentFocusedHash
        textSessionDismissed = true
        openedBySecureInput = false
        cancelPendingDebounces()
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
            isDismissed: textSessionDismissed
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
                self?.checkSecureInputTransition(trigger: trigger)
            }
            secureCheckWorks.append(work)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    private func cancelSecureChecks() {
        for w in secureCheckWorks { w.cancel() }
        secureCheckWorks.removeAll()
    }

    /// Coalesced ultra-low-cost (0.5s, tolerance 0.25s, ~15us, ZERO AX IPC) watcher for
    /// IsSecureEventInputEnabled() transitions. Required because EnableSecureEventInput() blocks
    /// global NSEvent monitors and SecurityAgent XPC password sheets can appear without firing
    /// NSWorkspace.didActivateApplicationNotification.
    private func startSecureInputWatcher() {
        stopSecureInputWatcher()
        let t = Timer(timeInterval: 0.5, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.checkSecureInputTransition(trigger: "secure_watch")
                self?.pollLoginwindowHold()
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

    /// While loginwindow holds Secure Event Input the system-wide focus is looked at with every tick of the watcher
    /// (0.5 s). The hold can outlive the unlock, and nothing else asks the system-wide focus then: no change of Secure
    /// Event Input, and the looks of one app keep what the last system-wide look found. Each look updates whether the
    /// hold is stale and moves or relayouts a keyboard that is up; it never hides one. The polling ends with the hold,
    /// and a session that is not on the console does not poll.
    private func pollLoginwindowHold() {
        guard isStarted, let kbd = keyboard, kbd.autoPopupEnabled, IsSecureEventInputEnabled(), AXIsProcessTrusted(),
              OPDKeyboardRemote.isOnConsole(OPDKeyboardRemote.currentSession),
              Self.currentSecureHolder().isLoginwindow else { return }
        evaluateSystemFocusedElementAsync(trigger: "loginwindow_hold", allowHide: false, isPoll: true)
    }

    /// Who holds Secure Event Input as the focus decisions see it: a stale hold of loginwindow counts as none.
    func secureHolder() -> OPDSecureInputHolder {
        let raw = Self.currentSecureHolder()
        return OPDKeyboardFocusPolicy.effectiveHolder(raw, isStale: isStaleHold(raw))
    }

    private func isStaleHold(_ raw: OPDSecureInputHolder) -> Bool {
        staleHoldPID != 0 && raw.isLoginwindow && raw.pid == staleHoldPID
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

    /// Looks at the focus now, through Accessibility when it is granted and through Secure Event Input otherwise.
    func evaluateCurrentFocus(trigger: String) {
        guard isStarted, let kbd = keyboard, kbd.autoPopupEnabled else { return }
        if AXIsProcessTrusted() {
            evaluateSystemFocusedElementAsync(trigger: trigger, allowHide: true)
        } else {
            applyFocus(.unavailable, field: nil, systemWide: .notAsked, trigger: trigger, tStart: CACurrentMediaTime(), allowHide: true)
        }
    }

    /// Secure Event Input goes on when a password field takes the focus (any app, SecurityAgent, the lock screen,
    /// the login window) and off when it loses it. Each change is a focus change, and the focus decides.
    private func checkSecureInputTransition(trigger: String) {
        let nowSecure = IsSecureEventInputEnabled()
        let prev = wasSecureInputActive
        wasSecureInputActive = nowSecure
        guard prev != nowSecure else { return }
        staleHoldPID = 0
        if nowSecure {
            // A password prompt of macOS gets the password layout and its place at once, also on a keyboard that is
            // already up, so that a one-shot Shift is cleared. An app's Secure Event Input waits for Accessibility.
            if Self.currentSecureHolder().isSystemPrompt { onFocusedElementChanged?(.password) }
            cancelSecureChecks()
        }
        evaluateCurrentFocus(trigger: nowSecure ? trigger : "\(trigger)_off")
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
        let myPID = ProcessInfo.processInfo.processIdentifier
        if pid == 0 || pid == myPID { return }

        guard let kbd = keyboard, kbd.autoPopupEnabled else {
            detachObserver()
            return
        }
        guard AXIsProcessTrusted() else {
            detachObserver()
            return
        }

        let switched = (pid != activePID)
        if switched {
            suppressedElementHash = 0
        }

        // Fast path: query focused element FIRST so keyboard pops immediately
        // instead of waiting behind synchronous AXObserverAddNotification Mach IPCs.
        let foundEditable = evaluateFocusedElement(for: pid, trigger: "activate", allowHide: true)

        if switched {
            attachObserver(to: pid)
        }

        // If app activation raced ahead of the click landing in the text field,
        // perform one short 40 ms follow-up check so popup never stalls.
        if !foundEditable && !kbd.isVisible {
            scheduleShortFollowupCheck()
        }
    }

    private func attachObserver(to pid: pid_t) {
        detachObserver()
        activePID = pid
        var obs: AXObserver?
        let refcon = Unmanaged.passUnretained(self).toOpaque()
        let err = AXObserverCreate(pid, { _, element, notif, refcon in
            guard let refcon else { return }
            let monitor = Unmanaged<OPDFocusMonitor>.fromOpaque(refcon).takeUnretainedValue()
            let notifName = notif as String
            let elemCopy = element
            // AXObserver source is scheduled on CFRunLoopGetMain(), so invoke directly
            // on the main thread with zero Task deferral hops.
            MainActor.assumeIsolated {
                monitor.handleAXNotification(name: notifName, element: elemCopy)
            }
        }, &obs)

        guard err == .success, let obs else { return }
        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)
        AXObserverAddNotification(obs, appElem, kAXFocusedUIElementChangedNotification as CFString, refcon)
        AXObserverAddNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString, refcon)
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)

        observer = obs
        observedApp = appElem
    }

    private func detachObserver() {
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

    private func handleAXNotification(name: String, element: AXUIElement) {
        guard let kbd = keyboard, kbd.autoPopupEnabled, AXIsProcessTrusted() else { return }
        let t0 = CACurrentMediaTime()
        if name == (kAXFocusedUIElementChangedNotification as String) {
            // If a non-activating overlay (e.g. Spotlight) currently owns keyboard focus,
            // don't let the underlying frontmost app's stale AX notification hide the keyboard.
            let allowHide = (lastFocusedPID == 0 || lastFocusedPID == activePID)
            evaluateElementAsync(element, pid: activePID, trigger: "ax_focus", tStart: t0, allowHide: allowHide)
        } else {
            evaluateFocusedElementAsync(for: activePID, trigger: "ax_win", allowHide: true)
        }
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
        if kbd.containsScreenPoint(loc) {
            doubleTapDetector.reset()
            cancelDoubleTapBurst()
            pendingDoubleTapUpCheck = false
            return
        }
        lastTapDownTime = timestamp
        lastTapScreenLoc = loc
        beginPress()
        if suppressedElementHash != 0 || textSessionDismissed {
            switch opdDismissTouchEffect(touchDown: loc, focusedFrame: lastFocusedFrameInScreen) {
            case .end: endManualDismiss()
            case .keep: endDismissTap()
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
            cancelDoubleTapBurst()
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
        hideWork?.cancel()
        hideWork = nil
        suppressedElementHash = 0
        lastFocusedPID = ProcessInfo.processInfo.processIdentifier
        lastFocusedFrameInScreen = rectOnScreen
        lastInputContextKind = .normal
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
    }

    private func evaluateDoubleTapShowAsync(at clickLoc: NSPoint, allowSelfPid: Bool, isFollowup: Bool) {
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
                tEditableMs: 0.0
            )
            lastAutoShowTime = now
            kbd.show(animated: true, perfContext: ctx)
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

        doubleTapGeneration &+= 1
        let gen = doubleTapGeneration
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

            // Fallback: when switching focus between fields or apps (e.g. WebKit/Electron/Notes/
            // System Settings), kAXFocusedUIElementAttribute can lag behind or still report the
            // PREVIOUS field. Hit-test the exact element under the user's finger (walking up to
            // 10 parent elements to step out of deeply nested DOM/SwiftUI leaves).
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
                guard self.doubleTapGeneration == gen else { return }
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
                self.hideWork?.cancel()
                self.hideWork = nil
                self.suppressedElementHash = 0
                self.currentFocusedHash = res.elemHash
                self.lastFocusedPID = res.pid
                self.lastFocusedFrameInScreen = focusedAppKit
                self.lastInputContextKind = res.inputContextKind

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
            }
        }
    }

    private func scheduleEarlyMouseDownCheck(at loc: NSPoint? = nil) {
        mouseDownCheckWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.isVisible else { return }
            guard AXIsProcessTrusted() else { return }
            self.evaluateSystemFocusedElementAsync(trigger: "mouseDown", allowHide: false, clickLoc: loc)
        }
        mouseDownCheckWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.006, execute: work)
    }

    private func reevaluateAfterExternalTap(at loc: NSPoint? = nil, allowHide: Bool = true) {
        guard let kbd = keyboard, kbd.autoPopupEnabled, AXIsProcessTrusted() else { return }
        evaluateSystemFocusedElementAsync(trigger: "mouseUp", allowHide: allowHide, scheduleFollowupIfMiss: true, clickLoc: loc)
        if let front = NSWorkspace.shared.frontmostApplication {
            let pid = front.processIdentifier
            if pid != 0 && pid != ProcessInfo.processInfo.processIdentifier && pid != activePID {
                attachObserver(to: pid)
            }
        }
    }

    private func scheduleShortFollowupCheck() {
        tapFollowupWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.isVisible else { return }
            guard AXIsProcessTrusted() else { return }
            self.evaluateSystemFocusedElementAsync(trigger: "followup", allowHide: false)
        }
        tapFollowupWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.022, execute: work)
    }

    /// `isPoll`: a look of pollLoginwindowHold. It does not cancel a look in flight, and it is dropped when another
    /// look begins before it ends.
    private func evaluateSystemFocusedElementAsync(trigger: String, allowHide: Bool, scheduleFollowupIfMiss: Bool = false,
                                                   clickLoc: NSPoint? = nil, isPoll: Bool = false) {
        let selfPid = ProcessInfo.processInfo.processIdentifier
        // Accessibility calls into this process would run AppKit off the main thread, so its own windows are
        // judged by Secure Event Input alone: a prompt that opens over them still gets the keyboard.
        if NSWorkspace.shared.frontmostApplication?.processIdentifier == selfPid || clickLoc.map({ ownWindowContaining($0) != nil }) == true {
            if isPoll { return }
            applyFocus(.unavailable, field: nil, systemWide: .notAsked, trigger: trigger, tStart: CACurrentMediaTime(), allowHide: false)
            return
        }
        if !isPoll { evalGeneration &+= 1 }
        let gen = evalGeneration
        let t0 = CACurrentMediaTime()
        let sysElem = systemWideElement
        let fallbackPid = activePID
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            let axTimeout: Float = 0.08
            var focusedRef: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(sysElem, kAXFocusedUIElementAttribute as CFString, &focusedRef)
            let tAxMs = (CACurrentMediaTime() - tAx0) * 1000.0
            var targetElem: AXUIElement?
            var elemPid: pid_t = fallbackPid
            var isSystemWide = false
            // .noValue: the query worked and nothing has the focus.
            var answered = rc == .success || rc == .noValue
            if rc == .success, let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                let el = focusedRef as! AXUIElement
                AXUIElementGetPid(el, &elemPid)
                guard elemPid != selfPid else {
                    // The system-wide focus is in this process: its windows are judged by Secure Event Input alone
                    // (see above), and this look is not used.
                    Task { @MainActor in opdKbdPerfLog("[kbd-focus] decide trigger=\(trigger) sw=self ignored") }
                    return
                }
                targetElem = el
                isSystemWide = true
            } else if fallbackPid != 0 && fallbackPid != selfPid {
                let appElem = AXUIElementCreateApplication(fallbackPid)
                AXUIElementSetMessagingTimeout(appElem, 0.04)
                var f2: CFTypeRef?
                let rc2 = AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &f2)
                answered = answered || rc2 == .success || rc2 == .noValue
                if rc2 == .success, let f2, CFGetTypeID(f2) == AXUIElementGetTypeID() {
                    targetElem = (f2 as! AXUIElement)
                    elemPid = fallbackPid
                }
            }
            var res = Self.inspectElementOffMain(targetElem, pid: elemPid, tAxMs: tAxMs, timeout: axTimeout)
            res.answered = answered
            res.isSystemWide = isSystemWide
            let systemWide: OPDSystemWideAnswer
            if isSystemWide {
                let path = Self.processPath(elemPid)
                let frame = res.focusedFrameTopLeft
                systemWide = .element(OPDSystemWideElement(
                    owner: path.map(OPDInputOwner.init(path:)),
                    processName: path.map { ($0 as NSString).lastPathComponent } ?? "pid\(elemPid)",
                    role: res.role, subrole: res.subrole,
                    isInputWithArea: res.editable && res.frameKnown && frame.width >= 1 && frame.height >= 1))
            } else {
                systemWide = .nothing
            }
            // Fallback hit-test under clickLoc for non-activating overlays (e.g. Spotlight, XPC sheets)
            // whose focused element is not exposed via the previous app's activePID.
            if !res.editable, let pt = clickLoc, primaryMaxY > 0 {
                let qx = Float(pt.x)
                let qy = Float(primaryMaxY - pt.y)
                var hitRef: AXUIElement?
                if AXUIElementCopyElementAtPosition(sysElem, qx, qy, &hitRef) == .success, let hitEl = hitRef {
                    var cur: AXUIElement? = hitEl
                    for _ in 0..<5 {
                        guard let el = cur else { break }
                        var hPid: pid_t = 0
                        AXUIElementGetPid(el, &hPid)
                        if hPid != selfPid {
                            let hRes = Self.inspectElementOffMain(el, pid: hPid, tAxMs: tAxMs, timeout: axTimeout)
                            if hRes.editable {
                                res = hRes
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
            res.systemWide = systemWide
            Task { @MainActor [weak self] in
                guard let self, self.evalGeneration == gen else { return }
                let found = self.applyInspectionResult(res, trigger: trigger, tStart: t0, allowHide: allowHide)
                if scheduleFollowupIfMiss && !found && self.keyboard?.isVisible == false {
                    self.scheduleShortFollowupCheck()
                }
            }
        }
    }

    private func evaluateFocusedElement(for pid: pid_t, trigger: String, allowHide: Bool) -> Bool {
        evaluateFocusedElementAsync(for: pid, trigger: trigger, allowHide: allowHide)
        return false
    }

    private func evaluateFocusedElementAsync(for pid: pid_t, trigger: String, allowHide: Bool) {
        evalGeneration &+= 1
        let gen = evalGeneration
        let t0 = CACurrentMediaTime()
        let selfPid = ProcessInfo.processInfo.processIdentifier
        guard pid != 0 && pid != selfPid else { return }
        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            let appElem = AXUIElementCreateApplication(pid)
            AXUIElementSetMessagingTimeout(appElem, 0.025)
            var focusedRef: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &focusedRef)
            let tAxMs = (CACurrentMediaTime() - tAx0) * 1000.0
            var targetElem: AXUIElement?
            if rc == .success, let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                targetElem = (focusedRef as! AXUIElement)
            }
            var res = Self.inspectElementOffMain(targetElem, pid: pid, tAxMs: tAxMs)
            res.answered = rc == .success || rc == .noValue
            Task { @MainActor [weak self] in
                guard let self, self.evalGeneration == gen else { return }
                _ = self.applyInspectionResult(res, trigger: trigger, tStart: t0, allowHide: allowHide)
            }
        }
    }

    private func evaluateElementAsync(_ element: AXUIElement, pid: pid_t, trigger: String, tStart: CFTimeInterval, allowHide: Bool) {
        evalGeneration &+= 1
        let gen = evalGeneration
        axQueue.async { [weak self] in
            let res = Self.inspectElementOffMain(element, pid: pid, tAxMs: 0.0)
            Task { @MainActor [weak self] in
                guard let self, self.evalGeneration == gen else { return }
                _ = self.applyInspectionResult(res, trigger: trigger, tStart: tStart, allowHide: allowHide)
            }
        }
    }

    @discardableResult
    private func applyInspectionResult(
        _ res: OPDAXInspectionResult,
        trigger: String,
        tStart: CFTimeInterval,
        allowHide: Bool
    ) -> Bool {
        let scope: OPDAXScope = res.isSystemWide ? .system(res.owner, pid: res.pid) : .app
        let ax: OPDAXFocus
        if res.editable {
            ax = .field(res.inputContextKind, owner: res.owner, frame: res.frameKnown ? res.focusedFrameTopLeft : nil, scope: scope)
        } else {
            ax = res.answered ? .noText(scope) : .failed
        }
        return applyFocus(ax, field: res.editable ? res : nil, systemWide: res.systemWide, trigger: trigger, tStart: tStart, allowHide: allowHide)
    }

    /// Turns one look at the focus into showing, hiding or leaving the keyboard. Returns true when something takes text.
    @discardableResult
    private func applyFocus(
        _ ax: OPDAXFocus,
        field: OPDAXInspectionResult?,
        systemWide: OPDSystemWideAnswer,
        trigger: String,
        tStart: CFTimeInterval,
        allowHide: Bool
    ) -> Bool {
        guard let kbd = keyboard, kbd.autoPopupEnabled else { return false }
        let isSilenced = kbd.silenceOnExternalKeyboard && (bridge?.hasExternalHardwareKeyboard ?? false)
        if isSilenced { cancelPendingDebounces() }
        let raw = Self.currentSecureHolder()
        let wasStale = isStaleHold(raw)
        let isStale = OPDKeyboardFocusPolicy.loginwindowHoldIsStale(systemWide: systemWide, secure: raw, wasStale: wasStale)
        if isStale != wasStale {
            opdKbdPerfLog("[kbd-focus] loginwindow Secure Event Input hold \(isStale ? "stale" : "live") pid=\(raw.pid ?? 0) trigger=\(trigger)")
        }
        staleHoldPID = isStale ? (raw.pid ?? 0) : 0
        let secure = OPDKeyboardFocusPolicy.effectiveHolder(raw, isStale: isStale)
        let verdict = OPDKeyboardFocusPolicy.verdict(ax: ax, secure: secure)
        let mayHide = allowHide && !OPDKeyboardFocusPolicy.manualShowHolds(sinceManualShow: CACurrentMediaTime() - lastManualShowTime)
        logDecision(trigger: trigger, systemWide: systemWide, raw: raw, isStale: isStale, ax: ax, verdict: verdict, mayHide: mayHide)

        switch verdict {
        case .focused(let kind):
            // A field of an app while a system prompt holds the keys is stale: the prompt has the focus, and the
            // keyboard keeps clear of the prompt's password area instead (OPDFocusPlacement.promptArea).
            let real = field.flatMap { f in
                OPDKeyboardFocusPolicy.fieldServes(owner: f.owner, kind: f.inputContextKind, pid: f.pid, secure: secure) ? f : nil
            }
            let hash = real?.elemHash ?? 0
            lastFocusedPID = real?.pid ?? 0
            lastFocusIsSystemPrompt = real?.owner.isSystemPrompt ?? false
            lastInputContextKind = kind
            if let real, !real.focusedFrameTopLeft.isEmpty, let scr = NSScreen.screens.first ?? NSScreen.main {
                // Convert Quartz top-left AX coordinates -> AppKit bottom-left screen coordinates
                lastFocusedFrameInScreen = opdQuartzToAppKitRect(real.focusedFrameTopLeft, primaryScreenMaxY: scr.frame.maxY)
            } else {
                lastFocusedFrameInScreen = .zero
            }
            if hash != currentFocusedHash {
                if hash != suppressedElementHash {
                    suppressedElementHash = 0
                }
                currentFocusedHash = hash
                onFocusedElementChanged?(kind)
            }
            // Without an element the dismissal lasts until the user touches something.
            let isSuppressed = hash != 0 ? suppressedElementHash == hash : textSessionDismissed
            let action = OPDKeyboardFocusPolicy.action(
                for: verdict, autoPopup: true, isSilenced: isSilenced, isSuppressed: isSuppressed,
                isTyping: kbd.isTypingRecently, mayHide: mayHide)
            if case .show = action {
                if real == nil, !kbd.isVisible { openedBySecureInput = true }
                let ctx = OPDFocusPerfContext(
                    trigger: trigger,
                    pid: real?.pid ?? 0,
                    role: real?.role ?? "SecureEventInput",
                    tTapDown: lastTapDownTime,
                    tEventStart: tStart,
                    tAxFetchMs: real?.tAxMs ?? 0,
                    tEditableMs: real?.tEditMs ?? 0,
                    focusedFrameInScreen: lastFocusedFrameInScreen,
                    inputContextKind: kind
                )
                triggerImmediateAutoShow(perfContext: ctx)
            }
            return true
        case .notFocused:
            lastFocusedPID = 0
            lastFocusedFrameInScreen = .zero
            lastInputContextKind = .normal
            lastFocusIsSystemPrompt = false
            let action = OPDKeyboardFocusPolicy.action(
                for: verdict, autoPopup: true, isSilenced: isSilenced, isSuppressed: false,
                isTyping: kbd.isTypingRecently, mayHide: mayHide)
            if action == .hide {
                currentFocusedHash = 0
                suppressedElementHash = 0
                openedBySecureInput = false
                onFocusedElementChanged?(.normal)
                scheduleAutoHide(decidedUnderSystemPrompt: secure.isSystemPrompt)
            }
            return false
        case .unknown:
            // Without Accessibility, the end of Secure Event Input closes a keyboard that it opened.
            if case .unavailable = ax, !secure.isOn, openedBySecureInput, mayHide {
                openedBySecureInput = false
                if kbd.isVisible && currentFocusedHash == 0 { scheduleAutoHide(decidedUnderSystemPrompt: false) }
            }
            return false
        }
    }

    /// One line per look at the focus: what the system-wide query found and who holds Secure Event Input. The polling
    /// of a loginwindow hold logs a line only when it differs from the last one it logged.
    private func logDecision(trigger: String, systemWide: OPDSystemWideAnswer, raw: OPDSecureInputHolder, isStale: Bool,
                             ax: OPDAXFocus, verdict: OPDFocusVerdict, mayHide: Bool) {
        let holder: String
        switch raw {
        case .none: holder = "none"
        case .unknown: holder = "unknown"
        case .owner(_, let pid): holder = "\(Self.processPath(pid).map { ($0 as NSString).lastPathComponent } ?? "?")(\(pid))"
        }
        let detail = "sw=\(systemWide.logDescription) holder=\(holder) stale=\(isStale ? 1 : 0) ax=\(ax) verdict=\(verdict) mayHide=\(mayHide ? 1 : 0)"
        if trigger == "loginwindow_hold" {
            guard detail != lastPollLog else { return }
            lastPollLog = detail
        }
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
        let subrole = copyStringAttrStatic(element, attr: kAXSubroleAttribute) ?? ""
        var isEditable = false

        if editableRoles.contains(role) || subrole == "AXSearchField" || subrole == "AXSecureTextField" {
            // Fast path: verify not explicitly disabled (1 quick check)
            if let en = copyBoolAttrStatic(element, attr: kAXEnabledAttribute), !en {
                isEditable = false
            } else {
                isEditable = true
            }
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

    /// `decidedUnderSystemPrompt`: the system-wide focus showed that the system prompt holding the keys has no text
    /// input. Any other hide is dropped if a system prompt has taken the keys by the time it fires, and the focus is
    /// looked at again.
    private func scheduleAutoHide(decidedUnderSystemPrompt: Bool) {
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        tapFollowupWork?.cancel()
        tapFollowupWork = nil
        if keyboard?.isVisible == false { return }
        hideWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled else { return }
            if kbd.isTypingRecently { return }
            if OPDKeyboardFocusPolicy.manualShowHolds(sinceManualShow: CACurrentMediaTime() - self.lastManualShowTime) { return }
            guard OPDKeyboardFocusPolicy.hideStillHolds(decidedUnderSystemPrompt: decidedUnderSystemPrompt,
                                                        secureNow: self.secureHolder()) else {
                self.evaluateCurrentFocus(trigger: "hide_prompt")
                return
            }
            opdKbdPerfLog("[kbd-focus] autoHide firing activePID=\(self.activePID) lastFocusedPID=\(self.lastFocusedPID)")
            kbd.hide(animated: true, manual: false)
        }
        hideWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.16, execute: work) // 160 ms anti-flicker debounce
    }

    /// Hides the keyboard after the end of a text session. The start of the next one cancels it, and a keyboard shown
    /// by hand within OPDKeyboardFocusPolicy.manualShowGrace stays.
    private func scheduleSessionHide(since end: CFTimeInterval) {
        if keyboard?.isVisible == false || manualShowHoldsNow() { return }
        hideWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled, kbd.isVisible, !self.manualShowHoldsNow() else { return }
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

    private func manualShowHoldsNow() -> Bool {
        OPDKeyboardFocusPolicy.manualShowHolds(sinceManualShow: CACurrentMediaTime() - lastManualShowTime)
    }

    private func cancelPendingDebounces() {
        hideWork?.cancel()
        hideWork = nil
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        tapFollowupWork?.cancel()
        tapFollowupWork = nil
        cancelDoubleTapBurst()
        pendingDoubleTapUpCheck = false
        cancelSecureChecks()
    }
}
