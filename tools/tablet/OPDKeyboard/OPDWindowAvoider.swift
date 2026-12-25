// SPDX-License-Identifier: BSD-2-Clause-Patent
// Moves the window that is being typed in out from under the docked keyboard and puts it back when the
// keyboard goes away. Needs Accessibility; without it nothing moves.
//
// All frames are in AppKit screen coordinates (origin at the bottom left).

import AppKit
@preconcurrency import ApplicationServices
import Foundation

struct OPDWindowRef: Equatable, @unchecked Sendable {
    let object: CFTypeRef

    static func == (a: OPDWindowRef, b: OPDWindowRef) -> Bool { CFEqual(a.object, b.object) }
}

struct OPDFocusedField: Sendable {
    let window: OPDWindowRef
    let frame: CGRect
    let canResizeWindow: Bool
}

protocol OPDWindowSystem: Sendable {
    /// The text field that has the keyboard focus, or nil when it is not in a window that can be moved.
    func focusedField() -> OPDFocusedField?
    func frame(of window: OPDWindowRef) -> CGRect?
    func setFrame(_ frame: CGRect, of window: OPDWindowRef)
}

struct OPDWindowAvoidance: Sendable {
    /// A window that stands where this code put it.
    struct Moved: Equatable, Sendable {
        let window: OPDWindowRef
        let original: CGRect
        let applied: CGRect
        let screen: CGRect
    }

    let system: any OPDWindowSystem
    static let margin: CGFloat = 8
    /// A window squeezed below this shows too little to be useful.
    static let minHeight: CGFloat = 200

    /// Where `window` has to be for `field` to be visible above the keyboard; nil when it can stay.
    /// The window moves up as far as needed. When there is no room for that, it takes the space between
    /// the keyboard and the top of the screen.
    static func plan(window: CGRect, field: CGRect, keyboard: CGRect, visible: CGRect, canResize: Bool) -> CGRect? {
        let target = field.intersection(window)
        let floor = keyboard.maxY + margin
        guard !target.isEmpty, target.maxX > keyboard.minX, target.minX < keyboard.maxX, target.minY < floor else { return nil }
        let shift = floor - target.minY
        let room = max(0, visible.maxY - window.maxY)
        if shift <= room { return window.offsetBy(dx: 0, dy: shift) }
        let height = visible.maxY - floor
        if canResize, height >= minHeight, height < window.height {
            return CGRect(x: window.minX, y: floor, width: window.width, height: height)
        }
        return room > 0 ? window.offsetBy(dx: 0, dy: room) : nil
    }

    /// One pass: `keyboard` is nil when the keyboard is away or does not cover windows. Returns the
    /// window that is out of its place afterwards.
    func update(_ moved: Moved?, keyboard: CGRect?, visible: CGRect, screen: CGRect) -> Moved? {
        // After a rotation or a new scale, macOS has placed the windows itself.
        var moved = moved?.screen == screen ? moved : nil
        guard let keyboard else {
            if let moved { restore(moved) }
            return nil
        }
        guard let field = system.focusedField(), field.frame.intersects(screen),
              let current = system.frame(of: field.window) else { return moved }
        if let other = moved, other.window != field.window {
            restore(other)
            moved = nil
        }
        // The user has moved or resized the window: it belongs where it is now.
        if let own = moved, !Self.matches(own.applied, current) { moved = nil }
        guard let target = Self.plan(window: current, field: field.frame, keyboard: keyboard, visible: visible,
                                     canResize: field.canResizeWindow) else { return moved }
        system.setFrame(target, of: field.window)
        // An app may accept only part of the change.
        let applied = system.frame(of: field.window) ?? target
        if Self.matches(applied, current) { return moved }
        return Moved(window: field.window, original: moved?.original ?? current, applied: applied, screen: screen)
    }

    private func restore(_ moved: Moved) {
        guard let current = system.frame(of: moved.window), Self.matches(current, moved.applied) else { return }
        system.setFrame(moved.original, of: moved.window)
    }

    private static func matches(_ a: CGRect, _ b: CGRect) -> Bool {
        abs(a.minX - b.minX) < 2 && abs(a.minY - b.minY) < 2 && abs(a.width - b.width) < 2 && abs(a.height - b.height) < 2
    }
}

/// Windows of other apps through Accessibility. Must not run on the main thread: a busy app answers late.
struct OPDAccessibilityWindows: OPDWindowSystem {
    let primaryScreenMaxY: CGFloat
    private static let timeout: Float = 0.25

    func focusedField() -> OPDFocusedField? {
        let system = AXUIElementCreateSystemWide()
        AXUIElementSetMessagingTimeout(system, Self.timeout)
        guard let element = Self.element(system, kAXFocusedUIElementAttribute) else { return nil }
        var pid: pid_t = 0
        // Accessibility calls to this process would run AppKit code on this thread.
        guard AXUIElementGetPid(element, &pid) == .success, pid != getpid(), Self.takesText(element),
              let frame = Self.frame(element, primaryScreenMaxY),
              var window = Self.element(element, kAXWindowAttribute) else { return nil }
        // A sheet moves with the window it belongs to.
        if Self.value(window, kAXRoleAttribute) as? String == kAXSheetRole, let parent = Self.element(window, kAXParentAttribute) {
            window = parent
        }
        guard Self.value(window, "AXFullScreen") as? Bool != true, Self.isSettable(window, kAXPositionAttribute) else { return nil }
        return OPDFocusedField(window: OPDWindowRef(object: window), frame: frame,
                               canResizeWindow: Self.isSettable(window, kAXSizeAttribute))
    }

    func frame(of window: OPDWindowRef) -> CGRect? {
        Self.frame(window.object as! AXUIElement, primaryScreenMaxY)
    }

    func setFrame(_ frame: CGRect, of window: OPDWindowRef) {
        let element = window.object as! AXUIElement
        AXUIElementSetMessagingTimeout(element, Self.timeout)
        let quartz = opdQuartzToAppKitRect(frame, primaryScreenMaxY: primaryScreenMaxY)
        var origin = quartz.origin
        var size = quartz.size
        let resizes = Self.frame(element, primaryScreenMaxY).map { abs($0.width - size.width) >= 1 || abs($0.height - size.height) >= 1 } ?? false
        if let value = AXValueCreate(.cgPoint, &origin) {
            AXUIElementSetAttributeValue(element, kAXPositionAttribute as CFString, value)
        }
        if resizes, let value = AXValueCreate(.cgSize, &size) {
            AXUIElementSetAttributeValue(element, kAXSizeAttribute as CFString, value)
        }
    }

    /// A focused list or page must not move its window.
    private static func takesText(_ element: AXUIElement) -> Bool {
        let role = value(element, kAXRoleAttribute) as? String ?? ""
        return [kAXTextFieldRole, kAXTextAreaRole, kAXComboBoxRole].contains(role)
            || value(element, "AXEditable") as? Bool == true
            || (isSettable(element, kAXSelectedTextRangeAttribute) && isSettable(element, kAXValueAttribute))
    }

    private static func value(_ element: AXUIElement, _ attribute: String) -> CFTypeRef? {
        AXUIElementSetMessagingTimeout(element, timeout)
        var ref: CFTypeRef?
        return AXUIElementCopyAttributeValue(element, attribute as CFString, &ref) == .success ? ref : nil
    }

    private static func element(_ element: AXUIElement, _ attribute: String) -> AXUIElement? {
        guard let ref = value(element, attribute), CFGetTypeID(ref) == AXUIElementGetTypeID() else { return nil }
        return (ref as! AXUIElement)
    }

    private static func isSettable(_ element: AXUIElement, _ attribute: String) -> Bool {
        var settable = DarwinBoolean(false)
        return AXUIElementIsAttributeSettable(element, attribute as CFString, &settable) == .success && settable.boolValue
    }

    private static func frame(_ element: AXUIElement, _ primaryScreenMaxY: CGFloat) -> CGRect? {
        guard let position = value(element, kAXPositionAttribute), CFGetTypeID(position) == AXValueGetTypeID(),
              let extent = value(element, kAXSizeAttribute), CFGetTypeID(extent) == AXValueGetTypeID() else { return nil }
        var origin = CGPoint.zero
        var size = CGSize.zero
        guard AXValueGetValue(position as! AXValue, .cgPoint, &origin), AXValueGetValue(extent as! AXValue, .cgSize, &size) else { return nil }
        return opdQuartzToAppKitRect(CGRect(origin: origin, size: size), primaryScreenMaxY: primaryScreenMaxY)
    }
}

/// Decides when a pass runs: off the main thread, one at a time, and not under a finger, because a window
/// that moves during a tap receives the lift somewhere else.
@MainActor
final class OPDWindowAvoider {
    /// Used on `queue` only.
    private final class Record: @unchecked Sendable {
        var moved: OPDWindowAvoidance.Moved?
    }

    private let queue = DispatchQueue(label: "org.unixnu.opdkbd.windows", qos: .userInitiated)
    private let record = Record()
    private var keyboardFrame: CGRect?
    private var fingerDown = false
    private var lastLift: TimeInterval = 0
    private var isWorking = false
    private var isRequested = false
    private var retry: DispatchWorkItem?
    private var deadline: TimeInterval = 0

    private static let retryDelay: TimeInterval = 0.1
    /// The touch screen reports a lift before the app has received it.
    private static let liftDelivery: TimeInterval = 0.08
    private static let patience: TimeInterval = 5

    /// The part of the screen the keyboard covers, or nil when windows can have their places back.
    func keyboardChanged(_ frame: CGRect?) {
        guard frame != nil || keyboardFrame != nil else { return }
        keyboardFrame = frame
        request()
    }

    func focusChanged() {
        if keyboardFrame != nil { request() }
    }

    func noteTouchScreenEdge(isDown: Bool) {
        fingerDown = isDown
        if !isDown { lastLift = ProcessInfo.processInfo.systemUptime }
    }

    /// Puts the window back at once: the process may be about to end.
    func stop() {
        retry?.cancel()
        retry = nil
        let isUnfinished = isRequested || isWorking || keyboardFrame != nil
        isRequested = false
        guard isUnfinished else { return }
        keyboardFrame = nil
        if let pass = makePass() { queue.sync(execute: pass) }
    }

    private func request() {
        isRequested = true
        deadline = ProcessInfo.processInfo.systemUptime + Self.patience
        step()
    }

    private func step() {
        retry?.cancel()
        retry = nil
        guard isRequested, !isWorking else { return }
        let now = ProcessInfo.processInfo.systemUptime
        if fingerDown || now - lastLift < Self.liftDelivery || NSEvent.pressedMouseButtons != 0 {
            if now < deadline {
                let work = DispatchWorkItem { [weak self] in self?.step() }
                retry = work
                DispatchQueue.main.asyncAfter(deadline: .now() + Self.retryDelay, execute: work)
                return
            }
            // A window is not left out of its place for a lift that never comes.
            if keyboardFrame != nil {
                isRequested = false
                return
            }
        }
        isRequested = false
        guard let pass = makePass() else { return }
        isWorking = true
        queue.async { [weak self] in
            pass()
            Task { @MainActor [weak self] in
                self?.isWorking = false
                self?.step()
            }
        }
    }

    private func makePass() -> (@Sendable () -> Void)? {
        // The focus is in one of this app's own windows, which it does not move.
        if keyboardFrame != nil, NSWorkspace.shared.frontmostApplication?.processIdentifier == getpid() { return nil }
        guard AXIsProcessTrusted(), let primary = NSScreen.screens.first else { return nil }
        let keyboard = keyboardFrame
        let screen = keyboard.flatMap { frame in NSScreen.screens.first { $0.frame.intersects(frame) } } ?? NSScreen.main ?? primary
        let screenFrame = screen.frame
        let visible = screen.visibleFrame
        let avoidance = OPDWindowAvoidance(system: OPDAccessibilityWindows(primaryScreenMaxY: primary.frame.maxY))
        let record = record
        return {
            record.moved = avoidance.update(record.moved, keyboard: keyboard, visible: visible, screen: screenFrame)
        }
    }
}
