// SPDX-License-Identifier: BSD-2-Clause-Patent
// Custom Multi-Touch NSView for OPD2515 Apple HI-Aligned Virtual Keyboard.
//
// How it works:
//   - Direct multi-touch (NSTouch allowedTouchTypes = [.direct]) + mouse fallback
//   - A key goes down when the finger lands and up when it lifts; macOS repeats a held key with the
//     delay and speed of System Settings. OPDKeyStrokeStateMachine decides which keys wait for the lift
//     because a touch gesture is on (Key Flicks, variants, slide to another letter, space cursor)
//   - All key output goes through one ordered queue and OPDHidStateComposer
//   - A key can never outlive its finger: see "Held keys that must not get stuck" below
//   - Modifier 3-state (One-Shot / Double-Tap Lock / Physical Chord) + Chord Slide (e.g. Cmd -> C)
//     + subtle corner shortcut hints on C/V/X/Z/A/S when Cmd is engaged
//   - Backspace left-swipe batch word delete (notifies Undo highlight)
//   - Top bar is strictly external (OPDTopBarView)
//   - WCAG 2.1 >= 4.5:1 palette via OPDKeyboardPalette (3 clear visual weight tiers)
//   - 100% native SF Symbols — ZERO Emoji characters

import AppKit
import QuartzCore

struct OPDKeyCell {
    let spec: OPDKeySpec
    let frame: NSRect
}

@MainActor
protocol OPDKeyboardViewDelegate: AnyObject {
    func keyboardViewDidRequestDismiss()
    func keyboardViewDidRequestModeMenu(anchorRectInScreen: NSRect)
    var languageKeyTargetsABC: Bool { get }
    func keyboardViewDidRequestABC()
    func keyboardViewDidRequestGlobeTap()
    func keyboardViewDidRequestGlobePicker(anchorRectInScreen: NSRect)
    func keyboardViewDidRequestEmoji()
    func keyboardViewDidRequestDictation()
    func keyboardViewDidRequestPinchMorph(shrink: Bool)
    func keyboardViewDidBulkDelete()
    func currentFieldCheck() -> () -> Bool
    func keyboardViewDidTypeUnicodeText(_ text: String)
    func keyboardViewDidShowVariants(_ variants: [OPDKeyVariant], selectedIndex: Int, frameInScreen: NSRect)
    func keyboardViewDidHideVariants()
    func keyboardViewDidShowCallout(text: String, isFlick: Bool, anchorRectInScreen: NSRect)
    func keyboardViewDidHideCallout()
    func keyboardViewDidDragFloating(deltaScreen: NSPoint, ended: Bool)
    /// The driver released all keys on its own, which also clears its direct-touch zone.
    func keyboardViewDidLoseTouchZone()
}

@MainActor
private final class OPDDirectTouchGestureRecognizer: NSGestureRecognizer {
    weak var keyView: OPDMultiTouchKeyView?

    init(keyView: OPDMultiTouchKeyView) {
        self.keyView = keyView
        super.init(target: nil, action: nil)
        allowedTouchTypes = [.direct]
        delaysPrimaryMouseButtonEvents = false
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    override func touchesBegan(with event: NSEvent) {
        keyView?.handlePanelTouchEvent(event, phase: .began)
        if state == .possible { state = .began }
        else if state == .began || state == .changed { state = .changed }
    }

    override func touchesMoved(with event: NSEvent) {
        keyView?.handlePanelTouchEvent(event, phase: .moved)
        if state == .began || state == .changed { state = .changed }
    }

    override func touchesEnded(with event: NSEvent) {
        keyView?.handlePanelTouchEvent(event, phase: .ended)
        if keyView?.hasActiveDirectContacts == false { state = .ended }
    }

    override func touchesCancelled(with event: NSEvent) {
        keyView?.handlePanelTouchEvent(event, phase: .cancelled)
        if keyView?.hasActiveDirectContacts == false { state = .cancelled }
    }
}

@MainActor
final class OPDMultiTouchKeyView: NSView {
    weak var delegate: OPDKeyboardViewDelegate?
    weak var bridge: (any OPDKeyboardHID)?

    // Telemetry counters for automated Gate C tests:
    //   - keyplaneRebuildCount: keypresses MUST cause 0 keyplane rebuilds!
    //   - fullViewDrawCount: wantsUpdateLayer=true -> 0 full-view NSView draw(_:) backing-store uploads!
    //   - highlightLayerUpdateCount: lightweight CALayer press highlight updates
    private(set) var keyplaneRebuildCount: Int = 0
    private(set) var fullViewDrawCount: Int = 0
    private(set) var highlightLayerUpdateCount: Int = 0

    // Pure GPU sublayer hierarchy (zero full-view CABackingStore upload per keypress!)
    // Implicit actions disabled permanently on sublayers so rapid taps coalesce cleanly
    // into the RunLoop's single vsync-aligned CA commit (zero synchronous per-tap commits!).
    private static let noImplicitActions: [String: CAAction] = [
        "position": NSNull(),
        "bounds": NSNull(),
        "contents": NSNull(),
        "contentsScale": NSNull(),
        "hidden": NSNull(),
        "opacity": NSNull(),
        "path": NSNull(),
    ]
    private static let nativeBgraBitmapInfo: UInt32 =
        CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue

    private let keyplaneLayer: CALayer = {
        let l = CALayer()
        l.actions = noImplicitActions
        l.contentsGravity = .resize
        return l
    }()
    private let highlightLayers: [CALayer] = (0..<6).map { _ in
        let l = CALayer()
        l.actions = noImplicitActions
        l.isHidden = true
        l.contentsGravity = .resize
        return l
    }
    private let cursorHudLayer: CALayer = {
        let l = CALayer()
        l.actions = noImplicitActions
        l.isHidden = true
        l.contentsGravity = .resize
        return l
    }()
    private var activeHighlightCount: Int = 0
    private var pressedKeyImageCache: [String: CGImage] = [:]
    private var cursorHudImageCache: [String: CGImage] = [:]
    private(set) var cursorHudCacheMissCount: Int = 0

    // Pre-rendered static Retina keyplane bitmap cache (keeps dimmed + normal variants warm)
    private var keyplaneImageCache: [String: CGImage] = [:]
    private var cachedKeyplaneImage: CGImage?
    private var cachedKeyplaneSig: String = ""

    private func invalidateKeyplaneCache() {
        keyplaneImageCache.removeAll(keepingCapacity: true)
        cachedKeyplaneImage = nil
        cachedKeyplaneSig = ""
        pressedKeyImageCache.removeAll(keepingCapacity: true)
        cursorHudImageCache.removeAll(keepingCapacity: true)
    }

    private func ensureSublayersAttached() {
        guard let root = layer else { return }
        if keyplaneLayer.superlayer !== root {
            keyplaneLayer.contentsGravity = .resize
            root.addSublayer(keyplaneLayer)
            for hl in highlightLayers {
                root.addSublayer(hl)
            }
            root.addSublayer(cursorHudLayer)
        }
    }

    private func currentKeyplaneCacheSignature(shiftEngaged: Bool, cmdEngaged: Bool) -> String {
        let scale = window?.backingScaleFactor ?? 2.0
        var modSig = 0
        for (bit, st) in modifierTracker.states { modSig ^= (Int(bit) &* 17 &+ st.rawValue) }
        return "\(Int(bounds.width))x\(Int(bounds.height))@\(Int(scale * 10))|\(isDarkAppearance ? 1 : 0)|\(currentLayer.rawValue)|\(shiftEngaged ? 1 : 0)|\(cmdEngaged ? 1 : 0)|\(isCapsLockOn ? 1 : 0)|\(isChineseActive ? 1 : 0)|\(isCompactFloating ? 1 : 0)|\(isSplitLayout ? 1 : 0)|\(isPortrait ? 1 : 0)|\(landscapeStyle.rawValue)|\(inputContextKind.rawValue)|\(keyFlickEnabled ? 1 : 0)|\(cells.count)|\(modSig)|\(cursorTrackpadActive ? 1 : 0)"
    }

    private func ensureStaticKeyplaneCache(shiftEngaged: Bool, cmdEngaged: Bool) -> CGImage? {
        guard bounds.width > 4, bounds.height > 4 else { return nil }
        let sig = currentKeyplaneCacheSignature(shiftEngaged: shiftEngaged, cmdEngaged: cmdEngaged)
        if sig == cachedKeyplaneSig, let img = cachedKeyplaneImage {
            return img
        }
        if let hit = keyplaneImageCache[sig] {
            cachedKeyplaneImage = hit
            cachedKeyplaneSig = sig
            return hit
        }
        keyplaneRebuildCount &+= 1
        let scale = max(1.0, window?.backingScaleFactor ?? 2.0)
        let pxW = max(1, Int(round(bounds.width * scale)))
        let pxH = max(1, Int(round(bounds.height * scale)))
        guard let cs = CGColorSpace(name: CGColorSpace.sRGB),
              let ctx = CGContext(
                data: nil,
                width: pxW,
                height: pxH,
                bitsPerComponent: 8,
                bytesPerRow: 0,
                space: cs,
                bitmapInfo: Self.nativeBgraBitmapInfo
              ) else { return nil }

        ctx.scaleBy(x: scale, y: scale)
        ctx.translateBy(x: 0, y: bounds.height)
        ctx.scaleBy(x: 1.0, y: -1.0)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)
        ctx.setShouldSmoothFonts(true)

        NSGraphicsContext.saveGraphicsState()
        NSGraphicsContext.current = NSGraphicsContext(cgContext: ctx, flipped: true)

        for cell in cells {
            drawKeyCell(cell, isPressed: false, isFlicking: false, isChordTarget: false, shiftEngaged: shiftEngaged, cmdEngaged: cmdEngaged, in: ctx)
        }
        drawGrabberIfNeeded()
        NSGraphicsContext.restoreGraphicsState()

        let img = ctx.makeImage()
        if let img {
            if keyplaneImageCache.count >= 4 {
                keyplaneImageCache.removeAll(keepingCapacity: true)
            }
            keyplaneImageCache[sig] = img
        }
        cachedKeyplaneImage = img
        cachedKeyplaneSig = sig
        return img
    }

    private func drawGrabberIfNeeded() {
        guard isCompactFloating && !grabberRect.isEmpty else { return }
        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: true)
        let gw: CGFloat = 58
        let gh: CGFloat = 5.0
        let gr = NSRect(x: round((bounds.width - gw) * 0.5), y: round(grabberRect.midY - gh * 0.5), width: gw, height: gh)
        let path = NSBezierPath(roundedRect: gr, xRadius: gh * 0.5, yRadius: gh * 0.5)
        nsColor(pal.grabberFill).setFill()
        path.fill()
    }

    // MARK: - Configuration Properties

    var isDarkAppearance: Bool = true {
        didSet {
            if oldValue != isDarkAppearance {
                symbolCache.removeAll(keepingCapacity: true)
                invalidateKeyplaneCache()
                needsDisplay = true
            }
        }
    }
    var isCompactFloating: Bool = false { didSet { if oldValue != isCompactFloating { rebuildLayout() } } }
    var isSplitLayout: Bool = false { didSet { if oldValue != isSplitLayout { rebuildLayout() } } }
    var isPortrait: Bool = true { didSet { if oldValue != isPortrait { rebuildLayout() } } }
    var landscapeStyle: OPDLandscapeLayoutStyle = .comfort { didSet { if oldValue != landscapeStyle { rebuildLayout() } } }
    var inputContextKind: OPDInputContextKind = .normal {
        didSet {
            if oldValue != inputContextKind {
                stateMachine.isPasswordField = (inputContextKind == .password)
                rebuildLayout()
            }
        }
    }
    /// Default OFF per HI spec — pure geometric accuracy until opt-in!
    var enableDynamicHitBias: Bool = false {
        didSet { stateMachine.config.enableDynamicHitBias = enableDynamicHitBias }
    }
    /// Touch-only gestures, each default OFF: a physical keyboard has none of them. Keys that a gesture
    /// can change are typed on the lift and do not repeat while it is on.
    /// Flicking a key down types the symbol in its corner; the corner symbols show only while this is on.
    var keyFlickEnabled: Bool = false {
        didSet {
            guard oldValue != keyFlickEnabled else { return }
            stateMachine.config.enableKeyFlick = keyFlickEnabled
            invalidateKeyplaneCache()
            needsDisplay = true
        }
    }
    /// Holding a key opens its accents and symbols.
    var longPressVariantsEnabled: Bool = false {
        didSet { stateMachine.config.enableVariants = longPressVariantsEnabled }
    }
    /// Holding the space bar and sliding moves the text cursor.
    var spaceCursorEnabled: Bool = false {
        didSet { stateMachine.config.enableSpaceCursor = spaceCursorEnabled }
    }
    /// A finger that leaves its letter and stays on another one types that one.
    var slideToChangeKeyEnabled: Bool = false {
        didSet { stateMachine.config.enableSlideRetarget = slideToChangeKeyEnabled }
    }
    /// Sliding left from Backspace deletes a word at a time.
    var backspaceSwipeEnabled: Bool = false {
        didSet { stateMachine.config.enableBackspaceSwipe = backspaceSwipeEnabled }
    }
    var keySoundEnabled: Bool = true { didSet { soundEngine.enabled = keySoundEnabled } }
    var currentLayer: OPDKeyboardLayer = .letters {
        didSet {
            if oldValue != currentLayer {
                stateMachine.setLayerIsNonLetters(currentLayer != .letters)
                rebuildLayout()
            }
        }
    }
    var isChineseActive: Bool = false {
        didSet {
            if oldValue != isChineseActive {
                if isChineseActive {
                    stateMachine.clearContext()
                    invalidateKeyplaneCache()
                } else {
                    lastABCRequest = nil
                    // A held language key belongs to the source active at touch-down.
                    for id in contacts.keys where contacts[id]?.targetsABC == true {
                        contacts[id]?.targetsABC = false
                    }
                }
                rebuildLayout()
            }
        }
    }
    var isCapsLockOn: Bool = false {
        didSet {
            if oldValue != isCapsLockOn {
                invalidateKeyplaneCache()
                needsDisplay = true
            }
        }
    }
    var debugTouchLogging: Bool = false

    // MARK: - Core Engines

    private let stateMachine = OPDKeyStrokeStateMachine(config: OPDEngineConfig(enableDynamicHitBias: false))
    private var modifierTracker = OPDModifierTracker()
    private var hidComposer = OPDHidStateComposer()
    private let soundEngine = OPDKeySoundEngine()
    private var lastSentReport: OPDHidReport = .empty

    // Proper value-equality key for NSTouch.identity
    private struct TouchContactID: Hashable, @unchecked Sendable {
        let key: AnyHashable

        init(touch: NSTouch) {
            if let obj = touch.identity as? NSObject {
                self.key = AnyHashable(obj)
            } else {
                self.key = AnyHashable(ObjectIdentifier(touch.identity as AnyObject))
            }
        }

        init(mouseToken: NSObject) {
            self.key = AnyHashable(mouseToken)
        }

        init(syntheticID: Int) {
            self.key = AnyHashable("synth:\(syntheticID)")
        }
    }

    var isCursorHudVisible: Bool { !cursorHudLayer.isHidden && cursorHudLayer.contents != nil }
    var activeChordSlideTargetID: String? { contacts.values.compactMap { $0.chordSlideTargetID }.first }
    var lastCursorStepsEmitted: Int { cursorStepsEmitted }

    func injectSyntheticTouchDown(id: Int, point: NSPoint, source: String = "synth") {
        handleContactDown(id: TouchContactID(syntheticID: id), at: point, source: source)
    }

    func injectSyntheticTouchMove(id: Int, point: NSPoint) {
        handleContactMove(id: TouchContactID(syntheticID: id), to: point)
    }

    func injectSyntheticTouchUp(id: Int, cancelled: Bool = false) {
        handleContactUp(id: TouchContactID(syntheticID: id), cancelled: cancelled)
    }

    private(set) var cells: [OPDKeyCell] = []
    private var cellByID: [String: OPDKeyCell] = [:]
    private var engineKeyRects: [OPDEngineKeyRect] = []
    private(set) var grabberRect: NSRect = .zero

    private struct ActiveContact {
        let numericID: Int
        var keyID: String
        var spec: OPDKeySpec
        var cellFrame: NSRect
        let startPoint: NSPoint
        var currentPoint: NSPoint
        let downTime: CFTimeInterval
        var heldModBit: UInt8
        var usedModifierAsChord: Bool
        var chordSlideTargetID: String?
        var chordSlideIsCurrent: (() -> Bool)?
        var isPreviewingFlick: Bool
        var didFlick: Bool
        var isCursorDrag: Bool
        var cursorAnchor: NSPoint
        var cursorLastMoveTime: CFTimeInterval
        var cursorAccumX: CGFloat
        var cursorAccumY: CGFloat
        var variantMenu: OPDVariantMenu?
        var variantIndex: Int
        var didBulkSwipeDelete: Bool
        var longPressWork: DispatchWorkItem?
        var targetsABC = false
        var fieldIsCurrent: (() -> Bool)?
    }

    private var lastABCRequest: CFTimeInterval?

    private var contacts: [TouchContactID: ActiveContact] = [:]
    private var nextNumericTouchID: Int = 1
    private let mouseContactToken = NSObject()
    private var lastDirectTouchTime: CFTimeInterval = 0
    private var lastDirectGRTime: CFTimeInterval = 0
    private var lastCharCommitTime: CFTimeInterval = 0
    private var isDraggingGrabber: Bool = false
    private var grabberLastScreenPt: NSPoint = .zero

    // 2D Cursor Trackpad state
    private(set) var cursorTrackpadActive: Bool = false
    private var cursorSelectionFingers: Set<TouchContactID> = []
    private var cursorSelectingText: Bool { !cursorSelectionFingers.isEmpty }
    private var cursorLastDir: UInt8 = 0
    private var cursorStepsEmitted: Int = 0

    private var lastPinchActionTime: CFTimeInterval = 0
    private var recentlyEndedDirectIDs: [TouchContactID: CFTimeInterval] = [:]

    /// True shortly after the user committed a key on this virtual keyboard (guards against
    /// spurious mid-typing auto-hide when WebKit/AX transiently returns non-editable).
    var isTypingRecently: Bool {
        (CACurrentMediaTime() - lastCharCommitTime) < 0.45 || !contacts.isEmpty
    }

    // 0 ms press highlight + 68 ms smooth visual hold
    private static let minVisualHoldSec: CFTimeInterval = 0.068
    private var visualHoldUntil: [String: CFTimeInterval] = [:]
    private var visualHoldFrames: [String: NSRect] = [:]
    private var visualHoldCleanupWork: DispatchWorkItem?

    private var activeCalloutKeyID: String?
    private var calloutHideWork: DispatchWorkItem?

    // A modifier belongs to the keys pressed between its down and up events,
    // even when an earlier key or toolbar action delays their reports.
    private enum KeyOutput {
        case heldModifiers(UInt8)
        case press(touch: Int, usage: UInt8, mods: UInt8, takesShiftFinger: Bool, isCurrent: (() -> Bool)?)
        case release(touch: Int)
        case pulse(mods: UInt8, usage: UInt8, isCursorStep: Bool, holdSec: Double, isCurrent: (() -> Bool)?)
        case literal(String, isCurrent: () -> Bool)
        case fieldStep(FieldAction, due: CFTimeInterval?, isCurrent: () -> Bool)

        var isCursorStep: Bool {
            if case .pulse(_, _, let step, _, _) = self { return step }
            return false
        }
    }
    /// AppKit can deliver the start and the end of a fast tap in one event; the key still stays down this long.
    private static let minKeyDownSec: CFTimeInterval = 0.006
    private static let pulseGapSec: CFTimeInterval = 0.004
    private var keyOutputs: [KeyOutput] = []
    private var keyOutputWaiting = false
    /// Tells a pending wait that the queue it belongs to was thrown away.
    private var keyOutputGeneration = 0
    /// Touches whose key is down, with the time it went down.
    private var keysDown: [Int: CFTimeInterval] = [:]

    private static let heartbeatSec: CFTimeInterval = 1.0
    private static let driverReleaseSec: CFTimeInterval = 3.0 // kKbdWatchdogTimeoutMs
    private var heartbeatTimer: Timer?
    private var lastReportTime: CFTimeInterval = 0

    /// A reset or the end of a selection can leave fingers on the glass. They type nothing until they lift.
    private var ignoredUntilLift: Set<TouchContactID> = []
    private var liftCheckWork: DispatchWorkItem?
    /// False while the panel is hidden or fading out.
    var acceptsKeys: Bool = true
    private var symbolCache: [String: NSImage] = [:]

    override var isFlipped: Bool { true }
    override var wantsUpdateLayer: Bool { true }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    override var acceptsFirstResponder: Bool { false }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layerContentsRedrawPolicy = .onSetNeedsDisplay
        layer?.backgroundColor = NSColor.clear.cgColor
        ensureSublayersAttached()
        allowedTouchTypes = [.direct]
        wantsRestingTouches = false
        let pinch = NSMagnificationGestureRecognizer(target: self, action: #selector(handlePinchGesture(_:)))
        addGestureRecognizer(pinch)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    @objc private func handlePinchGesture(_ gr: NSMagnificationGestureRecognizer) {
        let now = CACurrentMediaTime()
        guard now - lastPinchActionTime > 0.55 else { return }
        // Never hijack active rapid 2-thumb typing!
        guard contacts.count >= 2, (now - lastCharCommitTime) > 0.14, !cursorTrackpadActive else { return }
        if gr.magnification <= -0.24 {
            lastPinchActionTime = now
            resetAllInputState(sendClear: false)
            delegate?.keyboardViewDidRequestPinchMorph(shrink: true)
        } else if gr.magnification >= 0.24 {
            lastPinchActionTime = now
            resetAllInputState(sendClear: false)
            delegate?.keyboardViewDidRequestPinchMorph(shrink: false)
        }
    }

    // MARK: - Public API

    func warmUpAudioAndSymbols() {
        soundEngine.warmUp()
        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isCompactFloating)
        let fg = nsColor(pal.primaryFg)
        let commonSymbols = [
            "delete.left", "delete.left.fill", "capslock", "capslock.fill",
            "return", "arrow.right", "magnifyingglass", "paperplane.fill", "checkmark",
            "shift", "shift.fill", "globe", "face.smiling", "control", "option", "command",
            "arrow.left", "arrow.up", "arrow.down", "arrow.right",
            "keyboard.chevron.compact.down", "hand.draw", "arrow.right.to.line",
        ]
        for s in commonSymbols {
            _ = cachedTintedSymbol(name: s, pointSize: 15, weight: .medium, color: fg)
        }
    }

    func resumeAudio() { soundEngine.resume() }
    func suspendAudio() { soundEngine.suspend() }

    /// A toolbar tap can land while a letter still waits for a slide or long press.
    /// A gesture can outlive its field while the keyboard stays on screen.
    private func cancelIfFieldChanged(_ id: TouchContactID) -> Bool {
        guard contacts[id]?.fieldIsCurrent?() == false else { return false }
        if id != TouchContactID(mouseToken: mouseContactToken) { ignoredUntilLift.insert(id) }
        handleContactUp(id: id, cancelled: true)
        return true
    }

    /// A stationary finger gets no move event to stop macOS repeating Backspace in another field.
    func releaseStaleBackspace() {
        for (id, contact) in contacts {
            guard case .backspace = contact.spec.role, !contact.didBulkSwipeDelete else { continue }
            _ = cancelIfFieldChanged(id)
        }
    }

    private func commitWaitingTouches(at now: CFTimeInterval = CACurrentMediaTime()) {
        for id in contacts.keys { _ = cancelIfFieldChanged(id) }
        if cursorTrackpadActive {
            guard cursorStepsEmitted == 0 else { return }
            leaveCursorTrackpadMode()
        }
        dispatchEngineActions(stateMachine.commitWaitingTouches(timestamp: now, keys: engineKeyRects), now: now)
    }

    func sendLiteral(_ text: String, isCurrent: @escaping () -> Bool) {
        guard acceptsKeys, !text.isEmpty else { return }
        commitWaitingTouches()
        keyOutputs.append(.literal(text, isCurrent: isCurrent))
        runKeyOutputs()
    }

    func sendComboTap(mods: UInt8, usage: UInt8, holdSec: Double? = nil, isCurrent: (() -> Bool)? = nil) {
        guard acceptsKeys else { return }
        commitWaitingTouches()
        markHeldModifiersUsed(matching: mods)
        consumeOneShotModifiersAfterKey(matching: mods)
        enqueueQuickTap(mods: mods, usage: usage, holdSec: holdSec, isCurrent: isCurrent)
    }

    /// These modifiers implement a panel action and are independent of the user's shortcut.
    func sendActionTap(mods: UInt8, usage: UInt8, holdSec: Double? = nil) {
        enqueueQuickTap(mods: mods, usage: usage, holdSec: holdSec)
    }

    enum FieldAction { case clear, pasteAndGo }

    // Both taps belong to one field. Queue them together so a reset drops the rest of the action
    // and a letter typed during the gap stays after Backspace or Return.
    func sendFieldAction(_ action: FieldAction, isCurrent: @escaping () -> Bool) {
        guard acceptsKeys else { return }
        commitWaitingTouches()
        // Reserve Command before a letter can queue behind the two taps.
        markHeldModifiersUsed(matching: OPDHidMod.cmd)
        consumeOneShotModifiersAfterKey(matching: OPDHidMod.cmd)
        if action == .clear { clearTypedContext() }
        keyOutputs.append(.fieldStep(action, due: nil, isCurrent: isCurrent))
        runKeyOutputs()
    }

    func clearTypedContext() {
        stateMachine.clearContext()
    }

    var hasActiveDirectContacts: Bool {
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        return contacts.keys.contains { $0 != mouseID } || isDraggingGrabber || !barContacts.isEmpty
    }

    /// Forgets every touch and lifts every key. `sendClear` tells the driver even if no key is known to be down.
    func resetAllInputState(sendClear: Bool) {
        cancelBarTouch()
        ignoredUntilLift.formUnion(barContacts)
        barContacts.removeAll()
        for (_, c) in contacts {
            c.longPressWork?.cancel()
        }
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        ignoredUntilLift.formUnion(contacts.keys.filter { $0 != mouseID })
        contacts.removeAll()
        stateMachine.reset()
        visualHoldUntil.removeAll()
        visualHoldFrames.removeAll()
        visualHoldCleanupWork?.cancel()
        visualHoldCleanupWork = nil
        calloutHideWork?.cancel()
        calloutHideWork = nil
        activeCalloutKeyID = nil
        keyOutputs.removeAll()
        keyOutputWaiting = false
        keyOutputGeneration &+= 1
        keysDown.removeAll()
        liftCheckWork?.cancel()
        liftCheckWork = nil
        stopHeartbeat()
        cursorTrackpadActive = false
        endCursorSelection()
        cursorLastDir = 0
        cursorStepsEmitted = 0
        isDraggingGrabber = false
        recentlyEndedDirectIDs.removeAll(keepingCapacity: true)
        delegate?.keyboardViewDidHideCallout()
        delegate?.keyboardViewDidHideVariants()
        modifierTracker.clearAll()
        hidComposer.clearAll()
        let keysWereDown = lastSentReport != .empty
        lastSentReport = .empty
        if sendClear || keysWereDown {
            bridge?.clearAllKeys()
        }
        invalidateKeyplaneCache()
        needsDisplay = true
    }

    // MARK: - Layout

    override func setFrameSize(_ newSize: NSSize) {
        let oldSize = frame.size
        super.setFrameSize(newSize)
        if cells.isEmpty || abs(newSize.width - oldSize.width) > 0.25 || abs(newSize.height - oldSize.height) > 0.25 {
            rebuildLayout()
        }
    }

    func rebuildLayout() {
        cells.removeAll(keepingCapacity: true)
        cellByID.removeAll(keepingCapacity: true)
        let b = bounds
        guard b.width > 40, b.height > 40 else { return }

        let padX: CGFloat = isCompactFloating ? 7 : 8
        let padTop: CGFloat = isCompactFloating ? 5 : 7
        let grabberH: CGFloat = isCompactFloating ? 22 : 0
        // Docked safe bottom margin avoids home-bar swipe gesture conflicts!
        let padBottom: CGFloat = isCompactFloating ? 3 : 12
        let rowGap: CGFloat = isCompactFloating ? 5 : 7
        let keyGap: CGFloat = isCompactFloating ? 4 : 6

        let baseRows = OPDKeyboardLayoutBuilder.mainRows(
            layer: currentLayer,
            isChinese: isChineseActive && inputContextKind != .password,
            compact: isCompactFloating,
            isSplit: isSplitLayout,
            isPortrait: isPortrait,
            landscapeStyle: landscapeStyle,
            contextKind: inputContextKind
        )
        let rows = inputContextKind == .password ? OPDKeyboardLayoutBuilder.passwordRows(baseRows) : baseRows

        let usableH = max(b.height - padTop - padBottom - grabberH, 80)
        let rowCount = CGFloat(rows.count)
        let rowH = floor((usableH - rowGap * (rowCount - 1)) / rowCount)

        var y = padTop
        for row in rows {
            layoutRow(row, y: y, height: rowH, padX: padX, gap: keyGap, width: b.width)
            y += rowH + rowGap
        }

        if isCompactFloating {
            grabberRect = NSRect(x: 0, y: b.height - grabberH - padBottom, width: b.width, height: grabberH + padBottom)
        } else {
            grabberRect = .zero
        }

        engineKeyRects = cells.compactMap { cell -> OPDEngineKeyRect? in
            if case .spacer = cell.spec.role { return nil }
            switch cell.spec.role {
            case .character(_, _, let lbl, _, let flickLbl, _, _, let variants):
                let isL = lbl.count == 1 && lbl.first?.isLetter == true
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: lbl.lowercased(), flickChar: flickLbl, isLetter: isL, isCharacter: true, hasVariants: currentLayer == .letters ? !variants.isEmpty : variants.count > 1, hitFrame: cell.frame)
            case .space:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: " ", isSpace: true, isCharacter: false, hitFrame: cell.frame)
            case .backspace:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: "backspace", isBackspace: true, isCharacter: false, hitFrame: cell.frame)
            case .enter:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: "\n", isReturn: true, isCharacter: false, hitFrame: cell.frame)
            case .modifier(let bit, _, _):
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: cell.spec.id, isShift: bit == OPDHidMod.shift, isModifier: true, isCharacter: false, hitFrame: cell.frame)
            default:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: cell.spec.id, isCharacter: false, hitFrame: cell.frame)
            }
        }
        invalidateKeyplaneCache()
        needsDisplay = true
    }

    private func layoutRow(_ specs: [OPDKeySpec], y: CGFloat, height: CGFloat, padX: CGFloat, gap: CGFloat, width: CGFloat) {
        // A row can have more keys on one side. Fit each side inside its own touch zone.
        if isSplitLayout, !isCompactFloating, let divider = specs.firstIndex(where: { $0.role == .spacer }) {
            let wing = round(width * OPDKeyboardLayoutBuilder.splitWingFraction)
            layoutKeys(specs[..<divider], y: y, height: height, gap: gap, start: padX, end: wing - padX)
            layoutKeys(specs[(divider + 1)...], y: y, height: height, gap: gap, start: width - wing + padX, end: width - padX)
        } else {
            layoutKeys(specs[...], y: y, height: height, gap: gap, start: padX, end: width - padX)
        }
    }

    private func layoutKeys(_ specs: ArraySlice<OPDKeySpec>, y: CGFloat, height: CGFloat, gap: CGFloat, start: CGFloat, end: CGFloat) {
        guard !specs.isEmpty else { return }
        let totalWeight = specs.reduce(CGFloat(0)) { $0 + $1.weight }
        let availW = end - start - gap * CGFloat(specs.count - 1)
        var x = start
        for (idx, sp) in specs.enumerated() {
            let w: CGFloat
            if idx == specs.count - 1 {
                w = max(end - x, 14)
            } else {
                w = round(availW * (sp.weight / totalWeight))
            }
            let cell = OPDKeyCell(spec: sp, frame: NSRect(x: x, y: y, width: w, height: height))
            cells.append(cell)
            cellByID[sp.id] = cell
            x += w + gap
        }
    }

    private func cellAt(_ pt: NSPoint) -> OPDKeyCell? {
        if let hit = OPDDynamicHitTester.hitTest(
            point: pt,
            keys: engineKeyRects,
            recentContext: stateMachine.typedBuffer,
            config: stateMachine.config
        ) {
            return cellByID[hit.id]
        }
        return nil
    }

    // MARK: - Direct Touch & Mouse Routing

    private weak var directBar: OPDTopBarView?
    private weak var directContainer: NSView?
    private var barContacts = Set<TouchContactID>() {
        didSet { directBar?.hasDirectContacts = !barContacts.isEmpty }
    }
    private var barTouch: (id: TouchContactID, isCurrent: () -> Bool)?

    func installDirectTouches(in container: NSView, topBar: OPDTopBarView) {
        directBar = topBar
        directContainer = container
        container.allowedTouchTypes = [.direct]
        container.wantsRestingTouches = false
        container.addGestureRecognizer(OPDDirectTouchGestureRecognizer(keyView: self))
    }

    private func cancelBarTouch() {
        guard barTouch != nil else { return }
        barTouch = nil
        directBar?.endDirectTouch(at: .zero, cancelled: true)
    }

    // A single gesture spans both siblings. A toolbar finger never becomes a key on a drag.
    func handlePanelTouchEvent(_ event: NSEvent, phase: NSTouch.Phase) {
        guard let bar = directBar, let container = directContainer else { return }
        let strip = event.touches(matching: phase, in: bar)
        if phase == .began {
            if !barContacts.isEmpty {
                barContacts.formIntersection(event.touches(matching: .touching, in: container).map { TouchContactID(touch: $0) })
                if let held = barTouch, !barContacts.contains(held.id) { cancelBarTouch() }
            }
            if !strip.isEmpty {
                // An ambiguous chord must not clear a field, even if both fingers hit the same chip.
                cancelBarTouch()
                barContacts.formUnion(event.touches(matching: .touching, in: bar).map { TouchContactID(touch: $0) })
                if acceptsKeys, barContacts.count == 1, let t = strip.first, let delegate {
                    barTouch = (TouchContactID(touch: t), delegate.currentFieldCheck())
                    bar.beginDirectTouch(at: t.location(in: bar))
                }
            }
        }
        if !event.touches(matching: phase, in: self).isEmpty {
            handleDirectTouchEvent(event, phase: phase)
        }
        guard phase == .ended || phase == .cancelled else { return }
        for t in strip {
            let id = TouchContactID(touch: t)
            if contacts[id] != nil {
                recentlyEndedDirectIDs[id] = CACurrentMediaTime()
                handleContactUp(id: id, cancelled: true)
            }
        }
        guard !barContacts.isEmpty else { return }
        for t in event.touches(matching: phase, in: container) {
            let id = TouchContactID(touch: t)
            guard barContacts.remove(id) != nil else { continue }
            recentlyEndedDirectIDs[id] = CACurrentMediaTime()
            guard let held = barTouch, held.id == id else { continue }
            barTouch = nil
            let valid = phase == .ended && acceptsKeys &&
                event.touches(matching: .cancelled, in: container).isEmpty && held.isCurrent()
            bar.endDirectTouch(at: t.location(in: bar), cancelled: !valid)
        }
        if phase == .cancelled {
            cancelBarTouch()
            barContacts.formIntersection(event.touches(matching: .touching, in: container).map { TouchContactID(touch: $0) })
        }
    }

    func handleDirectTouchEvent(_ event: NSEvent, phase: NSTouch.Phase) {
        let now = CACurrentMediaTime()
        lastDirectTouchTime = now
        lastDirectGRTime = now

        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if phase == .began {
            let liveTouching = Set(event.touches(matching: .touching, in: directContainer ?? self).map { TouchContactID(touch: $0) })
            let staleIDs = contacts.keys.filter { $0 != mouseID && !liveTouching.contains($0) }
            // A lift in the same event can be delivered after the new press.
            // It must not qualify for the fast-tap fallback a second time.
            if !staleIDs.isEmpty {
                let cancelled = event.touches(matching: .cancelled, in: directContainer ?? self)
                for sid in staleIDs {
                    recentlyEndedDirectIDs[sid] = now
                    handleContactUp(id: sid, cancelled: cancelled.contains { TouchContactID(touch: $0) == sid })
                }
            }
            for id in ignoredUntilLift where !liveTouching.contains(id) {
                recentlyEndedDirectIDs[id] = now
            }
            for id in cursorSelectionFingers where !liveTouching.contains(id) {
                recentlyEndedDirectIDs[id] = now
            }
            ignoredUntilLift.formIntersection(liveTouching)
            cursorSelectionFingers.formIntersection(liveTouching)
        }

        if !recentlyEndedDirectIDs.isEmpty {
            recentlyEndedDirectIDs = recentlyEndedDirectIDs.filter { now - $0.value < 0.25 }
        }

        // Catch any live touching finger whose .began AppKit omitted while dispatching another
        // finger's event (e.g. rapid 25 ms 2-thumb rollover from space -> next letter).
        if !isDraggingGrabber {
            for lt in event.touches(matching: .touching, in: self) {
                guard lt.phase != .began && lt.phase != .ended && lt.phase != .cancelled else { continue }
                let ltid = TouchContactID(touch: lt)
                if barContacts.contains(ltid) { continue }
                if contacts[ltid] == nil && !cursorSelectionFingers.contains(ltid) && recentlyEndedDirectIDs[ltid] == nil && !ignoredUntilLift.contains(ltid) {
                    let lpt = lt.location(in: self)
                    if !(isCompactFloating && grabberRect.contains(lpt)) {
                        handleContactDown(id: ltid, at: lpt, source: "directGR-live-began", liveDirect: true)
                    }
                }
            }
        }

        for t in event.touches(matching: phase, in: self) {
            let pt = t.location(in: self)
            let tid = TouchContactID(touch: t)
            if barContacts.contains(tid) { continue }
            if phase != .began && ignoredUntilLift.contains(tid) {
                if phase != .moved {
                    recentlyEndedDirectIDs[tid] = now
                    ignoredUntilLift.remove(tid)
                }
                continue
            }
            switch phase {
            case .began:
                recentlyEndedDirectIDs.removeValue(forKey: tid)
                ignoredUntilLift.remove(tid)
                if isCompactFloating && grabberRect.contains(pt) {
                    isDraggingGrabber = true
                    grabberLastScreenPt = screenPoint(forLocal: pt)
                    continue
                }
                if contacts[tid] != nil {
                    handleContactUp(id: tid, cancelled: false)
                }
                handleContactDown(id: tid, at: pt, source: "directGR", liveDirect: true)
            case .moved:
                if isDraggingGrabber && contacts[tid] == nil {
                    let sp = screenPoint(forLocal: pt)
                    let delta = NSPoint(x: sp.x - grabberLastScreenPt.x, y: sp.y - grabberLastScreenPt.y)
                    grabberLastScreenPt = sp
                    delegate?.keyboardViewDidDragFloating(deltaScreen: delta, ended: false)
                    continue
                }
                // AppKit can coalesce .began into .moved during rapid 25 ms 2-thumb rollover
                if contacts[tid] == nil && !cursorSelectionFingers.contains(tid) && recentlyEndedDirectIDs[tid] == nil {
                    handleContactDown(id: tid, at: pt, source: "directGR-move-began", liveDirect: true)
                }
                handleContactMove(id: tid, to: pt)
            case .ended, .cancelled:
                if isDraggingGrabber && contacts[tid] == nil {
                    isDraggingGrabber = false
                    delegate?.keyboardViewDidDragFloating(deltaScreen: .zero, ended: true)
                    continue
                }
                // Recover a very fast tap whose .began + .ended were coalesced into one NSEvent
                if phase == .ended && contacts[tid] == nil && !cursorSelectionFingers.contains(tid) && recentlyEndedDirectIDs[tid] == nil {
                    handleContactDown(id: tid, at: pt, source: "directGR-end-began")
                }
                recentlyEndedDirectIDs[tid] = now
                handleContactUp(id: tid, cancelled: phase == .cancelled, at: pt)
            default:
                break
            }
        }
    }

    override func mouseDown(with event: NSEvent) {
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if !contacts.isEmpty && contacts[mouseID] == nil { return }
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.08 { return }
        let pt = convert(event.locationInWindow, from: nil)
        if isCompactFloating && grabberRect.contains(pt) {
            isDraggingGrabber = true
            grabberLastScreenPt = NSEvent.mouseLocation
            return
        }
        handleContactDown(id: mouseID, at: pt, source: "mouse")
    }

    override func mouseDragged(with event: NSEvent) {
        if isDraggingGrabber {
            let sp = NSEvent.mouseLocation
            let delta = NSPoint(x: sp.x - grabberLastScreenPt.x, y: sp.y - grabberLastScreenPt.y)
            grabberLastScreenPt = sp
            delegate?.keyboardViewDidDragFloating(deltaScreen: delta, ended: false)
            return
        }
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if contacts[mouseID] == nil { return }
        handleContactMove(id: mouseID, to: convert(event.locationInWindow, from: nil))
    }

    override func mouseUp(with event: NSEvent) {
        if isDraggingGrabber {
            isDraggingGrabber = false
            delegate?.keyboardViewDidDragFloating(deltaScreen: .zero, ended: true)
            return
        }
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if contacts[mouseID] == nil { return }
        handleContactUp(id: mouseID, cancelled: false, at: convert(event.locationInWindow, from: nil))
    }

    /// Key identities of a password never reach the log file.
    private var logsTouches: Bool { debugTouchLogging && inputContextKind != .password }

    // MARK: - Core Contact Lifecycle

    private func handleContactDown(id: TouchContactID, at pt: NSPoint, source: String, liveDirect: Bool = false) {
        guard acceptsKeys else { return }
        releaseKeysAfterStall()
        if isSplitLayout && !isCompactFloating {
            let wing = OPDKeyboardLayoutBuilder.splitCardWidth(bounds.width)
            if pt.x >= wing && pt.x < bounds.width - wing {
                // A later move or lift inside a wing must not recover a gap touch as a fast tap.
                if liveDirect { ignoredUntilLift.insert(id) }
                return
            }
        }
        // A key pressed before the cursor has moved is typing over a slow space, not text selection.
        if cursorTrackpadActive, let owner = contacts.first(where: { $0.value.isCursorDrag })?.key {
            _ = cancelIfFieldChanged(owner)
        }
        if cursorTrackpadActive && cursorStepsEmitted == 0 { leaveCursorTrackpadMode() }
        if cursorTrackpadActive {
            cursorSelectionFingers.insert(id)
            soundEngine.play(.modifier)
            syncOverlayLayers()
            return
        }

        guard let cell = cellAt(pt) else { return }
        if case .spacer = cell.spec.role { return }
        let now = CACurrentMediaTime()

        // 0 ms tactile key-click sound
        switch cell.spec.role {
        case .character, .literalText:
            soundEngine.play(.letter)
        case .space:
            soundEngine.play(.space)
        case .backspace, .forwardDelete:
            soundEngine.play(.delete)
        default:
            soundEngine.play(.modifier)
        }

        if logsTouches {
            opdKbdPerfLog(String(format: "[kbd-touch] down src=%@ key=%@ pt=(%.1f,%.1f) active=%d",
                                 source, cell.spec.id, pt.x, pt.y, contacts.count + 1))
        }

        keyOutputs.removeAll { $0.isCursorStep }

        // 0 ms visual highlight + 68 ms minimum visual hold
        visualHoldUntil[cell.spec.id] = now + Self.minVisualHoldSec
        visualHoldFrames[cell.spec.id] = cell.frame
        scheduleVisualHoldCleanup()

        markHeldModifiersUsed()

        // Sync Shift state into engine before rollover evaluation
        stateMachine.shiftEngaged = (modifierTracker.state(for: OPDHidMod.shift) != .off) || contacts.values.contains { $0.heldModBit == OPDHidMod.shift }

        let numID = nextNumericTouchID
        nextNumericTouchID &+= 1
        var contact = ActiveContact(
            numericID: numID,
            keyID: cell.spec.id,
            spec: cell.spec,
            cellFrame: cell.frame,
            startPoint: pt,
            currentPoint: pt,
            downTime: now,
            heldModBit: 0,
            usedModifierAsChord: false,
            chordSlideTargetID: nil,
            isPreviewingFlick: false,
            didFlick: false,
            isCursorDrag: false,
            cursorAnchor: pt,
            cursorLastMoveTime: now,
            cursorAccumX: 0,
            cursorAccumY: 0,
            variantMenu: nil,
            variantIndex: 0,
            didBulkSwipeDelete: false,
            longPressWork: nil
        )

        let engineRect = engineKeyRects.first(where: { $0.id == cell.spec.id })
        if let engineRect, stateMachine.waitsForLift(engineRect) || engineRect.isBackspace {
            contact.fieldIsCurrent = delegate?.currentFieldCheck()
        }

        // Before the switch below can change the layer that the waiting keys belong to.
        if engineRect?.isModifier != true {
            commitWaitingTouches(at: now)
        }

        switch cell.spec.role {
        case .character(let usage, let primaryShift, let label, let shiftedLabel, _, _, _, let variants):
            let nonShiftMods = effectiveAllMods() & ~OPDHidMod.shift
            if nonShiftMods != 0 {
                // Physical/sticky shortcut chord (e.g. Cmd+C)
                contacts[id] = contact
                pressKey(touch: numID, usage: usage,
                         mods: modifierTracker.stickyMask() | (primaryShift ? OPDHidMod.shift : 0),
                         isCurrent: queuedFieldCheck())
                consumeOneShotModifiersAfterKey()
                lastCharCommitTime = now
            } else {
                // An immediate key press consumes one-shot Shift during dispatch.
                let displayGlyph = characterLabel(label, shifted: shiftedLabel, shiftEngaged: isShiftVisuallyEngaged())
                let actions = stateMachine.handleTouchDown(touchID: numID, point: pt, timestamp: now, keys: engineKeyRects, preResolvedKey: engineRect)
                contacts[id] = contact
                dispatchEngineActions(actions, now: now)

                showCallout(keyID: cell.spec.id, text: displayGlyph, isFlick: false, cellFrame: cell.frame)

                // Long-press variants (440 ms stationary hold) — ZERO Backspace hack!
                if longPressVariantsEnabled && !variants.isEmpty &&
                    (currentLayer == .letters || (variants.count > 1 && !isShiftVisuallyEngaged())) {
                    let work = DispatchWorkItem { [weak self] in
                        guard let self, var c = self.contacts[id], !c.didFlick, !c.isCursorDrag else { return }
                    guard !self.cancelIfFieldChanged(id) else { return }
                        // Only open variants if not already rollover-committed
                        if self.stateMachine.activeTouches[c.numericID]?.committed == true { return }
                        let key = self.screenRect(forLocal: c.cellFrame)
                        let screen = self.window?.screen?.frame ?? self.bounds
                        let menu = OPDVariantMenu(variants, touchX: key.minX + c.startPoint.x - c.cellFrame.minX,
                                                  key: key, screen: screen)
                        c.variantMenu = menu
                        c.variantIndex = menu.initialIndex
                        self.contacts[id] = c
                        self.stateMachine.markCommitted(touchID: c.numericID, cancelledByGesture: true)
                        self.hideCalloutImmediately()
                        self.delegate?.keyboardViewDidShowVariants(menu.choices, selectedIndex: c.variantIndex,
                                                                  frameInScreen: menu.frame)
                    }
                    contacts[id]?.longPressWork = work
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.44, execute: work)
                }
            }

        case .space:
            let actions = stateMachine.handleTouchDown(touchID: numID, point: pt, timestamp: now, keys: engineKeyRects, preResolvedKey: engineRect)
            contacts[id] = contact
            dispatchEngineActions(actions, now: now)
            guard spaceCursorEnabled else { break }
            let work = DispatchWorkItem { [weak self] in
                guard let self, let c = self.contacts[id], !c.isCursorDrag else { return }
                guard !self.cancelIfFieldChanged(id) else { return }
                if self.stateMachine.activeTouches[c.numericID]?.committed == true { return }
                self.enterCursorTrackpadMode(id: id)
            }
            contacts[id]?.longPressWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + stateMachine.config.spaceCursorHoldDelaySec, execute: work)

        case .enter:
            let actions = stateMachine.handleTouchDown(touchID: numID, point: pt, timestamp: now, keys: engineKeyRects, preResolvedKey: engineRect)
            contacts[id] = contact
            dispatchEngineActions(actions, now: now)

        case .backspace:
            let actions = stateMachine.handleTouchDown(touchID: numID, point: pt, timestamp: now, keys: engineKeyRects, preResolvedKey: engineRect)
            contacts[id] = contact
            dispatchEngineActions(actions, now: now)

        case .forwardDelete:
            contacts[id] = contact
            pressKey(touch: numID, usage: OPDHidKey.forwardDelete, mods: modifierTracker.stickyMask())

        case .tab:
            contacts[id] = contact
            pressKey(touch: numID, usage: OPDHidKey.tab, mods: modifierTracker.stickyMask(),
                     isCurrent: queuedFieldCheck())
            consumeOneShotModifiersAfterKey()

        case .capsLock:
            contacts[id] = contact
            pressKey(touch: numID, usage: OPDHidKey.capsLock, mods: 0, takesShiftFinger: false)

        case .arrow(let usage, _):
            contacts[id] = contact
            pressKey(touch: numID, usage: usage, mods: modifierTracker.stickyMask(),
                     isCurrent: queuedFieldCheck())
            consumeOneShotModifiersAfterKey()

        case .modifier(let bit, _, _):
            contact.heldModBit = bit
            contacts[id] = contact
            queueHeldModifiers()
            if bit == OPDHidMod.shift || bit == OPDHidMod.cmd {
                invalidateKeyplaneCache()
                needsDisplay = true
                return
            }

        case .globe:
            contacts[id] = contact
            let work = DispatchWorkItem { [weak self] in
                guard let self, let c = self.contacts[id] else { return }
                self.contacts[id]?.didFlick = true
                self.delegate?.keyboardViewDidRequestGlobePicker(anchorRectInScreen: self.screenRect(forLocal: c.cellFrame))
            }
            contacts[id]?.longPressWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)

        case .dismiss:
            contacts[id] = contact
            let work = DispatchWorkItem { [weak self] in
                guard let self, let c = self.contacts[id] else { return }
                self.contacts[id]?.didFlick = true
                self.delegate?.keyboardViewDidRequestModeMenu(anchorRectInScreen: self.screenRect(forLocal: c.cellFrame))
            }
            contacts[id]?.longPressWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)

        case .layerSwitch(let target, _):
            contacts[id] = contact
            currentLayer = target

        case .imeLanguageToggle:
            contact.targetsABC = delegate?.languageKeyTargetsABC == true
            contacts[id] = contact
            if !contact.targetsABC {
                enqueueQuickTap(mods: OPDHidMod.shift, usage: 0, holdSec: 0.03)
                consumeOneShotModifiersAfterKey()
            }

        case .emoji:
            contacts[id] = contact
            delegate?.keyboardViewDidRequestEmoji()

        case .dictation:
            contacts[id] = contact
            delegate?.keyboardViewDidRequestDictation()

        case .literalText(let str):
            contacts[id] = contact
            if let delegate {
                sendLiteral(str, isCurrent: delegate.currentFieldCheck())
                stateMachine.appendContext(str)
            }

        case .combo(let mods, let usage, _, _):
            contacts[id] = contact
            pressKey(touch: numID, usage: usage, mods: mods, takesShiftFinger: false)
            consumeOneShotModifiersAfterKey()

        case .comboDeck, .spacer:
            return
        }

        invalidateKeyRect(cell.frame)
    }

    private func handleContactMove(id: TouchContactID, to pt: NSPoint) {
        guard !cancelIfFieldChanged(id), var c = contacts[id] else { return }
        let now = CACurrentMediaTime()
        c.currentPoint = pt

        // 1. 2D Cursor Trackpad
        if c.isCursorDrag {
            let fdx = pt.x - c.cursorAnchor.x
            var fdy = pt.y - c.cursorAnchor.y
            let dt = max(now - c.cursorLastMoveTime, 0.006)
            c.cursorAnchor = pt
            c.cursorLastMoveTime = now

            if abs(fdx) > abs(fdy) * 3.0 { fdy *= 0.25 }
            let speed = hypot(fdx, fdy) / dt
            let gain = 1.0 + min(max((speed - 180.0) / 520.0, 0.0), 1.2)
            c.cursorAccumX += fdx * gain
            c.cursorAccumY += fdy * gain

            let stepX: CGFloat = 11.0
            let stepY: CGFloat = 18.0
            let mods = modifierTracker.stickyMask() | (cursorSelectingText ? OPDHidMod.shift : 0)
            var emitted = 0
            var dirChanged = false

            while abs(c.cursorAccumX) >= stepX && emitted < 4 {
                let right = c.cursorAccumX > 0
                let usage = right ? OPDHidKey.rightArrow : OPDHidKey.leftArrow
                enqueueQuickTap(mods: mods, usage: usage, isCursorStep: true, isCurrent: c.fieldIsCurrent)
                c.cursorAccumX += right ? -stepX : stepX
                cursorStepsEmitted += 1
                if cursorLastDir != usage { cursorLastDir = usage; dirChanged = true }
                emitted += 1
            }
            while abs(c.cursorAccumY) >= stepY && emitted < 4 {
                let down = c.cursorAccumY > 0
                let usage = down ? OPDHidKey.downArrow : OPDHidKey.upArrow
                enqueueQuickTap(mods: mods, usage: usage, isCursorStep: true, isCurrent: c.fieldIsCurrent)
                c.cursorAccumY += down ? -stepY : stepY
                cursorStepsEmitted += 1
                if cursorLastDir != usage { cursorLastDir = usage; dirChanged = true }
                emitted += 1
            }
            contacts[id] = c
            if dirChanged { syncOverlayLayers() }
            return
        }

        // 2. Modifier Chord Slide (hold Cmd/Opt/Ctrl -> slide onto target letter key!)
        if c.heldModBit != 0 && !c.usedModifierAsChord {
            let prevTarget = c.chordSlideTargetID
            if let hovered = cellAt(pt), hovered.spec.id != c.keyID,
               case .character = hovered.spec.role {
                // Keep the first target's field even if the finger leaves the letter and returns.
                if c.chordSlideIsCurrent == nil { c.chordSlideIsCurrent = delegate?.currentFieldCheck() }
                c.chordSlideTargetID = hovered.spec.id
            } else {
                c.chordSlideTargetID = nil
            }
            contacts[id] = c
            if prevTarget != c.chordSlideTargetID {
                if let p = prevTarget, let pc = cellByID[p] { invalidateKeyRect(pc.frame) }
                if let n = c.chordSlideTargetID, let nc = cellByID[n] { invalidateKeyRect(nc.frame) }
            }
            return
        }

        // 3. Long-press variants scrub
        if let menu = c.variantMenu {
            let idx = menu.index(at: screenPoint(forLocal: pt).x)
            let changed = idx != c.variantIndex
            c.variantIndex = idx
            contacts[id] = c
            if changed {
                delegate?.keyboardViewDidShowVariants(menu.choices, selectedIndex: idx, frameInScreen: menu.frame)
            }
            return
        }

        let rawDx = pt.x - c.startPoint.x
        let rawDy = pt.y - c.startPoint.y

        // 4. A finger leaving the space bar vertically is not reaching for the cursor
        if c.spec.role == .space {
            if abs(rawDy) > 30 {
                c.longPressWork?.cancel()
                c.longPressWork = nil
            }
            contacts[id] = c
            return
        }

        // 5. Delegate move to OPDKeyStrokeStateMachine (Key Flicks, Backspace swipe-delete, sliding to another letter)
        if case .backspace = c.spec.role {
            let actions = stateMachine.handleTouchMove(touchID: c.numericID, point: pt, timestamp: now, keys: engineKeyRects)
            if !actions.isEmpty {
                c.longPressWork?.cancel()
                c.longPressWork = nil
                c.didBulkSwipeDelete = true
                contacts[id] = c
                releaseKey(touch: c.numericID)
                dispatchEngineActions(actions, now: now)
                delegate?.keyboardViewDidBulkDelete()
                return
            }
            // The key stays down as long as the finger, wherever it rolls.
            contacts[id] = c
            return
        } else if case .character = c.spec.role {
            let wasPreviewing = c.isPreviewingFlick
            let prevKeyID = c.keyID
            let actions = stateMachine.handleTouchMove(touchID: c.numericID, point: pt, timestamp: now, keys: engineKeyRects)
            if let smTouch = stateMachine.activeTouches[c.numericID] {
                c.isPreviewingFlick = smTouch.previewingFlick
                if smTouch.committedFlick {
                    c.didFlick = true
                    c.longPressWork?.cancel()
                    c.longPressWork = nil
                }
                if let candidate = smTouch.slideCandidate, smTouch.slideCandidateSince == now {
                    recheckSlide(id: id, candidateID: candidate.id)
                }
                if smTouch.key.id != prevKeyID, let newCell = cellByID[smTouch.key.id] {
                    // The pending popup holds the variants of the key the finger has left.
                    c.longPressWork?.cancel()
                    c.longPressWork = nil
                    let oldFrame = c.cellFrame
                    c.keyID = newCell.spec.id
                    c.spec = newCell.spec
                    c.cellFrame = newCell.frame
                    invalidateKeyRect(oldFrame)
                    invalidateKeyRect(newCell.frame)
                    if case .character(_, _, let lbl, let shLbl, _, _, _, _) = newCell.spec.role {
                        let g = characterLabel(lbl, shifted: shLbl, shiftEngaged: isShiftVisuallyEngaged())
                        showCallout(keyID: newCell.spec.id, text: g, isFlick: false, cellFrame: newCell.frame)
                    }
                }
                if c.isPreviewingFlick != wasPreviewing {
                    if case .character(_, _, let lbl, let shLbl, let fl, _, _, _) = c.spec.role {
                        if c.isPreviewingFlick, let fl, !fl.isEmpty {
                            showCallout(keyID: c.keyID, text: fl, isFlick: true, cellFrame: c.cellFrame)
                        } else {
                            let g = characterLabel(lbl, shifted: shLbl, shiftEngaged: isShiftVisuallyEngaged())
                            showCallout(keyID: c.keyID, text: g, isFlick: false, cellFrame: c.cellFrame)
                        }
                    }
                    invalidateKeyRect(c.cellFrame)
                }
            }
            if !actions.isEmpty {
                contacts[id] = c
                dispatchEngineActions(actions, now: now)
                return
            }
        }

        if hypot(rawDx, rawDy) > 16 {
            c.longPressWork?.cancel()
            c.longPressWork = nil
        }
        contacts[id] = c
    }

    /// A finger that stops on another letter may send no further moves, so the dwell is checked once more.
    private func recheckSlide(id: TouchContactID, candidateID: String) {
        DispatchQueue.main.asyncAfter(deadline: .now() + stateMachine.config.slideRetargetDwellSec + 0.005) { [weak self] in
            guard let self, let c = self.contacts[id],
                  self.stateMachine.activeTouches[c.numericID]?.slideCandidate?.id == candidateID else { return }
            self.handleContactMove(id: id, to: c.currentPoint)
        }
    }

    private func handleContactUp(id: TouchContactID, cancelled: Bool, at point: NSPoint? = nil) {
        releaseKeysAfterStall()
        let cancelled = cancelled || contacts[id]?.fieldIsCurrent?() == false ||
            contacts[id]?.chordSlideIsCurrent?() == false
        if cursorSelectionFingers.remove(id) != nil {
            syncOverlayLayers()
            return
        }

        // Lifting without having moved the cursor is a slow press of the space bar.
        if !cancelled, cursorTrackpadActive, cursorStepsEmitted == 0, contacts[id]?.isCursorDrag == true {
            leaveCursorTrackpadMode()
        }

        guard let c = contacts.removeValue(forKey: id) else { return }
        let now = CACurrentMediaTime()
        c.longPressWork?.cancel()
        if keysDown[c.numericID] != nil {
            releaseKey(touch: c.numericID)
            // macOS repeats a held key and may open its accent menu, so what the field holds is unknown now.
            if now - c.downTime >= NSEvent.keyRepeatDelay { stateMachine.clearContext() }
        }
        if logsTouches {
            opdKbdPerfLog(String(format: "[kbd-touch] up key=%@ from=(%.1f,%.1f) to=(%.1f,%.1f) held=%.3f cancelled=%d swipeDelete=%d",
                                 c.keyID, c.startPoint.x, c.startPoint.y, c.currentPoint.x, c.currentPoint.y,
                                 now - c.downTime, cancelled ? 1 : 0, c.didBulkSwipeDelete ? 1 : 0))
        }

        if c.isCursorDrag {
            stateMachine.handleTouchCancel(touchID: c.numericID)
            cursorTrackpadActive = false
            endCursorSelection()
            cursorLastDir = 0
            cursorStepsEmitted = 0
            keyOutputs.removeAll { $0.isCursorStep }
            stateMachine.clearContext()
            syncAllLayersNow()
            return
        }

        if let menu = c.variantMenu {
            delegate?.keyboardViewDidHideVariants()
            stateMachine.handleTouchCancel(touchID: c.numericID)
            if !cancelled {
                // A lift can supply the last position. An inferred lift keeps the highlighted choice.
                let slot = point.map { menu.index(at: screenPoint(forLocal: $0).x) } ?? c.variantIndex
                let chosen = menu.choices[slot]
                consumeOneShotModifiersAfterKey(matching: OPDHidMod.shift)
                if let uni = chosen.unicodeText, chosen.usage == 0 {
                    delegate?.keyboardViewDidTypeUnicodeText(uni)
                    stateMachine.appendContext(uni)
                } else {
                    enqueueQuickTap(mods: chosen.mods, usage: chosen.usage, isCurrent: c.fieldIsCurrent)
                    stateMachine.appendContext(chosen.display)
                }
            }
            invalidateKeyRect(c.cellFrame)
            return
        }

        // Schedule callout dismissal
        if activeCalloutKeyID == c.keyID {
            let holdUntil = visualHoldUntil[c.keyID] ?? now
            let remaining = max(holdUntil - now, c.didFlick ? 0.08 : 0.0)
            if remaining > 0.004 {
                calloutHideWork?.cancel()
                let keyBeingReleased = c.keyID
                let work = DispatchWorkItem { [weak self] in
                    guard let self, self.activeCalloutKeyID == keyBeingReleased else { return }
                    self.activeCalloutKeyID = nil
                    self.delegate?.keyboardViewDidHideCallout()
                }
                calloutHideWork = work
                DispatchQueue.main.asyncAfter(deadline: .now() + remaining, execute: work)
            } else {
                hideCalloutImmediately()
            }
        }

        var needFullRedraw = false
        if cancelled {
            stateMachine.handleTouchCancel(touchID: c.numericID)
            if c.heldModBit != 0 {
                queueHeldModifiers()
                invalidateKeyplaneCache()
                needFullRedraw = true
            }
        } else {
            switch c.spec.role {
            case .modifier(let bit, _, _):
                if let targetID = c.chordSlideTargetID,
                   let targetCell = cellByID[targetID],
                   case .character(let usage, let primaryShift, _, _, _, _, _, _) = targetCell.spec.role {
                    // Chord Slide completed! (e.g. Cmd -> C)
                    let mods = bit | modifierTracker.stickyMask() | (primaryShift ? OPDHidMod.shift : 0)
                    enqueueQuickTap(mods: mods, usage: usage, isCurrent: c.chordSlideIsCurrent)
                    modifierTracker.setState(.off, for: bit)
                    modifierTracker.consumeOneShots()
                } else if !c.usedModifierAsChord {
                    modifierTracker.toggleTap(bit: bit, timestamp: now)
                }
                queueHeldModifiers()
                if bit == OPDHidMod.shift || bit == OPDHidMod.cmd {
                    invalidateKeyplaneCache()
                    needFullRedraw = true
                }

            case .character, .space, .enter, .backspace:
                let actions = stateMachine.handleTouchUp(touchID: c.numericID, point: c.currentPoint, timestamp: now, keys: engineKeyRects)
                dispatchEngineActions(actions, now: now)

            case .imeLanguageToggle:
                // Ignore another finger or a repeat tap while the source switch is in flight.
                if c.targetsABC, isChineseActive, inputContextKind != .password,
                   delegate?.languageKeyTargetsABC == true,
                   lastABCRequest.map({ c.downTime - $0 >= 0.30 }) ?? true {
                    lastABCRequest = now
                    consumeOneShotModifiersAfterKey()
                    delegate?.keyboardViewDidRequestABC()
                }

            case .globe:
                if !c.didFlick { delegate?.keyboardViewDidRequestGlobeTap() }

            case .dismiss:
                if !c.didFlick { delegate?.keyboardViewDidRequestDismiss() }

            default:
                break
            }
        }

        if needFullRedraw {
            needsDisplay = true
        } else {
            invalidateKeyRect(c.cellFrame)
            if let tid = c.chordSlideTargetID, let tc = cellByID[tid] { invalidateKeyRect(tc.frame) }
        }
    }

    /// An earlier output can hold a key or shortcut in the queue while focus changes.
    private func queuedFieldCheck() -> (() -> Bool)? {
        keyOutputWaiting ? delegate?.currentFieldCheck() : nil
    }

    private func dispatchEngineActions(_ actions: [OPDEngineAction], now: CFTimeInterval) {
        guard !actions.isEmpty else { return }
        var holder: Int?
        /// `sticky` leaves out the modifiers under a finger; a held key gets those from the composer.
        func type(usage: UInt8, sticky: UInt8, all: UInt8, takesShiftFinger: Bool = true) {
            let check = queuedFieldCheck()
            if let touch = holder {
                pressKey(touch: touch, usage: usage, mods: sticky, takesShiftFinger: takesShiftFinger, isCurrent: check)
                holder = nil
            } else {
                enqueueQuickTap(mods: all, usage: usage, isCurrent: check)
            }
        }
        for act in actions {
            switch act {
            case .holdNextKey(let touchID):
                holder = touchID

            case .emitChar(let keyID, _, let isFlick, let uppercase):
                guard let cell = cellByID[keyID],
                      case .character(let usage, let primaryShift, let label, let shiftedLabel, _, let flickUsage, let flickShift, _) = cell.spec.role else { continue }
                let outUsage = (isFlick ? flickUsage : nil) ?? usage
                let others = modifierTracker.stickyMask() & ~OPDHidMod.shift
                let shiftedMark = shiftedLabel != nil && shiftedLabel != label && label.first?.isLetter == false
                let stickyShift = (uppercase || shiftedMark) && modifierTracker.state(for: OPDHidMod.shift) != .off
                let ownShift = isFlick ? flickShift : (primaryShift || stickyShift)
                let anyShift = ownShift || (!isFlick && (uppercase || isShiftPhysuallyHeld()))
                type(usage: outUsage,
                     sticky: others | (ownShift ? OPDHidMod.shift : 0),
                     all: others | (anyShift ? OPDHidMod.shift : 0))
                consumeOneShotModifiersAfterKey()
                lastCharCommitTime = now
                if logsTouches { opdKbdPerfLog("[kbd-touch] emit key=\(keyID) flick=\(isFlick ? 1 : 0)") }

            case .emitSpace:
                type(usage: OPDHidKey.space, sticky: modifierTracker.stickyMask(), all: effectiveAllMods())
                consumeOneShotModifiersAfterKey()
                lastCharCommitTime = now

            case .emitBackspace(let wordLevel):
                // Only the held key uses sticky modifiers. Shift stays available for the next letter.
                let applied = holder == nil ? 0 : modifierTracker.stickyMask() & ~OPDHidMod.shift
                type(usage: OPDHidKey.backspace,
                     sticky: applied,
                     all: wordLevel ? OPDHidMod.opt : (effectiveAllMods() & ~OPDHidMod.shift),
                     takesShiftFinger: false)
                if applied != 0 { consumeOneShotModifiersAfterKey(matching: applied) }
                if wordLevel { delegate?.keyboardViewDidBulkDelete() }

            case .emitReturn:
                type(usage: OPDHidKey.enter, sticky: modifierTracker.stickyMask(), all: effectiveAllMods())
                consumeOneShotModifiersAfterKey()

            case .requestReturnToLettersLayer:
                if currentLayer != .letters {
                    currentLayer = .letters
                }
            }
        }
    }

    private func endCursorSelection() {
        // A later move or lift here is part of the selection, not a tap with a missing start.
        ignoredUntilLift.formUnion(cursorSelectionFingers)
        cursorSelectionFingers.removeAll()
    }

    private func enterCursorTrackpadMode(id: TouchContactID) {
        guard var c = contacts[id], !c.isCursorDrag else { return }
        let now = CACurrentMediaTime()
        c.longPressWork?.cancel()
        c.longPressWork = nil
        c.isCursorDrag = true
        c.cursorAnchor = c.currentPoint
        c.cursorLastMoveTime = now
        c.cursorAccumX = 0
        c.cursorAccumY = 0
        contacts[id] = c
        hideCalloutImmediately()
        cursorTrackpadActive = true
        cursorLastDir = 0
        cursorStepsEmitted = 0
        soundEngine.play(.modifier)
        syncAllLayersNow()
    }

    /// Leaves a cursor mode that has not moved the cursor. The space bar goes back to being an
    /// ordinary held key, so its space is typed by the lift or by the next key.
    private func leaveCursorTrackpadMode() {
        for (id, c) in contacts where c.isCursorDrag { contacts[id]?.isCursorDrag = false }
        cursorTrackpadActive = false
        cursorLastDir = 0
        syncAllLayersNow()
    }

    // MARK: - Key Output

    private func effectiveAllMods() -> UInt8 {
        var m = modifierTracker.stickyMask()
        for (_, c) in contacts { m |= c.heldModBit }
        return m
    }

    private func isShiftPhysuallyHeld() -> Bool {
        contacts.values.contains { $0.heldModBit == OPDHidMod.shift }
    }

    var isShiftOneShotActive: Bool {
        modifierTracker.state(for: OPDHidMod.shift) == .oneShot
    }

    func clearOneShotModifiers() {
        if modifierTracker.consumeOneShots() {
            invalidateKeyplaneCache()
            needsDisplay = true
        }
    }

    private func isShiftVisuallyEngaged() -> Bool {
        modifierTracker.state(for: OPDHidMod.shift) != .off || isShiftPhysuallyHeld()
    }

    private func characterLabel(_ label: String, shifted: String?, shiftEngaged: Bool) -> String {
        if shiftEngaged { return shifted ?? label.uppercased() }
        return isCapsLockOn ? label.uppercased() : label
    }

    private func isCmdVisuallyEngaged() -> Bool {
        modifierTracker.state(for: OPDHidMod.cmd) != .off || contacts.values.contains { $0.heldModBit == OPDHidMod.cmd }
    }

    private func markHeldModifiersUsed(matching mask: UInt8 = .max) {
        for (id, var contact) in contacts where contact.heldModBit & mask != 0 {
            contact.usedModifierAsChord = true
            if let target = contact.chordSlideTargetID, let cell = cellByID[target] {
                invalidateKeyRect(cell.frame)
            }
            contact.chordSlideTargetID = nil
            contacts[id] = contact
        }
    }

    private func consumeOneShotModifiersAfterKey(matching mask: UInt8 = .max) {
        if modifierTracker.consumeOneShots(matching: mask) {
            invalidateKeyplaneCache()
            needsDisplay = true
        }
    }

    private func queueHeldModifiers() {
        keyOutputs.append(.heldModifiers(contacts.values.reduce(0) { $0 | $1.heldModBit }))
        runKeyOutputs()
    }

    private func send(_ rep: OPDHidReport) {
        guard rep != lastSentReport else { return }
        lastSentReport = rep
        transmit(rep)
        if rep == .empty { stopHeartbeat() } else { startHeartbeat() }
    }

    private func transmit(_ rep: OPDHidReport) {
        lastReportTime = CACurrentMediaTime()
        if rep == .empty {
            _ = bridge?.clearAllKeys()
        } else {
            rep.keys.withUnsafeBufferPointer { ptr in
                _ = bridge?.sendKeyStateMods(rep.mods, keys: ptr.baseAddress, count: UInt32(ptr.count))
            }
        }
    }

    /// Puts a key down until `releaseKey`. `mods` leaves out the modifiers under a finger.
    private func pressKey(touch: Int, usage: UInt8, mods: UInt8, takesShiftFinger: Bool = true,
                          isCurrent: (() -> Bool)? = nil) {
        keysDown[touch] = CACurrentMediaTime()
        keyOutputs.append(.press(touch: touch, usage: usage, mods: mods,
                                 takesShiftFinger: takesShiftFinger, isCurrent: isCurrent))
        runKeyOutputs()
    }

    private func releaseKey(touch: Int) {
        guard keysDown[touch] != nil else { return }
        keyOutputs.append(.release(touch: touch))
        runKeyOutputs()
    }

    /// Taps a key that no finger holds.
    private func enqueueQuickTap(mods: UInt8, usage: UInt8, isCursorStep: Bool = false,
                                 holdSec: Double? = nil, isCurrent: (() -> Bool)? = nil) {
        if isCursorStep, keyOutputs.filter(\.isCursorStep).count >= 3,
           let oldest = keyOutputs.firstIndex(where: \.isCursorStep) {
            keyOutputs.remove(at: oldest)
        }
        keyOutputs.append(.pulse(mods: mods, usage: usage, isCursorStep: isCursorStep,
                                 holdSec: holdSec ?? (isCursorStep ? 0.005 : 0.006), isCurrent: isCurrent))
        runKeyOutputs()
    }

    private func runKeyOutputs() {
        guard !keyOutputWaiting else { return }
        while let next = keyOutputs.first {
            switch next {
            case .heldModifiers(let mods):
                keyOutputs.removeFirst()
                hidComposer.setHeldMods(mods)
                send(hidComposer.effectiveReport())

            case .press(let touch, let usage, let mods, let takesShiftFinger, let isCurrent):
                keyOutputs.removeFirst()
                if let isCurrent, !acceptsKeys || !isCurrent() {
                    keysDown.removeValue(forKey: touch)
                    continue
                }
                keysDown[touch] = CACurrentMediaTime()
                hidComposer.press(id: touch, usage: usage, mods: mods, takesShiftFinger: takesShiftFinger).forEach(send)

            case .release(let touch):
                let left = (keysDown[touch] ?? 0) + Self.minKeyDownSec - CACurrentMediaTime()
                if left > 0 {
                    waitThenRunKeyOutputs(left)
                    return
                }
                keyOutputs.removeFirst()
                keysDown.removeValue(forKey: touch)
                hidComposer.release(id: touch)
                send(hidComposer.effectiveReport())

            case .pulse(let mods, let usage, _, let holdSec, let isCurrent):
                keyOutputs.removeFirst()
                if let isCurrent, !acceptsKeys || !isCurrent() { continue }
                runPulse(mods: mods, usage: usage, hold: holdSec)
                return

            case .literal(let text, let isCurrent):
                keyOutputs.removeFirst()
                guard acceptsKeys, isCurrent() else { continue }
                delegate?.keyboardViewDidTypeUnicodeText(text)

            case .fieldStep(let action, let due, let isCurrent):
                // Measure the interval from the first press. A late release still gets the normal gap.
                if let due {
                    let left = due - CACurrentMediaTime()
                    if left > 0 {
                        waitThenRunKeyOutputs(left)
                        return
                    }
                }
                keyOutputs.removeFirst()
                guard acceptsKeys, isCurrent() else { continue }
                let clear = action == .clear
                let usage: UInt8
                if due == nil {
                    let deadline = CACurrentMediaTime() + (clear ? 0.025 : 0.045)
                    keyOutputs.insert(.fieldStep(action, due: deadline, isCurrent: isCurrent), at: 0)
                    usage = clear ? OPDHidKey.a : OPDHidKey.v
                } else {
                    usage = clear ? OPDHidKey.backspace : OPDHidKey.enter
                }
                // A finger still on Command must not turn the second tap into a shortcut.
                runPulse(mods: due == nil ? OPDHidMod.cmd : 0, usage: usage,
                         hold: Self.minKeyDownSec, includeHeldModifiers: false)
                return
            }
        }
    }

    private func runPulse(mods: UInt8, usage: UInt8, hold: CFTimeInterval, includeHeldModifiers: Bool = true) {
        hidComposer.beginPulse(mods: mods, usage: usage, includeHeldModifiers: includeHeldModifiers).forEach(send)
        waitThenRunKeyOutputs(hold) { [weak self] in
            guard let self else { return }
            self.hidComposer.endPulse()
            self.send(self.hidComposer.effectiveReport())
            self.waitThenRunKeyOutputs(Self.pulseGapSec)
        }
    }

    /// Holds the queue back, then runs `then`, or the queue itself without one.
    private func waitThenRunKeyOutputs(_ seconds: CFTimeInterval, then: (() -> Void)? = nil) {
        keyOutputWaiting = true
        let generation = keyOutputGeneration
        DispatchQueue.main.asyncAfter(deadline: .now() + seconds) { [weak self] in
            guard let self, self.keyOutputGeneration == generation else { return }
            if let then {
                then()
            } else {
                self.keyOutputWaiting = false
                self.runKeyOutputs()
            }
        }
    }

    // MARK: - Held keys that must not get stuck
    //
    // macOS repeats a held key until its release arrives, so every way to lose a finger has to end in one:
    //   - lift or cancel of the touch: handleContactUp
    //   - hidden keyboard, lock screen change, display sleep, end of the app: resetAllInputState
    //   - a lift that AppKit does not deliver: noteTouchScreenEdge, or the next touch on the keyboard
    //   - a hung or crashed app: the driver releases all keys after 3 s without a report

    private func startHeartbeat() {
        guard heartbeatTimer == nil else { return }
        let timer = Timer(timeInterval: Self.heartbeatSec, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated { self?.renewHeldKeys() }
        }
        // Common modes: the keys stay down while AppKit tracks an event.
        RunLoop.main.add(timer, forMode: .common)
        heartbeatTimer = timer
    }

    /// Repeats the current report, which changes no key and restarts the driver's 3 s.
    private func renewHeldKeys() {
        guard lastSentReport != .empty else {
            stopHeartbeat()
            return
        }
        if !releaseKeysAfterStall() { transmit(lastSentReport) }
    }

    /// After a stall of this app the driver has let go of the keys. Any report that still names them would
    /// press them again, so this runs before every event that can send one.
    @discardableResult
    private func releaseKeysAfterStall() -> Bool {
        guard lastSentReport != .empty, CACurrentMediaTime() - lastReportTime >= Self.driverReleaseSec else { return false }
        resetAllInputState(sendClear: true)
        delegate?.keyboardViewDidLoseTouchZone()
        return true
    }

    private func stopHeartbeat() {
        heartbeatTimer?.invalidate()
        heartbeatTimer = nil
    }

    /// The touch screen's own report of the first finger down and the last finger up. Touches that are
    /// still here a moment after the last finger has gone have lost their end.
    func noteTouchScreenEdge(isDown: Bool) {
        liftCheckWork?.cancel()
        liftCheckWork = nil
        guard !isDown else { return }
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.liftCheckWork = nil
            // Fingers that landed together since then are down without an edge of their own.
            guard self.bridge?.isTouchScreenTouched != true else { return }
            let mouseID = TouchContactID(mouseToken: self.mouseContactToken)
            let now = CACurrentMediaTime()
            self.cancelBarTouch()
            for id in self.barContacts { self.recentlyEndedDirectIDs[id] = now }
            self.barContacts.removeAll()
            for id in self.contacts.keys.filter({ $0 != mouseID }) {
                self.recentlyEndedDirectIDs[id] = now
                self.handleContactUp(id: id, cancelled: false)
            }
            // AppKit may still deliver the final move or lift after the hardware reports no fingers.
            for id in self.ignoredUntilLift { self.recentlyEndedDirectIDs[id] = now }
            self.ignoredUntilLift.removeAll()
        }
        liftCheckWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.1, execute: work)
    }

    // MARK: - Visual Hold & Callout Helpers

    private func invalidateKeyRect(_ rect: NSRect) {
        _ = rect
        syncHighlightLayers()
    }

    private func scheduleVisualHoldCleanup() {
        let now = CACurrentMediaTime()
        var expiredAny = false
        for (kid, exp) in visualHoldUntil where exp <= now {
            visualHoldUntil.removeValue(forKey: kid)
            if visualHoldFrames.removeValue(forKey: kid) != nil { expiredAny = true }
        }
        if expiredAny {
            syncHighlightLayers()
        }
        visualHoldCleanupWork?.cancel()
        visualHoldCleanupWork = nil
        guard let earliest = visualHoldUntil.values.min() else { return }
        let delay = max(earliest - now + 0.002, 0.006)
        let work = DispatchWorkItem { [weak self] in
            self?.scheduleVisualHoldCleanup()
        }
        visualHoldCleanupWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    private func showCallout(keyID: String, text: String, isFlick: Bool, cellFrame: NSRect) {
        calloutHideWork?.cancel()
        calloutHideWork = nil
        activeCalloutKeyID = keyID
        delegate?.keyboardViewDidShowCallout(text: text, isFlick: isFlick, anchorRectInScreen: screenRect(forLocal: cellFrame))
    }

    private func hideCalloutImmediately() {
        calloutHideWork?.cancel()
        calloutHideWork = nil
        activeCalloutKeyID = nil
        delegate?.keyboardViewDidHideCallout()
    }

    private func screenPoint(forLocal pt: NSPoint) -> NSPoint {
        guard let win = window else { return pt }
        return win.convertPoint(toScreen: convert(pt, to: nil))
    }

    private func screenRect(forLocal rect: NSRect) -> NSRect {
        guard let win = window else { return rect }
        return win.convertToScreen(convert(rect, to: nil))
    }

    // MARK: - Pure CALayer Rendering (Static Keyplane Layer + Pooled Highlight Layers)

    override func updateLayer() {
        syncStaticKeyplaneLayer()
        syncHighlightLayers()
        syncOverlayLayers()
    }

    /// Force-sync static keyplane & highlight layers synchronously (useful for tests/offscreen capture).
    func syncAllLayersNow() {
        syncStaticKeyplaneLayer()
        syncHighlightLayers()
        syncOverlayLayers()
    }

    private func syncStaticKeyplaneLayer() {
        ensureSublayersAttached()
        guard bounds.width > 4, bounds.height > 4 else { return }
        let shiftEngaged = isShiftVisuallyEngaged()
        let cmdEngaged = isCmdVisuallyEngaged()
        let scale = max(1.0, window?.backingScaleFactor ?? 2.0)
        guard let baseImg = ensureStaticKeyplaneCache(shiftEngaged: shiftEngaged, cmdEngaged: cmdEngaged) else { return }
        keyplaneLayer.frame = bounds
        keyplaneLayer.contentsScale = scale
        if (keyplaneLayer.contents as AnyObject?) !== (baseImg as AnyObject) {
            keyplaneLayer.contents = baseImg
        }
    }

    private func syncHighlightLayers() {
        ensureSublayersAttached()
        let now = CACurrentMediaTime()
        var pressedIDs = Set<String>()
        var flickedIDs = Set<String>()
        var chordTargets = Set<String>()
        if !cursorTrackpadActive {
            for (_, c) in contacts {
                pressedIDs.insert(c.keyID)
                if c.didFlick || c.isPreviewingFlick { flickedIDs.insert(c.keyID) }
                if let tid = c.chordSlideTargetID { chordTargets.insert(tid) }
            }
            for (kid, exp) in visualHoldUntil where exp > now {
                pressedIDs.insert(kid)
            }
        }
        if pressedIDs.isEmpty && flickedIDs.isEmpty && chordTargets.isEmpty {
            if activeHighlightCount == 0 { return }
            for i in 0..<activeHighlightCount {
                highlightLayers[i].isHidden = true
            }
            activeHighlightCount = 0
            highlightLayerUpdateCount &+= 1
            return
        }

        let shiftEngaged = isShiftVisuallyEngaged()
        let cmdEngaged = isCmdVisuallyEngaged()
        let scale = max(1.0, window?.backingScaleFactor ?? 2.0)

        var unionIDs = pressedIDs
        unionIDs.formUnion(flickedIDs)
        unionIDs.formUnion(chordTargets)

        var slot = 0
        for kid in unionIDs {
            guard slot < highlightLayers.count, let cell = cellByID[kid] else { continue }
            let isP = pressedIDs.contains(kid)
            let isF = flickedIDs.contains(kid)
            let isCT = chordTargets.contains(kid)
            guard let img = cachedPressedKeyImage(
                for: cell,
                isPressed: isP,
                isFlicking: isF,
                isChordTarget: isCT,
                shiftEngaged: shiftEngaged,
                cmdEngaged: cmdEngaged,
                scale: scale
            ) else { continue }
            let hl = highlightLayers[slot]
            hl.frame = cell.frame
            hl.contentsScale = scale
            if (hl.contents as AnyObject?) !== (img as AnyObject) {
                hl.contents = img
            }
            if hl.isHidden { hl.isHidden = false }
            slot += 1
        }
        if slot < activeHighlightCount {
            for i in slot..<activeHighlightCount {
                highlightLayers[i].isHidden = true
            }
        }
        activeHighlightCount = slot
        highlightLayerUpdateCount &+= 1
    }

    private func syncOverlayLayers() {
        ensureSublayersAttached()
        let scale = max(1.0, window?.backingScaleFactor ?? 2.0)

        if cursorTrackpadActive, bounds.width > 40, bounds.height > 40 {
            let pillW: CGFloat = isCompactFloating ? 210 : 254
            let pillH: CGFloat = isCompactFloating ? 40 : 46
            let pr = NSRect(x: round((bounds.width - pillW) * 0.5), y: round((bounds.height - pillH) * 0.48), width: pillW, height: pillH)
            cursorHudLayer.frame = pr
            cursorHudLayer.contentsScale = scale
            let hudImg = cachedCursorHudImage(size: pr.size, scale: scale)
            if (cursorHudLayer.contents as AnyObject?) !== (hudImg as AnyObject?) {
                cursorHudLayer.contents = hudImg
            }
            if cursorHudLayer.isHidden { cursorHudLayer.isHidden = false }
        } else if !cursorHudLayer.isHidden {
            cursorHudLayer.isHidden = true
        }
    }

    private func cachedPressedKeyImage(
        for cell: OPDKeyCell,
        isPressed: Bool,
        isFlicking: Bool,
        isChordTarget: Bool,
        shiftEngaged: Bool,
        cmdEngaged: Bool,
        scale: CGFloat
    ) -> CGImage? {
        let key = "\(cell.spec.id)|\(isPressed ? 1 : 0)|\(isFlicking ? 1 : 0)|\(isChordTarget ? 1 : 0)|\(shiftEngaged ? 1 : 0)|\(isCapsLockOn ? 1 : 0)|\(cmdEngaged ? 1 : 0)|\(isDarkAppearance ? 1 : 0)|\(isCompactFloating ? 1 : 0)|\(Int((scale * 10).rounded()))"
        if let hit = pressedKeyImageCache[key] { return hit }
        let w = cell.frame.width
        let h = cell.frame.height
        guard w > 1, h > 1 else { return nil }
        let pxW = max(1, Int(round(w * scale)))
        let pxH = max(1, Int(round(h * scale)))
        guard let cs = CGColorSpace(name: CGColorSpace.sRGB),
              let ctx = CGContext(
                data: nil,
                width: pxW,
                height: pxH,
                bitsPerComponent: 8,
                bytesPerRow: 0,
                space: cs,
                bitmapInfo: Self.nativeBgraBitmapInfo
              ) else { return nil }
        ctx.scaleBy(x: scale, y: scale)
        ctx.translateBy(x: 0, y: h)
        ctx.scaleBy(x: 1.0, y: -1.0)
        ctx.translateBy(x: -cell.frame.minX, y: -cell.frame.minY)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)
        ctx.setShouldSmoothFonts(true)

        NSGraphicsContext.saveGraphicsState()
        NSGraphicsContext.current = NSGraphicsContext(cgContext: ctx, flipped: true)
        drawKeyCell(
            cell,
            isPressed: isPressed,
            isFlicking: isFlicking,
            isChordTarget: isChordTarget,
            shiftEngaged: shiftEngaged,
            cmdEngaged: cmdEngaged,
            forOverlay: true,
            in: ctx
        )
        NSGraphicsContext.restoreGraphicsState()

        guard let img = ctx.makeImage() else { return nil }
        if pressedKeyImageCache.count >= 128 {
            pressedKeyImageCache.removeAll(keepingCapacity: true)
        }
        pressedKeyImageCache[key] = img
        return img
    }

    private func cachedCursorHudImage(size: NSSize, scale: CGFloat) -> CGImage? {
        let key = "\(cursorLastDir)|\(cursorSelectingText ? 1 : 0)|\(isDarkAppearance ? 1 : 0)|\(isCompactFloating ? 1 : 0)|\(Int(round(size.width)))x\(Int(round(size.height)))@\(Int((scale * 10).rounded()))"
        if let hit = cursorHudImageCache[key] { return hit }
        cursorHudCacheMissCount &+= 1
        guard let img = renderCursorHudImage(size: size, scale: scale) else { return nil }
        if cursorHudImageCache.count >= 24 {
            cursorHudImageCache.removeAll(keepingCapacity: true)
        }
        cursorHudImageCache[key] = img
        return img
    }

    private func renderCursorHudImage(size: NSSize, scale: CGFloat) -> CGImage? {
        let pxW = max(1, Int(round(size.width * scale)))
        let pxH = max(1, Int(round(size.height * scale)))
        guard let cs = CGColorSpace(name: CGColorSpace.sRGB),
              let ctx = CGContext(
                data: nil,
                width: pxW,
                height: pxH,
                bitsPerComponent: 8,
                bytesPerRow: 0,
                space: cs,
                bitmapInfo: Self.nativeBgraBitmapInfo
              ) else { return nil }
        ctx.scaleBy(x: scale, y: scale)
        ctx.translateBy(x: 0, y: size.height)
        ctx.scaleBy(x: 1.0, y: -1.0)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)
        ctx.setShouldSmoothFonts(true)
        NSGraphicsContext.saveGraphicsState()
        NSGraphicsContext.current = NSGraphicsContext(cgContext: ctx, flipped: true)
        drawCursorTrackpadHUD(in: NSRect(origin: .zero, size: size), ctx: ctx)
        NSGraphicsContext.restoreGraphicsState()
        return ctx.makeImage()
    }

    override func draw(_ dirtyRect: NSRect) {
        // Not invoked when wantsUpdateLayer == true; kept only as a fallback for legacy callers.
        fullViewDrawCount &+= 1
        syncAllLayersNow()
    }

    private func drawCursorTrackpadHUD(in pr: NSRect, ctx: CGContext) {
        let path = NSBezierPath(roundedRect: pr, xRadius: pr.height * 0.5, yRadius: pr.height * 0.5)
        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isCompactFloating)
        nsColor(pal.accentKeyBg).setFill()
        path.fill()
        NSColor.white.withAlphaComponent(0.35).setStroke()
        path.lineWidth = 0.8
        path.stroke()

        let dirSym: String
        switch cursorLastDir {
        case OPDHidKey.leftArrow:  dirSym = "arrow.left"
        case OPDHidKey.rightArrow: dirSym = "arrow.right"
        case OPDHidKey.upArrow:    dirSym = "arrow.up"
        case OPDHidKey.downArrow:  dirSym = "arrow.down"
        default:                   dirSym = "hand.draw"
        }
        drawSFSymbol(dirSym, pointSize: 14.5, weight: .semibold, in: NSRect(x: pr.minX + 14, y: pr.minY, width: 20, height: pr.height), color: .white, ctx: ctx)
        let hudText = cursorSelectingText ? OPDL10n.s(en: "Selection mode · Drag to select text", zh: "选区模式 · 拖动选择文本") : OPDL10n.s(en: "Cursor trackpad · Second finger tap to select words", zh: "光标触控板 · 第二指轻点选字")
        drawCenteredText(hudText, in: NSRect(x: pr.minX + 36, y: pr.minY, width: pr.width - 44, height: pr.height), font: .systemFont(ofSize: 12.5, weight: .semibold), color: .white)
    }

    private func drawKeyCell(
        _ cell: OPDKeyCell,
        isPressed: Bool,
        isFlicking: Bool,
        isChordTarget: Bool,
        shiftEngaged: Bool,
        cmdEngaged: Bool,
        forOverlay: Bool = false,
        in ctx: CGContext
    ) {
        if case .spacer = cell.spec.role { return }
        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isCompactFloating)
        // Overlay highlight layer stays flush with cell.frame (cleanly covering the unpressed keycap)
        // and shifts glyph/content down +0.75 pt for tactile press depth without exposing top seams.
        let r = (isPressed && !forOverlay) ? cell.frame.offsetBy(dx: 0, dy: 0.75) : cell.frame
        let contentOffsetY: CGFloat = (isPressed && forOverlay) ? 0.75 : 0.0
        let corner: CGFloat = isCompactFloating ? 7.0 : 9.0
        let dimAll = cursorTrackpadActive

        var modState: OPDModifierState = .off
        var isActiveAccent = isChordTarget
        if !dimAll {
            switch cell.spec.role {
            case .modifier(let bit, _, _):
                modState = modifierTracker.state(for: bit)
                isActiveAccent = (modState != .off) || contacts.values.contains { $0.heldModBit == bit }
            case .capsLock:
                isActiveAccent = isCapsLockOn
            default:
                break
            }
        }

        let bgColor: NSColor
        let fgColor: NSColor
        let secColor: NSColor

        if dimAll {
            bgColor = isDarkAppearance ? NSColor.white.withAlphaComponent(0.08) : NSColor.white.withAlphaComponent(0.32)
            fgColor = isDarkAppearance ? NSColor.white.withAlphaComponent(0.10) : NSColor.black.withAlphaComponent(0.10)
            secColor = fgColor
        } else if isActiveAccent || cell.spec.style == .accent {
            bgColor = nsColor(isPressed ? pal.accentKeyPressedBg : pal.accentKeyBg)
            fgColor = nsColor(pal.accentFg)
            secColor = nsColor(pal.accentFg).withAlphaComponent(0.85)
        } else {
            let rawBg: OPDRGBA
            switch cell.spec.style {
            case .standard, .spacebar:
                rawBg = isPressed ? pal.standardKeyPressedBg : pal.standardKeyBg
            case .function, .shortcut:
                rawBg = isPressed ? pal.functionKeyPressedBg : pal.functionKeyBg
            case .accent:
                rawBg = pal.accentKeyBg
            }
            // Overlay highlight fills opaquely so the unpressed keycap underneath never double-blends
            bgColor = forOverlay
                ? NSColor(srgbRed: rawBg.r, green: rawBg.g, blue: rawBg.b, alpha: 1.0)
                : nsColor(rawBg)
            fgColor = nsColor(pal.primaryFg)
            secColor = nsColor(pal.secondaryFg)
        }

        if !dimAll && !isPressed && !forOverlay {
            let shadowRect = NSRect(x: r.minX, y: r.minY + 1.15, width: r.width, height: r.height)
            (isDarkAppearance ? NSColor.black.withAlphaComponent(0.42) : NSColor.black.withAlphaComponent(0.20)).setFill()
            NSBezierPath(roundedRect: shadowRect, xRadius: corner, yRadius: corner).fill()
        }

        let path = NSBezierPath(roundedRect: r, xRadius: corner, yRadius: corner)
        bgColor.setFill()
        path.fill()

        let rimColor: NSColor = isPressed
            ? (isDarkAppearance ? NSColor.white.withAlphaComponent(0.65) : nsColor(pal.accentKeyBg).withAlphaComponent(0.6))
            : (isDarkAppearance ? NSColor.white.withAlphaComponent(0.16) : NSColor.white.withAlphaComponent(0.70))
        rimColor.setStroke()
        path.lineWidth = isPressed ? 1.0 : 0.6
        path.stroke()

        let gr = contentOffsetY == 0 ? r : r.offsetBy(dx: 0, dy: contentOffsetY)

        if dimAll { return }

        if modState == .locked {
            let ul = NSRect(x: gr.midX - 8, y: gr.maxY - 5, width: 16, height: 2.0)
            NSColor.white.setFill()
            NSBezierPath(roundedRect: ul, xRadius: 1, yRadius: 1).fill()
        }

        if case .capsLock = cell.spec.role {
            let dot = NSRect(x: gr.minX + 6, y: gr.minY + 6, width: 5, height: 5)
            (isCapsLockOn ? NSColor.white : secColor.withAlphaComponent(0.45)).setFill()
            NSBezierPath(ovalIn: dot).fill()
        }

        switch cell.spec.role {
        case .character(_, _, let label, let shiftedLabel, let keyFlickLabel, _, _, _):
            let flickLabel = keyFlickEnabled ? keyFlickLabel : nil
            let mainText = characterLabel(label, shifted: shiftedLabel, shiftEngaged: shiftEngaged)
            if isFlicking, let fl = flickLabel, !fl.isEmpty {
                // HI spec: when flick reaches threshold, primary shifts up & fades, secondary centers & enlarges!
                let upFont = NSFont.systemFont(ofSize: isCompactFloating ? 11 : 12.5, weight: .regular)
                drawCenteredText(mainText, in: NSRect(x: gr.minX, y: gr.minY + 2, width: gr.width, height: 14), font: upFont, color: secColor.withAlphaComponent(0.45))
                let bigFont = NSFont.systemFont(ofSize: isCompactFloating ? 19 : 22, weight: .semibold)
                drawCenteredText(fl, in: gr.offsetBy(dx: 0, dy: 5), font: bigFont, color: isActiveAccent ? .white : nsColor(pal.accentKeyBg))
            } else {
                let mainSize: CGFloat = isCompactFloating ? 16.5 : 20
                let weight: NSFont.Weight = isPressed ? .medium : .regular
                var mainFont = NSFont.systemFont(ofSize: mainSize, weight: weight)
                if isCompactFloating && mainText.count > 1 {
                    let width = (mainText as NSString).size(withAttributes: [.font: mainFont]).width
                    let available = max(1, gr.width - 2)
                    if width > available {
                        mainFont = .systemFont(ofSize: max(10, floor(mainSize * available / width)), weight: weight)
                    }
                }
                let mainOffsetY: CGFloat = (flickLabel != nil && !isCompactFloating) ? 3.5 : 0
                drawCenteredText(mainText, in: gr.offsetBy(dx: 0, dy: mainOffsetY), font: mainFont, color: fgColor)

                if cmdEngaged, let hint = OPDModifierTracker.cmdShortcutHints[label.lowercased()], !isCompactFloating {
                    // Subtle corner shortcut hint when Cmd is engaged (C/V/X/Z/A/S)
                    let hFont = NSFont.systemFont(ofSize: 9.0, weight: .semibold)
                    let hColor = nsColor(pal.accentKeyBg)
                    let attr: [NSAttributedString.Key: Any] = [.font: hFont, .foregroundColor: hColor]
                    let sz = (hint as NSString).size(withAttributes: attr)
                    (hint as NSString).draw(at: NSPoint(x: gr.maxX - sz.width - 4.5, y: gr.minY + 2.5), withAttributes: attr)
                } else if let fl = flickLabel, !fl.isEmpty {
                    let flFont = NSFont.systemFont(ofSize: isCompactFloating ? 9.5 : 10.5, weight: .medium)
                    let attr: [NSAttributedString.Key: Any] = [.font: flFont, .foregroundColor: secColor]
                    let sz = (fl as NSString).size(withAttributes: attr)
                    (fl as NSString).draw(at: NSPoint(x: gr.maxX - sz.width - (isCompactFloating ? 3.5 : 5.5), y: gr.minY + (isCompactFloating ? 1.5 : 2.5)), withAttributes: attr)
                }
            }

        case .space:
            // Blank like the key of a physical keyboard; the menu bar shows the input source.
            break

        case .enter:
            if let lbl = cell.spec.secondaryHint, !lbl.isEmpty, gr.width >= 58 {
                let font = NSFont.systemFont(ofSize: 13.5, weight: .semibold)
                drawCenteredText(lbl, in: gr, font: font, color: fgColor)
            } else if let sym = cell.spec.sfSymbol {
                drawSFSymbol(sym, pointSize: 15.5, weight: .semibold, in: gr, color: fgColor, ctx: ctx)
            }

        case .layerSwitch(_, let label):
            drawCenteredText(label, in: gr, font: .systemFont(ofSize: isCompactFloating ? 12 : 13.5, weight: .medium), color: fgColor)

        case .imeLanguageToggle:
            drawCenteredText(OPDL10n.s(en: "ZH/EN", zh: "中/英"), in: gr, font: .systemFont(ofSize: isCompactFloating ? 11 : 13, weight: .medium), color: fgColor)

        case .literalText(let text):
            drawCenteredText(text, in: gr, font: .systemFont(ofSize: 13.5, weight: .medium), color: fgColor)

        case .modifier(let bit, let sym, _):
            let filled = (bit == OPDHidMod.shift && (modState != .off || contacts.values.contains { $0.heldModBit == bit })) ? "shift.fill" : sym
            drawSFSymbol(filled, pointSize: isCompactFloating ? 13.5 : 15.5, weight: .medium, in: gr, color: fgColor, ctx: ctx)

        case .capsLock:
            drawSFSymbol(isCapsLockOn ? "capslock.fill" : "capslock", pointSize: 15, weight: .medium, in: gr, color: fgColor, ctx: ctx)

        case .backspace:
            drawSFSymbol(isPressed ? "delete.left.fill" : "delete.left", pointSize: isCompactFloating ? 14.5 : 16.5, weight: .medium, in: gr, color: fgColor, ctx: ctx)

        default:
            if let sym = cell.spec.sfSymbol {
                drawSFSymbol(sym, pointSize: isCompactFloating ? 14 : 15.5, weight: .medium, in: gr, color: fgColor, ctx: ctx)
            }
        }
    }

    private func nsColor(_ c: OPDRGBA) -> NSColor {
        NSColor(srgbRed: c.r, green: c.g, blue: c.b, alpha: c.a)
    }

    private func drawCenteredText(_ text: String, in rect: NSRect, font: NSFont, color: NSColor) {
        let attr: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: color]
        let sz = (text as NSString).size(withAttributes: attr)
        (text as NSString).draw(at: NSPoint(x: round(rect.midX - sz.width * 0.5), y: round(rect.midY - sz.height * 0.5)), withAttributes: attr)
    }

    private func drawSFSymbol(_ name: String, pointSize: CGFloat, weight: NSFont.Weight, in rect: NSRect, color: NSColor, ctx: CGContext) {
        _ = ctx
        guard let img = cachedTintedSymbol(name: name, pointSize: pointSize, weight: weight, color: color) else { return }
        let isz = img.size
        img.draw(in: NSRect(x: round(rect.midX - isz.width * 0.5), y: round(rect.midY - isz.height * 0.5), width: isz.width, height: isz.height))
    }

    private func cachedTintedSymbol(name: String, pointSize: CGFloat, weight: NSFont.Weight, color: NSColor) -> NSImage? {
        let rgb = color.usingColorSpace(.sRGB) ?? color
        let key = "\(name)|\(Int((pointSize * 10).rounded()))|\(Int((weight.rawValue * 100).rounded()))|\(Int(rgb.redComponent * 255)),\(Int(rgb.greenComponent * 255)),\(Int(rgb.blueComponent * 255)),\(Int(rgb.alphaComponent * 255))"
        if let hit = symbolCache[key] { return hit }
        let cfg = NSImage.SymbolConfiguration(pointSize: pointSize, weight: weight)
        guard let base = NSImage(systemSymbolName: name, accessibilityDescription: name)?.withSymbolConfiguration(cfg) else { return nil }
        let tinted = NSImage(size: base.size, flipped: false) { dst in
            base.draw(in: dst)
            color.set()
            dst.fill(using: .sourceAtop)
            return true
        }
        tinted.isTemplate = false
        if symbolCache.count > 256 { symbolCache.removeAll(keepingCapacity: true) }
        symbolCache[key] = tinted
        return tinted
    }
}
