// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for moving the window that is being typed in out from under the keyboard and back.

import CoreGraphics
import Foundation

private nonisolated(unsafe) var failures = 0

private func check(_ cond: Bool, _ msg: String, line: UInt = #line) {
    if !cond {
        failures += 1
        print("FAIL [\(line)]: \(msg)")
    }
}

/// Windows with a field at a fixed distance from their top left corner, or at the bottom edge when the
/// window is not tall enough for that.
private final class FakeWindows: OPDWindowSystem, @unchecked Sendable {
    var frames: [String: CGRect] = [:]
    var fields: [String: CGRect] = [:]
    var focus: String?
    var singleLine: String?
    var caret: CGRect?
    var isCurrent = true
    var supersededOnRead = false
    var canResize = true
    var minHeight: CGFloat = 0
    var writes = 0
    /// Reads and writes that still time out.
    var busyReads = 0
    var busyWindowReads = 0
    var busyWrites = 0
    /// What a write that timed out still changes.
    var lateWrite: (CGRect, CGRect) -> CGRect = { old, _ in old }
    /// Frames that an animated window passes through, one per pause.
    var steps: [CGRect] = []
    var animates = false
    var onPause: ((FakeWindows) -> Void)?

    func ref(_ name: String) -> OPDWindowRef { OPDWindowRef(object: name as CFString) }
    private func name(_ ref: OPDWindowRef) -> String { ref.object as! CFString as String }

    /// `field`: x and distance from the window's top, width and height.
    func add(_ name: String, _ frame: CGRect, field: CGRect) {
        frames[name] = frame
        fields[name] = field
    }

    func fieldFrame(_ name: String) -> CGRect {
        let w = frames[name]!, f = fields[name]!
        return CGRect(x: w.minX + f.minX, y: max(w.minY, w.maxY - f.minY - f.height), width: f.width, height: f.height)
    }

    func focusedField() -> OPDFocusedField? {
        focus.map {
            OPDFocusedField(window: ref($0), frame: fieldFrame($0), canResizeWindow: canResize,
                            caret: caret, singleLine: singleLine.map(ref))
        }
    }

    func read(_ window: OPDWindowRef) -> OPDWindowReading {
        if supersededOnRead { isCurrent = false }
        if busyReads > 0 {
            busyReads -= 1
            return .busy
        }
        if name(window) == "field", let key = focus { return .frame(fieldFrame(key)) }
        if busyWindowReads > 0 {
            busyWindowReads -= 1
            return .busy
        }
        return frames[name(window)].map { .frame($0) } ?? .gone
    }

    func pause() {
        let action = onPause
        onPause = nil
        action?(self)
        if !steps.isEmpty { frames[focus!] = steps.removeFirst() }
    }

    func setFrame(_ frame: CGRect, of window: OPDWindowRef) -> Bool {
        writes += 1
        if busyWrites > 0 {
            busyWrites -= 1
            frames[name(window)] = lateWrite(frames[name(window)]!, frame)
            return false
        }
        if animates {
            let old = frames[name(window)]!
            steps = [old, old.offsetBy(dx: 0, dy: (frame.minY - old.minY) / 2), frame]
            return true
        }
        var next = frame
        if next.height < minHeight {
            // AppKit keeps the top edge when it enforces a minimum height.
            next.origin.y -= minHeight - next.height
            next.size.height = minHeight
        }
        frames[name(window)] = next
        return true
    }
}

private let screen = CGRect(x: 0, y: 0, width: 1000, height: 700)
private let visible = CGRect(x: 0, y: 0, width: 1000, height: 675)
private let landscape = OPDScreenArea(id: 1, frame: screen, visible: visible)
private let portrait = OPDScreenArea(id: 1, frame: CGRect(x: 0, y: 0, width: 700, height: 1000),
                                     visible: CGRect(x: 0, y: 0, width: 700, height: 975))
private let keyboard = CGRect(x: 10, y: 6, width: 980, height: 244) // top edge at 250

private extension OPDWindowAvoidance {
    func pass(_ moved: [Moved], _ keyboard: CGRect?, on area: OPDScreenArea = landscape) -> Outcome {
        update(moved, keyboard: keyboard, screen: area, screens: [area])
    }

    /// For apps that always answer and at most one window out of its place.
    func update(_ moved: Moved?, keyboard: CGRect?) -> Moved? {
        let out = pass(moved.map { [$0] } ?? [], keyboard)
        check(!out.isUnfinished && out.moved.count <= 1, "one finished pass: \(out)")
        return out.moved.first
    }
}

@main
struct WindowAvoidanceTest {
    static func testLineMovement() {
        enum Scenario: CaseIterable {
            case reveal, restore, dragged, resized, differentScreen, hidden, changedKeyboard
            case newField, newWindow, missing, stale, busyField, clear, protected, enlarged, clipped
            case busyThenDrag, busyThenSwitch, busyThenRecover, missedWrite, lateWrite
            case animation, interrupted, dragDuringLift, dragDuringMove, slideDuringLift, slideDuringMove
        }
        let area = OPDScreenArea(id: 8, frame: CGRect(x: 0, y: 0, width: 1260, height: 840),
                                 visible: CGRect(x: 0, y: 40, width: 1260, height: 760))
        let rect = CGRect(x: 162, y: 190, width: 294, height: 286)
        for top: CGFloat in [287, 292] {
            let kb = CGRect(x: 140, y: 6, width: 980, height: top - 6)
            for y: CGFloat in [271, 231] {
                for scenario in Scenario.allCases {
                    let w = FakeWindows()
                    w.add("a", rect, field: CGRect(x: 17, y: 91, width: 260, height: 50))
                    w.focus = "a"
                    let a = OPDWindowAvoidance(system: w)
                    check(a.pass([], kb, on: area).visibleLine == nil, "no watch on an unknown field")
                    w.singleLine = "field"
                    let initial = a.pass([], kb, on: area)
                    guard let line = initial.visibleLine else { check(false, "visible line missing"); continue }
                    let job = OPDWindowRequest()
                    job.track(line)
                    check(!job.edge(isDown: true, working: false) && job.edge(isDown: false, working: false), "lift only")
                    check(initial.moved.isEmpty && w.writes == 0, "initially clear")
                    var frame = rect
                    var keyboard: CGRect? = kb
                    var display = area
                    w.fields["a"]!.origin.y = rect.maxY - 50 - y
                    func switchWindow() {
                        w.focus = "b"
                        w.add("b", rect, field: w.fields["a"]!)
                    }
                    switch scenario {
                    case .dragged: frame.origin.y -= 14
                    case .resized: frame.size.width -= 20
                    case .differentScreen: display = landscape
                    case .hidden: keyboard = nil
                    case .changedKeyboard: keyboard = kb.offsetBy(dx: 0, dy: 4)
                    case .newField: w.singleLine = "changed"
                    case .newWindow: switchWindow()
                    case .missing: w.focus = nil
                    case .stale: w.supersededOnRead = true
                    case .busyField: w.busyReads = 1
                    case .clear: w.fields["a"]!.origin.y = 105
                    case .protected: w.singleLine = nil
                    case .enlarged: w.fields["a"]!.size.height += 6
                    case .clipped: w.fields["a"]!.origin.x = -1
                    case .busyThenDrag, .busyThenSwitch, .busyThenRecover: w.busyWindowReads = 1
                    case .missedWrite: w.busyWrites = 1
                    case .lateWrite:
                        w.busyWrites = 1
                        w.lateWrite = { _, target in target }
                    case .animation, .interrupted, .dragDuringLift, .dragDuringMove, .slideDuringLift, .slideDuringMove:
                        w.animates = true
                        w.onPause = { app in
                            if [.interrupted, .dragDuringLift, .slideDuringLift].contains(scenario) {
                                app.isCurrent = false
                            }
                            if scenario == .animation || scenario == .interrupted { return }
                            app.steps.removeAll()
                            let vertical = scenario == .slideDuringLift || scenario == .slideDuringMove
                            app.frames["a"] = rect.offsetBy(dx: vertical ? 0 : 29, dy: top + 8 - y + 9)
                        }
                    case .reveal, .restore: break
                    }
                    w.frames["a"] = frame
                    var next = a.update([], keyboard: keyboard, screen: display, screens: [display], rechecking: line)
                    if [.busyThenDrag, .busyThenSwitch, .busyThenRecover].contains(scenario) {
                        check(w.writes == 0 && next.isUnfinished, "defer when window is busy")
                        guard let saved = next.visibleLine else { check(false, "retry lost the field"); continue }
                        if scenario == .busyThenDrag {
                            frame.origin.x += 13
                            w.frames["a"] = frame
                        }
                        if scenario == .busyThenSwitch { switchWindow() }
                        next = a.update([], keyboard: kb, screen: area, screens: [area], rechecking: saved)
                    }
                    switch scenario {
                    case .reveal, .restore, .busyThenRecover:
                        check(w.writes == 1 && w.fieldFrame("a").minY == top + 8, "expose field once")
                        check(next.visibleLine == nil && next.moved.count == 1, "no repeat")
                        if scenario == .restore {
                            let done = a.pass(next.moved, nil, on: area)
                            check(w.frames["a"] == rect && done.moved.isEmpty, "original after hiding")
                        }
                    case .animation, .interrupted, .dragDuringLift, .dragDuringMove, .slideDuringLift, .slideDuringMove:
                        let userMoved = scenario != .animation && scenario != .interrupted
                        let stop = w.frames["a"]
                        check(stop != rect && w.writes == 1, "animation and user movement")
                        w.animates = false
                        w.isCurrent = true
                        let done = a.pass(next.moved, nil, on: area)
                        check(done.moved.isEmpty, "finish after animation")
                        check(w.frames["a"] == (userMoved ? stop : rect), "respect drag: \(scenario)")
                        check(w.writes == (userMoved ? 1 : 2), "restore only our move: \(scenario)")
                    case .lateWrite, .missedWrite:
                        check(!next.isUnfinished && next.moved.count == 1 && w.writes == 1, "no second write")
                        let done = a.pass(next.moved, nil, on: area)
                        check(w.frames["a"] == rect && done.moved.isEmpty, "resolve unconfirmed move")
                        check(w.writes == (scenario == .lateWrite ? 2 : 1), "restore only if moved")
                    default:
                        check(w.writes == 0 && w.frames["a"] == frame, "hands off: \(scenario)")
                        if scenario == .missing { check(next.visibleLine == nil, "stop watching a missing field") }
                        if scenario == .clear || scenario == .busyField {
                            check(next.visibleLine != nil && !next.isUnfinished, "wait for a lift")
                        }
                    }
                }
            }
        }
        if failures == 0 {
            print("PASS: field movement, retries and window ownership (\(Scenario.allCases.count * 4) cases)")
        }
    }

    static func main() {
        testLineMovement()
        testPlan()
        testLineBounds()
        testCaret()
        testMoveAndRestore()
        testShrinkAndRestore()
        testTwoWindows()
        testUserKeepsControl()
        testRotation()
        testScreens()
        testFocusRead()
        testFocusRetryAfterUserMove()
        testBusyApp()
        testAnimatedApp()
        if failures > 0 { exit(1) }
        print("PASS: kbd_window_avoidance_swift_test")
    }

    static func testLineBounds() {
        let covers = OPDFocusedField.coversInsertion
        let span = CFRange(location: 4, length: 3)
        check(covers(span, 4) && covers(span, 7), "leading and trailing insertion")
        check(!covers(span, 3) && !covers(span, 8), "different line")
        for bad in [CFRange(location: -1, length: 9), CFRange(location: 5, length: 0),
                    CFRange(location: 5, length: -2), CFRange(location: 2, length: .max)] {
            check(!covers(bad, 5), "invalid line range")
        }
        let top = CGRect(x: 287, y: 186, width: 646, height: 22)
        let raw = CGRect(x: 416.25, y: 164, width: 0, height: 22)
        let align = OPDFocusedField.alignedInsertion
        check(align(raw, top) == raw.offsetBy(dx: 0, dy: 22), "native collapsed range")
        let aligned = raw.offsetBy(dx: 0, dy: 22)
        check(align(aligned, top) == aligned, "aligned insertion")
        for invalid in [top.offsetBy(dx: 190, dy: 0), top.offsetBy(dx: 0, dy: 22),
                        CGRect(x: 287, y: 186, width: 300, height: 44),
                        CGRect(x: 700, y: 186, width: -550, height: 22), .null, .infinite] {
            check(align(raw, invalid) == raw, "unrelated line")
        }
        let wide = CGRect(x: 416, y: 164, width: 2, height: 22)
        check(align(wide, top) == wide, "a visible insertion rectangle")
        for h: CGFloat in [12, 18.5, 22, 27, 36] {
            let row = CGRect(x: -400, y: 120, width: 244.5, height: h)
            let end = CGRect(x: row.maxX, y: row.minY - h, width: 0, height: h)
            check(align(end, row) == end.offsetBy(dx: 0, dy: h), "trailing edge on another screen")
        }
    }

    static func testCaret() {
        let w = FakeWindows(), a = OPDWindowAvoidance(system: w)
        let original = CGRect(x: 100, y: 100, width: 600, height: 400)
        let field = CGRect(x: 20, y: 50, width: 500, height: 330)
        w.add("editor", original, field: field)
        w.focus = "editor"
        func line(_ y: CGFloat, x: CGFloat = 200, width: CGFloat = 0, height: CGFloat = 18) -> CGRect {
            CGRect(x: x, y: y, width: width, height: height)
        }
        func shift(_ rect: CGRect?, _ dy: CGFloat) {
            w.caret = rect
            let moved = a.update(nil, keyboard: keyboard)
            check(w.frames["editor"] == original.offsetBy(dx: 0, dy: dy), "insertion point shift \(dy)")
            check(a.update(moved, keyboard: nil) == nil && w.frames["editor"] == original, "restore after insertion point")
        }
        check(OPDFocusedField.insertion(CFRange(location: 0, length: 0)), "start of text")
        for range in [CFRange(location: -1, length: 0), CFRange(location: .max, length: 0), CFRange(location: 5, length: 2)] {
            check(!OPDFocusedField.insertion(range), "not an insertion point")
        }
        shift(line(410), 0)
        shift(line(280), 0)
        shift(line(258), 0)
        shift(line(257), 1)
        shift(line(140, width: 2), 118)
        shift(line(140, x: 620), 118)
        for invalid: CGRect? in [nil, .null, .infinite, line(.nan), line(140, x: 621), line(119), line(440),
                                 line(140, width: -1), line(140, height: 0), line(140, height: -1)] {
            shift(invalid, 138)
        }
        let wide = OPDFocusedField(window: w.ref("editor"), frame: screen, canResizeWindow: true, caret: line(160, x: 710))
        check(wide.anchor(in: original) == screen, "outside the window")
        let second = original.offsetBy(dx: -1000, dy: 0)
        let right = OPDFocusedField(window: w.ref("editor"), frame: second, canResizeWindow: true,
                                    caret: line(140, x: second.maxX))
        check(right.anchor(in: second) == line(140, x: second.maxX - 1, width: 1), "right edge on another display")

        w.caret = line(410)
        var moved = a.pass([], keyboard)
        w.caret = line(140)
        moved = a.pass(moved.moved, keyboard)
        let writes = w.writes
        w.caret = line(410)
        moved = a.pass(moved.moved, keyboard)
        check(w.writes == writes && w.frames["editor"]?.minY == 218, "scroll within a field without oscillating")
        w.add("next", original, field: field)
        w.focus = "next"
        w.supersededOnRead = true
        moved = a.pass(moved.moved, keyboard)
        check(moved.moved.count == 1 && w.writes == writes, "late reads keep restoration records")
        w.isCurrent = true
        w.supersededOnRead = false
        moved = a.pass(moved.moved, keyboard)
        check(moved.moved.isEmpty && w.frames["editor"] == original, "restore on focus change")
        w.caret = line(140)
        w.supersededOnRead = true
        check(a.pass([], keyboard).moved.isEmpty && w.frames["next"] == original, "stale caret cannot move a window")

        let job = OPDWindowRequest()
        check(!job.edge(isDown: false, working: false), "no lift reads by default")
        job.trackCaret()
        check(!job.edge(isDown: true, working: false) && job.edge(isDown: false, working: false), "refresh on lift only")
        let interrupted = OPDWindowRequest()
        check(!interrupted.edge(isDown: true, working: true) && !interrupted.isCurrent, "touch supersedes in-flight pass")
        check(interrupted.edge(isDown: false, working: false), "lift recovers an interrupted pass")
        job.cancel()
        check(!job.isCurrent, "superseded focus or display")
    }

    static func testPlan() {
        func plan(_ window: CGRect, _ field: CGRect, canResize: Bool = true, visible v: CGRect = visible) -> CGRect? {
            OPDWindowAvoidance.plan(window: window, field: field, keyboard: keyboard, visible: v, canResize: canResize)
        }
        let window = CGRect(x: 100, y: 100, width: 400, height: 300)
        check(plan(window, CGRect(x: 120, y: 300, width: 200, height: 30)) == nil, "a visible field moves nothing")
        check(plan(window, CGRect(x: 120, y: 120, width: 200, height: 30)) == window.offsetBy(dx: 0, dy: 138),
              "moves up until the field clears the keyboard by the margin")
        check(plan(window, .zero) == nil && plan(window, CGRect(x: 700, y: 0, width: 50, height: 20)) == nil, "a field outside its window")
        check(OPDWindowAvoidance.plan(window: window, field: CGRect(x: 120, y: 120, width: 200, height: 30),
                                      keyboard: CGRect(x: 600, y: 6, width: 300, height: 244), visible: visible, canResize: true) == nil,
              "a keyboard beside the field covers nothing")

        let full = CGRect(x: 0, y: 0, width: 1000, height: 675)
        let low = CGRect(x: 100, y: 20, width: 300, height: 30)
        check(plan(full, low) == CGRect(x: 0, y: 258, width: 1000, height: 417), "a full window takes the space above the keyboard")
        check(plan(full, low, canResize: false) == nil, "a full window of fixed size stays")
        check(plan(full.insetBy(dx: 0, dy: 30), low, canResize: false) == full.insetBy(dx: 0, dy: 30).offsetBy(dx: 0, dy: 30) ,
              "without room and without resizing it goes up as far as it can")
        check(plan(full, low, visible: CGRect(x: 0, y: 0, width: 1000, height: 400)) == nil, "never squeezed below the minimum height")
    }

    static func testMoveAndRestore() {
        let w = FakeWindows()
        let start = CGRect(x: 100, y: 50, width: 400, height: 300)
        w.add("notes", start, field: CGRect(x: 10, y: 250, width: 300, height: 30))
        w.focus = "notes"
        let a = OPDWindowAvoidance(system: w)

        var moved = a.update(nil, keyboard: keyboard)
        check(moved?.original == start && w.fieldFrame("notes").minY == 258, "field above the keyboard: \(w.fieldFrame("notes"))")
        let writes = w.writes
        moved = a.update(moved, keyboard: keyboard)
        check(w.writes == writes && moved?.original == start, "a second pass changes nothing")

        // Another field further down in the same window: the first place is still the one to return to.
        w.fields["notes"] = CGRect(x: 10, y: 270, width: 300, height: 20)
        moved = a.update(moved, keyboard: keyboard)
        check(w.fieldFrame("notes").minY == 258 && moved?.original == start, "next field of the same window")

        // Focus on something that is not a field leaves the window alone while the keyboard is up.
        w.focus = nil
        moved = a.update(moved, keyboard: keyboard)
        check(moved != nil && w.frames["notes"] != start, "no field: the window stays")

        moved = a.update(moved, keyboard: nil)
        check(moved == nil && w.frames["notes"] == start, "the window goes back with the keyboard")
    }

    static func testShrinkAndRestore() {
        let w = FakeWindows()
        w.add("safari", visible, field: CGRect(x: 10, y: 600, width: 300, height: 30))
        w.focus = "safari"
        let a = OPDWindowAvoidance(system: w)
        let moved = a.update(nil, keyboard: keyboard)
        check(w.frames["safari"] == CGRect(x: 0, y: 258, width: 1000, height: 417),
              "a full window: \(w.frames["safari"]!)")
        _ = a.update(moved, keyboard: nil)
        check(w.frames["safari"] == visible, "full size again")

        // An app that accepts only part of the change is put back too.
        w.fields["safari"] = CGRect(x: 10, y: 600, width: 300, height: 30)
        w.minHeight = 500
        let partly = a.update(nil, keyboard: keyboard)
        check(partly?.places == [CGRect(x: 0, y: 175, width: 1000, height: 500)], "the accepted frame is remembered: \(String(describing: partly))")
        _ = a.update(partly, keyboard: nil)
        check(w.frames["safari"] == visible, "full size again after a partial change")
    }

    static func testTwoWindows() {
        let w = FakeWindows()
        let first = CGRect(x: 0, y: 20, width: 400, height: 300), second = CGRect(x: 450, y: 30, width: 400, height: 300)
        w.add("first", first, field: CGRect(x: 10, y: 250, width: 300, height: 30))
        w.add("second", second, field: CGRect(x: 10, y: 250, width: 300, height: 30))
        let a = OPDWindowAvoidance(system: w)
        w.focus = "first"
        var moved = a.update(nil, keyboard: keyboard)
        w.focus = "second"
        moved = a.update(moved, keyboard: keyboard)
        check(w.frames["first"] == first && moved?.original == second, "the window that loses the focus goes back first")
        moved = a.update(moved, keyboard: nil)
        check(w.frames["second"] == second, "then the other one")
    }

    static func testUserKeepsControl() {
        let w = FakeWindows()
        w.add("notes", CGRect(x: 100, y: 50, width: 400, height: 300), field: CGRect(x: 10, y: 250, width: 300, height: 30))
        w.focus = "notes"
        let a = OPDWindowAvoidance(system: w)
        let moved = a.update(nil, keyboard: keyboard)
        let chosen = CGRect(x: 300, y: 350, width: 400, height: 300)
        w.frames["notes"] = chosen
        _ = a.update(moved, keyboard: nil)
        check(w.frames["notes"] == chosen, "a window the user moved stays there")

        w.frames["notes"] = CGRect(x: 300, y: 60, width: 400, height: 300)
        let again = a.update(moved, keyboard: keyboard)
        check(again?.original == CGRect(x: 300, y: 60, width: 400, height: 300), "and is the place to return to from then on")

        w.frames["notes"] = nil
        check(a.update(again, keyboard: nil) == nil, "a closed window is forgotten")
    }

    static func testRotation() {
        let w = FakeWindows()
        let a = OPDWindowAvoidance(system: w)
        let low = CGRect(x: 10, y: 600, width: 300, height: 30)
        w.focus = "safari"

        // A full window, squeezed, turned by OPDRotationWindowAdapter, then the keyboard goes away.
        w.add("safari", visible, field: low)
        var out = a.pass([], keyboard)
        let squeezed = w.frames["safari"]!
        check(squeezed.height < visible.height, "squeezed before the rotation")
        w.frames["safari"] = opdComputeAdaptedWindowFrame(current: squeezed, oldVisible: visible, newVisible: portrait.visible)
        out = a.pass(out.moved, nil, on: portrait)
        check(w.frames["safari"] == portrait.visible && out.moved.isEmpty, "full in the new orientation: \(w.frames["safari"]!)")

        // The same with a pass while the keyboard is still up, and turned back again.
        w.frames["safari"] = visible
        out = a.pass([], keyboard)
        w.frames["safari"] = CGRect(x: 0, y: 400, width: 700, height: 417)
        w.focus = nil
        out = a.pass(out.moved, keyboard, on: portrait)
        check(out.moved.count == 1 && w.frames["safari"]?.height == 417, "stays while the keyboard is up")
        out = a.pass(out.moved, keyboard)
        out = a.pass(out.moved, nil)
        check(w.frames["safari"] == visible, "the exact place in the first orientation")

        // Moved by the user after the rotation.
        w.focus = "safari"
        out = a.pass([], keyboard)
        w.focus = nil
        out = a.pass(out.moved, keyboard, on: portrait)
        let chosen = CGRect(x: 50, y: 500, width: 500, height: 300)
        w.frames["safari"] = chosen
        _ = a.pass(out.moved, nil, on: portrait)
        check(w.frames["safari"] == chosen, "the user's place in the new orientation")

        // A window of fixed size, or with the resizing switched off, keeps its size and stays on the screen.
        for resizes in [true, false] {
            let start = CGRect(x: 500, y: 20, width: 400, height: 300)
            w.add("notes", start, field: CGRect(x: 10, y: 250, width: 300, height: 30))
            w.focus = "notes"
            w.canResize = !resizes
            let b = OPDWindowAvoidance(system: w, resizesOnRotation: resizes)
            out = b.pass([], keyboard)
            _ = b.pass(out.moved, nil, on: portrait)
            check(w.frames["notes"] == CGRect(x: 300, y: 320, width: 400, height: 300), "size kept: \(w.frames["notes"]!)")
        }
    }

    static func testScreens() {
        let w = FakeWindows()
        let start = CGRect(x: 100, y: 50, width: 400, height: 300)
        w.add("notes", start, field: CGRect(x: 10, y: 250, width: 300, height: 30))
        w.focus = "notes"
        let a = OPDWindowAvoidance(system: w)
        let external = OPDScreenArea(id: 2, frame: CGRect(x: 1000, y: 0, width: 1920, height: 1080),
                                     visible: CGRect(x: 1000, y: 0, width: 1920, height: 1055))
        let moved = a.pass([], keyboard).moved
        let raised = w.frames["notes"]
        check(a.pass(moved, nil, on: external).moved.isEmpty && w.frames["notes"] == raised, "its display is gone: left where macOS put it")
        _ = a.update(moved, keyboard: nil, screen: external, screens: [external, landscape])
        check(w.frames["notes"] == start, "back on its own display")

        w.frames["notes"] = CGRect(x: 100, y: -650, width: 400, height: 300)
        check(a.update(nil, keyboard: keyboard) == nil, "a window on another display is left alone")
    }

    static func testFocusRead() {
        let request = OPDWindowRequest()
        var reads = 0, pauses = 0
        func query(_ busy: Bool, _ result: String?) -> String? {
            request.readFocus(pause: { pauses += 1 }) {
                reads += 1
                return (result, busy)
            }
        }
        check(query(false, nil) == nil && reads == 1 && pauses == 0, "no field")
        check(query(false, "a") == "a" && reads == 2 && pauses == 0, "immediate field")
        check(query(true, nil) == nil && reads == 4 && pauses == 1, "busy twice")
        check(query(true, nil) == nil && reads == 5 && pauses == 1, "one retry across passes")
        check(query(false, "b") == "b" && reads == 6, "a later pass can read normally")

        for stop in 0...3 {
            let job = OPDWindowRequest()
            var calls = 0
            if stop == 0 { job.cancel() }
            let focus: String? = job.readFocus(pause: { if stop == 2 { job.cancel() } }) {
                calls += 1
                if stop == 1 || (stop == 3 && calls == 2) { job.cancel() }
                return (calls == 2 ? "b" : nil, calls == 1)
            }
            check(focus == nil && calls == [0,1,1,2][stop], "cancel before, during or after retry")
        }
    }

    static func testFocusRetryAfterUserMove() {
        let w = FakeWindows()
        let first = CGRect(x: 0, y: 20, width: 400, height: 300)
        let second = first.offsetBy(dx: 450, dy: 10)
        let field = CGRect(x: 10, y: 250, width: 300, height: 30)
        w.add("a", first, field: field)
        w.add("b", second, field: field)
        w.focus = "a"
        let a = OPDWindowAvoidance(system: w)
        var out = a.pass([], keyboard)
        let chosen = w.frames["a"]!.offsetBy(dx: 20, dy: 0)
        var reads = 0
        w.focus = OPDWindowRequest().readFocus(pause: { w.frames["a"] = chosen }) {
            reads += 1
            return (reads == 2 ? "b" : nil, reads == 1)
        }
        out = a.pass(out.moved, keyboard)
        check(reads == 2 && w.fieldFrame("b").minY == 258, "second window clear")
        check(w.frames["a"] == chosen && out.moved.count == 1, "the user placed the first window")
        out = a.pass(out.moved, nil)
        check(w.frames["a"] == chosen && w.frames["b"] == second && out.moved.isEmpty, "restore the second only")
    }

    static func testBusyApp() {
        let w = FakeWindows()
        let start = CGRect(x: 100, y: 50, width: 400, height: 300)
        func reset() {
            w.add("notes", start, field: CGRect(x: 10, y: 250, width: 300, height: 30))
            w.focus = "notes"
        }
        let a = OPDWindowAvoidance(system: w)

        reset()
        var out = a.pass([], keyboard)
        w.busyReads = 1
        out = a.pass(out.moved, nil)
        check(out.isUnfinished && out.moved.count == 1 && w.frames["notes"] != start, "no answer: the place is remembered")
        out = a.pass(out.moved, nil)
        check(!out.isUnfinished && out.moved.isEmpty && w.frames["notes"] == start, "back with the next pass")

        // A write that timed out: not done, half done and done.
        let results: [(CGRect, CGRect) -> CGRect] = [
            { old, _ in old },
            { old, new in CGRect(x: new.minX, y: new.maxY - old.height, width: old.width, height: old.height) },
            { _, new in new },
        ]
        for (i, result) in results.enumerated() {
            for window in [start, visible] {
                w.add("notes", window, field: CGRect(x: 10, y: window == start ? 250 : 600, width: 300, height: 30))
                w.lateWrite = result
                w.busyWrites = 1
                out = a.pass([], keyboard)
                check(out.isUnfinished && out.moved.first?.original == window, "unconfirmed move \(i)")
                out = a.pass(out.moved, keyboard)
                check(!out.isUnfinished && w.fieldFrame("notes").minY >= 258, "moved after all \(i)")
                w.busyWrites = 1
                out = a.pass(out.moved, nil)
                check(out.isUnfinished && out.moved.count == 1, "unconfirmed return \(i)")
                out = a.pass(out.moved, nil)
                check(!out.isUnfinished && w.frames["notes"] == window, "returned after all \(i): \(w.frames["notes"]!)")
            }
        }

        // The window that loses the focus does not answer: both are remembered.
        reset()
        let second = CGRect(x: 520, y: 30, width: 400, height: 300)
        w.add("second", second, field: CGRect(x: 10, y: 250, width: 300, height: 30))
        out = a.pass([], keyboard)
        w.focus = "second"
        w.busyReads = 1
        out = a.pass(out.moved, keyboard)
        check(out.isUnfinished && out.moved.count == 2, "two windows out of their places")
        out = a.pass(out.moved, keyboard)
        check(w.frames["notes"] == start && out.moved.count == 1, "the first goes back")
        out = a.pass(out.moved, nil)
        check(w.frames["second"] == second && out.moved.isEmpty, "then the second")

        // Turned while the app does not answer.
        reset()
        out = a.pass([], keyboard)
        w.busyReads = 1
        out = a.pass(out.moved, keyboard, on: portrait)
        check(out.isUnfinished && out.moved.count == 1 && out.moved.first?.original == start, "the first place survives")
    }

    static func testAnimatedApp() {
        let w = FakeWindows()
        let start = CGRect(x: 100, y: 50, width: 400, height: 300)
        w.add("chat", start, field: CGRect(x: 10, y: 250, width: 300, height: 30))
        w.focus = "chat"
        w.animates = true
        let a = OPDWindowAvoidance(system: w)
        let moved = a.update(nil, keyboard: keyboard)
        check(moved?.places == [w.frames["chat"]!] && w.fieldFrame("chat").minY == 258, "remembers the end of the animation")
        w.animates = false
        _ = a.update(moved, keyboard: nil)
        check(w.frames["chat"] == start, "goes back after an animated move")
    }
}
