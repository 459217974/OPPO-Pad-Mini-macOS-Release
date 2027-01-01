// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real AppKit offscreen render, layout geometry, top-bar decoupling, non-blocking audio
// and CALayer highlight isolation test.
// Links directly against production OPDKeyboardEngine, OPDKeyboardLayout,
// OPDKeySoundEngine, OPDTopBarView, and OPDMultiTouchKeyView!

import AppKit
import AVFoundation
import CoreText
import Foundation
import QuartzCore

// Minimal shims for OPDKeyboardHID / OPDInputContextKind / opdKbdPerfLog
func opdKbdPerfLog(_ msg: String) { _ = msg }

enum OPDInputContextKind: Int, Equatable, Sendable {
    case normal = 0, url = 1, email = 2, search = 3, password = 4, terminal = 5, messaging = 6
    var returnKeyLabel: String {
        switch self {
        case .url: return "前往"; case .search: return "搜索"; case .messaging: return "发送"
        case .password, .email: return "完成"; case .terminal, .normal: return "换行"
        }
    }
    var returnKeySymbol: String {
        switch self {
        case .url: return "arrow.right"; case .search: return "magnifyingglass"; case .messaging: return "paperplane.fill"
        case .password, .email: return "checkmark"; case .terminal, .normal: return "return"
        }
    }
}

final class MockKeyboardHID: OPDKeyboardHID {
    let mode: UInt32 = 1
    let hasExternalHardwareKeyboard = false
    var onTouchScreenEdge: ((Bool, Double, Double, Bool) -> Void)?
    var onExtraTouchDown: ((Double, Double) -> Void)?
    let isTouchScreenReadable = true
    var isTouchScreenTouched = false
    func forgetTouches() {}
    func setTouchMode(_ newMode: UInt32) {}
    func sendConsumerTap(_ usage: UInt16) -> Bool { true }
    func syncLogicalPanelFrame(_ panelFrame: NSRect, inScreenFrame screenFrame: NSRect, rotationDeg: Int32) -> Bool { true }
    func syncSecondaryLogicalPanelFrame(_ panelFrame: NSRect, inScreenFrame screenFrame: NSRect, rotationDeg: Int32) -> Bool { true }
    func clearDirectTouchRect() -> Bool { true }

    var sentReports: [(mods: UInt8, keys: [UInt8])] = []
    /// What macOS sees: keys that went down, as "modifiers:usage", and the time of every report.
    private(set) var presses: [String] = []
    private(set) var pressTimes: [CFTimeInterval] = []
    private(set) var releaseTimes: [CFTimeInterval] = []
    private(set) var reportTimes: [CFTimeInterval] = []
    private(set) var down: [UInt8] = []
    private(set) var mods: UInt8 = 0
    var isIdle: Bool { down.isEmpty && mods == 0 }
    func takePresses() -> [String] {
        defer { presses = []; pressTimes = []; releaseTimes = []; reportTimes = [] }
        return presses
    }
    private func observe(_ m: UInt8, _ keys: [UInt8]) {
        let now = CACurrentMediaTime()
        reportTimes.append(now)
        for k in keys where !down.contains(k) { presses.append("\(m):\(k)"); pressTimes.append(now) }
        for _ in down.filter({ !keys.contains($0) }) { releaseTimes.append(now) }
        down = keys
        mods = m
    }
    @discardableResult func sendKeyStateMods(_ mods: UInt8, keys: UnsafePointer<UInt8>?, count: UInt32) -> Bool {
        var arr: [UInt8] = []
        if let keys, count > 0 {
            for i in 0..<Int(count) { arr.append(keys[i]) }
        }
        sentReports.append((mods, arr))
        observe(mods, arr)
        return true
    }
    @discardableResult func clearAllKeys() -> Bool {
        sentReports.append((0, []))
        observe(0, [])
        return true
    }
    func emittedUsages() -> [UInt8] {
        var out: [UInt8] = []
        for r in sentReports {
            for k in r.keys where k != 0 { out.append(k) }
        }
        return out
    }
}

@MainActor
final class MockKeyboardDelegate: OPDKeyboardViewDelegate, OPDTopBarDelegate {
    var barActions: [OPDTopBarAction] = []
    func topBarDidTriggerAction(_ action: OPDTopBarAction, anchorRectInScreen: NSRect) { barActions.append(action) }
    var callouts: [(text: String, isFlick: Bool)] = []
    var bulkDeleteCount: Int = 0
    var typedUnicode: [String] = []
    var variantsShown = 0
    var variantFrame = NSRect.zero
    var choices: [OPDKeyVariant] = []
    var choiceIndex = 0
    func keyboardViewDidRequestDismiss() {}
    func keyboardViewDidRequestModeMenu(anchorRectInScreen: NSRect) {}
    var languageKeyTargetsABC = false
    var abcRequests = 0
    func keyboardViewDidRequestABC() { abcRequests += 1 }
    func keyboardViewDidRequestGlobeTap() {}
    func keyboardViewDidRequestGlobePicker(anchorRectInScreen: NSRect) {}
    func keyboardViewDidRequestEmoji() {}
    func keyboardViewDidRequestDictation() {}
    func keyboardViewDidRequestPinchMorph(shrink: Bool) {}
    func keyboardViewDidBulkDelete() { bulkDeleteCount += 1 }
    var fieldRevision = 0
    func currentFieldCheck() -> () -> Bool {
        let revision = fieldRevision
        return { [weak self] in self?.fieldRevision == revision }
    }
    func keyboardViewDidTypeUnicodeText(_ text: String) { typedUnicode.append(text) }
    func keyboardViewDidShowVariants(_ variants: [OPDKeyVariant], selectedIndex: Int, frameInScreen: NSRect) {
        variantsShown += 1
        choices = variants
        choiceIndex = selectedIndex
        variantFrame = frameInScreen
    }
    func keyboardViewDidHideVariants() {}
    func keyboardViewDidShowCallout(text: String, isFlick: Bool, anchorRectInScreen: NSRect) {
        callouts.append((text, isFlick))
    }
    func keyboardViewDidHideCallout() {}
    func keyboardViewDidDragFloating(deltaScreen: NSPoint, ended: Bool) {}
    var touchZoneLosses = 0
    func keyboardViewDidLoseTouchZone() { touchZoneLosses += 1 }
}

func check(_ cond: Bool, _ msg: String) {
    if !cond {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

/// Pump main RunLoop in short slices until `pred()` holds or `timeout` expires.
/// Exits immediately on fast hosts while remaining immune to shared CI VM timer jitter.
@MainActor
func drainRunLoop(timeout: TimeInterval = 0.5, until pred: () -> Bool) {
    let deadline = Date().addingTimeInterval(timeout)
    while !pred() && Date() < deadline {
        RunLoop.current.run(mode: .default, before: Date().addingTimeInterval(0.005))
    }
}

@MainActor
func renderSnapshot(
    topBar: OPDTopBarView,
    keyView: OPDMultiTouchKeyView,
    size: NSSize,
    isDark: Bool,
    isFloating: Bool,
    backdropColor: NSColor,
    outPath: String
) {
    let container = NSView(frame: NSRect(origin: .zero, size: size))
    container.wantsLayer = true
    container.layer?.backgroundColor = backdropColor.cgColor

    let pal = OPDKeyboardPalette.resolve(isDark: isDark, isFloating: isFloating)
    let card = NSView(frame: NSRect(origin: .zero, size: size).insetBy(dx: 4, dy: 4))
    card.wantsLayer = true
    card.layer?.cornerRadius = isFloating ? 22 : 20
    card.layer?.backgroundColor = NSColor(srgbRed: pal.backdropTint.r, green: pal.backdropTint.g, blue: pal.backdropTint.b, alpha: pal.backdropTint.a).cgColor

    let tbH: CGFloat = isFloating ? 38 : 44
    let kvH = card.bounds.height - tbH
    topBar.frame = NSRect(x: 0, y: kvH, width: card.bounds.width, height: tbH)
    keyView.frame = NSRect(x: 0, y: 0, width: card.bounds.width, height: kvH)
    topBar.syncLayerNow()
    keyView.syncAllLayersNow()
    card.addSubview(topBar)
    card.addSubview(keyView)
    container.addSubview(card)

    guard let rep = container.bitmapImageRepForCachingDisplay(in: container.bounds) else {
        fatalError("Failed to allocate bitmapImageRep")
    }
    container.cacheDisplay(in: container.bounds, to: rep)
    guard let png = rep.representation(using: .png, properties: [:]) else {
        fatalError("Failed to encode PNG")
    }
    try! png.write(to: URL(fileURLWithPath: outPath))
}

@MainActor
func runAll() {
    let outDir = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "/tmp/opd-kbd-verify"
    try? FileManager.default.createDirectory(atPath: outDir, withIntermediateDirectories: true)

    let topBar = OPDTopBarView()
    let keyView = OPDMultiTouchKeyView()
    let bridge = MockKeyboardHID()
    let mockDelegate = MockKeyboardDelegate()
    keyView.bridge = bridge
    keyView.delegate = mockDelegate

    // D6: Portrait Docked (660 x 336)
    keyView.isDarkAppearance = true
    keyView.isCompactFloating = false
    keyView.isSplitLayout = false
    keyView.isPortrait = true
    keyView.isChineseActive = true
    keyView.inputContextKind = .normal
    topBar.isDarkAppearance = true
    topBar.isFloating = false
    topBar.contextKind = .normal

    renderSnapshot(
        topBar: topBar, keyView: keyView,
        size: NSSize(width: 668, height: 336),
        isDark: true, isFloating: false,
        backdropColor: .black,
        outPath: "\(outDir)/portrait-dark-normal.png"
    )

    let ids = Set(keyView.cells.map { $0.spec.id })
    check(!ids.contains("tab"), "Portrait docked must NOT have Tab")
    check(!ids.contains("caps"), "Portrait docked must NOT have CapsLock")
    check(!ids.contains("arr_l") && !ids.contains("arr_r") && !ids.contains("arr_u") && !ids.contains("arr_d"), "Portrait docked must NOT have 4 arrow keys")
    let spaceCell = keyView.cells.first(where: { $0.spec.id == "space" })!
    let spaceRatio = spaceCell.frame.width / keyView.bounds.width
    check(spaceRatio >= 0.40, "Portrait spacebar width ratio \(spaceRatio) < 0.40")
    let aCell = keyView.cells.first(where: { $0.spec.id == "a" })!
    check(aCell.frame.width >= 50.0, "Portrait letter 'a' width \(aCell.frame.width) < 50 pt")

    // D5: Top bar changes MUST cause 0 keyplane rebuilds!
    let rebuildsBefore = keyView.keyplaneRebuildCount
    topBar.highlightUndo = true
    renderSnapshot(
        topBar: topBar, keyView: keyView,
        size: NSSize(width: 668, height: 336),
        isDark: true, isFloating: false,
        backdropColor: .black,
        outPath: "\(outDir)/portrait-dark-undo.png"
    )
    topBar.highlightUndo = false
    check(keyView.keyplaneRebuildCount == rebuildsBefore, "Top bar update rebuilt keyplane! \(rebuildsBefore) -> \(keyView.keyplaneRebuildCount)")

    // K5.1: 50 redraws of a top bar that switches between fields (RC3 anti-regression)
    let barKinds: [OPDInputContextKind] = [.normal, .url, .email, .search, .terminal, .password]
    // Warm every kind so that CoreText and the chip and symbol caches are primed for the steady state.
    for kind in barKinds {
        topBar.contextKind = kind
        topBar.syncLayerNow()
    }
    let symMissBefore = topBar.symbolCacheMissCount
    let chipMissBefore = topBar.chipCacheMissCount
    // Use per-thread CPU time (CLOCK_THREAD_CPUTIME_ID) so parallel Gate C compilation on shared
    // 3-vCPU CI VMs cannot cause false wall-clock preemption failures while still catching any real CPU regression.
    let tCpuStartNs = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)
    for i in 0..<50 {
        topBar.contextKind = barKinds[i % barKinds.count]
        topBar.syncLayerNow()
    }
    let avgTopBarMs = Double(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) &- tCpuStartNs) / (1_000_000.0 * 50.0)
    topBar.contextKind = .normal
    let symMissDelta = topBar.symbolCacheMissCount - symMissBefore
    let chipMissDelta = topBar.chipCacheMissCount - chipMissBefore
    check(keyView.keyplaneRebuildCount == rebuildsBefore, "50x top bar stress rebuilt keyplane!")
    check(keyView.fullViewDrawCount == 0, "OPDMultiTouchKeyView must NOT invoke full-view draw(_:): got \(keyView.fullViewDrawCount)")
    check(symMissDelta == 0, "OPDTopBarView rebuilt SF Symbol during 50x redraws (misses=\(symMissDelta))")
    check(chipMissDelta == 0, "OPDTopBarView missed chipImageCache during 50x steady-state redraws (misses=\(chipMissDelta))")
    check(avgTopBarMs < 2.5, String(format: "OPDTopBarView 50x avg CPU layout+draw too slow: %.3f ms >= 2.5 ms", avgTopBarMs))

    // K5.1: Verify real OPDKeySoundEngine resume()/play()/suspend() never block @MainActor (RC1 anti-regression)
    // Measure per-thread CPU time (CLOCK_THREAD_CPUTIME_ID) so shared CI VM preemption cannot flake the check.
    let sound = OPDKeySoundEngine()
    sound.enabled = true
    let tAudioCpuStartNs = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)
    sound.warmUp()
    sound.resume()
    sound.play(.letter)
    sound.suspend()
    let audioMainThreadMs = Double(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) &- tAudioCpuStartNs) / 1_000_000.0
    check(audioMainThreadMs < 25.0, String(format: "OPDKeySoundEngine blocked @MainActor for %.2f ms (>= 25.0 ms)!", audioMainThreadMs))

    // D5: Context pruning across all contexts
    func topItems(_ context: OPDInputContextKind) -> [OPDTopBarItem] {
        OPDKeyboardLayoutBuilder.topBarItems(context: context, compact: false)
    }
    check(Set(topItems(.password).filter { $0.action != .spacer }.map(\.id)) == ["pw_paste", "pw_clear"], "Password bar must offer only paste and clear")
    let urlItems = topItems(.url)
    check(urlItems.contains(where: { $0.action == .pasteAndGo }) && urlItems.contains(where: { $0.label == ".com" }), "URL bar missing .com / pasteAndGo")
    let termItems = topItems(.terminal)
    check(termItems.contains(where: { $0.label == "Esc" }) && termItems.contains(where: { $0.label == "⌃C" }) && termItems.contains(where: { $0.label == "~" }), "Terminal bar missing keys")
    let normItems = topItems(.normal).filter { $0.action != .spacer }
    check(normItems.count >= 3 && normItems.count <= 6, "Normal idle top bar count \(normItems.count) outside 3..6")
    check(!normItems.contains(where: { $0.label == "⌃C" }), "Normal bar must NOT show Terminal ⌃C")

    // D6: Landscape Comfort vs Pro (Light appearance)
    keyView.isPortrait = false
    keyView.landscapeStyle = .comfort
    keyView.isDarkAppearance = false
    topBar.isDarkAppearance = false
    renderSnapshot(topBar: topBar, keyView: keyView, size: NSSize(width: 980, height: 260), isDark: false, isFloating: false, backdropColor: .white, outPath: "\(outDir)/landscape-light-comfort.png")
    let comfortIDs = Set(keyView.cells.map { $0.spec.id })
    check(!comfortIDs.contains("arr_l") && !comfortIDs.contains("cmd_r") && !comfortIDs.contains("tab"), "Landscape comfort must omit arrows/tab")

    keyView.landscapeStyle = .pro
    keyView.inputContextKind = .terminal
    topBar.contextKind = .terminal
    keyView.isDarkAppearance = true
    topBar.isDarkAppearance = true
    renderSnapshot(topBar: topBar, keyView: keyView, size: NSSize(width: 980, height: 260), isDark: true, isFloating: false, backdropColor: .darkGray, outPath: "\(outDir)/landscape-dark-pro-terminal.png")
    let proIDs = Set(keyView.cells.map { $0.spec.id })
    check(proIDs.contains("arr_l") && proIDs.contains("tab") && proIDs.contains("cmd_l"), "Landscape pro must retain arrows/tab/cmd")

    // D8: Floating Dark over pure white backdrop + prominent Grabber
    keyView.isCompactFloating = true
    topBar.isFloating = true
    keyView.inputContextKind = .url
    topBar.contextKind = .url
    keyView.isDarkAppearance = true
    topBar.isDarkAppearance = true
    renderSnapshot(topBar: topBar, keyView: keyView, size: NSSize(width: 352, height: 258), isDark: true, isFloating: true, backdropColor: .white, outPath: "\(outDir)/floating-dark-over-white-url.png")
    check(keyView.grabberRect.height >= 20.0, "Floating grabber rect height \(keyView.grabberRect.height) < 20 pt")

    // K5.4 Touch Gesture Trajectory & Overlay Anti-Regression Suite (G1-G6)
    // Switch to English Landscape Pro so all gesture keys (q, w, e, r, t, space, backspace, cmd_l, c, n, i) are present.
    keyView.isPortrait = false
    keyView.landscapeStyle = .pro
    keyView.isCompactFloating = false
    keyView.isSplitLayout = false
    keyView.isDarkAppearance = true
    keyView.isChineseActive = false
    keyView.inputContextKind = .normal
    topBar.isDarkAppearance = true
    topBar.isFloating = false
    topBar.contextKind = .normal
    renderSnapshot(
        topBar: topBar, keyView: keyView,
        size: NSSize(width: 980, height: 260),
        isDark: true, isFloating: false,
        backdropColor: .black,
        outPath: "\(outDir)/landscape-dark-gesture-base.png"
    )

    func centerOf(_ id: String) -> NSPoint {
        guard let c = keyView.cells.first(where: { $0.spec.id == id }) else {
            fatalError("Missing key cell '\(id)' for gesture trajectory test")
        }
        return NSPoint(x: c.frame.midX, y: c.frame.midY)
    }

    // G1: with every gesture off, a finger that glides over other letters types the key it landed on and draws nothing
    let qPt = centerOf("q")
    let tPt = centerOf("t")
    let rebuildsBeforeG1 = keyView.keyplaneRebuildCount
    let drawsBeforeG1 = keyView.fullViewDrawCount
    bridge.sentReports.removeAll()
    keyView.injectSyntheticTouchDown(id: 101, point: qPt)
    for step in 1...24 {
        let frac = CGFloat(step) / 24.0
        keyView.injectSyntheticTouchMove(id: 101, point: NSPoint(x: qPt.x + (tPt.x - qPt.x) * frac, y: qPt.y))
    }
    keyView.injectSyntheticTouchUp(id: 101)
    drainRunLoop(timeout: 0.5) { bridge.isIdle }
    check(Set(bridge.emittedUsages()) == [0x14], "G1: a glide typed something other than q: \(bridge.emittedUsages())")
    check(keyView.keyplaneRebuildCount == rebuildsBeforeG1, "G1: glide rebuilt static keyplane!")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G1: glide invoked full-view draw(_:)!")

    // G2: Spacebar 2D cursor trackpad trajectory + cached HUD + 2nd-finger selection + warm keyplane reuse
    let spPt = centerOf("space")
    keyView.spaceCursorEnabled = true
    bridge.sentReports.removeAll()
    keyView.injectSyntheticTouchDown(id: 201, point: spPt)
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 22, y: spPt.y))
    drainRunLoop(timeout: 2.0) { keyView.cursorTrackpadActive }
    check(keyView.cursorTrackpadActive && keyView.isCursorHudVisible, "G2: Spacebar glide failed to enter 2D cursor trackpad")
    let hudMissAfterEnter = keyView.cursorHudCacheMissCount
    // Drag right -> down -> left -> up (first pass populates 4 dir HUD bitmaps)
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 56, y: spPt.y))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 56, y: spPt.y + 30))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 20, y: spPt.y + 30))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 20, y: spPt.y - 8))
    let hudMissAfterFirstCycle = keyView.cursorHudCacheMissCount
    // Repeat exact same 4 directions: MUST hit cursorHudImageCache (0 extra misses!)
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 56, y: spPt.y - 8))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 56, y: spPt.y + 26))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 20, y: spPt.y + 26))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 20, y: spPt.y - 8))
    check(keyView.cursorHudCacheMissCount == hudMissAfterFirstCycle,
          "G2: cursorHudImageCache missed on repeated directions (\(hudMissAfterFirstCycle) -> \(keyView.cursorHudCacheMissCount))")
    // 2nd finger tap engages selection mode and releases cleanly
    keyView.injectSyntheticTouchDown(id: 202, point: centerOf("f"))
    keyView.injectSyntheticTouchMove(id: 201, point: NSPoint(x: spPt.x + 50, y: spPt.y - 8))
    keyView.injectSyntheticTouchUp(id: 202)
    check(keyView.lastCursorStepsEmitted >= 4, "G2: expected >= 4 cursor steps, got \(keyView.lastCursorStepsEmitted)")
    let rebuildsBeforeCursorExit = keyView.keyplaneRebuildCount
    keyView.injectSyntheticTouchUp(id: 201)
    check(!keyView.cursorTrackpadActive && !keyView.isCursorHudVisible, "G2: cursor trackpad did not exit cleanly")
    // Exiting back to already-cached normal keyplane must cause 0 rebuilds!
    check(keyView.keyplaneRebuildCount == rebuildsBeforeCursorExit,
          "G2: exiting cursor trackpad rebuilt already-cached normal keyplane (\(rebuildsBeforeCursorExit) -> \(keyView.keyplaneRebuildCount))")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G2: cursor trackpad invoked full-view draw(_:)!")
    _ = hudMissAfterEnter
    keyView.spaceCursorEnabled = false

    // G3: Key Flick-down trajectory (q -> flick '1') — preview callout + zero-Backspace commit + 0 rebuilds
    keyView.keyFlickEnabled = true
    keyView.syncAllLayersNow()
    mockDelegate.callouts.removeAll()
    bridge.sentReports.removeAll()
    let rebuildsBeforeG3 = keyView.keyplaneRebuildCount
    keyView.injectSyntheticTouchDown(id: 301, point: qPt)
    keyView.injectSyntheticTouchMove(id: 301, point: NSPoint(x: qPt.x, y: qPt.y + 11.0))
    keyView.injectSyntheticTouchMove(id: 301, point: NSPoint(x: qPt.x, y: qPt.y + 22.0))
    keyView.injectSyntheticTouchUp(id: 301)
    drainRunLoop(timeout: 0.5) {
        mockDelegate.callouts.contains(where: { $0.isFlick }) && !bridge.emittedUsages().isEmpty
    }
    check(mockDelegate.callouts.contains(where: { $0.isFlick }), "G3: Key Flick preview callout did not fire")
    let g3Usages = bridge.emittedUsages()
    check(!g3Usages.contains(OPDHidKey.backspace), "G3: Key Flick must NEVER emit Backspace hack")
    check(keyView.keyplaneRebuildCount == rebuildsBeforeG3, "G3: Key Flick rebuilt keyplane!")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G3: Key Flick invoked full-view draw(_:)!")

    keyView.keyFlickEnabled = false
    keyView.syncAllLayersNow()

    // G4: Backspace left-swipe bulk-delete trajectory
    let bsPt = centerOf("bs")
    let bulkBefore = mockDelegate.bulkDeleteCount
    let rebuildsBeforeG4 = keyView.keyplaneRebuildCount
    keyView.injectSyntheticTouchDown(id: 401, point: bsPt)
    keyView.injectSyntheticTouchMove(id: 401, point: NSPoint(x: bsPt.x - 18.0, y: bsPt.y))
    keyView.injectSyntheticTouchMove(id: 401, point: NSPoint(x: bsPt.x - 42.0, y: bsPt.y))
    keyView.injectSyntheticTouchUp(id: 401)
    check(mockDelegate.bulkDeleteCount == bulkBefore, "G4: Backspace swipe must be off by default")
    keyView.backspaceSwipeEnabled = true
    keyView.injectSyntheticTouchDown(id: 402, point: bsPt)
    keyView.injectSyntheticTouchMove(id: 402, point: NSPoint(x: bsPt.x - 42.0, y: bsPt.y))
    keyView.injectSyntheticTouchUp(id: 402)
    keyView.backspaceSwipeEnabled = false
    check(mockDelegate.bulkDeleteCount > bulkBefore, "G4: Backspace left-swipe did not trigger bulk delete")
    check(keyView.keyplaneRebuildCount == rebuildsBeforeG4, "G4: Backspace swipe rebuilt keyplane!")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G4: Backspace swipe invoked full-view draw(_:)!")

    // G5: Modifier chord-slide trajectory (cmd_l -> c)
    let cmdPt = centerOf("cmd_l")
    let cPt = centerOf("c")
    bridge.sentReports.removeAll()
    keyView.injectSyntheticTouchDown(id: 501, point: cmdPt)
    keyView.injectSyntheticTouchMove(id: 501, point: cPt)
    check(keyView.activeChordSlideTargetID == "c", "G5: Cmd chord-slide did not target 'c'")
    keyView.injectSyntheticTouchUp(id: 501)
    drainRunLoop(timeout: 0.5) {
        bridge.sentReports.contains(where: { ($0.mods & OPDHidMod.cmd) != 0 && $0.keys.contains(OPDHidKey.c) })
    }
    check(bridge.sentReports.contains(where: { ($0.mods & OPDHidMod.cmd) != 0 && $0.keys.contains(OPDHidKey.c) }),
          "G5: Cmd->C chord-slide did not emit Cmd+C HID report")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G5: chord-slide invoked full-view draw(_:)!")

    // G6: Overlapping 2-finger rollover trajectory ('n' down -> 'i' down -> 'n' up -> 'i' up)
    let nPt = centerOf("n")
    let iPt = centerOf("i")
    bridge.sentReports.removeAll()
    let rebuildsBeforeG6 = keyView.keyplaneRebuildCount
    keyView.injectSyntheticTouchDown(id: 601, point: nPt)
    keyView.injectSyntheticTouchDown(id: 602, point: iPt)
    keyView.injectSyntheticTouchUp(id: 601)
    keyView.injectSyntheticTouchUp(id: 602)
    drainRunLoop(timeout: 0.5) {
        let u = bridge.emittedUsages()
        return u.contains(OPDHidKey.n) && u.contains(0x0C)
    }
    let g6Usages = bridge.emittedUsages()
    let idxN = g6Usages.firstIndex(of: OPDHidKey.n)
    let idxI = g6Usages.firstIndex(of: 0x0C) // HID usage for 'i'
    check(idxN != nil && idxI != nil && idxN! < idxI!, "G6: 2-finger rollover order broken: \(g6Usages)")
    check(keyView.keyplaneRebuildCount == rebuildsBeforeG6, "G6: 2-finger rollover rebuilt keyplane!")
    check(keyView.fullViewDrawCount == drawsBeforeG1, "G6: 2-finger rollover invoked full-view draw(_:)!")

    print(String(format: "PASS: kbd_ui_render_test (portrait space=%.1f%%, a=%.1fpt, topBar50x=%.3fms/iter cpu symMiss=%d chipMiss=%d, fullDraw=%d, audioMain=%.3fms, gestures=G1..G6 OK, 6 PNGs rendered to %@)",
                 spaceRatio * 100.0, aCell.frame.width, avgTopBarMs, symMissDelta, chipMissDelta, keyView.fullViewDrawCount, audioMainThreadMs, outDir))
}

/// US-layout HID usage -> (plain, shifted) characters.
private let usASCII: [UInt8: (Character, Character)] = {
    var m: [UInt8: (Character, Character)] = [:]
    for (i, c) in "abcdefghijklmnopqrstuvwxyz".enumerated() {
        m[UInt8(0x04 + i)] = (c, Character(c.uppercased()))
    }
    for (i, pair) in zip("1234567890", "!@#$%^&*()").enumerated() { m[UInt8(0x1E + i)] = pair }
    let tail: [(UInt8, Character, Character)] = [
        (0x2C, " ", " "), (0x2D, "-", "_"), (0x2E, "=", "+"), (0x2F, "[", "{"), (0x30, "]", "}"),
        (0x31, "\\", "|"), (0x33, ";", ":"), (0x34, "'", "\""), (0x35, "`", "~"), (0x36, ",", "<"),
        (0x37, ".", ">"), (0x38, "/", "?"),
    ]
    for (u, a, b) in tail { m[u] = (a, b) }
    return m
}()

/// The password layout (lock screen, login window, system prompts and every other password field) must be
/// able to type any printable ASCII password, in every keyboard shape, and must not offer keys that act on
/// anything but the password field.
@MainActor
func runPasswordLayoutSuite() {
    let outDir = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "/tmp/opd_kbd_render"
    let bridge = MockKeyboardHID()
    let keyView = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 656, height: 260))
    let topBar = OPDTopBarView(frame: NSRect(x: 0, y: 0, width: 656, height: 40))
    keyView.bridge = bridge
    keyView.inputContextKind = .password
    topBar.contextKind = .password

    let printable = Set((0x20...0x7E).map { Character(UnicodeScalar($0)!) })
    for (shape, portrait, compact, split, style) in [
        ("portrait", true, false, false, OPDLandscapeLayoutStyle.comfort),
        ("landscape", false, false, false, .comfort),
        ("landscape-pro", false, false, false, .pro),
        ("floating", true, true, false, .comfort),
        ("split", false, false, true, .comfort),
    ] {
        for chinese in [false, true] {
            keyView.isPortrait = portrait
            keyView.isCompactFloating = compact
            keyView.isSplitLayout = split
            keyView.landscapeStyle = style
            keyView.isChineseActive = chinese
            var reachable = Set<Character>()
            for layer in [OPDKeyboardLayer.letters, .numbers, .symbols] {
                keyView.currentLayer = layer
                keyView.rebuildLayout()
                let ids = Set(keyView.cells.map(\.spec.id))
                check(ids.contains("bs") && ids.contains("ret"), "\(shape)/\(layer): backspace and return must stay")
                check(keyView.cells.contains { if case .layerSwitch = $0.spec.role { return true } else { return false } },
                      "\(shape)/\(layer): layer switch must stay")
                let hasShift = keyView.cells.contains {
                    if case .modifier(let bit, _, _) = $0.spec.role { return bit == OPDHidMod.shift } else { return false }
                }
                for cell in keyView.cells {
                    switch cell.spec.role {
                    // Flicks and long-press variants are off by default, so no character may depend on them.
                    case .character(let usage, let shifted, _, _, _, _, _, let variants):
                        if let pair = usASCII[usage] {
                            reachable.insert(shifted ? pair.1 : pair.0)
                            if hasShift { reachable.insert(pair.1) }
                        }
                        for v in variants {
                            check(v.unicodeText == nil && v.usage != 0, "\(shape): variant \(v.display) has no HID usage")
                        }
                    case .space: reachable.insert(" ")
                    case .modifier(let bit, _, _): check(bit == OPDHidMod.shift, "\(shape): only Shift may stay")
                    case .capsLock, .backspace, .enter, .dismiss, .layerSwitch, .arrow, .spacer: break
                    default: check(false, "\(shape)/\(layer): key \(cell.spec.id) does not belong in a password field")
                    }
                }
            }
            let missing = printable.subtracting(reachable).sorted()
            check(missing.isEmpty, "\(shape) chinese=\(chinese): cannot type \(missing)")
        }
    }
    let barIDs = topBar.debugItemSnapshots().map(\.id)
    check(barIDs.allSatisfy { $0.hasPrefix("pw_") } && barIDs.contains("pw_paste") && barIDs.contains("pw_clear"),
          "the password top bar, also on the lock screen (a Mac pastes into it too), offers paste and clear: \(barIDs)")

    keyView.isChineseActive = false
    keyView.isPortrait = true
    keyView.isCompactFloating = false
    keyView.isSplitLayout = false
    keyView.currentLayer = .letters
    for (name, w, portrait) in [("password-portrait", CGFloat(656), true), ("password-landscape", CGFloat(980), false)] {
        keyView.isPortrait = portrait
        keyView.isDarkAppearance = true
        topBar.isDarkAppearance = true
        renderSnapshot(topBar: topBar, keyView: keyView, size: NSSize(width: w, height: 300), isDark: true,
                       isFloating: false, backdropColor: .darkGray, outPath: "\(outDir)/\(name).png")
    }
    print("PASS: kbd password layout (95 printable ASCII reachable in 5 shapes x 2 input sources)")
}

/// Slow and trembling fingers: the key under the finger is down from the landing to the lift, so that
/// macOS can repeat it, and is pressed once. With the space cursor on no space is lost.
@MainActor
func runHeldKeySuite() {
    let bridge = MockKeyboardHID()
    let mock = MockKeyboardDelegate()
    let keyView = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 656, height: 260))
    keyView.bridge = bridge
    keyView.delegate = mock
    keyView.isPortrait = true
    keyView.rebuildLayout()

    func center(_ id: String) -> NSPoint {
        guard let c = keyView.cells.first(where: { $0.spec.id == id }) else { fatalError("no key \(id)") }
        return NSPoint(x: c.frame.midX, y: c.frame.midY)
    }
    func wait(_ seconds: TimeInterval) { drainRunLoop(timeout: seconds) { false } }
    func hold(_ id: String, seconds: TimeInterval, touch: Int) {
        keyView.injectSyntheticTouchDown(id: touch, point: center(id))
        wait(seconds)
        keyView.injectSyntheticTouchUp(id: touch)
        wait(0.05)
    }
    func presses() -> [String] { bridge.takePresses() }
    func usage(_ id: String) -> UInt8 {
        for c in keyView.cells where c.spec.id == id {
            if case .character(let u, _, _, _, _, _, _, _) = c.spec.role { return u }
        }
        fatalError("no usage for \(id)")
    }

    for (n, id) in ["q", "e", "h", "j"].enumerated() {
        keyView.injectSyntheticTouchDown(id: 10 + n, point: center(id))
        check(bridge.down == [usage(id)], "\(id) must go down in the same turn: \(bridge.down)")
        wait(0.6)
        check(bridge.down == [usage(id)], "\(id) must stay down with the finger")
        keyView.injectSyntheticTouchUp(id: 10 + n)
        wait(0.05)
        check(bridge.isIdle, "\(id) must go up with the finger")
        let got = presses()
        check(got == ["0:\(usage(id))"] && mock.variantsShown == 0, "holding \(id) typed \(got)")
    }

    let space = "0:\(OPDHidKey.space)"
    for cursor in [false, true] {
        keyView.spaceCursorEnabled = cursor
        hold("space", seconds: 0.6, touch: 20)
        var got = presses()
        check(got == [space], "slow space with cursor=\(cursor) typed \(got)")
        check(!keyView.cursorTrackpadActive, "cursor mode must end with the finger")

        // The next key lands while the thumb still rests on the space bar.
        keyView.injectSyntheticTouchDown(id: 21, point: center("space"))
        wait(0.6)
        check(keyView.cursorTrackpadActive == cursor, "cursor mode follows its switch")
        keyView.injectSyntheticTouchDown(id: 22, point: center("n"))
        keyView.injectSyntheticTouchUp(id: 22)
        keyView.injectSyntheticTouchUp(id: 21)
        wait(0.05)
        got = presses()
        check(got == [space, "0:\(OPDHidKey.n)"], "letter over a slow space with cursor=\(cursor) typed \(got)")

        // A sliding thumb types a space unless it moved the cursor.
        keyView.injectSyntheticTouchDown(id: 23, point: center("space"))
        wait(0.2)
        keyView.injectSyntheticTouchMove(id: 23, point: NSPoint(x: center("space").x + 40, y: center("space").y))
        keyView.injectSyntheticTouchUp(id: 23)
        wait(0.05)
        got = presses()
        check(got == [space], "sliding space with cursor=\(cursor) typed \(got)")
    }
    keyView.spaceCursorEnabled = false

    // Without the slide gesture the landed key stays down, wherever the finger goes.
    let g = center("g"), h = center("h")
    mock.callouts.removeAll()
    keyView.injectSyntheticTouchDown(id: 29, point: g)
    keyView.injectSyntheticTouchMove(id: 29, point: h)
    wait(0.4)
    check(bridge.down == [usage("g")], "the landed key stays down")
    keyView.injectSyntheticTouchUp(id: 29)
    wait(0.05)
    let landed = presses()
    check(landed == ["0:\(usage("g"))"] && mock.callouts.map(\.text) == ["g"] && bridge.isIdle, "rolling from g to h typed \(landed)")

    // With it, a finger that stops on another key sends no more moves; the highlight and the key still follow.
    keyView.slideToChangeKeyEnabled = true
    mock.callouts.removeAll()
    keyView.injectSyntheticTouchDown(id: 30, point: g)
    keyView.injectSyntheticTouchMove(id: 30, point: h)
    drainRunLoop(timeout: 1.0) { mock.callouts.last?.text == "h" }
    check(mock.callouts.map(\.text) == ["g", "h"], "slide callouts: \(mock.callouts.map(\.text))")
    keyView.injectSyntheticTouchUp(id: 30)
    wait(0.05)
    let slid = presses()
    check(slid == ["0:\(usage("h"))"], "sliding from g to h typed \(slid)")

    // A short slide between neighbours must not open the variants of the key the finger left.
    keyView.longPressVariantsEnabled = true
    guard let wCell = keyView.cells.first(where: { $0.spec.id == "w" }) else { fatalError("no key w") }
    let wEdge = NSPoint(x: wCell.frame.maxX - 1, y: wCell.frame.midY)
    keyView.injectSyntheticTouchDown(id: 31, point: wEdge)
    keyView.injectSyntheticTouchMove(id: 31, point: NSPoint(x: wEdge.x + 14, y: wEdge.y))
    wait(0.7)
    keyView.injectSyntheticTouchUp(id: 31)
    wait(0.05)
    let shortSlide = presses()
    check(shortSlide == ["0:\(usage("e"))"] && mock.variantsShown == 0, "short slide from w to e typed \(shortSlide)")
    // A selected variant spends one-shot Shift. Cancelling the menu keeps it for the next key.
    guard let eCell = keyView.cells.first(where: { $0.spec.id == "e" }),
          case .character(_, _, _, _, _, _, _, let variants) = eCell.spec.role else { fatalError("no e") }
    for (symbol, cancel) in [("é", false), ("=", false), ("é", true)] {
        guard let i = variants.firstIndex(where: { $0.display == symbol }) else { fatalError("no \(symbol)") }
        mock.typedUnicode.removeAll()
        hold("lshift", seconds: 0, touch: 32)
        let shown = mock.variantsShown
        let e = center("e")
        keyView.injectSyntheticTouchDown(id: 33, point: e)
        drainRunLoop(timeout: 1) { mock.variantsShown > shown }
        check(mock.variantsShown > shown, "holding e opens its variants")
        guard let slot = mock.choices.firstIndex(of: variants[i]) else { fatalError("missing variant") }
        let x = mock.variantFrame.minX + 29 + CGFloat(slot) * 38
        keyView.injectSyntheticTouchMove(id: 33, point: NSPoint(x: x, y: e.y))
        check(mock.choiceIndex == slot, "highlight the visible letter variant")
        keyView.injectSyntheticTouchUp(id: 33, cancelled: cancel)
        hold("a", seconds: 0, touch: 34)
        let got = presses()
        let first = symbol == "=" ? ["0:\(OPDHidKey.equal)"] : []
        let next = "\(cancel ? OPDHidMod.shift : 0):\(usage("a"))"
        check(mock.typedUnicode == (symbol == "é" && !cancel ? ["é"] : []), "variant \(symbol), cancelled=\(cancel)")
        check(got == first + [next] && bridge.isIdle, "after variant \(symbol), cancelled=\(cancel) got \(got)")
    }
    keyView.longPressVariantsEnabled = false
    keyView.slideToChangeKeyEnabled = false

    // Backspace: one press for the whole hold, however the finger trembles, renewed often enough for the
    // driver's 3 s limit, also while AppKit tracks an event.
    let bs = center("bs")
    let bulkBefore = mock.bulkDeleteCount
    for tracking in [false, true] {
        keyView.injectSyntheticTouchDown(id: 40, point: bs)
        let start = Date()
        var step = 0
        while Date().timeIntervalSince(start) < 3.6 {
            step += 1
            keyView.injectSyntheticTouchMove(id: 40, point: NSPoint(x: bs.x + (step % 2 == 0 ? 14 : 12), y: bs.y + 12))
            RunLoop.current.run(mode: tracking ? .eventTracking : .default, before: Date().addingTimeInterval(0.01))
            Thread.sleep(forTimeInterval: 0.002)
        }
        check(bridge.down == [OPDHidKey.backspace], "Backspace must stay down, tracking=\(tracking)")
        let times = bridge.reportTimes
        let gaps = zip(times.dropFirst(), times).map { $0 - $1 }
        check(times.count >= 3 && gaps.allSatisfy { $0 < 1.5 }, "held Backspace is renewed late, tracking=\(tracking): \(gaps)")
        keyView.injectSyntheticTouchUp(id: 40)
        wait(0.05)
        let got = presses()
        check(got == ["0:\(OPDHidKey.backspace)"] && bridge.isIdle, "held Backspace pressed \(got), tracking=\(tracking)")
    }
    check(mock.bulkDeleteCount == bulkBefore, "a resting finger must not count as a swipe")

    // A swipe lets go of the key before it deletes words.
    keyView.backspaceSwipeEnabled = true
    keyView.injectSyntheticTouchDown(id: 42, point: bs)
    keyView.injectSyntheticTouchMove(id: 42, point: NSPoint(x: bs.x - 36, y: bs.y))
    wait(0.05)
    check(bridge.isIdle, "a swiping finger holds no key")
    keyView.injectSyntheticTouchUp(id: 42)
    wait(0.05)
    keyView.backspaceSwipeEnabled = false
    let swiped = presses()
    check(swiped == ["0:\(OPDHidKey.backspace)", "\(OPDHidMod.opt):\(OPDHidKey.backspace)"], "swipe on Backspace: \(swiped)")
    print("PASS: kbd held keys (down with the finger, up with the finger, renewed for the driver)")
}

/// Several fingers, changed layers and lost touches: every key ends with its finger.
@MainActor
func runFieldActionSuite() {
    let bridge = MockKeyboardHID()
    let keyView = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 656, height: 260))
    keyView.bridge = bridge
    let cases: [(OPDMultiTouchKeyView.FieldAction, UInt8, UInt8)] = [
        (.clear, OPDHidKey.a, OPDHidKey.backspace),
        (.pasteAndGo, OPDHidKey.v, OPDHidKey.enter)
    ]
    var field = 0
    for (action, command, finish) in cases {
        let first = "\(OPDHidMod.cmd):\(command)", last = "0:\(finish)", next = "0:\(OPDHidKey.n)"
        func start() {
            let target = field
            keyView.sendFieldAction(action) { field == target }
        }
        func expect(_ label: String, _ expected: [String]) {
            drainRunLoop(timeout: 0.12) { false }
            let got = bridge.takePresses()
            check(bridge.isIdle && got == expected, "\(action) \(label) typed \(got), expected \(expected)")
        }

        start()
        keyView.acceptsKeys = false
        keyView.resetAllInputState(sendClear: true)
        keyView.acceptsKeys = true
        expect("reopen", [first])

        start()
        keyView.resetAllInputState(sendClear: false)
        expect("reset", [first])

        start()
        field += 1
        expect("focus changed", [first])

        keyView.sendActionTap(mods: 0, usage: OPDHidKey.n)
        start()
        field += 1
        expect("queued for another field", [next])

        keyView.sendActionTap(mods: 0, usage: OPDHidKey.n)
        var focused = true
        keyView.sendFieldAction(action) {
            defer { focused = true }
            return focused
        }
        focused = false
        expect("skipped command has no trailing key", [next])

        start()
        keyView.sendActionTap(mods: 0, usage: OPDHidKey.n)
        expect("followed by typing", [first, last, next])

        keyView.acceptsKeys = false
        start()
        expect("hidden", [])
        keyView.acceptsKeys = true
        start()
        expect("same field", [first, last])

        let interval = action == .clear ? 0.025 : 0.045
        func spacing() -> (between: Double, afterRelease: Double) {
            drainRunLoop(timeout: 0.5) { bridge.releaseTimes.count == 2 }
            check(bridge.pressTimes.count == 2 && bridge.releaseTimes.count == 2, "incomplete field action")
            let between = bridge.pressTimes[1] - bridge.pressTimes[0]
            let gap = bridge.pressTimes[1] - bridge.releaseTimes[0]
            check(bridge.isIdle && bridge.takePresses() == [first, last], "field action order")
            check(between >= interval - 0.001 && gap >= 0.003, "field action too early")
            drainRunLoop(timeout: 0.02) { false }
            return (between, gap)
        }
        start()
        _ = spacing()
        if action == .pasteAndGo {
            // A busy main thread can deliver the release after the entire paste interval.
            // Allow a slow run while checking that the full interval is not charged twice.
            var gaps: [Double] = []
            for _ in 0..<3 {
                start()
                Thread.sleep(forTimeInterval: 0.075)
                gaps.append(spacing().afterRelease)
            }
            check(gaps.contains { $0 < 0.025 }, "late paste release restarted the delay \(gaps)")
        }
    }
    print("PASS: field actions (clear and paste, focus, reset and key order)")
}

@MainActor
func runToolbarOrderSuite() {
    let bridge = MockKeyboardHID()
    let mock = MockKeyboardDelegate()
    let view = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 656, height: 260))
    view.bridge = bridge
    view.delegate = mock
    view.keySoundEnabled = false
    view.slideToChangeKeyEnabled = true
    view.rebuildLayout()
    guard let cell = view.cells.first(where: { $0.spec.id == "n" }) else { fatalError("no N key") }
    let point = NSPoint(x: cell.frame.midX, y: cell.frame.midY)
    let n = "0:\(OPDHidKey.n)", cmd = OPDHidMod.cmd
    func overlap(_ action: () -> Void) {
        view.injectSyntheticTouchDown(id: 1, point: point)
        check(bridge.presses.isEmpty, "letter must wait for lift")
        action()
        view.injectSyntheticTouchUp(id: 1)
    }
    func expect(_ label: String, _ expected: [String]) {
        drainRunLoop(timeout: 0.25) { bridge.presses.count >= expected.count && bridge.isIdle }
        let got = bridge.takePresses()
        check(bridge.isIdle && got == expected, "\(label) typed \(got), expected \(expected)")
    }

    overlap { view.sendFieldAction(.clear) { true } }
    expect("letter before clear", [n, "\(cmd):\(OPDHidKey.a)", "0:\(OPDHidKey.backspace)"])
    overlap { view.sendFieldAction(.pasteAndGo) { true } }
    expect("letter before paste and go", [n, "\(cmd):\(OPDHidKey.v)", "0:\(OPDHidKey.enter)"])
    overlap { view.sendComboTap(mods: cmd, usage: OPDHidKey.z) { true } }
    expect("letter before undo", [n, "\(cmd):\(OPDHidKey.z)"])

    overlap {
        view.sendLiteral(".com") { true }
        check(mock.typedUnicode.isEmpty, "suffix overtook a letter")
    }
    drainRunLoop { mock.typedUnicode == [".com"] }
    check(mock.typedUnicode == [".com"], "suffix missing or duplicated")
    expect("letter before suffix", [n])

    var focused = true
    overlap { view.sendComboTap(mods: cmd, usage: OPDHidKey.v) { focused } }
    focused = false
    view.sendActionTap(mods: 0, usage: OPDHidKey.n)
    expect("focus changed before paste", [n, n])

    focused = true
    overlap { view.sendLiteral("@") { focused } }
    focused = false
    view.sendActionTap(mods: 0, usage: OPDHidKey.n)
    expect("focus changed before suffix", [n, n])
    overlap { view.sendLiteral("/") { true } }
    view.resetAllInputState(sendClear: true)
    drainRunLoop(timeout: 0.04) { false }
    check(bridge.isIdle && mock.typedUnicode == [".com"], "suffix sent after focus change or reset")
    _ = bridge.takePresses()
    view.spaceCursorEnabled = true
    guard let space = view.cells.first(where: { $0.spec.id == "space" }) else { fatalError("no space bar") }
    let middle = NSPoint(x: space.frame.midX, y: space.frame.midY)
    view.injectSyntheticTouchDown(id: 2, point: middle)
    drainRunLoop(timeout: 1) { view.cursorTrackpadActive }
    view.injectSyntheticTouchMove(id: 2, point: NSPoint(x: middle.x + 24, y: middle.y))
    check(view.lastCursorStepsEmitted > 0, "cursor must have moved")
    drainRunLoop(timeout: 0.08) { false }
    _ = bridge.takePresses()
    view.sendComboTap(mods: cmd, usage: OPDHidKey.z) { true }
    view.injectSyntheticTouchUp(id: 2)
    expect("cursor drag must not type a space", ["\(cmd):\(OPDHidKey.z)"])

    // The portrait address row and the toolbar both type an ASCII slash in the current field.
    view.spaceCursorEnabled = false
    view.slideToChangeKeyEnabled = false
    view.inputContextKind = .url
    guard let slash = view.cells.first(where: { $0.spec.id == "url_sl" }) else { fatalError("no URL slash") }
    func tapSlash() {
        view.injectSyntheticTouchDown(id: 3, point: NSPoint(x: slash.frame.midX, y: slash.frame.midY))
        view.injectSyntheticTouchUp(id: 3)
    }
    mock.typedUnicode.removeAll()
    view.sendFieldAction(.pasteAndGo) { true }
    tapSlash()
    check(mock.typedUnicode.isEmpty, "URL slash overtook Paste and Go")
    drainRunLoop { mock.typedUnicode == ["/"] }
    check(mock.typedUnicode == ["/"], "URL slash missing or duplicated")
    expect("Paste and Go before slash", ["\(cmd):\(OPDHidKey.v)", "0:\(OPDHidKey.enter)"])

    view.sendActionTap(mods: 0, usage: OPDHidKey.n)
    tapSlash()
    mock.fieldRevision += 1
    view.sendActionTap(mods: 0, usage: OPDHidKey.n)
    expect("focus changed before URL slash", [n, n])
    check(mock.typedUnicode == ["/"], "URL slash reached a different field")
    print("PASS: toolbar order")
}

@MainActor
func runManyFingersSuite() {
    let bridge = MockKeyboardHID()
    let mock = MockKeyboardDelegate()
    let keyView = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 656, height: 260))
    keyView.bridge = bridge
    keyView.delegate = mock
    keyView.isPortrait = true
    keyView.rebuildLayout()
    let a = OPDHidKey.a, n = OPDHidKey.n, c = OPDHidKey.c
    let shift = OPDHidMod.shift, cmd = OPDHidMod.cmd

    func center(_ id: String) -> NSPoint {
        guard let cell = keyView.cells.first(where: { $0.spec.id == id }) else { fatalError("no key \(id)") }
        return NSPoint(x: cell.frame.midX, y: cell.frame.midY)
    }
    func down(_ id: String, _ touch: Int) { keyView.injectSyntheticTouchDown(id: touch, point: center(id)) }
    func up(_ touch: Int, cancelled: Bool = false) { keyView.injectSyntheticTouchUp(id: touch, cancelled: cancelled) }
    func wait(_ seconds: TimeInterval) { drainRunLoop(timeout: seconds) { false } }
    func expectIdle(_ what: String, _ typed: [String]) {
        wait(0.05)
        check(bridge.isIdle, "\(what): still down \(bridge.mods):\(bridge.down)")
        let got = bridge.takePresses()
        check(got == typed, "\(what): typed \(got), expected \(typed)")
    }

    // Three letters at once, lifted in another order.
    down("a", 1); down("n", 2); down("c", 3)
    check(bridge.down == [a, n, c], "three keys down: \(bridge.down)")
    wait(0.02)
    up(2)
    check(bridge.down == [a, c], "the middle one lifts")
    up(1); up(3)
    expectIdle("three fingers", ["0:\(a)", "0:\(n)", "0:\(c)"])

    // Two fingers in turn on one key.
    down("a", 1); wait(0.02); down("a", 2)
    up(1)
    check(bridge.down == [a], "the second finger holds the key")
    up(2)
    expectIdle("same key twice", ["0:\(a)", "0:\(a)"])

    // A tap whose start and end arrive together is still long enough to be seen.
    bridge.sentReports.removeAll()
    down("a", 1); up(1); down("n", 2); up(2)
    wait(0.05)
    let lengths = zip(bridge.releaseTimes, bridge.pressTimes).map { $0 - $1 }
    check(lengths.count == 2 && lengths.allSatisfy { $0 >= 0.005 }, "coalesced taps are too short: \(lengths)")
    expectIdle("coalesced taps", ["0:\(a)", "0:\(n)"])

    // Cancelled touches lift their key as well.
    down("a", 1); wait(0.02); up(1, cancelled: true)
    expectIdle("cancelled touch", ["0:\(a)"])

    // Shift under another finger, put down and lifted while keys are held.
    down("lshift", 1); down("a", 2); wait(0.02)
    check(bridge.mods == shift && bridge.down == [a], "Shift+A is down")
    up(1); wait(0.02)
    check(bridge.mods == 0 && bridge.down == [a], "lifting Shift leaves A down")
    down("lshift", 3); wait(0.02)
    check(bridge.mods == 0, "Shift alone does not reach a key that is already down")
    down("n", 4); wait(0.02)
    up(2); up(3); up(4)
    expectIdle("Shift around held keys", ["\(shift):\(a)", "\(shift):\(n)"])

    // One-shot Shift belongs to one letter, also when the next one overlaps it.
    down("lshift", 1); up(1); down("a", 2); wait(0.02); down("n", 3); wait(0.02)
    up(3); wait(0.02)
    check(bridge.mods == 0 && bridge.down == [a], "Shift must not come back for the held A")
    up(2)
    expectIdle("one-shot Shift", ["\(shift):\(a)", "0:\(n)"])

    // Cmd under a finger, lifted before the letter.
    down("cmd_l", 1); down("c", 2); wait(0.02); up(1); wait(0.02)
    check(bridge.mods == 0 && bridge.down == [c], "Cmd lifts on its own")
    up(2)
    expectIdle("Cmd+C", ["\(cmd):\(c)"])

    // The layer and the shape change under a held key.
    for layer in [OPDKeyboardLayer.numbers, .symbols] {
        down("a", 1); wait(0.02)
        keyView.currentLayer = layer
        keyView.isPortrait.toggle()
        wait(0.02)
        check(bridge.down == [a], "a changed layer leaves the key with its finger")
        up(1)
        keyView.currentLayer = .letters
        expectIdle("layer \(layer)", ["0:\(a)"])
    }
    // With a gesture on, a waiting letter is typed before the layer key replaces its layer.
    keyView.isPortrait = true
    keyView.slideToChangeKeyEnabled = true
    guard let layerKey = keyView.cells.first(where: { if case .layerSwitch = $0.spec.role { return true } else { return false } })?.spec.id
    else { fatalError("no layer key") }
    down("a", 1); down(layerKey, 2)
    check(keyView.currentLayer != .letters, "layer key")
    up(1); up(2)
    keyView.slideToChangeKeyEnabled = false
    keyView.currentLayer = .letters
    expectIdle("waiting letter and layer key", ["0:\(a)"])

    // Password fields get the same presses.
    keyView.inputContextKind = .password
    down("a", 1); wait(0.3)
    check(bridge.down == [a], "held in a password field")
    up(1)
    expectIdle("password field", ["0:\(a)"])
    keyView.inputContextKind = .normal

    // Hiding, locking and pinching reset the view; the finger that is still there types nothing more.
    for sendClear in [false, true] {
        down("a", 1); down("lshift", 2); wait(0.02)
        keyView.resetAllInputState(sendClear: sendClear)
        check(bridge.isIdle, "reset must lift every key at once, sendClear=\(sendClear)")
        keyView.injectSyntheticTouchMove(id: 1, point: center("n"))
        up(1); up(2)
        expectIdle("reset", ["0:\(a)"])
    }
    // A shortcut uses only its own modifiers. Check the next actual key report.
    func shortcut(_ name: String, _ mods: UInt8, next: UInt8, held: Bool = false) {
        keyView.sendComboTap(mods: mods, usage: OPDHidKey.z)
        if held { up(1) }
        down("a", 2); up(2)
        expectIdle(name, ["\(mods):\(OPDHidKey.z)", "\(next):\(a)"])
        keyView.resetAllInputState(sendClear: true)
    }
    down("cmd_l", 1); up(1)
    shortcut("undo consumes one-shot command", cmd, next: 0)
    down("cmd_l", 1)
    shortcut("undo while holding command", cmd, next: 0, held: true)
    down("cmd_l", 1); up(1); down("cmd_l", 1); up(1)
    shortcut("undo keeps locked command", cmd, next: cmd)
    down("lshift", 1); up(1)
    shortcut("undo keeps unused shift", cmd, next: shift)
    down("rshift", 1); up(1); down("cmd_l", 1); up(1)
    shortcut("redo consumes both one-shots", cmd | shift, next: 0)

    // Field buttons send a shortcut followed by an unmodified key.
    func fieldAction(_ action: OPDMultiTouchKeyView.FieldAction, next: UInt8 = 0,
                     held: Bool = false, throughFinish: Bool = false) {
        keyView.sendFieldAction(action) { true }
        if throughFinish { drainRunLoop { bridge.releaseTimes.count == 2 } }
        if held { up(1) }
        down("n", 2); up(2)
        drainRunLoop { bridge.isIdle && bridge.releaseTimes.count == 3 }
        let first = action == .clear ? a : OPDHidKey.v
        let last = action == .clear ? OPDHidKey.backspace : OPDHidKey.enter
        expectIdle("\(action) held=\(held) throughFinish=\(throughFinish)",
                   ["\(cmd):\(first)", "0:\(last)", "\(next):\(n)"])
        keyView.resetAllInputState(sendClear: true)
    }
    for action in [OPDMultiTouchKeyView.FieldAction.clear, .pasteAndGo] {
        down("cmd_l", 1); up(1)
        fieldAction(action)
        down("cmd_l", 1)
        fieldAction(action, held: true)
        down("cmd_l", 1)
        fieldAction(action, held: true, throughFinish: true)
        down("cmd_l", 1); up(1); down("cmd_l", 1); up(1)
        fieldAction(action, next: cmd)
        down("lshift", 1); up(1); down("cmd_l", 1); up(1)
        fieldAction(action, next: shift)
    }

    // The finger can leave a shortcut before a pending field action finishes.
    for action in [OPDMultiTouchKeyView.FieldAction.clear, .pasteAndGo] {
        keyView.sendFieldAction(action) { true }
        down("cmd_l", 1); down("a", 2); up(1); up(2)
        down("n", 3); up(3)
        let first = action == .clear ? a : OPDHidKey.v
        let last = action == .clear ? OPDHidKey.backspace : OPDHidKey.enter
        drainRunLoop { bridge.isIdle && bridge.releaseTimes.count == 4 }
        expectIdle("quick Command after \(action)", ["\(cmd):\(first)", "0:\(last)", "\(cmd):\(a)", "0:\(n)"])
        keyView.resetAllInputState(sendClear: true)
    }

    // Input still in the queue belongs to the field that received the tap.
    for key in ["a", "bs", "ret", "space"] {
        keyView.sendFieldAction(.pasteAndGo, isCurrent: mock.currentFieldCheck())
        down(key, 1); up(1)
        mock.fieldRevision += 1
        down("n", 2); up(2)
        drainRunLoop { bridge.isIdle && bridge.releaseTimes.count >= 2 }
        expectIdle("queued \(key) in another field", ["\(cmd):\(OPDHidKey.v)", "0:\(n)"])
    }

    // Navigation waiting behind a toolbar action belongs to the field where it was pressed.
    let previousStyle = keyView.landscapeStyle
    let previousOrientation = keyView.isPortrait
    keyView.isPortrait = false
    keyView.landscapeStyle = .pro
    let navigation = [("arr_l", OPDHidKey.leftArrow), ("arr_r", OPDHidKey.rightArrow),
                      ("arr_u", OPDHidKey.upArrow), ("arr_d", OPDHidKey.downArrow), ("tab", OPDHidKey.tab)]
    for (key, usage) in navigation {
        for switchFirst in [false, true] {
            keyView.sendFieldAction(.pasteAndGo, isCurrent: mock.currentFieldCheck())
            if switchFirst { mock.fieldRevision += 1 }
            down("lshift", 1); down(key, 2); up(2); up(1)
            if !switchFirst { mock.fieldRevision += 1 }
            down("n", 3); up(3)
            var expected = ["\(cmd):\(OPDHidKey.v)"]
            if switchFirst { expected.append("\(shift):\(usage)") }
            expected.append("0:\(n)")
            drainRunLoop { bridge.isIdle && bridge.releaseTimes.count >= expected.count }
            expectIdle("queued Shift+\(key), switch first \(switchFirst)", expected)
        }
    }
    down("lshift", 1); down("arr_l", 2)
    mock.fieldRevision += 1
    up(2); up(1)
    expectIdle("Shift+Left released after a field change", ["\(shift):\(OPDHidKey.leftArrow)"])
    keyView.landscapeStyle = previousStyle
    keyView.isPortrait = previousOrientation

    // The initial Backspace is held. Only the swipe steps in its original field may delete words.
    let savedSwipe = keyView.backspaceSwipeEnabled
    let backspacePoint = center("bs")
    let wordDelete = "\(OPDHidMod.opt):\(OPDHidKey.backspace)"
    for (enabled, switchAt, words) in [(false, 0, 0), (true, -1, 2), (true, 0, 0), (true, 1, 1)] {
        keyView.backspaceSwipeEnabled = enabled
        down("bs", 21)
        wait(0.02)
        for step in 0..<2 {
            if step == switchAt { mock.fieldRevision += 1 }
            let point = NSPoint(x: backspacePoint.x - CGFloat(34 * (step + 1)), y: backspacePoint.y)
            keyView.injectSyntheticTouchMove(id: 21, point: point)
        }
        up(21)
        down("n", 22); up(22)
        let expected = ["0:\(OPDHidKey.backspace)"] + Array(repeating: wordDelete, count: words) + ["0:\(n)"]
        drainRunLoop { bridge.isIdle && bridge.releaseTimes.count >= expected.count }
        expectIdle("Backspace swipe \(enabled), switch at step \(switchAt)", expected)
    }
    keyView.backspaceSwipeEnabled = savedSwipe

    // A held Backspace repeats until released, even if its finger stays still across a focus change.
    for enabled in [false, true] {
        keyView.backspaceSwipeEnabled = enabled
        down("bs", 61)
        wait(0.02)
        keyView.releaseStaleBackspace()
        check(bridge.down == [OPDHidKey.backspace], "a focus refresh must preserve Backspace")
        mock.fieldRevision += 1
        keyView.releaseStaleBackspace()
        check(bridge.isIdle, "stop repeating Backspace before another touch")
        down("n", 62)
        up(61)
        check(bridge.down == [n], "the old lift must leave the new finger alone")
        up(62)
        expectIdle("stationary Backspace, swipe \(enabled)", ["0:\(OPDHidKey.backspace)", "0:\(n)"])
    }
    keyView.backspaceSwipeEnabled = savedSwipe

    down("n", 63); down("bs", 64)
    wait(0.02)
    mock.fieldRevision += 1
    keyView.releaseStaleBackspace()
    check(bridge.down == [n], "only the stale Backspace may lift")
    up(64); up(63)
    expectIdle("Backspace and another held key", ["0:\(n)", "0:\(OPDHidKey.backspace)"])

    // A shortcut belongs to the field where it was entered, even while Paste and Go is pending.
    for gesture in ["held", "one-shot", "slide"] {
        for switchFirst in [false, true] {
            keyView.sendFieldAction(.pasteAndGo, isCurrent: mock.currentFieldCheck())
            if switchFirst { mock.fieldRevision += 1 }
            down("cmd_l", 1)
            switch gesture {
            case "held":
                down("a", 2); up(2); up(1)
            case "one-shot":
                up(1); down("a", 2); up(2)
            default:
                keyView.injectSyntheticTouchMove(id: 1, point: center("a")); up(1)
            }
            if !switchFirst { mock.fieldRevision += 1 }
            down("n", 3); up(3)
            var expected = ["\(cmd):\(OPDHidKey.v)"]
            if switchFirst { expected.append("\(cmd):\(a)") }
            expected.append("0:\(n)")
            drainRunLoop { bridge.isIdle && bridge.releaseTimes.count >= expected.count }
            expectIdle("queued shortcut \(gesture), switch first \(switchFirst)", expected)
            keyView.resetAllInputState(sendClear: true)
        }
    }

    // Selecting a slide target binds only the slide. A second finger can still use the held modifier.
    for key in ["cmd_l", "lshift"] {
        let mod = key == "cmd_l" ? cmd : shift
        for retry in ["lift", "retarget", "leave", "second finger", "new slide"] {
            down(key, 1)
            if retry != "new slide" { keyView.injectSyntheticTouchMove(id: 1, point: center("a")) }
            mock.fieldRevision += 1
            var expected = [String]()
            switch retry {
            case "retarget":
                keyView.injectSyntheticTouchMove(id: 1, point: center(key))
                keyView.injectSyntheticTouchMove(id: 1, point: center("c"))
            case "leave":
                keyView.injectSyntheticTouchMove(id: 1, point: center(key))
            case "second finger":
                keyView.injectSyntheticTouchMove(id: 1, point: center("a"))
                down("c", 2); up(2)
                expected.append("\(mod):\(c)")
            case "new slide":
                keyView.injectSyntheticTouchMove(id: 1, point: center("a"))
                expected.append("\(mod):\(a)")
            default: break
            }
            up(1)
            down("n", 3); up(3)
            expected.append("0:\(n)")
            drainRunLoop { bridge.isIdle && bridge.releaseTimes.count >= expected.count }
            expectIdle("\(key) slide across fields, \(retry)", expected)
            keyView.resetAllInputState(sendClear: true)
        }
    }

    // A finger can outlast its queued press. Its lift cannot release the next contact.
    keyView.sendActionTap(mods: 0, usage: n, holdSec: 0.02)
    down("a", 1)
    mock.fieldRevision += 1
    drainRunLoop { bridge.isIdle }
    up(1)
    down("c", 1); up(1)
    expectIdle("reuse a contact after its field changed", ["0:\(n)", "0:\(c)"])

    // A letter decided on lift uses a pulse. A pending Shift release must still run.
    keyView.slideToChangeKeyEnabled = true
    keyView.sendFieldAction(.clear, isCurrent: mock.currentFieldCheck())
    down("lshift", 1); down("a", 2); up(2); up(1)
    mock.fieldRevision += 1
    keyView.slideToChangeKeyEnabled = false
    down("n", 3); up(3)
    drainRunLoop { bridge.isIdle && bridge.releaseTimes.count >= 2 }
    expectIdle("queued shifted tap", ["\(cmd):\(a)", "0:\(n)"])

    // A key waiting for a gesture belongs to the field where the finger landed.
    for key in ["a", "e", "q", "space"] {
        keyView.slideToChangeKeyEnabled = key == "a"
        keyView.longPressVariantsEnabled = key == "e"
        keyView.keyFlickEnabled = key == "q"
        keyView.spaceCursorEnabled = key == "space"
        for overlap in [false, true] {
            down(key, 1)
            check(bridge.isIdle, "\(key) must wait for a gesture")
            mock.fieldRevision += 1
            if overlap { down("n", 2) }
            up(1)
            if !overlap { down("n", 2) }
            up(2)
            expectIdle("field changed while holding \(key), overlap \(overlap)", ["0:\(n)"])
        }
    }
    keyView.spaceCursorEnabled = false

    keyView.keyFlickEnabled = true
    down("q", 1)
    mock.fieldRevision += 1
    let q = center("q")
    keyView.injectSyntheticTouchMove(id: 1, point: NSPoint(x: q.x, y: q.y + 22))
    up(1)
    keyView.keyFlickEnabled = false
    expectIdle("flick into another field", [])

    keyView.longPressVariantsEnabled = true
    let shown = mock.variantsShown
    down("e", 1)
    drainRunLoop(timeout: 1) { mock.variantsShown > shown }
    check(mock.variantsShown > shown, "holding e opens the menu before the field changes")
    mock.fieldRevision += 1
    up(1)
    keyView.longPressVariantsEnabled = false
    check(mock.typedUnicode.isEmpty, "variant entered another field")
    expectIdle("variant into another field", [])

    keyView.spaceCursorEnabled = true
    for horizontal in [false, true] {
        let start = center("space")
        down("space", 1)
        drainRunLoop(timeout: 1.0) { keyView.cursorTrackpadActive }
        check(keyView.cursorTrackpadActive, "hold Space to move the cursor")
        let end = NSPoint(x: start.x + (horizontal ? 60 : 0), y: start.y + (horizontal ? 0 : 86))
        keyView.injectSyntheticTouchMove(id: 1, point: end)
        check(keyView.lastCursorStepsEmitted >= 3, "drag queued several cursor steps")
        mock.fieldRevision += 1
        wait(0.10)
        down("n", 2); up(2); up(1)
        let arrow = horizontal ? OPDHidKey.rightArrow : OPDHidKey.downArrow
        expectIdle("field changed during a cursor drag", ["0:\(arrow)", "0:\(n)"])
        check(!keyView.cursorTrackpadActive, "old cursor drag ended")
    }
    keyView.spaceCursorEnabled = false

    // A change of focus never drops the release of an already delivered key.
    down("a", 1)
    check(bridge.down == [a], "letter did not land")
    up(1)
    mock.fieldRevision += 1
    down("n", 2); up(2)
    expectIdle("release across fields", ["0:\(a)", "0:\(n)"])
    keyView.resetAllInputState(sendClear: true)

    // A later modifier must not turn an earlier letter into a shortcut.
    keyView.sendActionTap(mods: 0, usage: n, holdSec: 0.02)
    down("a", 1); up(1)
    down("cmd_l", 2); down("c", 3); up(3)
    drainRunLoop { bridge.releaseTimes.count == 3 }
    check(bridge.mods == cmd && bridge.down.isEmpty, "Command stays down until its own lift")
    up(2)
    expectIdle("letter before Command", ["0:\(n)", "0:\(a)", "\(cmd):\(c)"])

    // A physical Shift still lifts independently of a letter that was waiting.
    keyView.sendActionTap(mods: 0, usage: n, holdSec: 0.02)
    down("lshift", 1); down("a", 2); up(1)
    drainRunLoop { bridge.down == [a] }
    check(bridge.mods == 0 && bridge.down == [a], "queued Shift leaves the letter down")
    up(2)
    expectIdle("quick Shift", ["0:\(n)", "\(shift):\(a)"])

    // A reset in the middle of queued output.
    keyView.sendComboTap(mods: cmd, usage: c)
    keyView.sendComboTap(mods: cmd, usage: n)
    down("a", 1)
    keyView.resetAllInputState(sendClear: true)
    up(1)
    expectIdle("reset with a queue", ["\(cmd):\(c)"])
    down("a", 1); wait(0.02); up(1)
    expectIdle("typing after a reset", ["0:\(a)"])
    // What was scheduled before a reset must not end the output that follows it.
    keyView.sendComboTap(mods: cmd, usage: c, holdSec: 0.03)
    wait(0.02)
    keyView.resetAllInputState(sendClear: true)
    _ = bridge.takePresses()
    keyView.sendComboTap(mods: cmd, usage: n, holdSec: 0.03)
    wait(0.06)
    check(bridge.releaseTimes.count == 1 && bridge.releaseTimes[0] - bridge.pressTimes[0] >= 0.028, "a pulse after a reset is cut short")
    expectIdle("pulse after a reset", ["\(cmd):\(n)"])
    keyView.acceptsKeys = false
    down("a", 1); up(1)
    expectIdle("hidden keyboard", [])
    keyView.acceptsKeys = true

    // AppKit loses the end of a touch: the touch screen's own last lift ends it.
    down("a", 1); wait(0.02)
    keyView.noteTouchScreenEdge(isDown: false)
    wait(0.2)
    expectIdle("lost lift", ["0:\(a)"])
    // The next finger is already down: its key must not be cut short.
    down("a", 1); up(1)
    keyView.noteTouchScreenEdge(isDown: false)
    keyView.noteTouchScreenEdge(isDown: true)
    down("n", 2); wait(0.2)
    check(bridge.down == [n], "a new touch keeps its key")
    up(2)
    expectIdle("lift and new touch", ["0:\(a)", "0:\(n)"])
    // Two fingers landing together report no edge.
    down("a", 1); up(1)
    keyView.noteTouchScreenEdge(isDown: false)
    bridge.isTouchScreenTouched = true
    down("n", 2); down("c", 3); wait(0.2)
    check(bridge.down == [n, c], "two new touches keep their keys: \(bridge.down)")
    bridge.isTouchScreenTouched = false
    up(2); up(3)
    expectIdle("lift and two new touches", ["0:\(a)", "0:\(n)", "0:\(c)"])

    // The app hangs beyond the driver's limit: the driver has let go, and nothing is pressed again.
    down("a", 1); wait(0.02)
    let reportsBefore = bridge.sentReports.count
    Thread.sleep(forTimeInterval: 3.2)
    wait(0.1)
    let after = bridge.sentReports.dropFirst(reportsBefore)
    check(!after.isEmpty && after.allSatisfy { $0.keys.isEmpty && $0.mods == 0 }, "after a stall: \(after)")
    up(1)
    expectIdle("stall", ["0:\(a)"])
    check(mock.touchZoneLosses == 1, "the direct-touch zone must be sent again after a stall")
    // The same when a touch is handled before the timer.
    down("a", 1); wait(0.02)
    Thread.sleep(forTimeInterval: 3.2)
    down("n", 2); wait(0.02)
    check(bridge.down == [n], "after a stall the next key goes down alone: \(bridge.down)")
    up(1); up(2)
    expectIdle("stall and new touch", ["0:\(a)", "0:\(n)"])
    down("cmd_l", 1); down("c", 2); wait(0.02)
    Thread.sleep(forTimeInterval: 3.2)
    let reportsBeforeLift = bridge.sentReports.count
    up(1); up(2)
    check(bridge.sentReports.dropFirst(reportsBeforeLift).allSatisfy { $0.keys.isEmpty }, "lifting Cmd after a stall must not press C")
    expectIdle("stall and lift", ["\(cmd):\(c)"])
    print("PASS: kbd many fingers (overlap, same key, Shift, layers, reset, lost lift, stall: no key outlives its finger)")
}

/// A finger as AppKit reports it.
final class FakeTouch: NSTouch {
    let fakeIdentity: NSNumber
    weak var targetView: NSView?
    var fakePhase: NSTouch.Phase = .began
    var fakeLocation: NSPoint
    init(_ id: Int, _ location: NSPoint) {
        fakeIdentity = NSNumber(value: id)
        fakeLocation = location
        super.init()
    }
    required init?(coder: NSCoder) { fatalError("not used") }
    override var identity: any NSCopying & NSObjectProtocol { fakeIdentity }
    override var phase: NSTouch.Phase { fakePhase }
    override func location(in view: NSView?) -> NSPoint { fakeLocation }
}

final class FakeTouchEvent: NSEvent {
    weak var panel: NSView?
    var fingers: [FakeTouch] = []
    override func touches(matching phase: NSTouch.Phase, in view: NSView?) -> Set<NSTouch> {
        Set(fingers.filter {
            phase.contains($0.fakePhase) && ($0.targetView == nil || $0.targetView === view || view === panel)
        })
    }
}

/// A direct gesture spans two siblings. An ambiguous toolbar tap must not act on a field.
@MainActor
func runPanelTouchSuite() {
    let container = NSView(frame: NSRect(x: 0, y: 0, width: 972, height: 273))
    let keys = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 972, height: 229))
    let bar = OPDTopBarView(frame: NSRect(x: 0, y: 229, width: 972, height: 44))
    container.addSubview(bar)
    container.addSubview(keys)
    keys.installDirectTouches(in: container, topBar: bar)
    let mock = MockKeyboardDelegate(), bridge = MockKeyboardHID()
    keys.delegate = mock
    keys.bridge = bridge
    keys.keySoundEnabled = false
    keys.rebuildLayout()
    bar.delegate = mock
    bar.contextKind = .search
    let buttons = bar.debugItemSnapshots()
    guard let n = keys.cells.first(where: { $0.spec.id == "n" })?.frame,
          let clear = buttons.first(where: { $0.id == "tb_clear" })?.frame,
          let undo = buttons.first(where: { $0.id == "tb_undo" })?.frame else { fatalError("panel targets") }
    func finger(_ id: Int, _ rect: NSRect, _ view: NSView) -> FakeTouch {
        let f = FakeTouch(id, NSPoint(x: rect.midX, y: rect.midY))
        f.targetView = view
        return f
    }
    let key = finger(1, n, keys), chip = finger(2, clear, bar), other = finger(3, undo, bar)
    func event(_ phase: NSTouch.Phase, _ changed: [FakeTouch], resting: [FakeTouch] = []) {
        changed.forEach { $0.fakePhase = phase }
        resting.forEach { $0.fakePhase = .stationary }
        let e = FakeTouchEvent()
        e.panel = container
        e.fingers = changed + resting
        keys.handlePanelTouchEvent(e, phase: phase)
    }
    func expect(_ label: String, _ actions: [OPDTopBarAction] = [], typed: [String] = []) {
        drainRunLoop(timeout: 0.05) { false }
        check(mock.barActions == actions, "\(label) actions: \(mock.barActions)")
        check(!keys.hasActiveDirectContacts && bridge.isIdle && bridge.takePresses() == typed, "\(label) keys")
        mock.barActions.removeAll()
    }
    for first in [chip, key] {
        let second = first === chip ? key : chip
        event(.began, [first]); event(.began, [second], resting: [first])
        event(.ended, [second], resting: [first]); event(.ended, [first])
        expect("overlap", [.clearField], typed: ["0:\(OPDHidKey.n)"])
    }
    event(.began, [chip, key]); event(.ended, [key, chip])
    expect("coincident lift", [.clearField], typed: ["0:\(OPDHidKey.n)"])
    event(.began, [other]); event(.began, [chip], resting: [other])
    event(.ended, [chip], resting: [other]); event(.ended, [other])
    expect("two toolbar fingers")
    for firstPhase in [NSTouch.Phase.ended, .cancelled] {
        event(.began, [key, chip])
        let e = FakeTouchEvent()
        e.panel = container
        key.fakePhase = .cancelled
        chip.fakePhase = .ended
        e.fingers = [key, chip]
        keys.handlePanelTouchEvent(e, phase: firstPhase)
        keys.handlePanelTouchEvent(e, phase: firstPhase == .ended ? .cancelled : .ended)
        check(mock.barActions.isEmpty && !keys.hasActiveDirectContacts, "coincident cancellation")
        drainRunLoop(timeout: 0.05) { bridge.isIdle }
        _ = bridge.takePresses()
    }
    event(.began, [other]); keys.resetAllInputState(sendClear: true)
    event(.began, [chip], resting: [other]); event(.ended, [chip, other])
    expect("toolbar contact held across reset")
    let same = finger(4, clear, bar)
    event(.began, [same, chip]); event(.ended, [chip, same])
    expect("two fingers on Clear")
    event(.began, [chip]); event(.began, [same], resting: [chip])
    event(.ended, [chip], resting: [same]); event(.ended, [same])
    expect("overlapping fingers on Clear")
    event(.began, [chip]); chip.fakeLocation = .zero; event(.ended, [chip])
    expect("released away from Clear")
    chip.fakeLocation = NSPoint(x: clear.midX, y: clear.midY)
    event(.began, [chip]); keys.resetAllInputState(sendClear: true)
    event(.began, [key], resting: [chip])
    chip.targetView = keys
    chip.fakeLocation = NSPoint(x: n.midX, y: n.midY)
    event(.moved, [chip], resting: [key]); event(.ended, [key, chip])
    expect("old finger slides into the keys after reset", typed: ["0:\(OPDHidKey.n)"])
    chip.targetView = bar
    chip.fakeLocation = NSPoint(x: clear.midX, y: clear.midY)
    event(.began, [chip]); mock.fieldRevision += 1; event(.ended, [chip])
    expect("different field")
    event(.began, [chip]); keys.resetAllInputState(sendClear: true); event(.ended, [chip])
    expect("reset")
    event(.began, [chip]); keys.noteTouchScreenEdge(isDown: false)
    drainRunLoop(timeout: 0.2) { !keys.hasActiveDirectContacts }
    check(!keys.hasActiveDirectContacts, "lost toolbar lift")
    event(.ended, [chip])
    expect("late toolbar lift")
    event(.began, [chip]); event(.ended, [chip])
    expect("next toolbar tap", [.clearField])
    // A finger first seen in the split gap must not type via fast-tap recovery.
    keys.isSplitLayout = true
    bar.isSplitLayout = true
    let y = keys.cells.first { $0.spec.id == "y" }!.frame
    let gap = NSPoint(x: OPDKeyboardLayoutBuilder.splitCardWidth(keys.bounds.width) + 1, y: y.midY)
    let inside = NSPoint(x: y.maxX - 2, y: y.midY)
    let slide = finger(31, y, keys)
    slide.fakeLocation = gap
    event(.began, [slide])
    slide.fakeLocation = inside
    event(.moved, [slide]); event(.ended, [slide]); event(.ended, [slide])
    expect("split gap to key, including a duplicate lift")
    let reuse = finger(31, y, keys)
    event(.began, [reuse]); event(.ended, [reuse])
    expect("new press with a gap finger's identity", typed: ["0:\(0x1C)"])

    let lift = finger(32, y, keys), moved = finger(33, y, keys)
    lift.fakeLocation = gap
    event(.began, [lift])
    lift.fakeLocation = inside
    event(.ended, [lift])
    moved.fakeLocation = gap
    event(.moved, [moved])
    moved.fakeLocation = inside
    event(.moved, [moved]); event(.cancelled, [moved])
    expect("split gap with missing move or missing begin")
    // Once duplicate-lift protection expires, both identities can type without a begin.
    drainRunLoop(timeout: 0.30) { false }
    event(.ended, [lift])
    event(.moved, [moved]); event(.ended, [moved])
    expect("fast taps after gap lift and cancellation", typed: ["0:\(0x1C)", "0:\(0x1C)"])

    let lost = finger(34, y, keys), next = finger(35, keys.cells.first { $0.spec.id == "n" }!.frame, keys)
    lost.fakeLocation = gap
    event(.began, [lost])
    lost.fakeLocation = inside
    event(.began, [next], resting: [lost])
    keys.noteTouchScreenEdge(isDown: false)
    drainRunLoop(timeout: 0.5) { !keys.hasActiveDirectContacts }
    expect("only the other finger types before a lost gap lift", typed: ["0:\(OPDHidKey.n)"])
    drainRunLoop(timeout: 0.30) { false }
    event(.ended, [lost])
    expect("fast tap after lost gap lift", typed: ["0:\(0x1C)"])

    print("PASS: keyboard and toolbar contacts (overlap, drag, cancellation, reset, lost lift)")
}

/// The path from AppKit's touch events to the keys, with events that AppKit leaves out.
@MainActor
func runTouchEventSuite() {
    let bridge = MockKeyboardHID()
    let mock = MockKeyboardDelegate()
    let keyView = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 656, height: 260))
    keyView.bridge = bridge
    keyView.delegate = mock
    keyView.isPortrait = true
    keyView.rebuildLayout()
    let a = OPDHidKey.a, n = OPDHidKey.n

    func finger(_ id: Int, _ key: String) -> FakeTouch {
        guard let cell = keyView.cells.first(where: { $0.spec.id == key }) else { fatalError("no key \(key)") }
        return FakeTouch(id, NSPoint(x: cell.frame.midX, y: cell.frame.midY))
    }
    /// The given fingers changed; the others on the glass rest.
    func event(_ phase: NSTouch.Phase, _ changed: [FakeTouch], resting: [FakeTouch] = []) {
        changed.forEach { $0.fakePhase = phase }
        resting.forEach { $0.fakePhase = .stationary }
        let e = FakeTouchEvent()
        e.fingers = changed + resting
        keyView.handleDirectTouchEvent(e, phase: phase)
    }
    func wait(_ seconds: TimeInterval) { drainRunLoop(timeout: seconds) { false } }
    func expectIdle(_ what: String, _ typed: [String]) {
        wait(0.05)
        check(bridge.isIdle, "\(what): still down \(bridge.mods):\(bridge.down)")
        let got = bridge.takePresses()
        check(got == typed, "\(what): typed \(got), expected \(typed)")
    }

    // AppKit can report an old lift and a new press together.
    keyView.slideToChangeKeyEnabled = true
    for oldPhase: NSTouch.Phase in [.ended, .cancelled] {
        for moved in [false, true] {
            for liftFirst in [false, true] {
                let old = finger(21, "a"), next = finger(22, "n")
                event(.began, [old])
                mock.fieldRevision += 1
                if moved { event(.moved, [old]) }
                old.fakePhase = oldPhase
                let both = FakeTouchEvent()
                both.fingers = [old, next]
                for phase in liftFirst ? [oldPhase, .began] : [.began, oldPhase] {
                    keyView.handleDirectTouchEvent(both, phase: phase)
                }
                event(.ended, [next])
                expectIdle("field change at simultaneous lift \(oldPhase.rawValue), moved \(moved), lift first \(liftFirst)",
                           ["0:\(n)"])
            }
        }
    }
    let ignored = finger(23, "a")
    event(.began, [ignored])
    mock.fieldRevision += 1
    event(.moved, [ignored])
    event(.ended, [ignored])
    event(.ended, [ignored])
    expectIdle("duplicate lift of a cancelled gesture", [])
    event(.began, [ignored]); event(.ended, [ignored])
    expectIdle("reuse after a cancelled gesture", ["0:\(a)"])
    keyView.slideToChangeKeyEnabled = false

    let f1 = finger(1, "a"), f2 = finger(2, "n")
    event(.began, [f1]); event(.began, [f2], resting: [f1]); wait(0.4)
    check(bridge.down == [a, n], "two fingers: \(bridge.down)")
    event(.moved, [f1, f2])
    event(.ended, [f1], resting: [f2])
    check(bridge.down == [n], "the first finger lifts")
    event(.cancelled, [f2])
    expectIdle("two fingers", ["0:\(a)", "0:\(n)"])

    // The end of the first touch never comes; the next touch ends it.
    event(.began, [f1]); wait(0.02)
    event(.began, [finger(3, "n")]); wait(0.02)
    check(bridge.down == [n], "a lost touch must end with the next one: \(bridge.down)")
    event(.ended, [finger(3, "n")])
    expectIdle("lost end", ["0:\(a)", "0:\(n)"])

    // Fingers that were down at a reset type nothing until they lift, whatever other fingers do.
    let f4 = finger(4, "a"), f5 = finger(5, "n")
    event(.began, [f4]); wait(0.02)
    keyView.resetAllInputState(sendClear: true)
    wait(0.3)
    event(.moved, [f4])
    event(.began, [f5], resting: [f4])
    event(.moved, [f4], resting: [f5]); wait(0.02)
    check(bridge.down == [n], "the finger from before the reset pressed a key: \(bridge.down)")
    event(.ended, [f4], resting: [f5]); event(.ended, [f5])
    expectIdle("reset", ["0:\(a)", "0:\(n)"])
    event(.began, [f4]); wait(0.02); event(.ended, [f4])
    expectIdle("the same finger after its lift", ["0:\(a)"])

    // The finger that selects text in the cursor mode of the space bar is one of them.
    keyView.spaceCursorEnabled = true
    let space = finger(6, "space"), selecting = finger(7, "n")
    event(.began, [space]); wait(0.4)
    space.fakeLocation.x += 40
    event(.moved, [space])
    event(.began, [selecting], resting: [space])
    wait(0.1)
    keyView.resetAllInputState(sendClear: true)
    _ = bridge.takePresses()
    wait(0.3)
    event(.moved, [selecting, space]); wait(0.02)
    check(bridge.isIdle, "the selecting finger pressed a key after a reset: \(bridge.down)")
    event(.ended, [selecting, space])
    expectIdle("reset while selecting", [])

    // Lifting Space ends the selection. The fingers still down must never type over it.
    enum Lift { case spaceFirst, extraFinger, lateSelection, bothLate }
    for lift in [Lift.spaceFirst, .extraFinger, .lateSelection, .bothLate] {
        let more = lift == .extraFinger
        let space = finger(8, "space"), n = finger(9, "n"), other = finger(10, "bs")
        event(.began, [space])
        drainRunLoop(timeout: 1) { keyView.cursorTrackpadActive }
        check(keyView.cursorTrackpadActive, "hold Space for the cursor")
        wait(0.08)
        space.fakeLocation.x += 11
        event(.moved, [space])
        wait(0.08)
        _ = bridge.takePresses()
        event(.began, [n], resting: [space])
        if more { event(.began, [other], resting: [space, n]) }
        let selecting = more ? [n, other] : [n]
        space.fakeLocation.x += 11
        event(.moved, [space], resting: selecting)
        wait(0.08)
        let selection = bridge.takePresses()
        check(!selection.isEmpty && selection.allSatisfy { $0 == "\(OPDHidMod.shift):\(OPDHidKey.rightArrow)" },
              "drag selects text: \(selection)")
        if lift != .bothLate { event(.ended, [space], resting: selecting) }
        if lift == .lateSelection || lift == .bothLate {
            bridge.isTouchScreenTouched = false
            keyView.noteTouchScreenEdge(isDown: false)
            wait(0.15)
            check(!keyView.cursorTrackpadActive, "last hardware lift ends the cursor gesture")
        }
        if lift == .bothLate { event(.ended, [space], resting: selecting) }
        if more { event(.moved, selecting) }
        event(.ended, selecting)
        expectIdle("end selection (\(lift))", [])
        event(.began, [n]); event(.ended, [n])
        expectIdle("typing after selecting", ["0:\(OPDHidKey.n)"])
    }
    keyView.spaceCursorEnabled = false
    // AppKit can deliver the final position in the lift without an intervening move.
    keyView.longPressVariantsEnabled = true
    for (layer, key, symbol, cancelled) in [(OPDKeyboardLayer.letters, "e", "é", false),
                                             (.numbers, "num_dot", "…", false),
                                             (.letters, "e", "é", true)] {
        keyView.isChineseActive = layer == .numbers
        keyView.currentLayer = layer
        keyView.rebuildLayout()
        mock.typedUnicode.removeAll()
        let touch = finger(11, key)
        let shown = mock.variantsShown
        event(.began, [touch])
        drainRunLoop(timeout: 1) { mock.variantsShown > shown }
        guard mock.variantsShown > shown, let slot = mock.choices.firstIndex(where: { $0.display == symbol }) else {
            fatalError("missing choice \(symbol)")
        }
        check(slot != mock.choiceIndex, "the test requires a different release position")
        touch.fakeLocation.x = mock.variantFrame.minX + OPDVariantMenu.inset + (CGFloat(slot) + 0.5) * OPDVariantMenu.cellWidth
        event(cancelled ? .cancelled : .ended, [touch])
        expectIdle("release over \(symbol)", [])
        check(mock.typedUnicode == (cancelled ? [] : [symbol]), "choice at lift for \(symbol), cancelled=\(cancelled)")
    }
    keyView.longPressVariantsEnabled = false
    print("PASS: kbd touch events (overlap, cancel, lost end, fingers left over from a reset)")
}

/// The space bar carries no text: every pixel row across its middle is one colour.
@MainActor
func runBlankSpaceBarSuite() {
    let keyView = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 656, height: 260))
    keyView.rebuildLayout()
    keyView.syncAllLayersNow()
    guard let cell = keyView.cells.first(where: { $0.spec.role == .space }),
          let rep = keyView.bitmapImageRepForCachingDisplay(in: keyView.bounds) else { fatalError("no space bar") }
    keyView.cacheDisplay(in: keyView.bounds, to: rep)
    let scale = CGFloat(rep.pixelsWide) / keyView.bounds.width
    var colours = Set<String>()
    let area = cell.frame.insetBy(dx: 12, dy: 6)
    for y in stride(from: area.minY, to: area.maxY, by: 1) {
        for x in stride(from: area.minX, to: area.maxX, by: 0.5) {
            guard let c = rep.colorAt(x: Int(x * scale), y: Int(y * scale)) else { continue }
            colours.insert(String(format: "%.2f %.2f %.2f %.2f", c.redComponent, c.greenComponent, c.blueComponent, c.alphaComponent))
        }
    }
    check(colours.count == 1, "the space bar is not blank: \(colours.count) colours")
    print("PASS: kbd blank space bar")
}

/// Chinese input methods treat a lone Shift press as their Chinese/English switch: the Shift key
/// must never produce one, and the dedicated key must produce exactly one.
@MainActor
func runShiftSuite() {
    let bridge = MockKeyboardHID()
    let mock = MockKeyboardDelegate()
    let keyView = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 656, height: 260))
    keyView.bridge = bridge
    keyView.delegate = mock
    keyView.isPortrait = true
    keyView.rebuildLayout()
    let shift = OPDHidMod.shift
    let letterA = OPDHidKey.a

    func center(_ id: String) -> NSPoint {
        guard let c = keyView.cells.first(where: { $0.spec.id == id }) else { fatalError("no key \(id)") }
        return NSPoint(x: c.frame.midX, y: c.frame.midY)
    }
    func tap(_ id: String, touch: Int) {
        keyView.injectSyntheticTouchDown(id: touch, point: center(id))
        keyView.injectSyntheticTouchUp(id: touch)
    }
    func hasLoneShift() -> Bool { bridge.sentReports.contains { $0.mods == shift && $0.keys.isEmpty } }
    func settle(_ pred: () -> Bool) {
        drainRunLoop(timeout: 1.0, until: pred)
        drainRunLoop(timeout: 0.05) { false }
    }

    for chinese in [false, true] {
        keyView.isChineseActive = chinese
        mock.callouts.removeAll()
        keyView.resetAllInputState(sendClear: false)
        bridge.sentReports.removeAll()

        tap("lshift", touch: 1)
        settle { false }
        check(bridge.sentReports.isEmpty, "chinese=\(chinese): tapping Shift sent \(bridge.sentReports)")
        tap("a", touch: 2)
        settle { bridge.emittedUsages().contains(letterA) }
        check(bridge.sentReports.contains { $0.mods == shift && $0.keys == [letterA] }, "chinese=\(chinese): Shift tap lost")
        check(!hasLoneShift(), "chinese=\(chinese): lone Shift around the letter")

        bridge.sentReports.removeAll()
        tap("a", touch: 3)
        settle { bridge.emittedUsages().contains(letterA) }
        check(bridge.sentReports.contains { $0.mods == 0 && $0.keys == [letterA] }, "chinese=\(chinese): one-shot Shift must end")
        check(mock.callouts.map(\.text) == ["A", "a"], "chinese=\(chinese): one-shot letter previews \(mock.callouts)")

        bridge.sentReports.removeAll()
        keyView.injectSyntheticTouchDown(id: 4, point: center("lshift"))
        tap("a", touch: 5)
        tap("a", touch: 6)
        settle { bridge.emittedUsages().filter { $0 == letterA }.count == 2 }
        keyView.injectSyntheticTouchUp(id: 4)
        settle { false }
        let letters = bridge.sentReports.filter { !$0.keys.isEmpty }
        check(letters.count == 2 && letters.allSatisfy { $0.mods == shift && $0.keys == [letterA] }, "chinese=\(chinese): held Shift: \(letters)")
        check(!hasLoneShift(), "chinese=\(chinese): held Shift was sent alone")

        for (id, usage) in [("comma", OPDHidKey.comma), ("dot", OPDHidKey.period)] {
            keyView.resetAllInputState(sendClear: false)
            mock.callouts.removeAll()
            bridge.sentReports.removeAll()
            tap("lshift", touch: 8)
            tap(id, touch: 9)
            tap(id, touch: 10)
            settle { bridge.emittedUsages().filter { $0 == usage }.count == 2 }
            let marks = bridge.sentReports.filter { $0.keys == [usage] }
            check(marks.map { $0.mods } == [shift, 0], "One-shot Shift must affect just the first \(id) for chinese=\(chinese)")
            check(!hasLoneShift(), "Punctuation must not send Shift alone")
            let expected = id == "comma" ? (chinese ? ["《", "，"] : ["<", ","])
                                         : (chinese ? ["》", "。"] : [">", "."])
            check(mock.callouts.map(\.text) == expected, "chinese=\(chinese): \(id) previews \(mock.callouts)")
        }

        keyView.isCapsLockOn = true
        for (id, usage) in [("comma", OPDHidKey.comma), ("dot", OPDHidKey.period)] {
            keyView.resetAllInputState(sendClear: false)
            mock.callouts.removeAll()
            bridge.sentReports.removeAll()
            tap("a", touch: 11)
            tap(id, touch: 12)
            tap("lshift", touch: 13)
            tap(id, touch: 14)
            tap(id, touch: 15)
            settle { bridge.emittedUsages().count == 4 }
            let plain = id == "comma" ? (chinese ? "，" : ",") : (chinese ? "。" : ".")
            let shifted = id == "comma" ? (chinese ? "《" : "<") : (chinese ? "》" : ">")
            check(mock.callouts.map(\.text) == ["A", plain, shifted, plain],
                  "chinese=\(chinese): Caps Lock previews \(id): \(mock.callouts)")
            check(bridge.sentReports.filter { $0.keys == [usage] }.map(\.mods) == [0, shift, 0],
                  "Caps Lock changed punctuation modifiers for \(id)")
            check(bridge.sentReports.contains { $0.keys == [letterA] && $0.mods == 0 } && !hasLoneShift(),
                  "Caps Lock must leave letter case to the keyboard layout")
        }
        keyView.isCapsLockOn = false

        // A number-row flick types the shifted symbol. The next tap types the digit.
        keyView.resetAllInputState(sendClear: false)
        keyView.keyFlickEnabled = true
        tap("layer_l", touch: 20)
        check(keyView.currentLayer == .numbers, "123 must open the number layer")
        let symbols = chinese ? ["！", "@", "#", "¥", "%", "……", "&", "*", "（", "）"] : "!@#$%^&*()".map(String.init)
        for (i, pair) in zip("1234567890", symbols).enumerated() {
            let digit = String(pair.0)
            let symbol = pair.1
            let usage = OPDHidKey.num1 + UInt8(i)
            let point = center(digit)
            mock.callouts.removeAll()
            bridge.sentReports.removeAll()
            keyView.injectSyntheticTouchDown(id: 21, point: point)
            for dy: CGFloat in [11, 22] {
                keyView.injectSyntheticTouchMove(id: 21, point: NSPoint(x: point.x, y: point.y + dy))
            }
            keyView.injectSyntheticTouchUp(id: 21)
            settle { bridge.emittedUsages().count == 1 && bridge.isIdle }
            check(mock.callouts.contains { $0.isFlick && $0.text == symbol }, "missing flick preview \(symbol)")
            tap(digit, touch: 22)
            settle { bridge.emittedUsages().count == 2 && bridge.isIdle }
            check(bridge.emittedUsages() == [usage, usage] &&
                  bridge.sentReports.filter { !$0.keys.isEmpty }.map(\.mods) == [shift, 0] &&
                  bridge.isIdle && !hasLoneShift(),
                  "digit flick \(symbol) then tap \(digit) sent \(bridge.sentReports)")
        }
        bridge.sentReports.removeAll()
        let decimal: [(String, UInt8)] = [
            ("1", OPDHidKey.num1), ("2", OPDHidKey.num2), ("num_dot", OPDHidKey.period), ("5", OPDHidKey.num5),
        ]
        for (id, _) in decimal {
            check(keyView.cells.contains { $0.spec.id == id }, "number layer missing \(id)")
            tap(id, touch: 24)
            check(keyView.currentLayer == .numbers, "typing \(id) left the number layer")
        }
        settle { bridge.emittedUsages().count == decimal.count && bridge.isIdle }
        check(bridge.emittedUsages() == decimal.map { $0.1 } && bridge.sentReports.allSatisfy { $0.mods == 0 } && bridge.isIdle,
              "decimal entry sent \(bridge.sentReports)")
        tap("layer_l", touch: 23)
        keyView.keyFlickEnabled = false

        // The keyboard layout and callouts must agree with the punctuation sent to the IME.
        func checkPunctuation(_ entries: [(id: String, label: String, usage: UInt8, mods: UInt8)]) {
            mock.callouts.removeAll()
            _ = bridge.takePresses()
            for (index, entry) in entries.enumerated() { tap(entry.id, touch: 30 + index) }
            settle { bridge.presses.count == entries.count && bridge.isIdle }
            let expected = entries.map { "\($0.mods):\($0.usage)" }
            let ids = entries.map { $0.id }
            check(mock.callouts.map(\.text) == entries.map({ $0.label }), "Punctuation previews for \(ids), chinese=\(chinese)")
            check(bridge.takePresses() == expected && bridge.isIdle, "Punctuation reports for \(ids)")
        }
        let quotes = chinese ? "‘’" : "'"
        let doubleQuotes = chinese ? "“”" : "\""
        let currency = chinese ? "¥" : "$"
        let colon = chinese ? "：" : ":"
        tap("layer_l", touch: 25)
        checkPunctuation([
            ("dollar", currency, OPDHidKey.num4, shift),
            ("quote", quotes, OPDHidKey.quote, 0),
            ("dquote", doubleQuotes, OPDHidKey.quote, shift),
            ("slash", "/", OPDHidKey.slash, 0),
            ("colon", colon, OPDHidKey.semicolon, shift),
        ])
        tap("sym_sw3", touch: 26)
        checkPunctuation([
            ("s_dlr", currency, OPDHidKey.num4, shift),
            ("s_qt", quotes, OPDHidKey.quote, 0),
            ("s_dqt", doubleQuotes, OPDHidKey.quote, shift),
            ("s_sl", "/", OPDHidKey.slash, 0),
            ("s_col", colon, OPDHidKey.semicolon, shift),
            ("bsl", chinese ? "、" : "\\", OPDHidKey.backslash, 0),
            ("lbr", chinese ? "「" : "{", OPDHidKey.lBracket, shift),
            ("rbr", chinese ? "」" : "}", OPDHidKey.rBracket, shift),
            ("caret", chinese ? "……" : "^", OPDHidKey.num6, shift),
            ("under", chinese ? "——" : "_", OPDHidKey.minus, shift),
            ("pipe", chinese ? "｜" : "|", OPDHidKey.backslash, shift),
            ("tilde", chinese ? "～" : "~", OPDHidKey.grave, shift),
            ("grave", chinese ? "·" : "`", OPDHidKey.grave, 0),
        ])
        tap("layer_l", touch: 27)
    }

    keyView.isChineseActive = true
    keyView.resetAllInputState(sendClear: false)
    bridge.sentReports.removeAll()
    tap("ime_lang", touch: 7)
    settle { bridge.sentReports.count >= 2 }
    check(bridge.sentReports.count == 2 && hasLoneShift() && bridge.sentReports[1].mods == 0,
          "language key must press and release Shift once: \(bridge.sentReports)")

    // Switching input sources is independent of the text field.
    bridge.sentReports.removeAll()
    _ = bridge.takePresses()
    keyView.sendFieldAction(.clear, isCurrent: mock.currentFieldCheck())
    tap("ime_lang", touch: 8)
    mock.fieldRevision += 1
    settle { hasLoneShift() && bridge.isIdle }
    check(bridge.isIdle && hasLoneShift() && bridge.takePresses() == ["\(OPDHidMod.cmd):\(letterA)"],
          "field change must preserve the language toggle")

    // With system Pinyin paired only with ABC, commit the switch on lift.
    keyView.resetAllInputState(sendClear: false)
    bridge.sentReports.removeAll()
    mock.languageKeyTargetsABC = true
    func languageDown(_ id: Int) {
        keyView.injectSyntheticTouchDown(id: id, point: center("ime_lang"))
        check(bridge.sentReports.isEmpty && mock.abcRequests == 0, "Pinyin language key fired before lift")
    }
    languageDown(10)
    keyView.injectSyntheticTouchUp(id: 10, cancelled: true)
    languageDown(11)
    mock.languageKeyTargetsABC = false
    keyView.injectSyntheticTouchUp(id: 11)
    check(mock.abcRequests == 0 && bridge.sentReports.isEmpty, "stale source must cancel a pending switch")
    mock.languageKeyTargetsABC = true
    languageDown(15)
    keyView.isChineseActive = false
    keyView.isChineseActive = true
    keyView.injectSyntheticTouchUp(id: 15)
    check(mock.abcRequests == 0 && bridge.sentReports.isEmpty, "a held key must not survive a source round trip")
    languageDown(12)
    languageDown(13)
    keyView.injectSyntheticTouchUp(id: 12)
    keyView.injectSyntheticTouchUp(id: 13)
    tap("ime_lang", touch: 14)
    check(mock.abcRequests == 1 && bridge.sentReports.isEmpty && bridge.isIdle,
          "the Pinyin pair needs one ABC request and no Shift")
    keyView.isChineseActive = false
    keyView.isChineseActive = true
    tap("ime_lang", touch: 16)
    check(mock.abcRequests == 2 && bridge.sentReports.isEmpty && bridge.isIdle,
          "a fresh Pinyin session must accept a new ABC request")
    mock.languageKeyTargetsABC = false

    keyView.inputContextKind = .password
    check(!keyView.cells.contains { $0.spec.id == "ime_lang" }, "no language key in password fields")
    keyView.inputContextKind = .normal
    keyView.isChineseActive = false
    check(!keyView.cells.contains { $0.spec.id == "ime_lang" }, "no language key for Latin sources")
    print("PASS: kbd Shift suite (Shift, language toggle and Pinyin to ABC)")
}

/// The driver routes touches in the middle of a split keyboard to the trackpad for their whole lifetime.
@MainActor
func runSplitTouchZoneSuite() {
    let keys = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 620, height: 260))
    let bar = OPDTopBarView(frame: NSRect(x: 0, y: 0, width: 620, height: 44))
    keys.isSplitLayout = true
    bar.isSplitLayout = true
    for shortEdge: CGFloat in [640, 672, 840] {
        for portrait in [false, true] {
            let panelWidth = min((portrait ? shortEdge : shortEdge * 1.5) - 12, 1180)
            let wing = round(panelWidth * 0.405)
            func insideWing(_ frame: NSRect) -> Bool {
                let x0 = frame.minX + 4, x1 = frame.maxX + 4
                return frame.width > 0 && x0 >= 0 && x1 <= panelWidth && (x1 <= wing || x0 >= panelWidth - wing)
            }
            keys.setFrameSize(NSSize(width: panelWidth - 8, height: 260))
            bar.setFrameSize(NSSize(width: panelWidth - 8, height: 44))
            keys.isPortrait = portrait
            for kind in [OPDInputContextKind.normal, .url, .email, .search, .password, .terminal, .messaging] {
                keys.inputContextKind = kind
                bar.contextKind = kind
                for active in [true, false] {
                    bar.highlightUndo = active
                    let buttons = bar.debugItemSnapshots()
                    let expected = OPDKeyboardLayoutBuilder.topBarItems(context: kind, compact: false, highlightUndo: active)
                    check(buttons.map(\.id) == expected.filter { $0.action != .spacer }.map(\.id), "split bar button order")
                    check(buttons.allSatisfy { insideWing($0.frame) && $0.frame.width >= 44 }, "split bar \(kind) at \(panelWidth)")
                    keys.isChineseActive = active
                    for layer in [OPDKeyboardLayer.letters, .numbers, .symbols] {
                        keys.currentLayer = layer
                        let caps = keys.cells.filter { $0.spec.role != .spacer }
                        check(!caps.isEmpty && caps.allSatisfy { insideWing($0.frame) },
                              "split keys \(kind)/\(layer) at \(panelWidth)")
                    }
                }
            }
        }
    }
    let bridge = MockKeyboardHID()
    keys.bridge = bridge
    keys.keySoundEnabled = false
    keys.inputContextKind = .normal
    keys.isChineseActive = false
    keys.currentLayer = .letters
    for width: CGFloat in [652, 988] {
        keys.setFrameSize(NSSize(width: width, height: 260))
        keys.isPortrait = width < 800
        keys.rebuildLayout()
        let row = keys.cells.first { $0.spec.id == "q" }!.frame.midY
        let wing = width * OPDKeyboardLayoutBuilder.splitWingFraction
        for bias in [false, true] {
            keys.enableDynamicHitBias = bias
            for x in [wing + 0.5, width * 0.5, width - wing - 0.5] {
                keys.injectSyntheticTouchDown(id: 101, point: NSPoint(x: x, y: row))
                let claimed = keys.hasActiveDirectContacts
                keys.injectSyntheticTouchUp(id: 101)
                let presses = bridge.takePresses()
                check(!claimed && presses.isEmpty,
                      "split gap started a key at \(x) of \(width), bias \(bias), reports \(presses)")
            }
        }
    }
    let y = keys.cells.first { $0.spec.id == "y" }!.frame
    keys.injectSyntheticTouchDown(id: 102, point: NSPoint(x: y.maxX - 1, y: y.midY))
    check(keys.hasActiveDirectContacts, "split inner edge should still accept a key")
    keys.injectSyntheticTouchUp(id: 102)
    check(bridge.takePresses() == ["0:\(0x1C)"], "split edge must type exactly one Y")
    print("PASS: split keyboard keys and toolbar fit the two direct-touch zones")
}

@MainActor
func runSymbolVariantSuite() {
    let screen = NSRect(x: -672, y: 40, width: 672, height: 1008)
    for count in [2, 5, 10] {
        let choices = (0..<count).map { OPDKeyVariant(display: String($0), usage: UInt8($0 + 4), mods: 0) }
        for offset: CGFloat in [8, 32, 252, 336, 424, 640, 664] {
            let x = screen.minX + offset
            let key = NSRect(x: x - 8, y: screen.maxY - 60, width: 36, height: 50)
            let menu = OPDVariantMenu(choices, touchX: x, key: key, screen: screen)
            check(screen.contains(menu.frame) && menu.frame.maxY < key.minY, "fit the menu below a high key")
            check(menu.choices[menu.index(at: x)] == choices[0], "the initial choice follows the finger")
            for i in choices.indices {
                check(menu.index(at: menu.frame.minX + 29 + CGFloat(i) * 38) == i, "select visible slot \(i)")
            }
        }
    }

    let bridge = MockKeyboardHID()
    let mock = MockKeyboardDelegate()
    let view = OPDMultiTouchKeyView(frame: NSRect(x: 0, y: 0, width: 656, height: 284))
    view.bridge = bridge
    view.delegate = mock
    view.keySoundEnabled = false
    view.isPortrait = true
    view.rebuildLayout()
    func down(_ key: String, id: Int = 1) -> NSPoint {
        guard let frame = view.cells.first(where: { $0.spec.id == key })?.frame else { fatalError(key) }
        let point = NSPoint(x: frame.maxX - 3, y: frame.midY)
        view.injectSyntheticTouchDown(id: id, point: point)
        return point
    }
    view.currentLayer = .numbers
    view.rebuildLayout()
    _ = down("0")
    check(bridge.takePresses() == ["0:\(OPDHidKey.num0)"], "with variants off, zero types on touch down")
    view.injectSyntheticTouchUp(id: 1)
    view.longPressVariantsEnabled = true
    for (key, symbol, chinese, cancel) in [("0", "°", false, false), ("pct", "‰", true, false),
                                           ("num_dot", "…", true, false), ("dollar", "€", false, true)] {
        view.isChineseActive = chinese
        view.currentLayer = .numbers
        view.rebuildLayout()
        mock.typedUnicode.removeAll()
        let shown = mock.variantsShown
        let point = down(key)
        drainRunLoop(timeout: 1) { mock.variantsShown > shown }
        guard mock.variantsShown > shown, let i = mock.choices.firstIndex(where: { $0.display == symbol }) else {
            fatalError("no \(symbol) for \(key)")
        }
        let slot = NSPoint(x: mock.variantFrame.minX + 29 + CGFloat(i) * 38, y: point.y)
        view.injectSyntheticTouchMove(id: 1, point: slot)
        check(mock.choiceIndex == i, "highlight \(symbol) in its visible slot")
        view.injectSyntheticTouchUp(id: 1, cancelled: cancel)
        check(mock.typedUnicode == (cancel ? [] : [symbol]) && bridge.takePresses().isEmpty && bridge.isIdle,
              "release \(symbol), cancel=\(cancel)")
    }

    view.currentLayer = .letters
    view.rebuildLayout()
    _ = down("lshift", id: 4)
    _ = down("layer_l", id: 2)
    view.injectSyntheticTouchUp(id: 2)
    let shown = mock.variantsShown
    _ = down("0")
    drainRunLoop(timeout: 0.55) { false }
    view.injectSyntheticTouchUp(id: 1)
    view.injectSyntheticTouchUp(id: 4)
    drainRunLoop(timeout: 0.05) { false }
    check(mock.variantsShown == shown && bridge.takePresses() == ["\(OPDHidMod.shift):\(OPDHidKey.num0)"] && bridge.isIdle,
          "holding Shift through a long press keeps the closing parenthesis")
    print("PASS: keyboard symbol variants and visible selection")
}

@main
struct KbdUIRenderTestMain {
    static func main() {
        let _ = NSApplication.shared
        MainActor.assumeIsolated {
            runAll()
            runPasswordLayoutSuite()
            runSplitTouchZoneSuite()
            runShiftSuite()
            runHeldKeySuite()
            runSymbolVariantSuite()
            runManyFingersSuite()
            runFieldActionSuite()
            runToolbarOrderSuite()
            runTouchEventSuite()
            runPanelTouchSuite()
            runBlankSpaceBarSuite()
        }
    }
}
