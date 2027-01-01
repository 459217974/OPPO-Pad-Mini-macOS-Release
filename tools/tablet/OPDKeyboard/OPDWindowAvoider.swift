// SPDX-License-Identifier: BSD-2-Clause-Patent
// Moves the window that is being typed in out from under the docked keyboard and puts it back when the
// keyboard goes away. Needs Accessibility; without it nothing moves.
//
// All frames are in AppKit screen coordinates (origin at the bottom left).

import AppKit
@preconcurrency import ApplicationServices
import Carbon
import Foundation

struct OPDWindowRef: Equatable, @unchecked Sendable {
    let object: CFTypeRef

    static func == (a: OPDWindowRef, b: OPDWindowRef) -> Bool { CFEqual(a.object, b.object) }
}

struct OPDFocusedField: Sendable {
    let window: OPDWindowRef
    let frame: CGRect
    let canResizeWindow: Bool
    var caret: CGRect? = nil
    var singleLine: OPDWindowRef? = nil

    static func insertion(_ range: CFRange) -> Bool {
        range.location >= 0 && range.location < Int.max && range.length == 0
    }

    /// A collapsed range and its visible line can share an edge instead of an origin.
    /// Keep the insertion x, including the trailing edge of a right-aligned line.
    static func alignedInsertion(_ point: CGRect, on row: CGRect) -> CGRect {
        guard point.origin.x.isFinite, point.origin.y.isFinite, point.size.width == 0,
              point.size.height.isFinite, point.size.height > 0,
              row.width.isFinite, row.height.isFinite, row.size.width > 0, row.size.height > 0,
              !row.isInfinite, !row.isNull,
              point.minX >= row.minX, point.minX <= row.maxX,
              abs(point.height - row.height) <= 0.5,
              abs(point.maxY - row.minY) <= 0.5 else { return point }
        return CGRect(x: point.minX, y: row.minY, width: 0, height: row.height)
    }

    static func coversInsertion(_ range: CFRange, at location: Int) -> Bool {
        range.location >= 0 && range.length > 0 && range.length <= Int.max - range.location
            && range.location <= location && location - range.location <= range.length
    }

    /// A collapsed range can have no width, including at the right edge.
    func anchor(in window: CGRect) -> CGRect {
        guard var line = caret, line.origin.x.isFinite, line.origin.y.isFinite,
              line.size.width.isFinite, line.size.height.isFinite, line.size.width >= 0, line.size.height > 0,
              !line.isNull, !line.isInfinite else { return frame }
        let box = frame.intersection(window)
        if line.size.width == 0 {
            guard box.width >= 1, line.minX >= box.minX, line.minX <= box.maxX else { return frame }
            line.origin.x = min(line.minX, box.maxX - 1)
            line.size.width = 1
        }
        return box.contains(line) ? line : frame
    }
}

enum OPDWindowReading: Equatable, Sendable {
    case frame(CGRect)
    /// The window is closed or its app has ended.
    case gone
    /// The app did not answer in time.
    case busy
}

protocol OPDWindowSystem: Sendable {
    var isCurrent: Bool { get }
    /// The text field that has the keyboard focus, or nil when it is not in a window that can be moved.
    func focusedField() -> OPDFocusedField?
    func read(_ window: OPDWindowRef) -> OPDWindowReading
    /// False when the app did not confirm the change. It may still carry it out later.
    func setFrame(_ frame: CGRect, of window: OPDWindowRef) -> Bool
    /// Leaves an app that animates its windows time for the next step.
    func pause()
}

extension OPDWindowSystem {
    var isCurrent: Bool { true }
}

/// Shared only by jobs for the same keyboard, focus and display state.
final class OPDWindowRequest: @unchecked Sendable {
    private let lock = NSLock()
    private var current = true
    private var followsCaret = false
    private var didRetryFocus = false
    private var visibleLine: OPDWindowAvoidance.VisibleLine?

    var trackedLine: OPDWindowAvoidance.VisibleLine? { lock.withLock { visibleLine } }

    func track(_ line: OPDWindowAvoidance.VisibleLine?) {
        lock.withLock { if current { visibleLine = line } }
    }

    var isCurrent: Bool { lock.withLock { current } }
    func cancel() { lock.withLock { current = false } }
    func trackCaret() { lock.withLock { followsCaret = true } }

    /// Retry a busy focus query once per request, even across multiple layout passes.
    func readFocus<T>(pause: () -> Void, _ read: () -> (value: T?, busy: Bool)) -> T? {
        guard isCurrent else { return nil }
        let first = read()
        if !first.busy { return isCurrent ? first.value : nil }
        let retry = lock.withLock {
            guard current, !didRetryFocus else { return false }
            didRetryFocus = true
            return true
        }
        guard retry else { return nil }
        pause()
        guard isCurrent else { return nil }
        let second = read()
        return isCurrent && !second.busy ? second.value : nil
    }

    /// A touch that interrupts a read also needs a fresh pass on release.
    func edge(isDown: Bool, working: Bool) -> Bool {
        lock.withLock {
            if isDown && working {
                current = false
                followsCaret = true
            }
            return !isDown && (followsCaret || visibleLine != nil)
        }
    }
}

struct OPDScreenArea: Equatable, Sendable {
    let id: UInt32
    let frame: CGRect
    let visible: CGRect
}

struct OPDWindowAvoidance: Sendable {
    /// A window that this code took from its place.
    struct Moved: Sendable {
        let window: OPDWindowRef
        let original: CGRect
        /// The screen as it was when the window stood at `original`.
        let originalScreen: OPDScreenArea
        let canResize: Bool
        /// Where the window can stand without the user having moved it: more than one frame while the
        /// app has not confirmed a change.
        var places: [CGRect]
        /// The screen frame that `places` belong to.
        var screenFrame: CGRect

        /// An unconfirmed change can be half done, so the corner and the size are compared on their own.
        func stands(at frame: CGRect) -> Bool {
            places.contains { abs($0.minX - frame.minX) < 2 && abs($0.maxY - frame.maxY) < 2 }
                && places.contains { abs($0.width - frame.width) < 2 && abs($0.height - frame.height) < 2 }
        }
    }

    /// A form can slide under the keyboard without a change of focus or a layout notification.
    struct VisibleLine: Sendable {
        let element: OPDWindowRef
        let size: CGSize
        let window: OPDWindowRef
        let frame: CGRect
        let screen: OPDScreenArea
        let keyboard: CGRect
    }

    struct Outcome: Sendable {
        var visibleLine: VisibleLine?
        /// The windows that are out of their places.
        var moved: [Moved] = []
        /// An app did not answer; another pass is needed.
        var isUnfinished = false
    }

    let system: any OPDWindowSystem
    /// Whether windows get a new size when the display is turned.
    var resizesOnRotation = true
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

    /// One pass: `keyboard` is nil when the keyboard is away or does not cover windows, `screen` is the
    /// one it is on.
    func update(_ moved: [Moved], keyboard: CGRect?, screen: OPDScreenArea, screens: [OPDScreenArea],
                rechecking line: VisibleLine? = nil) -> Outcome {
        var out = Outcome()
        if let line {
            // A lift may uncover a layout change. It never reclaims a window moved by the user.
            guard moved.isEmpty, let keyboard, line.keyboard == keyboard, line.screen == screen,
                  system.isCurrent else { return Outcome(moved: moved) }
            let reading = system.read(line.element)
            if reading == .gone { return out }
            guard case .frame(let rect) = reading, rect.intersects(keyboard) else {
                out.visibleLine = line
                return out
            }
        }
        let known = moved.compactMap { follow($0, screens, &out) }
        guard let keyboard else {
            for record in known { putBack(record, screens, &out) }
            return out
        }
        guard let field = system.focusedField(), field.frame.intersects(screen.frame) else {
            out.moved += known
            out.visibleLine = line
            return out
        }
        if let line {
            guard field.singleLine == line.element, field.window == line.window, field.frame.size == line.size,
                  line.frame.contains(field.frame), field.frame.intersects(keyboard) else { return out }
        }
        for record in known where record.window != field.window { putBack(record, screens, &out) }
        // Its app did not answer above, so the place to return to must not be taken from a new reading.
        if out.moved.contains(where: { $0.window == field.window }) { return out }
        var own = known.first { $0.window == field.window }
        let current: CGRect
        switch system.read(field.window) {
        case .gone:
            return out
        case .busy:
            if let own { out.moved.append(own) }
            out.visibleLine = line
            out.isUnfinished = true
            return out
        case .frame(let frame):
            current = frame
        }
        if let line, current != line.frame { return out }
        // The user has moved or resized the window: it belongs where it is now.
        if own?.stands(at: current) == false { own = nil }
        guard system.isCurrent,
              let target = Self.plan(window: current, field: field.anchor(in: current), keyboard: keyboard,
                                     visible: screen.visible, canResize: field.canResizeWindow) else {
            if let own { out.moved.append(own) }
            if moved.isEmpty, system.isCurrent, let element = field.singleLine,
               current.intersects(keyboard), current.contains(field.frame),
               field.frame.minY >= keyboard.maxY + Self.margin {
                out.visibleLine = VisibleLine(element: element, size: field.frame.size,
                                              window: field.window, frame: current,
                                              screen: screen, keyboard: keyboard)
            }
            return out
        }
        let isConfirmed = system.setFrame(target, of: field.window)
        // An app may accept only part of the change.
        var settled = isConfirmed ? settledFrame(of: field.window, from: current, to: target) : nil
        if line != nil, let observed = settled {
            // An app can constrain a resize. For a translation, another position can be a manual drag.
            let translation = current.size == target.size
            if !system.isCurrent || (translation && !Self.matches(observed, target)) { settled = nil }
        }
        var record = own ?? Moved(window: field.window, original: current, originalScreen: screen,
                                  canResize: field.canResizeWindow, places: [], screenFrame: screen.frame)
        record.places = settled.map { [$0] } ?? [current, target]
        out.moved.append(record)
        // Keep an unconfirmed move for restore. A lift must not retry it on a different window.
        if !isConfirmed, line == nil { out.isUnfinished = true }
        return out
    }

    /// After a rotation or a new scale, macOS and OPDRotationWindowAdapter have placed the windows. Where
    /// they stand then is not the user's choice. Nil when the window needs no more care, or `out` has it.
    private func follow(_ record: Moved, _ screens: [OPDScreenArea], _ out: inout Outcome) -> Moved? {
        // macOS moves the windows of a removed display to another one.
        guard let screen = screens.first(where: { $0.id == record.originalScreen.id }) else { return nil }
        guard record.screenFrame != screen.frame else { return record }
        switch system.read(record.window) {
        case .gone:
            return nil
        case .busy:
            out.moved.append(record)
            out.isUnfinished = true
            return nil
        case .frame(let frame):
            var next = record
            next.places = [frame]
            next.screenFrame = screen.frame
            return next
        }
    }

    private func putBack(_ record: Moved, _ screens: [OPDScreenArea], _ out: inout Outcome) {
        guard let screen = screens.first(where: { $0.id == record.originalScreen.id }) else { return }
        var record = record
        switch system.read(record.window) {
        case .gone:
            return
        case .busy:
            break
        case .frame(let current):
            let home = home(of: record, on: screen)
            // Even a one-point adjustment can leave a caret clear of the keyboard.
            let confirmed = record.places.count == 1 && record.places.first == current
            guard record.stands(at: current), current != home, confirmed || !Self.matches(current, home) else { return }
            guard system.isCurrent else { out.moved.append(record); return }
            if system.setFrame(home, of: record.window) { return }
            if !record.places.contains(home) { record.places.append(home) }
        }
        out.moved.append(record)
        out.isUnfinished = true
    }

    /// The original place, carried over to the present size and orientation of the screen.
    private func home(of record: Moved, on screen: OPDScreenArea) -> CGRect {
        let original = record.original, old = record.originalScreen
        if old.frame == screen.frame { return original }
        let isTurned = (old.frame.width > old.frame.height) != (screen.frame.width > screen.frame.height)
        // The same rule as OPDRotationWindowAdapter, applied to the size the user knows.
        if isTurned, record.canResize, resizesOnRotation,
           let adapted = opdComputeAdaptedWindowFrame(current: original, oldVisible: old.visible, newVisible: screen.visible) {
            return adapted
        }
        let area = screen.visible
        let size = record.canResize
            ? CGSize(width: min(original.width, area.width), height: min(original.height, area.height)) : original.size
        let x = area.minX + original.minX - old.visible.minX
        let top = area.maxY - (old.visible.maxY - original.maxY)
        // The title bar stays reachable when the window is larger than the screen.
        return CGRect(x: max(area.minX, min(x, area.maxX - size.width)),
                      y: min(area.maxY - size.height, max(area.minY, top - size.height)),
                      width: size.width, height: size.height)
    }

    /// The frame once it no longer changes: some apps animate a move or carry it out late.
    private func settledFrame(of window: OPDWindowRef, from start: CGRect, to target: CGRect) -> CGRect? {
        var last: CGRect?
        for _ in 0..<8 {
            guard case .frame(let frame) = system.read(window) else { return nil }
            if Self.matches(frame, target) || (frame == last && !Self.matches(frame, start)) { return frame }
            last = frame
            system.pause()
        }
        return nil
    }

    private static func matches(_ a: CGRect, _ b: CGRect) -> Bool {
        abs(a.minX - b.minX) < 2 && abs(a.minY - b.minY) < 2 && abs(a.width - b.width) < 2 && abs(a.height - b.height) < 2
    }
}

/// Windows of other apps through Accessibility. Must not run on the main thread: a busy app answers late.
struct OPDAccessibilityWindows: OPDWindowSystem {
    let primaryScreenMaxY: CGFloat
    let request: OPDWindowRequest
    var isCurrent: Bool { request.isCurrent }
    private static let timeout: Float = 0.25

    func focusedField() -> OPDFocusedField? {
        guard isCurrent else { return nil }
        let system = AXUIElementCreateSystemWide()
        AXUIElementSetMessagingTimeout(system, Self.timeout)
        let ref: CFTypeRef? = request.readFocus(pause: pause) {
            var value: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(system, kAXFocusedUIElementAttribute as CFString, &value)
            return (rc == .success ? value : nil, rc == .cannotComplete)
        }
        guard let ref, CFGetTypeID(ref) == AXUIElementGetTypeID() else { return nil }
        let element = ref as! AXUIElement
        var pid: pid_t = 0
        // Accessibility calls to this process would run AppKit code on this thread. Only windows of regular apps
        // move: password prompts of macOS (loginwindow, SecurityAgent) are not theirs to lose.
        guard isCurrent, AXUIElementGetPid(element, &pid) == .success, pid != getpid(),
              NSRunningApplication(processIdentifier: pid)?.activationPolicy == .regular else { return nil }
        let role = Self.value(element, kAXRoleAttribute) as? String ?? ""
        guard Self.takesText(element, role: role),
              let frame = Self.frame(element, primaryScreenMaxY),
              var window = Self.element(element, kAXWindowAttribute) else { return nil }
        // A sheet moves with the window it belongs to.
        if Self.value(window, kAXRoleAttribute) as? String == kAXSheetRole, let parent = Self.element(window, kAXParentAttribute) {
            window = parent
        }
        guard Self.value(window, "AXFullScreen") as? Bool != true, Self.isSettable(window, kAXPositionAttribute) else { return nil }
        var field = OPDFocusedField(window: OPDWindowRef(object: window), frame: frame,
                                    canResizeWindow: Self.isSettable(window, kAXSizeAttribute))
        if role == kAXTextFieldRole, isCurrent, !IsSecureEventInputEnabled(), unprotected(element) {
            field.singleLine = OPDWindowRef(object: element)
        }
        if role == kAXTextAreaRole {
            field.caret = insertionRect(element)
            guard isCurrent, let latest = Self.element(system, kAXFocusedUIElementAttribute),
                  CFEqual(element, latest) else { return nil }
        }
        return field
    }

    private func unprotected(_ element: AXUIElement) -> Bool {
        for name in [kAXSubroleAttribute, "AXProtectedContent"] {
            var flag: CFTypeRef?
            switch AXUIElementCopyAttributeValue(element, name as CFString, &flag) {
            case .attributeUnsupported, .noValue: break
            case .success:
                if name == kAXSubroleAttribute {
                    guard let role = flag as? String, role != kAXSecureTextFieldSubrole else { return false }
                } else if flag as? Bool != false { return false }
            default: return false
            }
        }
        return true
    }

    /// Ask only an editable, non-protected text area for the rectangle of
    /// its insertion point. Neither the text nor the range leaves this call.
    private func insertionRect(_ element: AXUIElement) -> CGRect? {
        guard isCurrent, AXIsProcessTrusted(), !IsSecureEventInputEnabled() else { return nil }
        AXUIElementSetMessagingTimeout(element, 0.05)
        defer { AXUIElementSetMessagingTimeout(element, Self.timeout) }
        guard unprotected(element) else { return nil }
        var editable: CFTypeRef?
        switch AXUIElementCopyAttributeValue(element, "AXEditable" as CFString, &editable) {
        case .success: guard editable as? Bool == true else { return nil }
        case .attributeUnsupported, .noValue: guard Self.isSettable(element, kAXValueAttribute) else { return nil }
        default: return nil
        }
        var selected: CFTypeRef?
        var range = CFRange()
        guard isCurrent else { return nil }
        let read = AXUIElementCopyAttributeValue(element, kAXSelectedTextRangeAttribute as CFString, &selected)
        if read == .noValue || read == .cannotComplete { request.trackCaret() }
        guard read == .success, let selected, CFGetTypeID(selected) == AXValueGetTypeID(),
              AXValueGetValue(selected as! AXValue, .cfRange, &range) else { return nil }
        if range.location >= 0, range.length > 0 { request.trackCaret() }
        guard OPDFocusedField.insertion(range), isCurrent, !IsSecureEventInputEnabled() else { return nil }
        var bounds: CFTypeRef?
        var line = CGRect.zero
        let status = AXUIElementCopyParameterizedAttributeValue(element, kAXBoundsForRangeParameterizedAttribute as CFString,
                                                                 selected, &bounds)
        guard status != .parameterizedAttributeUnsupported, status != .attributeUnsupported else { return nil }
        request.trackCaret()
        guard status == .success, let bounds, CFGetTypeID(bounds) == AXValueGetTypeID(),
              AXValueGetValue(bounds as! AXValue, .cgRect, &line) else { return nil }
        if line.width == 0, let row = lineBounds(element, at: range.location) {
            line = OPDFocusedField.alignedInsertion(line, on: row)
        }
        return opdQuartzToAppKitRect(line, primaryScreenMaxY: primaryScreenMaxY)
    }

    private func lineBounds(_ element: AXUIElement, at index: Int) -> CGRect? {
        func parameter(_ name: String, _ argument: CFTypeRef) -> CFTypeRef? {
            guard isCurrent, AXIsProcessTrusted(), !IsSecureEventInputEnabled() else { return nil }
            var result: CFTypeRef?
            guard AXUIElementCopyParameterizedAttributeValue(element, name as CFString, argument, &result) == .success else { return nil }
            return result
        }
        var span = CFRange()
        var bounds = CGRect.zero
        guard let number = parameter(kAXLineForIndexParameterizedAttribute, NSNumber(value: index)),
              CFGetTypeID(number) == CFNumberGetTypeID(), let line = number as? Int, line >= 0,
              let range = parameter(kAXRangeForLineParameterizedAttribute, number),
              CFGetTypeID(range) == AXValueGetTypeID(), AXValueGetValue(range as! AXValue, .cfRange, &span),
              OPDFocusedField.coversInsertion(span, at: index),
              let box = parameter(kAXBoundsForRangeParameterizedAttribute, range),
              CFGetTypeID(box) == AXValueGetTypeID(), AXValueGetValue(box as! AXValue, .cgRect, &bounds) else { return nil }
        return bounds
    }

    func read(_ window: OPDWindowRef) -> OPDWindowReading {
        let element = window.object as! AXUIElement
        AXUIElementSetMessagingTimeout(element, Self.timeout)
        var origin = CGPoint.zero
        var size = CGSize.zero
        for (attribute, type) in [(kAXPositionAttribute, AXValueType.cgPoint), (kAXSizeAttribute, .cgSize)] {
            var ref: CFTypeRef?
            let error = AXUIElementCopyAttributeValue(element, attribute as CFString, &ref)
            if error == .cannotComplete || error == .failure { return Self.hasEnded(element) ? .gone : .busy }
            guard error == .success, let ref, CFGetTypeID(ref) == AXValueGetTypeID() else { return .gone }
            let isRead = type == .cgPoint ? AXValueGetValue(ref as! AXValue, type, &origin) : AXValueGetValue(ref as! AXValue, type, &size)
            guard isRead else { return .gone }
        }
        return .frame(opdQuartzToAppKitRect(CGRect(origin: origin, size: size), primaryScreenMaxY: primaryScreenMaxY))
    }

    func setFrame(_ frame: CGRect, of window: OPDWindowRef) -> Bool {
        let element = window.object as! AXUIElement
        guard case .frame(let current) = read(window) else { return false }
        if let line = request.trackedLine {
            guard line.window == window, line.frame == current, !IsSecureEventInputEnabled() else { return false }
        }
        guard isCurrent, AXIsProcessTrusted() else { return false }
        // With AXEnhancedUserInterface on, Electron and Chrome animate or drop changes made by programs.
        let enhanced = "AXEnhancedUserInterface"
        var app: AXUIElement?
        var pid: pid_t = 0
        if AXUIElementGetPid(element, &pid) == .success {
            let candidate = AXUIElementCreateApplication(pid)
            if Self.value(candidate, enhanced) as? Bool == true, isCurrent {
                app = candidate
                AXUIElementSetAttributeValue(candidate, enhanced as CFString, kCFBooleanFalse)
            }
        }
        defer {
            if let app { AXUIElementSetAttributeValue(app, enhanced as CFString, kCFBooleanTrue) }
        }
        if let line = request.trackedLine {
            // Focus or placement can change while an app handles the window queries.
            guard isCurrent, !IsSecureEventInputEnabled(),
                  let currentField = Self.element(AXUIElementCreateSystemWide(), kAXFocusedUIElementAttribute),
                  CFEqual(currentField, line.element.object), unprotected(currentField),
                  read(window) == .frame(line.frame), !IsSecureEventInputEnabled() else { return false }
        }
        guard isCurrent, AXIsProcessTrusted() else { return false }
        let quartz = opdAppKitToQuartzRect(frame, primaryScreenMaxY: primaryScreenMaxY)
        var origin = quartz.origin
        var size = quartz.size
        if let value = AXValueCreate(.cgPoint, &origin),
           AXUIElementSetAttributeValue(element, kAXPositionAttribute as CFString, value) == .cannotComplete { return false }
        guard isCurrent else { return false }
        if abs(current.width - size.width) >= 1 || abs(current.height - size.height) >= 1, let value = AXValueCreate(.cgSize, &size),
           AXUIElementSetAttributeValue(element, kAXSizeAttribute as CFString, value) == .cannotComplete { return false }
        return true
    }

    func pause() { usleep(50_000) }

    private static func hasEnded(_ element: AXUIElement) -> Bool {
        var pid: pid_t = 0
        return AXUIElementGetPid(element, &pid) == .success && kill(pid, 0) != 0 && errno == ESRCH
    }

    /// A focused list or page must not move its window.
    private static func takesText(_ element: AXUIElement, role: String) -> Bool {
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
        var moved: [OPDWindowAvoidance.Moved] = []
    }

    private let queue = DispatchQueue(label: "org.unixnu.opdkbd.windows", qos: .userInitiated)
    private let record = Record()
    private var active = OPDWindowRequest()
    private var keyboardFrame: CGRect?
    private var fingerDown = false
    private var lastLift: TimeInterval = 0
    private var isWorking = false
    private var isRequested = false
    private var retry: DispatchWorkItem?
    private var deadline: TimeInterval = 0
    private var attemptsLeft = 0
    private var settledAt: TimeInterval = 0
    private var displayID: UInt32?

    private static let retryDelay: TimeInterval = 0.1
    /// The touch screen reports a lift before the app has received it.
    private static let liftDelivery: TimeInterval = 0.08
    private static let lineCheckDelay: TimeInterval = 0.45
    private static let patience: TimeInterval = 5
    /// For an app that does not answer. A window that is still out of its place after the last attempt
    /// gets the next chance when the keyboard comes or goes.
    private static let attempts = 20
    private static let attemptDelay: TimeInterval = 0.5
    /// OPDRotationWindowAdapter waits 0.22 s after the last screen change and then fits the front window.
    private static let screenSettling: TimeInterval = 0.7

    /// The part of the screen the keyboard covers, or nil when windows can have their places back.
    func keyboardChanged(_ frame: CGRect?) {
        guard frame != nil || keyboardFrame != nil else { return }
        keyboardFrame = frame
        request()
    }

    func focusChanged() {
        if keyboardFrame != nil { request() }
    }

    /// The display was turned or has a new scale.
    func screenChanged() {
        settledAt = ProcessInfo.processInfo.systemUptime + Self.screenSettling
        if keyboardFrame != nil || isRequested || isWorking { request() }
    }

    /// Forget the held finger without scheduling a synthetic lift.
    func forgetScreenPress() {
        guard fingerDown else { return }
        fingerDown = false
        // A queued restore still has to return the window to its place.
        guard keyboardFrame != nil else { return }
        active.cancel()
        active = OPDWindowRequest()
        isRequested = false
        retry?.cancel()
        retry = nil
    }

    func noteTouchScreenEdge(isDown: Bool) {
        let changed = fingerDown != isDown
        fingerDown = isDown
        if !isDown { lastLift = ProcessInfo.processInfo.systemUptime }
        if changed, keyboardFrame != nil, active.edge(isDown: isDown, working: isWorking || isRequested) {
            request(rechecking: active.trackedLine)
        }
    }

    /// Puts the window back at once: the process may be about to end.
    func stop() {
        active.cancel()
        active = OPDWindowRequest()
        retry?.cancel()
        retry = nil
        let isUnfinished = isRequested || isWorking || keyboardFrame != nil
        isRequested = false
        guard isUnfinished else { return }
        keyboardFrame = nil
        guard let pass = makePass() else { return }
        attemptsLeft = Self.attempts
        if queue.sync(execute: pass) { tryAgain() }
    }

    private func request(rechecking line: OPDWindowAvoidance.VisibleLine? = nil) {
        active.cancel()
        active = OPDWindowRequest()
        active.track(line)
        if fingerDown && keyboardFrame != nil { active.trackCaret() }
        isRequested = true
        attemptsLeft = line == nil ? Self.attempts : 1
        deadline = ProcessInfo.processInfo.systemUptime + Self.patience
        step()
    }

    private func tryAgain() {
        guard attemptsLeft > 0 else { return }
        attemptsLeft -= 1
        isRequested = true
        deadline = ProcessInfo.processInfo.systemUptime + Self.patience
        step(after: Self.attemptDelay)
    }

    private func step(after delay: TimeInterval) {
        retry?.cancel()
        let work = DispatchWorkItem { [weak self] in self?.step() }
        retry = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    private func step() {
        retry?.cancel()
        retry = nil
        guard isRequested, !isWorking else { return }
        let now = ProcessInfo.processInfo.systemUptime
        if now < settledAt {
            step(after: settledAt - now)
            return
        }
        // Coalesce consecutive keystrokes. The field needs only one check after the burst.
        let checkAt = lastLift + Self.lineCheckDelay
        if active.trackedLine != nil, now < checkAt {
            step(after: checkAt - now)
            return
        }
        if fingerDown || now - lastLift < Self.liftDelivery || NSEvent.pressedMouseButtons != 0 {
            if now < deadline {
                step(after: Self.retryDelay)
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
        let request = active
        queue.async { [weak self] in
            let isUnfinished = pass()
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.isWorking = false
                // A request made during the pass runs at once and brings its own attempts.
                if isUnfinished, request.isCurrent, !self.isRequested { self.tryAgain() } else { self.step() }
            }
        }
    }

    /// The pass returns true when an app did not answer.
    private func makePass() -> (@Sendable () -> Bool)? {
        // The focus is in one of this app's own windows, which it does not move.
        if keyboardFrame != nil, NSWorkspace.shared.frontmostApplication?.processIdentifier == getpid() { return nil }
        guard AXIsProcessTrusted(), let primary = NSScreen.screens.first else { return nil }
        let keyboard = keyboardFrame
        let screens = NSScreen.screens.map(Self.area)
        if let keyboard { displayID = screens.first { $0.frame.intersects(keyboard) }?.id }
        guard let screen = screens.first(where: { $0.id == displayID }) ?? screens.first else { return nil }
        let control = UserDefaults.standard.persistentDomain(forName: "org.unixnu.OPDTouchControl")
        let avoidance = OPDWindowAvoidance(
            system: OPDAccessibilityWindows(primaryScreenMaxY: primary.frame.maxY, request: active),
            resizesOnRotation: control?["AutoResizeWindowOnRotation"] as? Bool ?? true)
        let record = record
        let job = active
        let line = job.trackedLine
        return {
            if line != nil && IsSecureEventInputEnabled() { return false }
            let outcome = avoidance.update(record.moved, keyboard: keyboard, screen: screen, screens: screens,
                                           rechecking: line)
            job.track(outcome.visibleLine)
            record.moved = outcome.moved
            return outcome.isUnfinished
        }
    }

    private static func area(_ screen: NSScreen) -> OPDScreenArea {
        let id = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber
        return OPDScreenArea(id: id?.uint32Value ?? 0, frame: screen.frame, visible: screen.visibleFrame)
    }
}
