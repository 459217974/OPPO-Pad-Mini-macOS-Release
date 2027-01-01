// SPDX-License-Identifier: BSD-2-Clause-Patent
// L1 Real-Source Swift Automated Unit Test for OPDKeyboardEngine.swift (wired into Gate C).
// Compiles production tools/tablet/OPDKeyboard/OPDKeyboardEngine.swift directly!

import CoreGraphics
import Foundation

func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        exit(1)
    }
}

func buildIPadMiniKeyplane() -> [OPDEngineKeyRect] {
    var keys: [OPDEngineKeyRect] = []
    let row1: [(String, String)] = [
        ("q","1"),("w","2"),("e","3"),("r","4"),("t","5"),
        ("y","6"),("u","7"),("i","8"),("o","9"),("p","0")
    ]
    let row2: [(String, String)] = [
        ("a","@"),("s","#"),("d","$"),("f","&"),("g","*"),
        ("h","("),("j",")"),("k","'"),("l","\"")
    ]
    let row3: [(String, String)] = [
        ("z","%"),("x","-"),("c","+"),("v","="),("b","/"),
        ("n",";"),("m",":"),(",","!"),(".","?")
    ]
    for (i, (ch, fl)) in row1.enumerated() {
        keys.append(OPDEngineKeyRect(
            id: ch, primaryChar: ch, flickChar: fl, isLetter: true,
            hitFrame: CGRect(x: 3.0 + CGFloat(i) * 66.5, y: 7.0, width: 66.5, height: 64.5)
        ))
    }
    keys.append(OPDEngineKeyRect(
        id: "backspace", primaryChar: "backspace", isBackspace: true,
        hitFrame: CGRect(x: 668.0, y: 7.0, width: 79.0, height: 64.5)
    ))
    for (i, (ch, fl)) in row2.enumerated() {
        keys.append(OPDEngineKeyRect(
            id: ch, primaryChar: ch, flickChar: fl, isLetter: true,
            hitFrame: CGRect(x: 29.5 + CGFloat(i) * 66.5, y: 71.5, width: 66.5, height: 64.5)
        ))
    }
    keys.append(OPDEngineKeyRect(
        id: "return", primaryChar: "\n", isReturn: true,
        hitFrame: CGRect(x: 628.0, y: 71.5, width: 119.0, height: 64.5)
    ))
    keys.append(OPDEngineKeyRect(
        id: "shift", primaryChar: "shift", isShift: true,
        hitFrame: CGRect(x: 3.0, y: 136.0, width: 66.5, height: 64.5)
    ))
    for (i, (ch, fl)) in row3.enumerated() {
        let isL = ch.first?.isLetter == true
        keys.append(OPDEngineKeyRect(
            id: ch, primaryChar: ch, flickChar: fl, isLetter: isL,
            hitFrame: CGRect(x: 69.5 + CGFloat(i) * 66.5, y: 136.0, width: 66.5, height: 64.5)
        ))
    }
    keys.append(OPDEngineKeyRect(
        id: "space", primaryChar: " ", isSpace: true,
        hitFrame: CGRect(x: 210.0, y: 200.5, width: 330.0, height: 64.5)
    ))
    return keys
}

func centerOf(_ id: String, in keys: [OPDEngineKeyRect]) -> CGPoint {
    guard let k = keys.first(where: { $0.id == id }) else { fatalError("missing key \(id)") }
    return CGPoint(x: k.hitFrame.midX, y: k.hitFrame.midY)
}

/// Puts a finger on a key and lifts it, and returns what was typed.
func tap(_ sm: OPDKeyStrokeStateMachine, _ id: String, touch: Int, at t: Double, keys: [OPDEngineKeyRect]) -> [OPDEngineAction] {
    let pt = centerOf(id, in: keys)
    let acts = sm.handleTouchDown(touchID: touch, point: pt, timestamp: t, keys: keys)
        + sm.handleTouchUp(touchID: touch, point: pt, timestamp: t + 0.04, keys: keys)
    return acts.filter { $0 != .holdNextKey(touchID: touch) }
}

func replayOverlapping(_ text: String, keys: [OPDEngineKeyRect], waiting: Bool, overlapSec: Double = 0.025, stepSec: Double = 0.055) -> String {
    let sm = OPDKeyStrokeStateMachine(config: OPDEngineConfig(enableDynamicHitBias: false))
    sm.config.enableSlideRetarget = waiting
    sm.config.enableSpaceCursor = waiting
    var emitted = ""
    func collect(_ acts: [OPDEngineAction]) {
        for a in acts {
            switch a {
            case let .emitChar(_, c, _, _): emitted.append(c)
            case .emitSpace: emitted.append(" ")
            default: break
            }
        }
    }
    var t = 1.0
    let chars = Array(text)
    for (idx, ch) in chars.enumerated() {
        let id = (ch == " ") ? "space" : String(ch)
        let pt = centerOf(id, in: keys)
        collect(sm.handleTouchDown(touchID: idx + 1, point: pt, timestamp: t, keys: keys))
        if idx > 0 {
            let prevId = (chars[idx - 1] == " ") ? "space" : String(chars[idx - 1])
            collect(sm.handleTouchUp(touchID: idx, point: centerOf(prevId, in: keys), timestamp: t + overlapSec, keys: keys))
        }
        t += stepSec
    }
    if let last = chars.last {
        let lastId = (last == " ") ? "space" : String(last)
        collect(sm.handleTouchUp(touchID: chars.count, point: centerOf(lastId, in: keys), timestamp: t + overlapSec, keys: keys))
    }
    return emitted
}

func testDynamicHitTestingAndDefaults(_ keys: [OPDEngineKeyRect]) {
    // Default config MUST have enableDynamicHitBias == false
    let defCfg = OPDEngineConfig()
    check(!defCfg.enableDynamicHitBias, "Default OPDEngineConfig.enableDynamicHitBias must be false")

    // With default OFF, tapping 1.5 pt inside 'r' hits 'r' (zero hijack!)
    let boundaryER = CGPoint(x: 204.0, y: 36.0)
    let hitOff = OPDDynamicHitTester.hitTest(point: boundaryER, keys: keys, recentContext: "th", config: defCfg)
    check(hitOff?.id == "r", "With bias OFF, expected 'r', got \(hitOff?.id ?? "nil")")

    // With explicit bias ON, bigram expansion still works as designed
    let onCfg = OPDEngineConfig(enableDynamicHitBias: true)
    let hitAfterTH = OPDDynamicHitTester.hitTest(point: boundaryER, keys: keys, recentContext: "th", config: onCfg)
    check(hitAfterTH?.id == "e", "With bias ON, expected 'e' after 'th', got \(hitAfterTH?.id ?? "nil")")

    let clearR = OPDDynamicHitTester.hitTest(point: centerOf("r", in: keys), keys: keys, recentContext: "th", config: onCfg)
    check(clearR?.id == "r", "Interior tap on 'r' must never be hijacked")

    let boundaryYU = CGPoint(x: 400.5, y: 36.0)
    let hitAfterQ = OPDDynamicHitTester.hitTest(point: boundaryYU, keys: keys, recentContext: "q", config: onCfg)
    check(hitAfterQ?.id == "u", "With bias ON, expected 'u' after 'q', got \(hitAfterQ?.id ?? "nil")")
}

func testRolloverFastTwoThumbTyping(_ keys: [OPDEngineKeyRect]) {
    // 10+ overlapping trajectories including the infamous "the cat" -> "thec at" spacebar swap!
    let phrases = [
        "hello",
        "the cat",
        "the quick brown fox",
        "hello world",
        "nihaoshijie",
        "zhongguo",
        "jintiantianqizhenhao",
        "a b c d e f",
        "apple ipad macos",
        "keyboard input test",
    ]
    for p in phrases {
        for waiting in [false, true] {
            let got = replayOverlapping(p, keys: keys, waiting: waiting, overlapSec: 0.030, stepSec: 0.048)
            check(got == p, "Rollover waiting=\(waiting) expected '\(p)', got '\(got)'")
        }
    }

    // 3-finger simultaneous rollover, lifted in another order -> 'the'
    let sm = OPDKeyStrokeStateMachine()
    var out = ""
    func add(_ acts: [OPDEngineAction]) {
        for a in acts { if case let .emitChar(_, c, _, _) = a { out.append(c) } }
    }
    add(sm.handleTouchDown(touchID: 1, point: centerOf("t", in: keys), timestamp: 1.00, keys: keys))
    add(sm.handleTouchDown(touchID: 2, point: centerOf("h", in: keys), timestamp: 1.02, keys: keys))
    add(sm.handleTouchDown(touchID: 3, point: centerOf("e", in: keys), timestamp: 1.04, keys: keys))
    add(sm.handleTouchUp(touchID: 1, point: centerOf("t", in: keys), timestamp: 1.06, keys: keys))
    add(sm.handleTouchUp(touchID: 3, point: centerOf("e", in: keys), timestamp: 1.07, keys: keys))
    add(sm.handleTouchUp(touchID: 2, point: centerOf("h", in: keys), timestamp: 1.08, keys: keys))
    check(out == "the", "3-finger rollover expected 'the', got '\(out)'")
}

/// Keys go down on landing and stay down until the lift. A gesture that is on makes its keys wait.
func testPressOnLanding(_ keys: [OPDEngineKeyRect]) {
    func char(_ id: String) -> OPDEngineAction { .emitChar(keyID: id, char: id, isFlick: false, uppercase: false) }
    let sm = OPDKeyStrokeStateMachine()
    for (n, (id, action)) in [("q", char("q")), (",", char(",")), ("space", OPDEngineAction.emitSpace), ("return", .emitReturn),
                              ("backspace", .emitBackspace(wordLevel: false))].enumerated() {
        let pt = centerOf(id, in: keys)
        let down = sm.handleTouchDown(touchID: n, point: pt, timestamp: Double(n), keys: keys)
        check(Array(down.prefix(2)) == [.holdNextKey(touchID: n), action], "\(id) must go down on landing: \(down)")
        // However long and wherever the finger rests, the engine types nothing more.
        let moved = sm.handleTouchMove(touchID: n, point: CGPoint(x: pt.x + 90, y: pt.y + 20), timestamp: Double(n) + 0.5, keys: keys)
        let up = sm.handleTouchUp(touchID: n, point: CGPoint(x: pt.x + 90, y: pt.y + 20), timestamp: Double(n) + 0.9, keys: keys)
        check(moved.isEmpty && up.isEmpty, "\(id) typed again: \(moved) \(up)")
    }

    let gestures: [(String, (inout OPDEngineConfig) -> Void, waits: Set<String>)] = [
        ("flick", { $0.enableKeyFlick = true }, ["q", ","]),
        ("variants", { $0.enableVariants = true }, ["v"]),
        ("slide", { $0.enableSlideRetarget = true }, ["q", "v"]),
        ("space cursor", { $0.enableSpaceCursor = true }, ["space"]),
    ]
    let rects = keys.map { k in
        k.id != "v" ? k : OPDEngineKeyRect(id: "v", primaryChar: "v", isLetter: true, hasVariants: true, hitFrame: k.hitFrame)
    }
    for (name, enable, waits) in gestures {
        let g = OPDKeyStrokeStateMachine()
        enable(&g.config)
        for id in ["q", "v", ",", "space", "return", "backspace"] {
            check(g.waitsForLift(rects.first { $0.id == id }!) == waits.contains(id), "\(name): \(id) waits for the lift")
        }
    }

    // A waiting key is typed as a tap before the key that lands next goes down.
    let mixed = OPDKeyStrokeStateMachine()
    mixed.config.enableSpaceCursor = true
    let space = mixed.handleTouchDown(touchID: 1, point: centerOf("space", in: keys), timestamp: 1, keys: keys)
    let next = mixed.handleTouchDown(touchID: 2, point: centerOf("n", in: keys), timestamp: 1.1, keys: keys)
    check(space.isEmpty && next == [.emitSpace, .holdNextKey(touchID: 2), char("n")], "order of a waiting key: \(space) \(next)")
}

func testHidStateComposer() {
    func rep(_ mods: UInt8, _ keys: [UInt8]) -> OPDHidReport { OPDHidReport(mods: mods, keys: keys) }
    let a: UInt8 = 0x04, b: UInt8 = 0x05, sp: UInt8 = 0x2C, shift: UInt8 = 0x02, cmd: UInt8 = 0x08

    // Keys under several fingers add up and lift one by one, in any order.
    var c = OPDHidStateComposer()
    check(c.press(id: 1, usage: a, mods: 0) == [rep(0, [a])], "first key")
    check(c.press(id: 2, usage: b, mods: 0) == [rep(0, [a, b])], "second key keeps the first")
    c.release(id: 1)
    check(c.effectiveReport() == rep(0, [b]), "first lift keeps the second key")
    c.release(id: 1)
    c.release(id: 9)
    check(c.effectiveReport() == rep(0, [b]), "an unknown lift changes nothing")
    c.release(id: 2)
    check(c.effectiveReport() == .empty, "all lifted")

    // Two fingers on one key: the key goes up and down again, and stays down for the later finger.
    _ = c.press(id: 1, usage: a, mods: 0)
    check(c.press(id: 2, usage: a, mods: 0) == [rep(0, []), rep(0, [a])], "same key again")
    c.release(id: 1)
    check(c.effectiveReport() == rep(0, [a]), "the later finger holds the key")
    c.release(id: 2)
    check(c.effectiveReport() == .empty, "same key lifted")

    // Shift that came with a key ends with that key or with the next one, and never returns alone.
    check(c.press(id: 1, usage: a, mods: shift) == [rep(shift, [a])], "Shift goes down with its key")
    check(c.press(id: 2, usage: b, mods: 0) == [rep(0, [a]), rep(0, [a, b])], "Shift ends before the next key goes down")
    c.release(id: 2)
    check(c.effectiveReport() == rep(0, [a]), "Shift must not return for the key still held")
    check(c.press(id: 3, usage: b, mods: shift) == [rep(shift, [a]), rep(shift, [a, b])], "Shift starts before its key")
    c.release(id: 3)
    check(c.effectiveReport() == rep(0, [a]), "Shift ends with its key")
    c.clearAll()

    // A finger on Shift is reported only with a key, and lifting it ends the Shift.
    c.setHeldMods(shift)
    check(c.effectiveReport() == .empty, "a resting Shift finger is not sent")
    check(c.press(id: 1, usage: a, mods: 0) == [rep(shift, [a])], "Shift finger joins the key")
    c.setHeldMods(0)
    check(c.effectiveReport() == rep(0, [a]), "lifting Shift ends it for the held key")
    c.setHeldMods(shift)
    check(c.effectiveReport() == rep(0, [a]), "Shift put down after the key is not sent")
    c.release(id: 1)
    _ = c.press(id: 2, usage: 0x1E, mods: shift) // "!" brings its own Shift
    c.setHeldMods(0)
    check(c.effectiveReport() == rep(shift, [0x1E]), "a key keeps the Shift it needs")
    c.release(id: 2)
    c.setHeldMods(shift)
    check(c.press(id: 3, usage: 0x2A, mods: 0, takesShiftFinger: false) == [rep(0, [0x2A])], "Backspace ignores the Shift finger")
    c.release(id: 3)
    c.setHeldMods(shift | cmd)
    check(c.effectiveReport() == rep(cmd, []), "a Cmd finger is sent at once")
    check(c.press(id: 4, usage: a, mods: 0) == [rep(shift | cmd, [a])], "Cmd+Shift+A")
    c.clearAll()
    check(c.effectiveReport() == .empty && c.press(id: 5, usage: a, mods: 0) == [rep(0, [a])], "nothing survives clearAll")
    c.clearAll()

    // A pulse leaves the held keys down, except the one it has to press itself.
    c.setHeldMods(cmd)
    _ = c.press(id: 1, usage: a, mods: 0)
    check(c.beginPulse(mods: 0, usage: sp) == [rep(cmd, [a, sp])], "pulse beside held keys")
    c.endPulse()
    check(c.effectiveReport() == rep(cmd, [a]), "held keys after the pulse")
    check(c.beginPulse(mods: 0, usage: a) == [rep(cmd, []), rep(cmd, [a])], "pulse of a held key")
    c.endPulse()
    check(c.effectiveReport() == rep(cmd, []), "the pulse lifted it")
    c.clearAll()
    // A field action keeps its own modifiers, even when fingers change mid-pulse.
    let option: UInt8 = 0x04
    c.setHeldMods(option)
    check(c.beginPulse(mods: cmd, usage: a, includeHeldModifiers: false) == [rep(cmd, [a])], "field shortcut")
    c.setHeldMods(cmd)
    c.endPulse()
    check(c.effectiveReport() == rep(cmd, []), "held Command between taps")
    check(c.beginPulse(mods: 0, usage: sp, includeHeldModifiers: false) == [rep(0, [sp])], "plain second tap")
    c.setHeldMods(option)
    check(c.effectiveReport() == rep(0, [sp]), "field tap ignores a new modifier")
    c.endPulse()
    check(c.effectiveReport() == rep(option, []), "restore the current finger")
    c.clearAll()

    // The Chinese/English key sends Shift with no other key.
    check(c.beginPulse(mods: shift, usage: 0) == [rep(shift, [])], "lone Shift pulse was dropped")
    c.endPulse()
    check(c.effectiveReport() == .empty, "lone Shift pulse was not released")

    // Never more than six keys, and the newest one is always among them.
    for i in 0..<8 { _ = c.press(id: i, usage: UInt8(0x10 + i), mods: 0) }
    check(c.effectiveReport().keys == [0x12, 0x13, 0x14, 0x15, 0x16, 0x17], "six keys at most: \(c.effectiveReport())")
    check(c.beginPulse(mods: 0, usage: sp).last?.keys == [0x13, 0x14, 0x15, 0x16, 0x17, sp], "a pulse fits in too")
}

/// Random fingers: whatever the order of presses, lifts and pulses, no key outlives its finger, and
/// Shift never goes down and up without a key in between.
func testComposerNeverSticks() {
    var rng = SystemRandomNumberGenerator()
    for _ in 0..<2000 {
        var c = OPDHidStateComposer()
        var down: Set<Int> = []
        var last = OPDHidReport.empty
        var shiftSawKey = true
        func see(_ r: OPDHidReport) {
            let newKey = r.keys.contains { !last.keys.contains($0) }
            if r.mods & 2 != 0 && last.mods & 2 == 0 { shiftSawKey = newKey }
            if r.mods & 2 != 0 && newKey { shiftSawKey = true }
            if r.mods & 2 == 0 && last.mods & 2 != 0 { check(shiftSawKey, "lone Shift: \(last) -> \(r)") }
            check(r.keys.count <= 6 && Set(r.keys).count == r.keys.count, "bad report \(r)")
            last = r
        }
        for _ in 0..<40 {
            switch Int.random(in: 0..<6, using: &rng) {
            case 0, 1:
                let id = Int.random(in: 0..<5, using: &rng)
                down.insert(id)
                c.press(id: id, usage: UInt8.random(in: 4..<8, using: &rng), mods: Bool.random(using: &rng) ? 2 : 0,
                        takesShiftFinger: Bool.random(using: &rng)).forEach(see)
            case 2, 3:
                if let id = down.randomElement(using: &rng) { down.remove(id); c.release(id: id); see(c.effectiveReport()) }
            case 4:
                c.setHeldMods([0, 2, 8, 10].randomElement(using: &rng)!)
                see(c.effectiveReport())
            default:
                c.beginPulse(mods: Bool.random(using: &rng) ? 2 : 0, usage: UInt8.random(in: 4..<9, using: &rng)).forEach(see)
                c.endPulse()
                see(c.effectiveReport())
            }
        }
        for id in down { c.release(id: id); see(c.effectiveReport()) }
        c.setHeldMods(0)
        see(c.effectiveReport())
        check(last == .empty, "stuck after every finger lifted: \(last)")
    }
}

func testPasswordBackspaceAndContext(_ keys: [OPDEngineKeyRect]) {
    let bsPt = centerOf("backspace", in: keys)

    // Password field Backspace guard:
    // macOS NSSecureTextField ignores Option+Backspace (deleteWordBackward:), so a left-swipe on
    // Backspace may not escalate to wordLevel=true.
    do {
        let pwSm = OPDKeyStrokeStateMachine()
        pwSm.isPasswordField = true
        pwSm.config.enableBackspaceSwipe = true
        let d0 = pwSm.handleTouchDown(touchID: 20, point: bsPt, timestamp: 5.0, keys: keys)
        check(d0 == [.holdNextKey(touchID: 20), .emitBackspace(wordLevel: false)], "Password initial Backspace must be char-level, got \(d0)")
        let swPw = pwSm.handleTouchMove(touchID: 20, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 6.55, keys: keys)
        check(swPw == [.emitBackspace(wordLevel: false)], "Password left-swipe Backspace must stay char-level, got \(swPw)")
        _ = pwSm.handleTouchUp(touchID: 20, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 6.60, keys: keys)
    }

    // Backspace & clearContext sync typedBuffer accurately
    let sm = OPDKeyStrokeStateMachine()
    for (i, ch) in ["h", "e", "l", "x"].enumerated() {
        _ = sm.handleTouchDown(touchID: i + 1, point: centerOf(ch, in: keys), timestamp: Double(i) * 0.1, keys: keys)
        _ = sm.handleTouchUp(touchID: i + 1, point: centerOf(ch, in: keys), timestamp: Double(i) * 0.1 + 0.04, keys: keys)
    }
    check(sm.typedBuffer == "helx", "Expected buffer 'helx'")
    _ = sm.handleTouchDown(touchID: 9, point: bsPt, timestamp: 0.5, keys: keys)
    _ = sm.handleTouchUp(touchID: 9, point: bsPt, timestamp: 0.54, keys: keys)
    check(sm.typedBuffer == "hel", "Backspace must sync typedBuffer to 'hel', got '\(sm.typedBuffer)'")
    sm.appendContext(".com")
    check(sm.typedBuffer == "hel.com", "appendContext mismatch: '\(sm.typedBuffer)'")
    sm.clearContext()
    check(sm.typedBuffer.isEmpty, "clearContext must empty buffer")
}

func testKeyFlickSwipeDeleteAndModifiers(_ keys: [OPDEngineKeyRect]) {
    let sm = OPDKeyStrokeStateMachine()
    check(!sm.config.enableKeyFlick, "Key Flick must be off by default")
    sm.config.enableKeyFlick = true
    // 1. Downward flick on 'q' -> '1' (16 pt, ±35°, zero Backspace hack!)
    let qPt = centerOf("q", in: keys)
    let a0 = sm.handleTouchDown(touchID: 10, point: qPt, timestamp: 1.0, keys: keys)
    check(a0.isEmpty, "Touch down must wait before commit")
    let a1 = sm.handleTouchMove(touchID: 10, point: CGPoint(x: qPt.x + 4, y: qPt.y + 18), timestamp: 1.08, keys: keys)
    check(a1 == [.emitChar(keyID: "q", char: "1", isFlick: true, uppercase: false)], "Expected flick '1', got \(a1)")
    let a2 = sm.handleTouchUp(touchID: 10, point: CGPoint(x: qPt.x + 4, y: qPt.y + 20), timestamp: 1.11, keys: keys)
    check(a2.isEmpty, "Already committed flick must not double-emit on up")

    // 2. Slide-off cancel (> 78 pt away) emits nothing!
    _ = sm.handleTouchDown(touchID: 12, point: qPt, timestamp: 2.0, keys: keys)
    let cancelActs = sm.handleTouchUp(touchID: 12, point: CGPoint(x: qPt.x, y: qPt.y - 110), timestamp: 2.1, keys: keys)
    check(cancelActs.isEmpty, "Slide-off cancel must emit nothing, got \(cancelActs)")

    // 3. Backspace left-swipe: off by default, one word per step when on
    let bsPt = centerOf("backspace", in: keys)
    check(sm.handleTouchDown(touchID: 14, point: bsPt, timestamp: 2.5, keys: keys) == [.holdNextKey(touchID: 14), .emitBackspace(wordLevel: false)],
          "Backspace deletes on landing")
    check(sm.handleTouchMove(touchID: 14, point: CGPoint(x: bsPt.x - 70, y: bsPt.y), timestamp: 2.6, keys: keys).isEmpty,
          "a swipe from Backspace deletes nothing more by default")
    check(sm.handleTouchUp(touchID: 14, point: CGPoint(x: bsPt.x - 70, y: bsPt.y), timestamp: 2.7, keys: keys).isEmpty, "nor on the lift")
    sm.config.enableBackspaceSwipe = true
    _ = sm.handleTouchDown(touchID: 15, point: bsPt, timestamp: 3.0, keys: keys)
    let sw1 = sm.handleTouchMove(touchID: 15, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 3.08, keys: keys)
    check(sw1 == [.emitBackspace(wordLevel: true)], "Backspace left-swipe must emit word-level delete, got \(sw1)")
    _ = sm.handleTouchUp(touchID: 15, point: CGPoint(x: bsPt.x - 36, y: bsPt.y), timestamp: 3.12, keys: keys)

    // Two swipes in one touch are two taps; none of them is a held key.
    _ = sm.handleTouchDown(touchID: 17, point: bsPt, timestamp: 3.5, keys: keys)
    let sw2 = sm.handleTouchMove(touchID: 17, point: CGPoint(x: bsPt.x - 70, y: bsPt.y), timestamp: 3.6, keys: keys)
    check(sw2 == [.emitBackspace(wordLevel: true), .emitBackspace(wordLevel: true)], "two swipe steps: \(sw2)")
    _ = sm.handleTouchUp(touchID: 17, point: bsPt, timestamp: 3.7, keys: keys)

    // A finger resting on Backspace trembles; two seconds of it must not add up to a swipe.
    _ = sm.handleTouchDown(touchID: 16, point: bsPt, timestamp: 4.0, keys: keys)
    for i in 1...240 {
        let acts = sm.handleTouchMove(touchID: 16, point: CGPoint(x: bsPt.x + (i % 2 == 0 ? 0.4 : -0.4), y: bsPt.y),
                                      timestamp: 4.0 + Double(i) / 120, keys: keys)
        check(acts.isEmpty, "Resting tremble swiped a word away at move \(i): \(acts)")
    }
    _ = sm.handleTouchUp(touchID: 16, point: bsPt, timestamp: 6.1, keys: keys)

    // 4. Modifier 3-state tracker
    var mt = OPDModifierTracker()
    check(mt.toggleTap(bit: 0x08, timestamp: 1.0) == .oneShot, "1st tap -> oneShot")
    check(mt.toggleTap(bit: 0x08, timestamp: 1.2) == .locked, "2nd tap within 360ms -> locked")
    check(mt.toggleTap(bit: 0x08, timestamp: 2.0) == .off, "3rd tap -> off")
    _ = mt.toggleTap(bit: 0x02, timestamp: 3.0)
    check(mt.consumeOneShots() && mt.state(for: 0x02) == .off, "consumeOneShots must clear oneShot")

    // Backspace uses the non-Shift one-shots, leaving Shift for the next letter.
    mt.setState(.oneShot, for: 0x08)
    mt.setState(.oneShot, for: 0x02)
    mt.setState(.locked, for: 0x04)
    check(mt.consumeOneShots(matching: 0x0C), "used Command is consumed")
    check(mt.stickyMask() == 0x06, "unused Shift and locked Option survive Backspace")
    check(!mt.consumeOneShots(matching: 0x0C), "no matching one-shot is left")
    check(mt.consumeOneShots() && mt.stickyMask() == 0x04, "plain consumption keeps locks")
}

/// Without the slide gesture the key is the one the finger landed on. With it, a tap still types that
/// key however the finger rolls, and only a deliberate slide changes it.
func testSlideToAnotherLetter(_ keys: [OPDEngineKeyRect]) {
    let g = keys.first { $0.id == "g" }!.hitFrame
    let landed = CGPoint(x: g.maxX - 4, y: g.midY)
    func typed(_ path: [(dx: CGFloat, dy: CGFloat, t: Double)], next: Bool = false, flick: Bool = false, slide: Bool = true) -> [String] {
        let sm = OPDKeyStrokeStateMachine()
        sm.config.enableSlideRetarget = slide
        sm.config.enableKeyFlick = flick
        var out = sm.handleTouchDown(touchID: 1, point: landed, timestamp: 1, keys: keys)
        for p in path.dropLast() {
            out += sm.handleTouchMove(touchID: 1, point: CGPoint(x: landed.x + p.dx, y: landed.y + p.dy), timestamp: 1 + p.t, keys: keys)
        }
        let last = path.last!
        let end = CGPoint(x: landed.x + last.dx, y: landed.y + last.dy)
        if next {
            out += sm.handleTouchMove(touchID: 1, point: end, timestamp: 1 + last.t, keys: keys)
            out += sm.handleTouchDown(touchID: 2, point: centerOf("space", in: keys), timestamp: 1 + last.t, keys: keys)
        }
        out += sm.handleTouchUp(touchID: 1, point: end, timestamp: 1 + last.t, keys: keys)
        return out.compactMap { if case .emitChar(_, let ch, _, _) = $0 { return ch } else { return nil } }
    }
    check(!OPDEngineConfig().enableSlideRetarget, "the slide gesture is off by default")
    for next in [false, true] {
        check(typed([(30, 0, 0.05), (30, 0, 0.15), (96, 0, 0.60), (96, 0, 0.90)], next: next, slide: false) == ["g"],
              "a typed key is never changed or typed twice")
    }
    // 'h' starts 4 pt to the right, 'b'/'v' below, 't'/'y' above.
    check(typed([(6, 0, 0.05)]) == ["g"], "crossing the gap keeps the key")
    check(typed([(6, 0, 0.1), (6, 0, 0.9)]) == ["g"], "resting just past the edge keeps the key")
    check(typed([(30, 0, 0.05), (30, 0, 0.12)]) == ["g"], "a short tap that rolls far keeps the key")
    check(typed([(4, 45, 0.05), (4, 45, 0.12)]) == ["g"], "a short tap that rolls down a row keeps the key")
    check(typed([(4, -45, 0.05), (4, -45, 0.12)]) == ["g"], "a short tap that rolls up a row keeps the key")
    check(typed([(30, 0, 0.05), (30, 0, 0.15), (30, 0, 0.30)]) == ["h"], "a slide that stays on the other key changes it")
    check(typed([(4, -45, 0.1), (4, -45, 0.5)]) == ["t"] || typed([(4, -45, 0.1), (4, -45, 0.5)]) == ["y"], "sliding works between rows")
    check(typed([(30, 0, 0.1), (0, 0, 0.2), (30, 0, 0.4), (30, 0, 0.5)]) == ["g"], "the stay is counted from the last arrival")
    check(typed([(30, 0, 0.1), (0, 0, 0.5)]) == ["g"], "sliding back keeps the key")
    check(typed([(30, 0, 0.1), (96, 0, 0.4), (96, 0, 0.7)]) == ["j"], "a long deliberate slide types the key it ends on")
    check(typed([(30, 0, 0.05), (30, 0, 0.10)], next: true) == ["g"], "the next key must not make a roll count as a slide")

    // Downward rolls never type the corner symbol while typing, with the gesture off or on.
    for dy: CGFloat in [9, 12, 15] {
        for flick in [false, true] {
            check(typed([(0, dy, 0.05), (0, dy, 0.08)], next: true, flick: flick) == ["g"], "rollover after a \(dy) pt roll, flick=\(flick)")
            check(typed([(0, dy, 0.05), (0, dy, 0.08)], flick: flick) == ["g"], "lift after a \(dy) pt roll, flick=\(flick)")
        }
    }
    check(typed([(0, 24, 0.05), (0, 24, 0.08)]) == ["g"], "no flick while the gesture is off")
    check(typed([(0, 24, 0.05), (0, 24, 0.08)], flick: true) == ["*"], "flick while it is on")
    check(typed([(0, 12, 0.3), (0, 24, 0.6)], flick: true) == ["g"], "a slow downward roll is not a flick")
}

/// A space is a space and a letter is lowercase unless Shift was pressed, as on a physical keyboard.
func testSpaceReturnAndShift(_ keys: [OPDEngineKeyRect]) {
    let sm = OPDKeyStrokeStateMachine()
    func letter(_ ch: String, upper: Bool = false) -> OPDEngineAction { .emitChar(keyID: "a", char: ch, isFlick: false, uppercase: upper) }
    _ = tap(sm, "a", touch: 1, at: 1.0, keys: keys)
    check(tap(sm, "space", touch: 2, at: 1.12, keys: keys) == [.emitSpace], "first space")
    check(tap(sm, "space", touch: 3, at: 1.24, keys: keys) == [.emitSpace], "a quick second space is a space too")
    check(tap(sm, "a", touch: 4, at: 1.50, keys: keys) == [letter("a")], "a letter after two spaces stays lowercase")
    check(tap(sm, "return", touch: 5, at: 1.70, keys: keys) == [.emitReturn], "return types only return")
    check(tap(sm, "a", touch: 6, at: 1.90, keys: keys) == [letter("a")], "a letter on a new line stays lowercase")

    sm.shiftEngaged = true
    check(tap(sm, "a", touch: 7, at: 2.1, keys: keys) == [letter("A", upper: true)], "Shift reaches the letter")
    check(tap(sm, "a", touch: 8, at: 2.3, keys: keys) == [letter("a")], "Shift lasts for one letter")

    sm.setLayerIsNonLetters(true)
    check(tap(sm, "space", touch: 9, at: 2.5, keys: keys).contains(.requestReturnToLettersLayer), "123->ABC")
}

/// Return goes down when its finger lands, as on a physical keyboard, and keeps its place in arrival
/// order: a letter grazed while Return is held is typed after it, a letter still waiting for its lift is
/// typed before it, and neither the lift nor a lost touch of Return types anything more.
/// Backspace swipes count net travel to the left, so a finger rocking back and forth deletes no word.
func testReturnOrderAndBackspaceRocking(_ keys: [OPDEngineKeyRect]) {
    let retPt = centerOf("return", in: keys)
    let lPt = centerOf("l", in: keys)
    func letter(_ ch: String) -> OPDEngineAction { .emitChar(keyID: ch, char: ch, isFlick: false, uppercase: false) }

    let sm = OPDKeyStrokeStateMachine()
    check(sm.handleTouchDown(touchID: 1, point: retPt, timestamp: 1.0, keys: keys) == [.holdNextKey(touchID: 1), .emitReturn],
          "Return is typed when it lands")
    check(sm.handleTouchDown(touchID: 2, point: lPt, timestamp: 1.05, keys: keys) == [.holdNextKey(touchID: 2), letter("l")],
          "a letter grazed while Return is held comes after it and adds no Return")
    check(sm.handleTouchUp(touchID: 2, point: lPt, timestamp: 1.08, keys: keys).isEmpty, "the letter's lift types nothing")
    check(sm.handleTouchUp(touchID: 1, point: retPt, timestamp: 1.20, keys: keys).isEmpty, "Return's lift types nothing")

    _ = sm.handleTouchDown(touchID: 3, point: retPt, timestamp: 2.0, keys: keys)
    _ = sm.handleTouchDown(touchID: 4, point: lPt, timestamp: 2.05, keys: keys)
    sm.handleTouchCancel(touchID: 3)
    check(sm.handleTouchUp(touchID: 4, point: lPt, timestamp: 2.10, keys: keys).isEmpty, "a lost Return touch types nothing later")
    check(sm.handleTouchUp(touchID: 3, point: retPt, timestamp: 2.12, keys: keys).isEmpty, "nor does a release that comes after the loss")

    sm.config.enableKeyFlick = true
    check(sm.handleTouchDown(touchID: 5, point: lPt, timestamp: 3.0, keys: keys).isEmpty, "a flick key waits for its lift")
    check(sm.handleTouchDown(touchID: 6, point: retPt, timestamp: 3.05, keys: keys) == [letter("l"), .holdNextKey(touchID: 6), .emitReturn],
          "a letter that was down first is typed before Return")
    check(sm.handleTouchUp(touchID: 5, point: lPt, timestamp: 3.08, keys: keys).isEmpty, "and only once")
    _ = sm.handleTouchUp(touchID: 6, point: retPt, timestamp: 3.10, keys: keys)

    let bs = OPDKeyStrokeStateMachine()
    bs.config.enableBackspaceSwipe = true
    let bsPt = centerOf("backspace", in: keys)
    _ = bs.handleTouchDown(touchID: 7, point: bsPt, timestamp: 4.0, keys: keys)
    var t = 4.0
    for _ in 0..<20 {
        for dx: CGFloat in [-8, 0] {
            t += 0.03
            let acts = bs.handleTouchMove(touchID: 7, point: CGPoint(x: bsPt.x + dx, y: bsPt.y), timestamp: t, keys: keys)
            check(acts.isEmpty, "rocking 8 pt left and back deleted at \(t): \(acts)")
        }
    }
    for p in [CGPoint(x: bsPt.x - 20, y: bsPt.y + 50), CGPoint(x: bsPt.x, y: bsPt.y + 50), CGPoint(x: bsPt.x - 20, y: bsPt.y)] {
        t += 0.03
        check(bs.handleTouchMove(touchID: 7, point: p, timestamp: t, keys: keys).isEmpty,
              "coming back from a vertical excursion deleted at \(p)")
    }
    t += 0.03
    check(bs.handleTouchMove(touchID: 7, point: CGPoint(x: bsPt.x - 33, y: bsPt.y), timestamp: t, keys: keys) == [.emitBackspace(wordLevel: true)],
          "a steady 33 pt slide to the left deletes one word")
    for dx: CGFloat in [-25, -33, -25, -33, -25, -33] {
        t += 0.03
        check(bs.handleTouchMove(touchID: 7, point: CGPoint(x: bsPt.x + dx, y: bsPt.y), timestamp: t, keys: keys).isEmpty,
              "rocking after a deleted word deleted another at \(dx)")
    }
    _ = bs.handleTouchUp(touchID: 7, point: CGPoint(x: bsPt.x - 33, y: bsPt.y), timestamp: t + 0.03, keys: keys)
}

func testFloatingKeyboardQuadrantAvoidance() {
    let screen = CGRect(x: 0, y: 0, width: 672, height: 980) // below 28pt menu bar
    let floatSize = CGSize(width: 340, height: 258)

    // 1. Floating quadrant selection avoids focused rect in bottom-right
    let brFocus = CGRect(x: 450, y: 40, width: 200, height: 100)
    let flOrigin = OPDViewportAvoidancePlanner.planFloatingOrigin(focusedFrame: brFocus, floatingSize: floatSize, visibleScreenFrame: screen)
    let flRect = CGRect(origin: flOrigin, size: floatSize)
    check(!flRect.intersects(brFocus), "Floating keyboard must avoid bottom-right focus, got \(flRect)")

    // 2. Empty focused rect defaults to bottom-right quadrant
    let emptyOrigin = OPDViewportAvoidancePlanner.planFloatingOrigin(focusedFrame: .zero, floatingSize: floatSize, visibleScreenFrame: screen)
    check(emptyOrigin.x > screen.midX - 50 && emptyOrigin.y <= 20, "Empty focus should prefer bottom-right, got \(emptyOrigin)")

    let desktop = CGRect(x: 0, y: 0, width: 1260, height: 800)
    let right = CGRect(x: 894, y: 14, width: 352, height: 258)
    let left = CGRect(x: 14, y: 14, width: 352, height: 258)
    let first = CGRect(x: 95, y: 124, width: 466, height: 88)
    let second = CGRect(x: 682, y: 197, width: 466, height: 52)
    var focus = OPDViewportAvoidancePlanner.FloatingFocus()
    check(focus.origin(for: right, field: first, in: desktop) == right.origin, "keep the clear corner")
    check(focus.origin(for: right, field: second, in: desktop) == left.origin, "switch corners for a covered field")
    let drag = right.offsetBy(dx: -90, dy: 32)
    check(focus.origin(for: drag, field: second, in: desktop) == drag.origin, "keep a drag on repeated focus reports")
    check(focus.origin(for: drag, field: nil, in: desktop) == drag.origin, "no field position")
    check(focus.origin(for: drag, field: second, in: desktop) == left.origin, "a field position can arrive late")
    check(focus.origin(for: left, field: first, in: desktop) == right.origin, "return to the left field")
    check(focus.origin(for: drag, field: desktop, in: desktop) == drag.origin, "keep still if no corner is free")
}

func testWCAGContrastAndThreeTiers() {
    let extremeBackdrops: [(String, OPDRGBA)] = [
        ("white", OPDRGBA(1, 1, 1)),
        ("black", OPDRGBA(0, 0, 0)),
        ("green", OPDRGBA(0, 0.72, 0.25)),
        ("pink",  OPDRGBA(1, 0.15, 0.45)),
        ("blue",  OPDRGBA(0.05, 0.35, 1.0)),
    ]
    for isDark in [true, false] {
        for isFloating in [true, false] {
            let pal = OPDKeyboardPalette.resolve(isDark: isDark, isFloating: isFloating)
            for (bName, wall) in extremeBackdrops {
                let plate = pal.backdropTint.over(wall)
                let stdBg = pal.standardKeyBg.over(plate)
                let fnBg  = pal.functionKeyBg.over(plate)
                let accBg = pal.accentKeyBg.over(plate)
                let cStd = OPDRGBA.contrastRatio(pal.primaryFg, stdBg)
                let cFn  = OPDRGBA.contrastRatio(pal.primaryFg, fnBg)
                let cAcc = OPDRGBA.contrastRatio(pal.accentFg, accBg)
                let tag = "dark=\(isDark) float=\(isFloating) over \(bName)"
                check(cStd >= 4.5, "\(tag) standard key contrast \(cStd) < 4.5")
                check(cFn  >= 4.5, "\(tag) function key contrast \(cFn) < 4.5")
                check(cAcc >= 4.5, "\(tag) accent key contrast \(cAcc) < 4.5")
                // Verify visual separation between standard and function tiers
                let tierDiff = abs(stdBg.relativeLuminance - fnBg.relativeLuminance)
                check(tierDiff >= 0.04, "\(tag) std/fn luminance separation too small: \(tierDiff)")
            }
        }
    }
}

func testVariants() {
    let eVars = OPDIPadOSVariants.variants(for: "e")
    check(eVars.contains("é") && eVars.contains("è") && eVars.contains("ê"), "Missing 'e' accents")
    let dotVars = OPDIPadOSVariants.variants(for: ".")
    check(dotVars.contains("…") && dotVars.contains(".com"), "Missing '.' variants")
}

@main
struct KbdEngineSwiftTestMain {
    static func main() {
        let keys = buildIPadMiniKeyplane()
        testDynamicHitTestingAndDefaults(keys)
        testRolloverFastTwoThumbTyping(keys)
        testPressOnLanding(keys)
        testHidStateComposer()
        testComposerNeverSticks()
        testPasswordBackspaceAndContext(keys)
        testKeyFlickSwipeDeleteAndModifiers(keys)
        testSlideToAnotherLetter(keys)
        testSpaceReturnAndShift(keys)
        testReturnOrderAndBackspaceRocking(keys)
        testFloatingKeyboardQuadrantAvoidance()
        testWCAGContrastAndThreeTiers()
        testVariants()
        print("PASS: kbd_engine_swift_test (13/13 suites: defaults + rollover/spacebar + press on landing + HID composer + random fingers + password Backspace + flick/swipe-del/mods + slide to another letter + space, return and Shift + Return order and Backspace rocking + floating quadrant avoidance + WCAG>=4.5:1 + variants 100% GREEN)")
    }
}
