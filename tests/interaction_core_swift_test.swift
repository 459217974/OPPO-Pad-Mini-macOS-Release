// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDInteractionCore.swift:
//   1. Rotation normalization & Quartz <-> AppKit rect conversion
//   2. Adaptable window filtering (resizable, non-minimized, non-fullscreen, standard window)
//   3. Rotation window adaptation geometry (near-full, single-axis full, proportional, same-orientation, min floor)
//   4. Post-resize origin clamping when app enforces a larger minSize
//   5. Double-tap detector (native clickCount == 2, touch-synthesized clickCount == 1, jitter/timeout/triple-tap)
//   6. Focused input hit-testing with tolerance and empty-frame fallback
//   7. Portrait secondary window (AXSheet / AXDialog) classification, monitoring gate, and overflow fit geometry
//   8. Secondary window fit against windows that enforce a larger minimum size than requested
//   9. External pointer ping rate limit
//  10. Panels that stay wider than the screen keep the position the user dragged them to
//  11. Attached sheet lookup order and its limit on accessibility calls
//  12. One recheck per window event, void after a newer event or a cancel
//  13. Which sheets and dialogs count as new

import CoreGraphics
import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func checkRect(_ a: CGRect?, _ b: CGRect, tol: CGFloat = 1.5, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    guard let a else {
        fputs("FAIL [\(file):\(line)]: \(msg) — got nil, expected \(b)\n", stderr)
        failures += 1
        return
    }
    let ok = abs(a.minX - b.minX) <= tol
        && abs(a.minY - b.minY) <= tol
        && abs(a.width - b.width) <= tol
        && abs(a.height - b.height) <= tol
    if !ok {
        fputs("FAIL [\(file):\(line)]: \(msg) — got \(a), expected \(b)\n", stderr)
        failures += 1
    }
}

@main
struct InteractionCoreSwiftTest {
    static func main() {
        testRotationAndCoords()
        testAdaptableWindowFilter()
        testWindowAdaptGeometry()
        testClampOriginAfterResize()
        testDoubleTapDetector()
        testPointMatchesFocusedInput()
        testDismissTouch()
        testPortraitSecondaryWindowFit()
        testSecondaryFitCorrectsForEnforcedMinSize()
        testInputPingGate()
        testWidePanelKeepsUserPosition()
        testWideSheetOnWideParent()
        testSheetLookupOrderAndLimit()
        testSecondaryRecheckGate()
        testSeenWindows()
        testMultiDisplayOrientationAndWindowScoping()
        testWindowPlaceBeforeRotation()

        if failures > 0 {
            fputs("FAILED: interaction_core_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: interaction_core_swift_test (16/16 suites: rotation/coords + AX filter + adapt geometry + clamp + double-tap + hit-test + secondary-sheet fit + min-size correction + ping gate + wide panel + sheet lookup + recheck + seen windows + multi-display + window place 100% GREEN)")
    }

    private static func testRotationAndCoords() {
        check(opdNormalizeRotationDeg(0) == 0, "norm 0")
        check(opdNormalizeRotationDeg(90) == 90, "norm 90")
        check(opdNormalizeRotationDeg(180) == 180, "norm 180")
        check(opdNormalizeRotationDeg(270) == 270, "norm 270")
        check(opdNormalizeRotationDeg(-90) == 270, "norm -90")
        check(opdNormalizeRotationDeg(450) == 90, "norm 450")

        check(!opdIsLandscapeRotation(0), "0 is portrait")
        check(opdIsLandscapeRotation(90), "90 is landscape")
        check(!opdIsLandscapeRotation(180), "180 is portrait")
        check(opdIsLandscapeRotation(270), "270 is landscape")

        let q = CGRect(x: 100, y: 24, width: 1000, height: 700)
        let ak = opdQuartzToAppKitRect(q, primaryScreenMaxY: 840)
        checkRect(ak, CGRect(x: 100, y: 116, width: 1000, height: 700), "quartz -> appkit")
        let back = opdAppKitToQuartzRect(ak, primaryScreenMaxY: 840)
        checkRect(back, q, "appkit -> quartz roundtrip")

        let landVF = CGRect(x: 0, y: 60, width: 1260, height: 756)
        let portVF = CGRect(x: 0, y: 60, width: 840, height: 1176)
        check(opdShouldTriggerRotationAdapt(oldDeg: 270, newDeg: 0, oldVisible: landVF, newVisible: portVF), "270->0 triggers")
        check(!opdShouldTriggerRotationAdapt(oldDeg: 270, newDeg: 270, oldVisible: landVF, newVisible: CGRect(x: 0, y: 50, width: 1008, height: 600)), "same deg scale change ignored")
    }

    private static func testAdaptableWindowFilter() {
        check(opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "standard resizable")
        check(opdIsAdaptableWindow(role: "AXWindow", subrole: "", isMinimized: false, isFullScreen: false, isSizeSettable: true), "empty subrole resizable")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: false), "fixed size rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: true, isFullScreen: false, isSizeSettable: true), "minimized rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: true, isSizeSettable: true), "fullscreen rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXDialog", isMinimized: false, isFullScreen: false, isSizeSettable: true), "dialog rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXFloatingWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "floating rejected")
        check(!opdIsAdaptableWindow(role: "AXSheet", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "sheet rejected")
    }

    private static func testWindowAdaptGeometry() {
        let landVF = CGRect(x: 0, y: 60, width: 1260, height: 756)
        let portVF = CGRect(x: 0, y: 60, width: 840, height: 1176)

        // 1. Near-full window fills new visible frame in both directions
        let nearFullLand = CGRect(x: 8, y: 66, width: 1244, height: 740)
        checkRect(opdComputeAdaptedWindowFrame(current: nearFullLand, oldVisible: landVF, newVisible: portVF), portVF, "near-full land -> port")
        checkRect(opdComputeAdaptedWindowFrame(current: portVF, oldVisible: portVF, newVisible: landVF), landVF, "full port -> land")

        // 2. Same-orientation (90 <-> 270): in-bounds stays nil, out-of-bounds clamps
        let mid = CGRect(x: 200, y: 120, width: 600, height: 500)
        check(opdComputeAdaptedWindowFrame(current: mid, oldVisible: landVF, newVisible: landVF) == nil, "same orient in-bounds unchanged")
        let oob = CGRect(x: 900, y: 120, width: 600, height: 500)
        checkRect(opdComputeAdaptedWindowFrame(current: oob, oldVisible: landVF, newVisible: landVF), CGRect(x: 660, y: 120, width: 600, height: 500), "same orient oob clamped")

        // 3. Single-axis near-full width: stays full width, height scales proportionally
        let wideOnly = CGRect(x: 0, y: 400, width: 1260, height: 378) // ratioH = 0.5
        if let adapted = opdComputeAdaptedWindowFrame(current: wideOnly, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.width - 840) <= 1, "wideOnly stays full width: \(adapted)")
            check(abs(adapted.height - 588) <= 2, "wideOnly scales height to 50%: \(adapted)")
            check(adapted.minX >= portVF.minX && adapted.maxX <= portVF.maxX && adapted.minY >= portVF.minY && adapted.maxY <= portVF.maxY, "wideOnly inside portVF")
        } else {
            check(false, "wideOnly should adapt")
        }

        // 4. Centered non-full window preserves centered alignment and scales cleanly
        let centered = CGRect(x: 315, y: 249, width: 630, height: 378) // 50% x 50%, centered
        if let adapted = opdComputeAdaptedWindowFrame(current: centered, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.width - 420) <= 2 && abs(adapted.height - 588) <= 2, "centered 50% scaled: \(adapted)")
            check(abs(adapted.midX - portVF.midX) <= 2 && abs(adapted.midY - portVF.midY) <= 2, "centered stays centered: \(adapted)")
        } else {
            check(false, "centered should adapt")
        }

        // 5. Left-docked window stays left-docked
        let leftWin = CGRect(x: 0, y: 60, width: 630, height: 756) // 50% x 100%, left
        if let adapted = opdComputeAdaptedWindowFrame(current: leftWin, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.minX - 0) <= 1, "leftWin stays left: \(adapted)")
            check(abs(adapted.height - 1176) <= 1, "leftWin stays full height: \(adapted)")
        } else {
            check(false, "leftWin should adapt")
        }

        // 6. Small window avoids getting crushed below min floor (360x320)
        let smallPort = CGRect(x: 170, y: 400, width: 500, height: 400) // ratioH = 400/1176 = 0.34 -> 257 < 320
        if let adapted = opdComputeAdaptedWindowFrame(current: smallPort, oldVisible: portVF, newVisible: landVF) {
            check(adapted.height >= 320, "small window height floor respected: \(adapted)")
        } else {
            check(false, "smallPort should adapt")
        }
    }

    private static func testClampOriginAfterResize() {
        let vf = CGRect(x: 0, y: 60, width: 672, height: 924)
        // Fits cleanly -> nil
        check(opdClampOriginAfterResize(actual: CGRect(x: 10, y: 100, width: 600, height: 500), targetVisible: vf) == nil, "fits cleanly -> nil")
        // Overflows right edge due to minSize
        if let pt = opdClampOriginAfterResize(actual: CGRect(x: 200, y: 100, width: 600, height: 500), targetVisible: vf) {
            check(abs(pt.x - 72) <= 1 && abs(pt.y - 100) <= 1, "right overflow pushed left: \(pt)")
        } else {
            check(false, "right overflow should clamp")
        }
        // Wider than visible frame -> pin left edge at minX
        if let pt = opdClampOriginAfterResize(actual: CGRect(x: 50, y: 100, width: 720, height: 500), targetVisible: vf) {
            check(abs(pt.x - 0) <= 1, "wider than screen pinned left: \(pt)")
        } else {
            check(false, "wider than screen should clamp")
        }
    }

    private static func testDoubleTapDetector() {
        var det = OPDDoubleTapDetector()
        // Native clickCount == 2
        check(!det.recordMouseDown(timestamp: 1.00, location: CGPoint(x: 100, y: 200), clickCount: 1), "native 1st click")
        check(det.recordMouseDown(timestamp: 1.15, location: CGPoint(x: 102, y: 198), clickCount: 2), "native 2nd click")
        // Triple click does not re-trigger
        check(!det.recordMouseDown(timestamp: 1.28, location: CGPoint(x: 102, y: 198), clickCount: 3), "triple click ignored")

        // Touch-synthesized clickCount == 1 pair within interval & jitter tolerance
        check(!det.recordMouseDown(timestamp: 2.00, location: CGPoint(x: 300, y: 400), clickCount: 1), "touch 1st tap")
        check(det.recordMouseDown(timestamp: 2.22, location: CGPoint(x: 314, y: 412), clickCount: 1), "touch 2nd tap (18.4pt jitter)")
        // Immediate 3rd tap starts a fresh sequence (not another double tap)
        check(!det.recordMouseDown(timestamp: 2.38, location: CGPoint(x: 314, y: 412), clickCount: 1), "touch 3rd tap resets")

        // Too far apart in distance
        det.reset()
        check(!det.recordMouseDown(timestamp: 3.00, location: CGPoint(x: 100, y: 100), clickCount: 1), "far 1st")
        check(!det.recordMouseDown(timestamp: 3.15, location: CGPoint(x: 160, y: 100), clickCount: 1), "far 2nd rejected")

        // Too slow
        det.reset()
        check(!det.recordMouseDown(timestamp: 4.00, location: CGPoint(x: 100, y: 100), clickCount: 1, maxInterval: 0.40), "slow 1st")
        check(!det.recordMouseDown(timestamp: 4.55, location: CGPoint(x: 101, y: 100), clickCount: 1, maxInterval: 0.40), "slow 2nd rejected")

        // Reset cancels pending tap
        det.reset()
        check(!det.recordMouseDown(timestamp: 5.00, location: CGPoint(x: 100, y: 100), clickCount: 1), "reset 1st")
        det.reset()
        check(!det.recordMouseDown(timestamp: 5.10, location: CGPoint(x: 100, y: 100), clickCount: 1), "after reset 2nd")
    }

    private static func testPointMatchesFocusedInput() {
        let box = CGRect(x: 200, y: 600, width: 400, height: 36)
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 350, y: 618), focusedFrame: box), "inside box")
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 190, y: 644), focusedFrame: box, tolerance: 16), "within tolerance")
        check(!opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 50, y: 100), focusedFrame: box, tolerance: 16), "outside box")
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 50, y: 100), focusedFrame: .zero), "empty frame allowed")
    }

    private static func testDismissTouch() {
        // A launcher's search field at the top, its icon grid below.
        let field = CGRect(x: 300, y: 700, width: 400, height: 40)
        check(opdDismissTouchEffect(touchDown: CGPoint(x: 500, y: 300), focusedFrame: field) == .keep, "swipe on the grid keeps the keyboard hidden")
        check(opdDismissTouchEffect(touchDown: CGPoint(x: 500, y: 720), focusedFrame: field) == .end, "tap on the field")
        check(opdDismissTouchEffect(touchDown: CGPoint(x: 290, y: 750), focusedFrame: field) == .end, "tap within tolerance")
        check(opdDismissTouchEffect(touchDown: CGPoint(x: 500, y: 300), focusedFrame: .zero) == .endIfTap, "no frame")
        let p = CGPoint(x: 500, y: 300)
        check(opdTouchIsTap(down: p, up: CGPoint(x: 505, y: 296), duration: 0.12, movedEvents: false), "tap")
        check(!opdTouchIsTap(down: p, up: CGPoint(x: 500, y: 300), duration: 0.12, movedEvents: true), "scrolled in place")
        check(!opdTouchIsTap(down: p, up: CGPoint(x: 260, y: 300), duration: 0.15, movedEvents: false), "flick")
        check(!opdTouchIsTap(down: p, up: p, duration: 0.9, movedEvents: false), "long press")
    }

    private static func testPortraitSecondaryWindowFit() {
        // 1. Secondary window classification
        check(opdClassifySecondaryWindow(role: "AXSheet", subrole: "", isMinimized: false, isFullScreen: false) == .sheet, "AXSheet role")
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXSheet", isMinimized: false, isFullScreen: false) == .sheet, "AXSheet subrole")
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXDialog", isMinimized: false, isFullScreen: false) == .dialog, "AXDialog")
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXSystemDialog", isMinimized: false, isFullScreen: false) == .dialog, "AXSystemDialog")
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false) == nil, "standard ignored")
        for id in ["open-panel", "save-panel"] {
            check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXStandardWindow", identifier: id, isMinimized: false, isFullScreen: false) == .dialog, id)
            check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXStandardWindow", identifier: id, isMinimized: true, isFullScreen: false) == nil, "minimized \(id)")
            check(opdClassifySecondaryWindow(role: "AXSheet", subrole: "", identifier: id, isMinimized: false, isFullScreen: false) == .sheet, "attached \(id)")
        }
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXStandardWindow", identifier: "main", isMinimized: false, isFullScreen: false) == nil, "named standard window ignored")
        check(opdClassifySecondaryWindow(role: "AXSheet", subrole: "", isMinimized: true, isFullScreen: false) == nil, "minimized ignored")
        check(opdClassifySecondaryWindow(role: "AXWindow", subrole: "AXDialog", isMinimized: false, isFullScreen: true) == nil, "fullscreen ignored")

        // 2. Portrait / narrow monitoring gate
        let portVF = CGRect(x: 0, y: 80, width: 840, height: 1117) // Real OPD2515 2.0x HiDPI portrait visibleFrame
        let landVF = CGRect(x: 0, y: 80, width: 1260, height: 700)
        check(opdShouldMonitorSecondaryOverflow(rotationDeg: 0, visibleFrame: portVF), "0 deg portrait monitored")
        check(opdShouldMonitorSecondaryOverflow(rotationDeg: 180, visibleFrame: portVF), "180 deg portrait monitored")
        check(!opdShouldMonitorSecondaryOverflow(rotationDeg: 90, visibleFrame: landVF), "90 deg landscape idle")
        check(!opdShouldMonitorSecondaryOverflow(rotationDeg: 270, visibleFrame: landVF), "270 deg landscape idle")

        // 3. In-bounds sheet in portrait or landscape -> nil (no-op)
        let inBoundsSheet = CGRect(x: 120, y: 400, width: 600, height: 480)
        let centeredParent = CGRect(x: 43, y: 350, width: 754, height: 685)
        check(opdComputeSecondaryWindowFit(
            secondary: inBoundsSheet,
            kind: .sheet,
            secondarySizeSettable: false,
            secondaryPosSettable: false,
            parent: centeredParent,
            parentSizeSettable: true,
            parentPosSettable: true,
            visibleFrame: portVF
        ) == nil, "in-bounds sheet unchanged")

        // 4. Non-draggable System Settings AXSheet overflowing right edge -> shift parent left
        let rightParent = CGRect(x: 160, y: 512, width: 754, height: 685)
        let rightOverflowSheet = CGRect(x: 197, y: 650, width: 680, height: 520) // maxX = 877 > 840
        if let adj = opdComputeSecondaryWindowFit(
            secondary: rightOverflowSheet,
            kind: .sheet,
            secondarySizeSettable: false,
            secondaryPosSettable: false,
            parent: rightParent,
            parentSizeSettable: true,
            parentPosSettable: true,
            visibleFrame: portVF
        ) {
            check(adj.targetSecondaryFrame == nil, "fixed sheet not resized directly")
            if let tp = adj.targetParentFrame {
                let shiftedSheetMaxX = rightOverflowSheet.maxX + (tp.minX - rightParent.minX)
                let shiftedSheetMinX = rightOverflowSheet.minX + (tp.minX - rightParent.minX)
                check(shiftedSheetMaxX <= portVF.maxX && shiftedSheetMinX >= portVF.minX,
                      "shifted sheet fits horizontally: [\(shiftedSheetMinX), \(shiftedSheetMaxX)]")
                check(tp.maxY <= portVF.maxY, "parent title bar stays below menu bar: \(tp)")
            } else {
                check(false, "expected targetParentFrame for right-overflowing sheet")
            }
        } else {
            check(false, "right-overflowing fixed sheet should produce adjustment")
        }

        // 5. Real OPD2515 vector: resizable NSOpenPanel sheet caching landscape width 1059x448
        //    attached to right-aligned System Settings main window (x=86, w=754) on 840x1117 portrait
        let realParent = CGRect(x: 86, y: 512, width: 754, height: 685)
        let cachedOpenSheet = CGRect(x: -67, y: 720, width: 1059, height: 448) // overflows both sides
        if let adj = opdComputeSecondaryWindowFit(
            secondary: cachedOpenSheet,
            kind: .sheet,
            secondarySizeSettable: true,
            secondaryPosSettable: false,
            parent: realParent,
            parentSizeSettable: true,
            parentPosSettable: true,
            visibleFrame: portVF
        ) {
            if let ts = adj.targetSecondaryFrame {
                check(ts.width <= portVF.width - 16 + 1, "oversized open-panel sheet shrunk to fit: \(ts)")
                check(abs(ts.width - 824) <= 1, "expected 824pt width: \(ts)")
            } else {
                check(false, "resizable oversized sheet should shrink")
            }
            if let tp = adj.targetParentFrame {
                check(tp.minX < realParent.minX, "right-biased parent shifted left to center shrunk sheet: \(tp)")
                check(tp.maxY <= portVF.maxY, "parent top edge stays within visibleFrame: \(tp)")
            } else {
                check(false, "right-biased parent should shift left for shrunk sheet")
            }
        } else {
            check(false, "cached 1059pt open-panel sheet should produce adjustment")
        }

        // 6. Bottom-overflowing attached sheet -> lift parent window without pushing title bar above menu bar
        let lowParent = CGRect(x: 43, y: 180, width: 754, height: 685)
        let lowSheet = CGRect(x: 120, y: 10, width: 600, height: 620) // minY = 10 < 80 (behind Dock)
        if let adj = opdComputeSecondaryWindowFit(
            secondary: lowSheet,
            kind: .sheet,
            secondarySizeSettable: false,
            secondaryPosSettable: false,
            parent: lowParent,
            parentSizeSettable: true,
            parentPosSettable: true,
            visibleFrame: portVF
        ) {
            if let tp = adj.targetParentFrame {
                let liftedSheetMinY = lowSheet.minY + (tp.minY - lowParent.minY)
                check(liftedSheetMinY >= portVF.minY, "lifted sheet clears bottom Dock: \(liftedSheetMinY)")
                check(tp.maxY <= portVF.maxY, "lifted parent does not exceed menu bar: \(tp)")
            } else {
                check(false, "low sheet should lift parent")
            }
        } else {
            check(false, "bottom-overflowing sheet should produce adjustment")
        }

        // 7. Movable + resizable AXDialog overflowing screen -> resize & clamp directly without moving parent
        let bigDialog = CGRect(x: 500, y: 20, width: 920, height: 500)
        if let adj = opdComputeSecondaryWindowFit(
            secondary: bigDialog,
            kind: .dialog,
            secondarySizeSettable: true,
            secondaryPosSettable: true,
            parent: centeredParent,
            parentSizeSettable: true,
            parentPosSettable: true,
            visibleFrame: portVF
        ) {
            check(adj.targetParentFrame == nil, "independent movable dialog should not move parent")
            if let ts = adj.targetSecondaryFrame {
                check(ts.minX >= portVF.minX && ts.maxX <= portVF.maxX, "dialog fits X: \(ts)")
                check(ts.minY >= portVF.minY && ts.maxY <= portVF.maxY, "dialog fits Y: \(ts)")
            } else {
                check(false, "movable dialog should return targetSecondaryFrame")
            }
        } else {
            check(false, "overflowing movable dialog should produce adjustment")
        }
    }

    /// A parent window with an attached sheet, or a free dialog when `kind` is `.dialog`. Resizing keeps the top edge.
    private final class FakeWindows {
        let kind: OPDSecondaryWindowKind
        var secondary: CGRect
        var parent: CGRect
        let minSize: CGSize
        let parentResizable: Bool
        var applied = 0

        init(kind: OPDSecondaryWindowKind, secondary: CGRect, parent: CGRect, minSize: CGSize, parentResizable: Bool = false) {
            self.kind = kind
            self.secondary = secondary
            self.parent = parent
            self.minSize = minSize
            self.parentResizable = parentResizable
        }

        func apply(_ adj: OPDSecondaryWindowAdjustment) {
            applied += 1
            if let t = adj.targetSecondaryFrame {
                let w = max(t.width, minSize.width), h = max(t.height, minSize.height)
                let x = kind == .sheet ? secondary.midX - w * 0.5 : t.minX
                let top = kind == .sheet ? secondary.maxY : t.maxY
                secondary = CGRect(x: x, y: top - h, width: w, height: h)
            }
            if let p = adj.targetParentFrame {
                // A sheet stays centered on its parent.
                secondary = secondary.offsetBy(dx: p.midX - parent.midX, dy: p.maxY - parent.maxY)
                parent = p
            }
        }

        func fit(in visible: CGRect, alignLeft: Bool = false) -> Bool {
            opdApplySecondaryWindowFit(
                kind: kind, secondarySizeSettable: true, secondaryPosSettable: kind == .dialog,
                parentSizeSettable: parentResizable, parentPosSettable: true, visibleFrame: visible, alignLeft: alignLeft,
                readSecondary: { self.secondary }, readParent: { self.parent }
            ) { adj, _ in self.apply(adj) }
        }
    }

    private static func testSecondaryFitCorrectsForEnforcedMinSize() {
        let vf = CGRect(x: 0, y: 80, width: 840, height: 1117)
        let parent = CGRect(x: 0, y: 500, width: 820, height: 600)

        // A dialog that stops shrinking at 836 pt: the position chosen for 824 pt would leave it over the right edge.
        let dialog = FakeWindows(kind: .dialog, secondary: CGRect(x: 300, y: 400, width: 1000, height: 400),
                                 parent: parent, minSize: CGSize(width: 836, height: 300))
        check(dialog.fit(in: vf), "oversized dialog is adjusted")
        check(dialog.secondary.maxX <= vf.maxX, "dialog at its minimum size stays on screen: \(dialog.secondary)")
        check(dialog.secondary.minX >= vf.minX, "dialog left edge stays on screen: \(dialog.secondary)")

        // The same in height: AX positions the top edge, so the extra height goes below the Dock line.
        let tall = FakeWindows(kind: .dialog, secondary: CGRect(x: 100, y: -200, width: 600, height: 1300),
                               parent: parent, minSize: CGSize(width: 400, height: 1112))
        check(tall.fit(in: vf), "tall dialog is adjusted")
        check(tall.secondary.minY >= vf.minY && tall.secondary.maxY <= vf.maxY, "tall dialog stays on screen: \(tall.secondary)")

        // A sheet that stays taller than requested: its parent has to move up until the bottom edge clears the Dock.
        let sheet = FakeWindows(kind: .sheet, secondary: CGRect(x: 100, y: -100, width: 600, height: 1116),
                                parent: CGRect(x: 0, y: 410, width: 820, height: 600), minSize: CGSize(width: 400, height: 1116))
        check(sheet.fit(in: vf), "oversized sheet is adjusted")
        check(sheet.secondary.minY >= vf.minY - 2.0, "sheet at its minimum size clears the Dock: \(sheet.secondary)")
        check(sheet.parent.maxY <= vf.maxY, "parent stays below the menu bar: \(sheet.parent)")

        // An app that accepts the requested size needs one adjustment; a window that fits needs none.
        let plain = FakeWindows(kind: .dialog, secondary: CGRect(x: 300, y: 400, width: 1000, height: 400),
                                parent: parent, minSize: .zero)
        check(plain.fit(in: vf) && plain.applied == 1, "honoured resize is not corrected again")
        check(!plain.fit(in: vf) && plain.applied == 1, "fitting window is left alone")
    }

    private static func testWidePanelKeepsUserPosition() {
        let vf = CGRect(x: 0, y: 80, width: 840, height: 1117)
        let minSize = CGSize(width: 1059, height: 266)

        // An open panel that refuses to shrink, dragged so that its right part is visible.
        for kind in [OPDSecondaryWindowKind.dialog, .sheet] {
            for x in [CGFloat(-219), -110, 0] {
                let start = CGRect(x: x, y: 400, width: 1059, height: 448)
                let parent = CGRect(x: x + 152, y: 163, width: 754, height: 685)
                let panel = FakeWindows(kind: kind, secondary: start, parent: parent, minSize: minSize)
                for _ in 0..<3 { _ = panel.fit(in: vf) }
                checkRect(panel.secondary, start, "\(kind) spanning the screen stays at x=\(x)")
                checkRect(panel.parent, parent, "\(kind) parent stays at x=\(x)")

                for resizable in [false, true] where !resizable || kind == .dialog {
                    let adj = opdComputeSecondaryWindowFit(
                        secondary: start, kind: kind, secondarySizeSettable: false, secondaryPosSettable: kind == .dialog,
                        parent: parent, parentSizeSettable: resizable, parentPosSettable: true, visibleFrame: vf)
                    check(adj == nil, "\(kind) that cannot be resized needs no adjustment at x=\(x)")
                }
            }

            // A gap at one side is closed from that side.
            for (x, expected) in [(CGFloat(-300), CGFloat(-219)), (120, 0)] {
                let panel = FakeWindows(kind: kind, secondary: CGRect(x: x, y: 400, width: 1059, height: 448),
                                        parent: CGRect(x: x + 152, y: 163, width: 754, height: 685), minSize: minSize)
                _ = panel.fit(in: vf)
                check(abs(panel.secondary.minX - expected) <= 1.5, "\(kind) gap at x=\(x) closed: \(panel.secondary)")
            }

            // A panel seen for the first time starts at its left edge.
            let fresh = FakeWindows(kind: kind, secondary: CGRect(x: -110, y: 400, width: 1059, height: 448),
                                    parent: CGRect(x: 42, y: 163, width: 754, height: 685), minSize: minSize)
            _ = fresh.fit(in: vf, alignLeft: true)
            check(abs(fresh.secondary.minX) <= 1.5, "new \(kind) starts at the left edge: \(fresh.secondary)")

            // A panel that accepts the size ends up fully on screen from the same start.
            let elastic = FakeWindows(kind: kind, secondary: CGRect(x: -110, y: 400, width: 1059, height: 448),
                                      parent: CGRect(x: 42, y: 163, width: 754, height: 685), minSize: .zero)
            _ = elastic.fit(in: vf)
            check(elastic.secondary.minX >= vf.minX && elastic.secondary.maxX <= vf.maxX,
                  "\(kind) that shrinks fits: \(elastic.secondary)")
        }
    }

    /// The parent is wider than the screen as well and accepts a new size, which would center the sheet on it again.
    private static func testWideSheetOnWideParent() {
        let vf = CGRect(x: 0, y: 80, width: 840, height: 1117)
        for (x, expected) in [(CGFloat(-300), CGFloat(-219)), (-110, -110), (120, 0)] {
            let panel = FakeWindows(kind: .sheet, secondary: CGRect(x: x, y: 400, width: 1059, height: 448),
                                    parent: CGRect(x: x + 29.5, y: 163, width: 1000, height: 685),
                                    minSize: CGSize(width: 1059, height: 266), parentResizable: true)
            for _ in 0..<2 { _ = panel.fit(in: vf) }
            check(abs(panel.secondary.minX - expected) <= 1.5, "sheet at x=\(x) on a wide parent: \(panel.secondary)")
        }

        // Once the sheet fits, the parent is narrowed to the screen.
        let elastic = FakeWindows(kind: .sheet, secondary: CGRect(x: 120, y: 400, width: 1059, height: 448),
                                  parent: CGRect(x: 149.5, y: 163, width: 1000, height: 685), minSize: .zero,
                                  parentResizable: true)
        _ = elastic.fit(in: vf)
        checkRect(elastic.parent, CGRect(x: 0, y: 163, width: 840, height: 685), "wide parent of a fitting sheet")
        check(elastic.secondary.minX >= vf.minX && elastic.secondary.maxX <= vf.maxX, "sheet fits: \(elastic.secondary)")
    }

    private static func testSeenWindows() {
        func make(limit: Int = 64) -> OPDSeenWindows<String> { OPDSeenWindows(limit: limit, isSame: ==) }

        let seen = make()
        check(seen.isNew("save", app: 1), "first sight")
        check(seen.isNew("replace?", app: 1), "a confirmation on top of it is new as well")
        check(!seen.isNew("save", app: 1), "the save panel is still known after the confirmation")
        check(!seen.isNew("replace?", app: 1), "switching back and forth keeps both")
        check(seen.isNew("save", app: 2), "apps are separate")

        // A search that fails or comes too early says nothing about the panel.
        seen.foundNothing(app: 1, isRecheck: false, complete: true)
        check(!seen.isNew("save", app: 1), "the first search is not the last word")
        seen.foundNothing(app: 1, isRecheck: true, complete: false)
        check(!seen.isNew("save", app: 1), "an app that did not answer keeps its panels")
        seen.foundNothing(app: 1, isRecheck: true, complete: true)
        check(seen.isNew("save", app: 1) && seen.isNew("replace?", app: 1), "closed panels are new when they return")
        check(!seen.isNew("save", app: 2), "other apps are not affected")

        seen.removeAll()
        check(seen.isNew("save", app: 1) && seen.isNew("save", app: 2), "a rotation makes every panel new")

        let small = make(limit: 2)
        _ = small.isNew("a", app: 1)
        _ = small.isNew("b", app: 1)
        _ = small.isNew("a", app: 1)
        _ = small.isNew("c", app: 1)
        check(!small.isNew("a", app: 1), "the panel in use is kept")
        check(small.isNew("b", app: 1), "the panel used least recently goes first")
    }

    private static func testSheetLookupOrderAndLimit() {
        func search(count: Int, sheets: Set<Int>, budget: Int = opdSheetSearchBudget) -> (found: Int?, seen: [Int], left: Int) {
            var seen: [Int] = [], left = budget
            let found = opdFindSheetChild(in: Array(0..<count), budget: &left) { seen.append($0); return sheets.contains($0) }
            return (found, seen, left)
        }
        check(search(count: 0, sheets: []).found == nil, "no children")
        check(search(count: 40, sheets: [39]).seen == [39], "a sheet at the end is found first")
        check(search(count: 40, sheets: [20]).found == 20, "a sheet after the 16th child is found")
        check(search(count: 500, sheets: [3]).found == 3, "a sheet at the start is found")
        check(search(count: 5, sheets: []).seen == [4, 3, 2, 1, 0], "every child is examined once")

        let long = search(count: 500, sheets: [])
        check(long.seen.count == opdSheetSearchTail + opdSheetSearchHead, "examined children are limited: \(long.seen.count)")
        check(Set(long.seen).count == long.seen.count, "no child is examined twice")
        check(long.left == opdSheetSearchBudget - long.seen.count, "examined children are charged to the budget")
        check(search(count: 500, sheets: [3], budget: 10).seen.count == 10, "the budget ends the search")
        check(search(count: 5, sheets: [4], budget: 0).seen.isEmpty, "no calls without budget")
    }

    private static func testSecondaryRecheckGate() {
        var gate = OPDSecondaryRecheckGate()
        let first = gate.begin()
        check(gate.shouldRecheck(ticket: first, found: false), "nothing found: check again")
        check(gate.isCurrent(first), "the recheck may run")
        check(!gate.shouldRecheck(ticket: first, found: false), "only one recheck per event")

        let second = gate.begin()
        check(!gate.isCurrent(first), "a newer event voids the pending recheck")
        check(!gate.shouldRecheck(ticket: first, found: false), "a late result of an old event is ignored")
        check(!gate.shouldRecheck(ticket: second, found: true), "no recheck after a match")

        let third = gate.begin()
        gate.cancel()
        check(!gate.isCurrent(third) && !gate.shouldRecheck(ticket: third, found: false), "cancel voids the event")
        check(OPDSecondaryRecheckGate.delay == 0.22, "recheck delay")
    }

    private static func testInputPingGate() {
        var gate = OPDInputPingGate()
        check(gate.shouldSend(at: 5.0), "first event sends")
        check(!gate.shouldSend(at: 5.0), "same timestamp is limited")
        check(!gate.shouldSend(at: 5.119), "119 ms is limited")
        check(gate.shouldSend(at: 5.121), "121 ms sends")
        check(!gate.shouldSend(at: 5.2), "interval counts from the last ping")
        check(gate.shouldSend(at: 1.0), "a timestamp that went backwards sends")

        var busy = OPDInputPingGate()
        let sent = (0..<240).filter { busy.shouldSend(at: 100.0 + Double($0) / 240.0) }.count
        check(sent <= 9 && sent >= 7, "240 events in one second give 7...9 pings: \(sent)")
    }

    private static func testMultiDisplayOrientationAndWindowScoping() {
        let extMain = OPDDisplayDescriptor(
            id: 2,
            isBuiltin: false,
            isMain: true,
            isInMirrorSet: false,
            rotationDeg: 0,
            nativeWidth: 1920,
            nativeHeight: 1080,
            frame: CGRect(x: 0, y: 0, width: 1920, height: 1080),
            visibleFrame: CGRect(x: 0, y: 0, width: 1920, height: 1055)
        )
        let builtinSecondary = OPDDisplayDescriptor(
            id: 1,
            isBuiltin: true,
            isMain: false,
            isInMirrorSet: false,
            rotationDeg: 270,
            nativeWidth: 1680,
            nativeHeight: 2520,
            frame: CGRect(x: 1920, y: 0, width: 1260, height: 840),
            visibleFrame: CGRect(x: 1920, y: 60, width: 1260, height: 756)
        )

        // 1. Always picks built-in display even when external DP is Main Display
        let picked = opdSelectBuiltinDisplay([extMain, builtinSecondary])
        check(picked?.id == 1, "selectBuiltinDisplay picks builtin id=1 over external main id=2")

        // 2. Windows on the external monitor keep their size when the tablet turns
        let screens = OPDScreenLayout(builtin: builtinSecondary.frame, others: [extMain.frame])
        check(!screens.isOnBuiltin(CGRect(x: 100, y: 100, width: 1400, height: 900)), "window on external monitor")
        check(screens.isOnBuiltin(CGRect(x: 2000, y: 100, width: 900, height: 600)), "window on built-in display")
        check(screens.isOnBuiltin(CGRect(x: 1800, y: 100, width: 1500, height: 600)), "mostly on built-in display")
        check(!screens.isOnBuiltin(CGRect(x: 1000, y: 100, width: 1200, height: 600)), "mostly on external monitor")
        check(!screens.isOnBuiltin(CGRect(x: 5000, y: 5000, width: 100, height: 100)), "window on no screen")

        // 3. A window at the top of the portrait screen is above the landscape one, and still the tablet's
        let top = CGRect(x: 100, y: 700, width: 400, height: 300)
        check(OPDScreenLayout(builtin: CGRect(x: 0, y: 0, width: 1008, height: 672), others: []).isOnBuiltin(top),
              "every window is on the only display")

        // 4. At 2.5x the active mode renders 1344x2016 pixels; the panel is known by its other modes
        func display(_ id: UInt32, main: Bool, rotation: Int, native: (width: Int, height: Int)) -> OPDDisplayDescriptor {
            OPDDisplayDescriptor(
                id: id, isBuiltin: true, isMain: main, isInMirrorSet: false, rotationDeg: rotation,
                nativeWidth: native.width, nativeHeight: native.height, frame: .zero, visibleFrame: .zero
            )
        }
        let external = opdNativeDisplaySize(modes: [(1920, 1080), (1280, 720)], current: (1920, 1080), rotationDeg: 0)
        let portrait = opdNativeDisplaySize(modes: [(1344, 2016), (1680, 2520)], current: (1344, 2016), rotationDeg: 0)
        let landscape = opdNativeDisplaySize(modes: [(2016, 1344), (2520, 1680)], current: (2016, 1344), rotationDeg: 270)
        check(external == (1920, 1080), "external keeps its active size")
        check(portrait == (1680, 2520) && landscape == (1680, 2520), "2.5x panel reports its own size")
        for (rotation, native) in [(0, portrait), (270, landscape)] {
            let both = [display(2, main: true, rotation: 0, native: external),
                        display(1, main: false, rotation: rotation, native: native)]
            check(opdSelectBuiltinDisplay(both)?.id == 1, "2.5x panel selected over an external flagged builtin")
        }
    }

    /// The tablet at 2.5x left of an external display; turning it to portrait moves the external one from x=1008 to 672.
    private static func testWindowPlaceBeforeRotation() {
        let external = CGSize(width: 1920, height: 1080)
        let before = OPDScreenLayout(builtin: CGRect(x: 0, y: 0, width: 1008, height: 672),
                                     others: [CGRect(origin: CGPoint(x: 1008, y: 0), size: external)])
        let after = OPDScreenLayout(builtin: CGRect(x: 0, y: 0, width: 672, height: 1008),
                                    others: [CGRect(origin: CGPoint(x: 672, y: 0), size: external)])
        func window(_ number: UInt32, _ frame: CGRect, name: String = "", layer: Int = 0) -> OPDWindowRecord {
            OPDWindowRecord(number: number, name: name, layer: layer, frame: frame)
        }

        // 1. One app with a window on each screen; the larger one is not the focused one. No titles.
        let bigOnTablet = CGRect(x: 0, y: 0, width: 1000, height: 640)
        let smallOnExternal = CGRect(x: 1200, y: 100, width: 600, height: 400)
        let smallNow = OPDWindowPlace(frame: smallOnExternal.offsetBy(dx: -336, dy: 0), screens: after)
        let snapA = OPDWindowSnapshot(screens: before, windows: [window(10, bigOnTablet), window(11, smallOnExternal)])
        for number in [11, nil] as [UInt32?] {
            let place = opdWindowPlaceBeforeRotation(number: number, title: "Page", live: smallNow, snapshot: snapA)
            check(place.frame == smallOnExternal && !place.isOnBuiltin, "focused window on the external display stays there")
        }

        let smallOnTablet = CGRect(x: 40, y: 40, width: 500, height: 400)
        let bigOnExternal = CGRect(x: 1100, y: 0, width: 1700, height: 1000)
        let snapB = OPDWindowSnapshot(screens: before, windows: [window(20, bigOnExternal), window(21, smallOnTablet)])
        for number in [21, nil] as [UInt32?] {
            let place = opdWindowPlaceBeforeRotation(
                number: number, title: "Page", live: OPDWindowPlace(frame: smallOnTablet, screens: after), snapshot: snapB
            )
            check(place.frame == smallOnTablet && place.isOnBuiltin, "focused window on the tablet is adapted")
        }

        // 2. The number wins over size and title; a window the snapshot lacks keeps its live place
        let live = OPDWindowPlace(frame: CGRect(x: 10, y: 10, width: 300, height: 300), screens: after)
        let snapC = OPDWindowSnapshot(screens: before, windows: [
            window(30, bigOnTablet, name: "Page"), window(31, smallOnTablet, name: "Page"),
        ])
        check(opdWindowPlaceBeforeRotation(number: 31, title: "Page", live: live, snapshot: snapC).frame == smallOnTablet,
              "same title, matched by number")
        check(opdWindowPlaceBeforeRotation(number: 99, title: "Page", live: live, snapshot: snapC) == live,
              "a new window is not given another window's place")
        check(opdWindowPlaceBeforeRotation(number: 31, title: "Page", live: live, snapshot: nil) == live, "no snapshot")

        // 3. Without a number: title first, then the largest ordinary window
        let snapD = OPDWindowSnapshot(screens: before, windows: [
            window(40, bigOnTablet, layer: 25), window(41, smallOnTablet), window(42, live.frame, name: "Page"),
        ])
        check(opdWindowPlaceBeforeRotation(number: nil, title: "Page", live: live, snapshot: snapD).frame == live.frame,
              "matched by title")
        check(opdWindowPlaceBeforeRotation(number: nil, title: "", live: live, snapshot: snapD).frame == smallOnTablet,
              "largest ordinary window")

        // 4. A dialog that was on the tablet is mostly over the external display's new area. Modal panels are on layer 8.
        let dialog = CGRect(x: 400, y: 100, width: 600, height: 300)
        let dialogNow = OPDWindowPlace(frame: dialog, screens: after)
        let snapE = OPDWindowSnapshot(screens: before, windows: [window(50, bigOnTablet), window(51, dialog, layer: 8)])
        check(!dialogNow.isOnBuiltin, "the new layout alone puts the dialog on the external display")
        check(opdWindowPlaceBeforeRotation(number: 51, title: "", live: dialogNow, snapshot: snapE).isOnBuiltin,
              "the dialog belongs to the tablet")
    }
}
