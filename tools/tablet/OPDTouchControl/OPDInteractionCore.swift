// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, zero-AppKit geometry & interaction logic shared by:
//   - OPDRotationWindowAdapter (auto-adapt active resizable window after rotation)
//   - OPDFocusMonitor (double-tap focused input area to show virtual keyboard)
//   - Host-side Gate C unit tests (tests/interaction_core_swift_test.swift)

import CoreGraphics
import Foundation

// MARK: - Display Rotation & Coordinate Helpers

public func opdNormalizeRotationDeg(_ deg: Int) -> Int {
    let m = ((deg % 360) + 360) % 360
    switch m {
    case 45..<135:  return 90
    case 135..<225: return 180
    case 225..<315: return 270
    default:        return 0
    }
}

public func opdIsLandscapeRotation(_ deg: Int) -> Bool {
    opdNormalizeRotationDeg(deg) % 180 != 0
}

/// Converts a Quartz global top-left-origin rect to AppKit global bottom-left-origin coordinates.
/// `primaryScreenMaxY` is the height (`frame.maxY`) of the primary display (`NSScreen.screens.first`).
public func opdQuartzToAppKitRect(_ quartzRect: CGRect, primaryScreenMaxY: CGFloat) -> CGRect {
    guard !quartzRect.isNull else { return .zero }
    return CGRect(
        x: quartzRect.origin.x,
        y: primaryScreenMaxY - quartzRect.origin.y - quartzRect.size.height,
        width: quartzRect.size.width,
        height: quartzRect.size.height
    )
}

/// Converts an AppKit global bottom-left-origin rect to Quartz global top-left-origin coordinates.
public func opdAppKitToQuartzRect(_ appKitRect: CGRect, primaryScreenMaxY: CGFloat) -> CGRect {
    guard !appKitRect.isNull else { return .zero }
    return CGRect(
        x: appKitRect.origin.x,
        y: primaryScreenMaxY - appKitRect.origin.y - appKitRect.size.height,
        width: appKitRect.size.width,
        height: appKitRect.size.height
    )
}

// MARK: - Active Window Rotation Adaptation

public func opdIsAdaptableWindow(
    role: String,
    subrole: String,
    isMinimized: Bool,
    isFullScreen: Bool,
    isSizeSettable: Bool
) -> Bool {
    guard isSizeSettable, !isMinimized, !isFullScreen else { return false }
    if !role.isEmpty && role != "AXWindow" { return false }
    if !subrole.isEmpty && subrole != "AXStandardWindow" { return false }
    return true
}

public func opdShouldTriggerRotationAdapt(
    oldDeg: Int,
    newDeg: Int,
    oldVisible: CGRect,
    newVisible: CGRect
) -> Bool {
    guard oldVisible.width >= 200, oldVisible.height >= 200,
          newVisible.width >= 200, newVisible.height >= 200 else {
        return false
    }
    return opdNormalizeRotationDeg(oldDeg) != opdNormalizeRotationDeg(newDeg)
}

/// Computes the adapted frame for a resizable window (in a uniform coordinate space such as AppKit)
/// when the display rotates from `oldVisible` to `newVisible`.
/// Returns `nil` if the window already matches the target within `2 pt` on every edge.
public func opdComputeAdaptedWindowFrame(
    current: CGRect,
    oldVisible: CGRect,
    newVisible: CGRect
) -> CGRect? {
    guard current.width >= 40, current.height >= 40,
          oldVisible.width >= 200, oldVisible.height >= 200,
          newVisible.width >= 200, newVisible.height >= 200 else {
        return nil
    }

    let sameDims = abs(oldVisible.width - newVisible.width) <= 4.0
        && abs(oldVisible.height - newVisible.height) <= 4.0

    let targetW: CGFloat
    let targetH: CGFloat
    let targetX: CGFloat
    let targetY: CGFloat

    if sameDims {
        // Same-orientation rotation (e.g. 90 <-> 270 or 0 <-> 180): keep frame unless out of bounds.
        let tol: CGFloat = 2.0
        let fits = current.minX >= newVisible.minX - tol
            && current.maxX <= newVisible.maxX + tol
            && current.minY >= newVisible.minY - tol
            && current.maxY <= newVisible.maxY + tol
        if fits { return nil }
        targetW = round(min(current.width, newVisible.width))
        targetH = round(min(current.height, newVisible.height))
        targetX = round(min(max(current.minX, newVisible.minX), newVisible.maxX - targetW))
        targetY = round(min(max(current.minY, newVisible.minY), newVisible.maxY - targetH))
    } else {
        let ratioW = min(max(current.width / oldVisible.width, 0.0), 1.5)
        let ratioH = min(max(current.height / oldVisible.height, 0.0), 1.5)
        let nearFullW = ratioW >= 0.90 || current.width >= oldVisible.width - 24.0
        let nearFullH = ratioH >= 0.86 || current.height >= oldVisible.height - 24.0
        let nearFullBoth = (ratioW >= 0.88 && ratioH >= 0.82)
            || (current.width >= oldVisible.width - 24.0 && current.height >= oldVisible.height - 24.0)

        if nearFullBoth {
            targetW = round(newVisible.width)
            targetH = round(newVisible.height)
            targetX = round(newVisible.minX)
            targetY = round(newVisible.minY)
        } else {
            let minW = min(newVisible.width, min(current.width, 360.0))
            let minH = min(newVisible.height, min(current.height, 320.0))

            if nearFullW {
                targetW = round(newVisible.width)
                let scaledH = round(newVisible.height * min(ratioH, 1.0))
                targetH = min(round(newVisible.height), max(scaledH, round(minH)))
            } else if nearFullH {
                targetH = round(newVisible.height)
                let scaledW = round(newVisible.width * min(ratioW, 1.0))
                targetW = min(round(newVisible.width), max(scaledW, round(minW)))
            } else {
                let scaledW = round(newVisible.width * min(ratioW, 1.0))
                let scaledH = round(newVisible.height * min(ratioH, 1.0))
                targetW = min(round(newVisible.width), max(scaledW, round(minW)))
                targetH = min(round(newVisible.height), max(scaledH, round(minH)))
            }

            let oldSlackX = oldVisible.width - current.width
            let oldSlackY = oldVisible.height - current.height
            let relX: CGFloat = oldSlackX > 1.0
                ? min(max((current.minX - oldVisible.minX) / oldSlackX, 0.0), 1.0)
                : 0.5
            let relY: CGFloat = oldSlackY > 1.0
                ? min(max((current.minY - oldVisible.minY) / oldSlackY, 0.0), 1.0)
                : 0.5

            let newSlackX = max(0.0, newVisible.width - targetW)
            let newSlackY = max(0.0, newVisible.height - targetH)
            targetX = round(min(max(newVisible.minX + relX * newSlackX, newVisible.minX), newVisible.maxX - targetW))
            targetY = round(min(max(newVisible.minY + relY * newSlackY, newVisible.minY), newVisible.maxY - targetH))
        }
    }

    let result = CGRect(x: targetX, y: targetY, width: targetW, height: targetH)
    if abs(result.minX - current.minX) < 2.0
        && abs(result.minY - current.minY) < 2.0
        && abs(result.width - current.width) < 2.0
        && abs(result.height - current.height) < 2.0 {
        return nil
    }
    return result
}

/// After attempting to resize a window, an app may enforce a larger `minSize` than requested.
/// Returns a clamped origin (keeping the top-left / visible portion on screen) if `actual`
/// overflows `targetVisible` by more than `2 pt`.
public func opdClampOriginAfterResize(actual: CGRect, targetVisible: CGRect) -> CGPoint? {
    guard actual.width >= 1, actual.height >= 1,
          targetVisible.width >= 1, targetVisible.height >= 1 else {
        return nil
    }
    let clampedX: CGFloat
    if actual.width >= targetVisible.width {
        clampedX = targetVisible.minX
    } else {
        clampedX = min(max(actual.minX, targetVisible.minX), targetVisible.maxX - actual.width)
    }

    let clampedY: CGFloat
    if actual.height >= targetVisible.height {
        // In AppKit coords, maxY is the top edge (title bar); keep top edge pinned at visible maxY.
        clampedY = targetVisible.maxY - actual.height
    } else {
        clampedY = min(max(actual.minY, targetVisible.minY), targetVisible.maxY - actual.height)
    }

    let rx = round(clampedX)
    let ry = round(clampedY)
    if abs(rx - actual.minX) < 2.0 && abs(ry - actual.minY) < 2.0 {
        return nil
    }
    return CGPoint(x: rx, y: ry)
}

// MARK: - Portrait Secondary Window (AXSheet / AXDialog) Overflow Fit

public enum OPDSecondaryWindowKind: Equatable, Sendable {
    /// Attached modal sheet (AppKit `AXSheet`), bound to a parent window and not independently draggable.
    case sheet
    /// Modal or auxiliary dialog (`AXDialog` / `AXSystemDialog`), which may be resizable and/or movable.
    case dialog
}

public struct OPDSecondaryWindowAdjustment: Equatable, Sendable {
    public let targetSecondaryFrame: CGRect?
    public let targetParentFrame: CGRect?

    public init(targetSecondaryFrame: CGRect?, targetParentFrame: CGRect?) {
        self.targetSecondaryFrame = targetSecondaryFrame
        self.targetParentFrame = targetParentFrame
    }
}

/// Classifies an AX element as a secondary modal surface (sheet or dialog) eligible for
/// portrait overflow recovery. Returns `nil` for standard windows, menus, popovers, or minimized/fullscreen windows.
/// An open or save panel that is not attached to a window reports itself as a standard window; only its identifier
/// tells it from a window whose size and place are the user's choice.
public func opdClassifySecondaryWindow(
    role: String,
    subrole: String,
    identifier: String = "",
    isMinimized: Bool,
    isFullScreen: Bool
) -> OPDSecondaryWindowKind? {
    guard !isMinimized, !isFullScreen else { return nil }
    if role == "AXSheet" || subrole == "AXSheet" {
        return .sheet
    }
    if (role.isEmpty || role == "AXWindow")
        && (subrole == "AXDialog" || subrole == "AXSystemDialog") {
        return .dialog
    }
    if role == "AXWindow" && opdIsFilePanel(identifier: identifier) {
        return .dialog
    }
    return nil
}

/// Whether an `AXIdentifier` is the one AppKit gives to `NSOpenPanel` or `NSSavePanel`.
public func opdIsFilePanel(identifier: String) -> Bool {
    identifier == "open-panel" || identifier == "save-panel"
}

/// Enables event-driven secondary-window overflow monitoring only in portrait / narrow-width orientations
/// so landscape desktop usage stays at zero extra AX observer overhead.
public func opdShouldMonitorSecondaryOverflow(
    rotationDeg: Int,
    visibleFrame: CGRect
) -> Bool {
    guard visibleFrame.width >= 200, visibleFrame.height >= 200 else { return false }
    if !opdIsLandscapeRotation(rotationDeg) {
        return true
    }
    return visibleFrame.width < visibleFrame.height
}

/// Computes an adjustment (in uniform AppKit bottom-left coordinates) to bring an overflowing
/// `AXSheet` or `AXDialog` back inside `visibleFrame`.
///
/// Strategy:
///   1. If the secondary window already fits within `visibleFrame` (±2 pt), return `nil`.
///   2. For resizable secondary panels (e.g. an `NSOpenPanel` remembering a wide landscape size
///      such as `1059x448` on an `840x1117` portrait screen), shrink it to fit within
///      `visibleFrame` inset by `margin`.
///   3. For movable dialogs (`secondaryPosSettable == true` and `.dialog`), clamp the dialog's
///      own origin inside `visibleFrame`.
///   4. For non-draggable attached sheets (`.sheet`) or fixed-position dialogs, translate the
///      owning parent window's `AXPosition` (and optionally narrow an oversized resizable parent)
///      so the bound secondary surface shifts back inside `visibleFrame`, while keeping the parent's
///      top edge (title bar) at or below `visibleFrame.maxY`.
///   5. A surface that stays wider than the screen can only be used by dragging it sideways, so while it covers the
///      whole width its horizontal position belongs to the user. Only a gap at one side is closed.
///      `alignLeft` puts its left edge on screen instead, for a panel the user has not had a chance to move yet.
///      The parent keeps its size here: narrowing it would center the sheet on it again and lose that position.
public func opdComputeSecondaryWindowFit(
    secondary: CGRect,
    kind: OPDSecondaryWindowKind,
    secondarySizeSettable: Bool,
    secondaryPosSettable: Bool,
    parent: CGRect?,
    parentSizeSettable: Bool,
    parentPosSettable: Bool,
    visibleFrame: CGRect,
    margin: CGFloat = 8.0,
    alignLeft: Bool = false
) -> OPDSecondaryWindowAdjustment? {
    guard secondary.width >= 40, secondary.height >= 40,
          visibleFrame.width >= 200, visibleFrame.height >= 200 else {
        return nil
    }

    let tol: CGFloat = 2.0
    let fits = secondary.minX >= visibleFrame.minX - tol
        && secondary.maxX <= visibleFrame.maxX + tol
        && secondary.minY >= visibleFrame.minY - tol
        && secondary.maxY <= visibleFrame.maxY + tol
    if fits {
        return nil
    }

    let safeMargin = max(0.0, min(margin, min(visibleFrame.width, visibleFrame.height) * 0.1))
    let maxW = max(160.0, visibleFrame.width - safeMargin * 2.0)
    let maxH = max(160.0, visibleFrame.height - safeMargin * 2.0)

    let newSecW = (secondarySizeSettable && secondary.width > maxW) ? round(maxW) : secondary.width
    let newSecH = (secondarySizeSettable && secondary.height > maxH) ? round(maxH) : secondary.height
    let secSizeChanged = abs(newSecW - secondary.width) >= 2.0 || abs(newSecH - secondary.height) >= 2.0

    // Independent movable dialogs can be shrunk & clamped directly without touching any parent window.
    if kind == .dialog && secondaryPosSettable {
        let clampedX: CGFloat
        if newSecW >= visibleFrame.width {
            clampedX = round(secondary.minX + opdWideSurfaceShift(
                minX: secondary.minX, width: newSecW, visibleFrame: visibleFrame, alignLeft: alignLeft))
        } else {
            let effM = min(safeMargin, (visibleFrame.width - newSecW) * 0.5)
            clampedX = round(min(max(secondary.minX, visibleFrame.minX + effM), visibleFrame.maxX - effM - newSecW))
        }

        let clampedY: CGFloat
        if newSecH >= visibleFrame.height {
            clampedY = round(visibleFrame.maxY - newSecH)
        } else {
            let effM = min(safeMargin, (visibleFrame.height - newSecH) * 0.5)
            clampedY = round(min(max(secondary.minY, visibleFrame.minY + effM), visibleFrame.maxY - effM - newSecH))
        }

        let targetSec = CGRect(x: clampedX, y: clampedY, width: newSecW, height: newSecH)
        let changed = secSizeChanged
            || abs(targetSec.minX - secondary.minX) >= 2.0
            || abs(targetSec.minY - secondary.minY) >= 2.0
        return changed ? OPDSecondaryWindowAdjustment(targetSecondaryFrame: targetSec, targetParentFrame: nil) : nil
    }

    // Attached sheet (or non-movable dialog): predict post-resize bounds anchored horizontally at midX
    // and vertically at top edge (AppKit maxY, where sheets attach to the parent title bar).
    let predSec = CGRect(
        x: round(secondary.midX - newSecW * 0.5),
        y: round(secondary.maxY - newSecH),
        width: newSecW,
        height: newSecH
    )
    let targetSecRect: CGRect? = secSizeChanged ? predSec : nil

    var targetParentRect: CGRect? = nil
    if let parent, parentPosSettable, parent.width >= 40, parent.height >= 40 {
        let dx: CGFloat
        if predSec.width >= visibleFrame.width {
            dx = opdWideSurfaceShift(
                minX: predSec.minX, width: predSec.width, visibleFrame: visibleFrame, alignLeft: alignLeft)
        } else {
            let effMX = min(safeMargin, (visibleFrame.width - predSec.width) * 0.5)
            if predSec.maxX > visibleFrame.maxX + tol {
                dx = (visibleFrame.maxX - effMX) - predSec.maxX
            } else if predSec.minX < visibleFrame.minX - tol {
                dx = (visibleFrame.minX + effMX) - predSec.minX
            } else {
                dx = 0.0
            }
        }

        let dy: CGFloat
        if predSec.height >= visibleFrame.height {
            dy = (predSec.maxY > visibleFrame.maxY + tol || predSec.minY < visibleFrame.minY - tol)
                ? (visibleFrame.maxY - predSec.maxY)
                : 0.0
        } else {
            let effMY = min(safeMargin, (visibleFrame.height - predSec.height) * 0.5)
            if predSec.minY < visibleFrame.minY - tol {
                dy = (visibleFrame.minY + effMY) - predSec.minY
            } else if predSec.maxY > visibleFrame.maxY + tol {
                dy = (visibleFrame.maxY - effMY) - predSec.maxY
            } else {
                dy = 0.0
            }
        }

        let newParentW = (parentSizeSettable && parent.width > visibleFrame.width && predSec.width < visibleFrame.width && abs(dx) >= 2.0)
            ? round(visibleFrame.width)
            : parent.width
        let newParentH = parent.height

        var newParentX = (newParentW < parent.width && abs(newParentW - visibleFrame.width) <= 2.0)
            ? round(visibleFrame.minX)
            : round(parent.minX + dx)
        var newParentY = round(parent.minY + dy)

        // Never push the parent title bar above the menu bar (`visibleFrame.maxY`).
        if newParentY + newParentH > visibleFrame.maxY {
            newParentY = round(visibleFrame.maxY - newParentH)
        }

        // Keep at least a usable horizontal anchor of the parent window on-screen.
        let minVisibleOverlap = min(120.0, newParentW * 0.5)
        let minAllowedX = round(visibleFrame.minX - newParentW + minVisibleOverlap)
        let maxAllowedX = round(visibleFrame.maxX - minVisibleOverlap)
        newParentX = min(max(newParentX, minAllowedX), maxAllowedX)

        let candidateParent = CGRect(x: newParentX, y: newParentY, width: newParentW, height: newParentH)
        let parentChanged = abs(candidateParent.minX - parent.minX) >= 2.0
            || abs(candidateParent.minY - parent.minY) >= 2.0
            || abs(candidateParent.width - parent.width) >= 2.0
            || abs(candidateParent.height - parent.height) >= 2.0
        if parentChanged {
            targetParentRect = candidateParent
        }
    }

    if targetSecRect == nil && targetParentRect == nil {
        return nil
    }
    return OPDSecondaryWindowAdjustment(
        targetSecondaryFrame: targetSecRect,
        targetParentFrame: targetParentRect
    )
}

/// Horizontal shift for a surface at least as wide as `visibleFrame`: zero while it covers the whole width, otherwise
/// the distance that closes the gap at the uncovered side. With `alignLeft` the left edges are matched.
private func opdWideSurfaceShift(minX: CGFloat, width: CGFloat, visibleFrame: CGRect, alignLeft: Bool) -> CGFloat {
    let tol: CGFloat = 2.0
    if alignLeft || minX > visibleFrame.minX + tol {
        return visibleFrame.minX - minX
    }
    let gapRight = visibleFrame.maxX - (minX + width)
    return gapRight > tol ? gapRight : 0.0
}

// MARK: - Attached Sheet Lookup

/// Children examined per window. AppKit appends an attached sheet to the end of `AXChildren`, so the end comes first.
public let opdSheetSearchTail = 32
public let opdSheetSearchHead = 16
/// Children examined in one search over all windows of an app. Every child costs up to two AX round trips.
public let opdSheetSearchBudget = 96

/// Returns the first child that `isSheet` accepts: the last `opdSheetSearchTail` children from the end, then the first
/// `opdSheetSearchHead`. Each examined child takes one from `budget`; the search stops when it is used up.
public func opdFindSheetChild<Element>(
    in children: [Element],
    budget: inout Int,
    isSheet: (Element) -> Bool
) -> Element? {
    let tailStart = max(0, children.count - opdSheetSearchTail)
    let order = [Array((tailStart..<children.count).reversed()), Array(0..<min(tailStart, opdSheetSearchHead))].joined()
    for index in order {
        guard budget > 0 else { return nil }
        budget -= 1
        if isSheet(children[index]) { return children[index] }
    }
    return nil
}

/// Allows one more search when a window event found no sheet or dialog: a remote open/save panel can enter the
/// accessibility tree after the event that announced it. A newer event or `cancel()` makes earlier tickets void.
public struct OPDSecondaryRecheckGate {
    public static let delay: TimeInterval = 0.22
    private var current = 0
    private var available = false

    public init() {}

    /// Starts handling a window event and returns its ticket.
    public mutating func begin() -> Int {
        current += 1
        available = true
        return current
    }

    public mutating func cancel() {
        current += 1
        available = false
    }

    public func isCurrent(_ ticket: Int) -> Bool { ticket == current }

    /// True once per event, and only if the search for that event found nothing.
    public mutating func shouldRecheck(ticket: Int, found: Bool) -> Bool {
        guard isCurrent(ticket), available else { return false }
        available = false
        return !found
    }
}

/// The sheets and dialogs that were already handled, so that only a panel the user could not have moved yet is aligned
/// to the left edge. An app can have several at once (a confirmation on top of a save panel), and the user can switch
/// between them or between apps, so more than the latest one is kept. Not synchronized: use it from one queue.
public final class OPDSeenWindows<Element>: @unchecked Sendable {
    /// Entries kept over all apps. The one used least recently goes first.
    public let limit: Int
    private let isSame: (Element, Element) -> Bool
    private var entries: [(app: Int32, element: Element)] = []

    public init(limit: Int = 64, isSame: @escaping (Element, Element) -> Bool) {
        self.limit = limit
        self.isSame = isSame
    }

    /// Records the window and tells whether it was unknown.
    public func isNew(_ element: Element, app: Int32) -> Bool {
        let known = entries.firstIndex { $0.app == app && isSame($0.element, element) }
        if let known { entries.remove(at: known) }
        entries.append((app, element))
        if entries.count > limit { entries.removeFirst() }
        return known == nil
    }

    /// Handles a search that found no sheet or dialog. An app may show the same panel again later, and then it counts as
    /// new. The app's windows are only forgotten if the recheck found nothing either and every question to the app was
    /// answered: a busy app or a remote panel that is not in the accessibility tree yet does not mean that it is closed.
    public func foundNothing(app: Int32, isRecheck: Bool, complete: Bool) {
        if isRecheck && complete { entries.removeAll { $0.app == app } }
    }

    public func removeAll() { entries.removeAll() }
}

// MARK: - Double-Tap Focused Input Detection

/// Detects double-taps from both native `clickCount >= 2` mouse events and touch-synthesized
/// rapid `clickCount == 1` leftMouseDown pairs (with finger jitter tolerance).
public struct OPDDoubleTapDetector {
    private var lastDownTime: Double = -1.0
    private var lastDownLocation: CGPoint = .zero

    public init() {}

    public mutating func reset() {
        lastDownTime = -1.0
        lastDownLocation = .zero
    }

    public mutating func recordMouseDown(
        timestamp: Double,
        location: CGPoint,
        clickCount: Int,
        maxInterval: Double = 0.45,
        maxDistance: CGFloat = 28.0
    ) -> Bool {
        if clickCount >= 2 {
            reset()
            return clickCount == 2
        }
        let dt = timestamp - lastDownTime
        let dist = hypot(location.x - lastDownLocation.x, location.y - lastDownLocation.y)
        if lastDownTime >= 0.0 && dt >= 0.02 && dt <= maxInterval && dist <= maxDistance {
            reset()
            return true
        }
        lastDownTime = timestamp
        lastDownLocation = location
        return false
    }
}

/// What a touch does to a keyboard the user hid by hand while an input still has focus.
public enum OPDDismissTouchEffect: Equatable {
    /// The touch is away from the input: the keyboard stays hidden. Swiping a list or a page
    /// under a focused search field is such a touch.
    case keep
    /// The touch is on the input: the keyboard may come back at once.
    case end
    /// The input reports no frame: a tap brings the keyboard back when it lifts, a swipe does not.
    case endIfTap
}

public func opdDismissTouchEffect(touchDown: CGPoint, focusedFrame: CGRect, tolerance: CGFloat = 16.0) -> OPDDismissTouchEffect {
    if focusedFrame.isNull || focusedFrame.isEmpty || focusedFrame.width <= 1.0 || focusedFrame.height <= 1.0 {
        return .endIfTap
    }
    return focusedFrame.insetBy(dx: -tolerance, dy: -tolerance).contains(touchDown) ? .end : .keep
}

/// A touch is a tap when nothing was dragged or scrolled, it lifted within `slop` points of where it went down,
/// and it lasted at most `maxDuration` seconds.
public func opdTouchIsTap(
    down: CGPoint, up: CGPoint, duration: TimeInterval, movedEvents: Bool,
    slop: CGFloat = 12.0, maxDuration: TimeInterval = 0.5
) -> Bool {
    !movedEvents && duration <= maxDuration && hypot(up.x - down.x, up.y - down.y) <= slop
}

/// Checks whether a click point lies inside (or within `tolerance` of) the focused input element frame.
/// If the element reports an empty/unknown frame, returns `true` so custom inputs without AX geometry still work.
public func opdPointMatchesFocusedInput(
    clickPoint: CGPoint,
    focusedFrame: CGRect,
    tolerance: CGFloat = 16.0
) -> Bool {
    if focusedFrame.isNull || focusedFrame.isEmpty || focusedFrame.width <= 1.0 || focusedFrame.height <= 1.0 {
        return true
    }
    return focusedFrame.insetBy(dx: -tolerance, dy: -tolerance).contains(clickPoint)
}

/// Runs `opdComputeSecondaryWindowFit` against live windows. An app may enforce a larger minimum size than requested,
/// so both frames are read again after the resize and the position is corrected for the size the window really has.
/// `apply` receives the adjustment and the parent frame it was computed from.
///
/// A surface wider than the screen is resized first and positioned afterwards. If the app refuses the size, the surface
/// is still where the user dragged it when its position is decided. A dialog with a gap on its left goes to the left
/// edge at any size, so it takes the combined step.
public func opdApplySecondaryWindowFit(
    kind: OPDSecondaryWindowKind,
    secondarySizeSettable: Bool,
    secondaryPosSettable: Bool,
    parentSizeSettable: Bool,
    parentPosSettable: Bool,
    visibleFrame: CGRect,
    alignLeft: Bool = false,
    readSecondary: () -> CGRect?,
    readParent: () -> CGRect?,
    apply: (OPDSecondaryWindowAdjustment, CGRect?) -> Void
) -> Bool {
    func fit(resizeSecondary: Bool, resizeParent: Bool) -> Bool {
        guard let secondary = readSecondary() else { return false }
        let parent = readParent()
        guard let adj = opdComputeSecondaryWindowFit(
            secondary: secondary,
            kind: kind,
            secondarySizeSettable: resizeSecondary && secondarySizeSettable,
            secondaryPosSettable: secondaryPosSettable,
            parent: parent,
            parentSizeSettable: resizeParent && parentSizeSettable,
            parentPosSettable: parentPosSettable,
            visibleFrame: visibleFrame,
            alignLeft: alignLeft
        ) else { return false }
        apply(adj, parent)
        return true
    }

    if !alignLeft, secondarySizeSettable, let secondary = readSecondary(),
       secondary.width >= visibleFrame.width, kind == .sheet || secondary.minX <= visibleFrame.minX + 2.0,
       let size = opdComputeSecondaryWindowFit(
           secondary: secondary, kind: kind, secondarySizeSettable: true, secondaryPosSettable: secondaryPosSettable,
           parent: nil, parentSizeSettable: false, parentPosSettable: false, visibleFrame: visibleFrame
       )?.targetSecondaryFrame?.size {
        // The top-left corner is the AX origin; keeping it makes this step a pure resize.
        let resized = CGRect(x: secondary.minX, y: secondary.maxY - size.height, width: size.width, height: size.height)
        apply(OPDSecondaryWindowAdjustment(targetSecondaryFrame: resized, targetParentFrame: nil), readParent())
        if fit(resizeSecondary: false, resizeParent: true) {
            _ = fit(resizeSecondary: false, resizeParent: false)
        }
        return true
    }

    guard fit(resizeSecondary: true, resizeParent: true) else { return false }
    _ = fit(resizeSecondary: false, resizeParent: false)
    return true
}

// MARK: - External Pointer Activity

/// Limits activity pings to one per 120 ms: shorter than the 200 ms GPU activity window they keep open.
public struct OPDInputPingGate {
    public static let interval: TimeInterval = 0.12
    private var last: TimeInterval = -.infinity

    public init() {}

    /// `timestamp` is the event time in seconds since boot. A time before the last ping also counts as due.
    public mutating func shouldSend(at timestamp: TimeInterval) -> Bool {
        if timestamp >= last && timestamp - last < Self.interval { return false }
        last = timestamp
        return true
    }
}

// MARK: - Multi-Display Built-in Selection & Window Placement

public struct OPDDisplayDescriptor: Equatable, Sendable {
    public let id: UInt32
    public let isBuiltin: Bool
    public let isMain: Bool
    public let isInMirrorSet: Bool
    public let rotationDeg: Int
    public let nativeWidth: Int
    public let nativeHeight: Int
    public let frame: CGRect
    public let visibleFrame: CGRect

    public init(
        id: UInt32,
        isBuiltin: Bool,
        isMain: Bool,
        isInMirrorSet: Bool,
        rotationDeg: Int,
        nativeWidth: Int,
        nativeHeight: Int,
        frame: CGRect,
        visibleFrame: CGRect
    ) {
        self.id = id
        self.isBuiltin = isBuiltin
        self.isMain = isMain
        self.isInMirrorSet = isInMirrorSet
        self.rotationDeg = rotationDeg
        self.nativeWidth = nativeWidth
        self.nativeHeight = nativeHeight
        self.frame = frame
        self.visibleFrame = visibleFrame
    }
}

private func opdIsPanelSize(_ width: Int, _ height: Int) -> Bool {
    (width == 1680 && height == 2520) || (width == 2520 && height == 1680)
}

/// The display's size at rotation 0. `modes` are the pixel sizes of all its modes, `current` that of the active one. The
/// active one is not the panel's size at every scale (2.5x renders 1344x2016), but the panel offers 1680x2520 at each.
public func opdNativeDisplaySize(
    modes: [(width: Int, height: Int)],
    current: (width: Int, height: Int),
    rotationDeg: Int
) -> (width: Int, height: Int) {
    let size = modes.first(where: { opdIsPanelSize($0.width, $0.height) }) ?? current
    let rot = opdNormalizeRotationDeg(rotationDeg)
    return rot == 90 || rot == 270 ? (size.height, size.width) : size
}

/// Selects the built-in OPD2515 tablet display even when an external USB-C DP/HDMI monitor
/// becomes the macOS Main Display (`Origin=(0,0)`) or Mirror Master.
public func opdSelectBuiltinDisplay(_ displays: [OPDDisplayDescriptor]) -> OPDDisplayDescriptor? {
    let matchesOpdPanel: (OPDDisplayDescriptor) -> Bool = { opdIsPanelSize($0.nativeWidth, $0.nativeHeight) }
    if let exact = displays.first(where: { $0.isBuiltin && matchesOpdPanel($0) }) {
        return exact
    }
    if let geom = displays.first(where: matchesOpdPanel) {
        return geom
    }
    if let builtin = displays.first(where: { $0.isBuiltin }) {
        return builtin
    }
    if let main = displays.first(where: { $0.isMain }) {
        return main
    }
    return displays.first
}

/// The screens at one moment, in AppKit coordinates. A rotation moves them, so a window frame recorded before it belongs
/// to the layout recorded with it.
public struct OPDScreenLayout: Equatable, Sendable {
    public let builtin: CGRect
    public let others: [CGRect]

    public init(builtin: CGRect, others: [CGRect]) {
        self.builtin = builtin
        self.others = others
    }

    /// Whether the window is on the tablet's own screen: the one it overlaps most. Windows on an external display keep
    /// their size when the tablet turns. Without an external display every window is on the tablet, also one that hangs
    /// over the edge.
    public func isOnBuiltin(_ window: CGRect) -> Bool {
        func overlap(_ screen: CGRect) -> CGFloat {
            let part = window.intersection(screen)
            return part.isNull ? 0 : part.width * part.height
        }
        guard let most = others.map(overlap).max() else { return true }
        let own = overlap(builtin)
        return own > 0 && own >= most
    }
}

/// One window of the front application, in AppKit coordinates.
public struct OPDWindowRecord: Equatable, Sendable {
    public let number: UInt32
    /// Empty without the screen recording permission.
    public let name: String
    public let layer: Int
    public let frame: CGRect

    public init(number: UInt32, name: String, layer: Int, frame: CGRect) {
        self.number = number
        self.name = name
        self.layer = layer
        self.frame = frame
    }
}

/// The front application's windows and the screens just before a rotation.
public struct OPDWindowSnapshot: Equatable, Sendable {
    public let screens: OPDScreenLayout
    public let windows: [OPDWindowRecord]

    public init(screens: OPDScreenLayout, windows: [OPDWindowRecord]) {
        self.screens = screens
        self.windows = windows
    }
}

/// A window frame with the screens it was measured on.
public struct OPDWindowPlace: Equatable, Sendable {
    public let frame: CGRect
    public let screens: OPDScreenLayout

    public init(frame: CGRect, screens: OPDScreenLayout) {
        self.frame = frame
        self.screens = screens
    }

    public var isOnBuiltin: Bool { screens.isOnBuiltin(frame) }
}

/// Where a window was before the rotation, or `live` if the snapshot does not have it.
///
/// The window number identifies it. Without a number, only windows on the same side (tablet or external display) as the
/// live one are candidates, so a window on one screen never gets the place of a window on the other: the one with the
/// same title, else the largest ordinary one, which skips small browser bubbles.
public func opdWindowPlaceBeforeRotation(
    number: UInt32?,
    title: String,
    live: OPDWindowPlace,
    snapshot: OPDWindowSnapshot?
) -> OPDWindowPlace {
    guard let snapshot else { return live }
    func place(_ window: OPDWindowRecord) -> OPDWindowPlace {
        OPDWindowPlace(frame: window.frame, screens: snapshot.screens)
    }
    if let number {
        return snapshot.windows.first { $0.number == number }.map(place) ?? live
    }
    let candidates = snapshot.windows.filter {
        $0.layer == 0 && $0.frame.width >= 100 && $0.frame.height >= 80 && place($0).isOnBuiltin == live.isOnBuiltin
    }
    if !title.isEmpty, let named = candidates.first(where: { $0.name == title }) {
        return place(named)
    }
    return candidates.max { $0.frame.width * $0.frame.height < $1.frame.width * $1.frame.height }.map(place) ?? live
}
