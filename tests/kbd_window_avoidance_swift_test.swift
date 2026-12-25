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

/// Windows with a field at a fixed distance from their top left corner, as in a real app.
private final class FakeWindows: OPDWindowSystem, @unchecked Sendable {
    var frames: [String: CGRect] = [:]
    var fields: [String: CGRect] = [:]
    var focus: String?
    var canResize = true
    var minHeight: CGFloat = 0
    var writes = 0

    func ref(_ name: String) -> OPDWindowRef { OPDWindowRef(object: name as CFString) }
    private func name(_ ref: OPDWindowRef) -> String { ref.object as! CFString as String }

    /// `field`: x and distance from the window's top, width and height.
    func add(_ name: String, _ frame: CGRect, field: CGRect) {
        frames[name] = frame
        fields[name] = field
    }

    func fieldFrame(_ name: String) -> CGRect {
        let w = frames[name]!, f = fields[name]!
        return CGRect(x: w.minX + f.minX, y: w.maxY - f.minY - f.height, width: f.width, height: f.height)
    }

    func focusedField() -> OPDFocusedField? {
        focus.map { OPDFocusedField(window: ref($0), frame: fieldFrame($0), canResizeWindow: canResize) }
    }

    func frame(of window: OPDWindowRef) -> CGRect? { frames[name(window)] }

    func setFrame(_ frame: CGRect, of window: OPDWindowRef) {
        writes += 1
        var next = frame
        if next.height < minHeight {
            // AppKit keeps the top edge when it enforces a minimum height.
            next.origin.y -= minHeight - next.height
            next.size.height = minHeight
        }
        frames[name(window)] = next
    }
}

private let screen = CGRect(x: 0, y: 0, width: 1000, height: 700)
private let visible = CGRect(x: 0, y: 0, width: 1000, height: 675)
private let keyboard = CGRect(x: 10, y: 6, width: 980, height: 244) // top edge at 250

@main
struct WindowAvoidanceTest {
    static func main() {
        testPlan()
        testMoveAndRestore()
        testShrinkAndRestore()
        testTwoWindows()
        testUserKeepsControl()
        testScreenChange()
        if failures > 0 { exit(1) }
        print("PASS: kbd_window_avoidance_swift_test")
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

        var moved = a.update(nil, keyboard: keyboard, visible: visible, screen: screen)
        check(moved?.original == start && w.fieldFrame("notes").minY == 258, "field above the keyboard: \(w.fieldFrame("notes"))")
        let writes = w.writes
        moved = a.update(moved, keyboard: keyboard, visible: visible, screen: screen)
        check(w.writes == writes && moved?.original == start, "a second pass changes nothing")

        // Another field further down in the same window: the first place is still the one to return to.
        w.fields["notes"] = CGRect(x: 10, y: 270, width: 300, height: 20)
        moved = a.update(moved, keyboard: keyboard, visible: visible, screen: screen)
        check(w.fieldFrame("notes").minY == 258 && moved?.original == start, "next field of the same window")

        // Focus on something that is not a field leaves the window alone while the keyboard is up.
        w.focus = nil
        moved = a.update(moved, keyboard: keyboard, visible: visible, screen: screen)
        check(moved != nil && w.frames["notes"] != start, "no field: the window stays")

        moved = a.update(moved, keyboard: nil, visible: visible, screen: screen)
        check(moved == nil && w.frames["notes"] == start, "the window goes back with the keyboard")
    }

    static func testShrinkAndRestore() {
        let w = FakeWindows()
        w.add("safari", visible, field: CGRect(x: 10, y: 380, width: 300, height: 30))
        w.focus = "safari"
        let a = OPDWindowAvoidance(system: w)
        let moved = a.update(nil, keyboard: keyboard, visible: visible, screen: screen)
        check(w.frames["safari"] == CGRect(x: 0, y: 258, width: 1000, height: 417) || w.fieldFrame("safari").minY >= 258,
              "a full window: \(w.frames["safari"]!)")
        _ = a.update(moved, keyboard: nil, visible: visible, screen: screen)
        check(w.frames["safari"] == visible, "full size again")

        // An app that accepts only part of the change is put back too.
        w.fields["safari"] = CGRect(x: 10, y: 600, width: 300, height: 30)
        w.minHeight = 500
        let partly = a.update(nil, keyboard: keyboard, visible: visible, screen: screen)
        check(partly?.applied == CGRect(x: 0, y: 175, width: 1000, height: 500), "the accepted frame is remembered: \(String(describing: partly))")
        _ = a.update(partly, keyboard: nil, visible: visible, screen: screen)
        check(w.frames["safari"] == visible, "full size again after a partial change")
    }

    static func testTwoWindows() {
        let w = FakeWindows()
        let first = CGRect(x: 0, y: 20, width: 400, height: 300), second = CGRect(x: 450, y: 30, width: 400, height: 300)
        w.add("first", first, field: CGRect(x: 10, y: 250, width: 300, height: 30))
        w.add("second", second, field: CGRect(x: 10, y: 250, width: 300, height: 30))
        let a = OPDWindowAvoidance(system: w)
        w.focus = "first"
        var moved = a.update(nil, keyboard: keyboard, visible: visible, screen: screen)
        w.focus = "second"
        moved = a.update(moved, keyboard: keyboard, visible: visible, screen: screen)
        check(w.frames["first"] == first && moved?.original == second, "the window that loses the focus goes back first")
        moved = a.update(moved, keyboard: nil, visible: visible, screen: screen)
        check(w.frames["second"] == second, "then the other one")
    }

    static func testUserKeepsControl() {
        let w = FakeWindows()
        w.add("notes", CGRect(x: 100, y: 50, width: 400, height: 300), field: CGRect(x: 10, y: 250, width: 300, height: 30))
        w.focus = "notes"
        let a = OPDWindowAvoidance(system: w)
        let moved = a.update(nil, keyboard: keyboard, visible: visible, screen: screen)
        let chosen = CGRect(x: 300, y: 350, width: 400, height: 300)
        w.frames["notes"] = chosen
        _ = a.update(moved, keyboard: nil, visible: visible, screen: screen)
        check(w.frames["notes"] == chosen, "a window the user moved stays there")

        w.frames["notes"] = CGRect(x: 300, y: 60, width: 400, height: 300)
        let again = a.update(moved, keyboard: keyboard, visible: visible, screen: screen)
        check(again?.original == CGRect(x: 300, y: 60, width: 400, height: 300), "and is the place to return to from then on")

        w.frames["notes"] = nil
        check(a.update(again, keyboard: nil, visible: visible, screen: screen) == nil, "a closed window is forgotten")
    }

    static func testScreenChange() {
        let w = FakeWindows()
        w.add("notes", CGRect(x: 100, y: 50, width: 400, height: 300), field: CGRect(x: 10, y: 250, width: 300, height: 30))
        w.focus = "notes"
        let a = OPDWindowAvoidance(system: w)
        let moved = a.update(nil, keyboard: keyboard, visible: visible, screen: screen)
        let after = w.frames["notes"]
        _ = a.update(moved, keyboard: nil, visible: visible, screen: CGRect(x: 0, y: 0, width: 700, height: 1000))
        check(w.frames["notes"] == after, "a frame from another orientation is not restored")

        w.frames["notes"] = CGRect(x: 100, y: -650, width: 400, height: 300)
        check(a.update(nil, keyboard: keyboard, visible: visible, screen: screen) == nil, "a window on another display is left alone")
    }
}
