// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shortcut bar above the keys of the OPD2515 virtual keyboard: 3-6 frequent items chosen for the focused
// field (normal text, URL, email, search, terminal, password).
//
// It is separate from the static Retina keyplane bitmap of OPDMultiTouchKeyView, so redrawing it never
// rebuilds the keys.

import AppKit
import CoreText
import QuartzCore

@MainActor
protocol OPDTopBarDelegate: AnyObject {
    func topBarDidTriggerAction(_ action: OPDTopBarAction, anchorRectInScreen: NSRect)
}

@MainActor
private final class OPDTopBarDirectTouchGR: NSGestureRecognizer {
    var onDown: ((NSPoint) -> Void)?
    var onUp: ((NSPoint, Bool) -> Void)?

    override init(target: Any?, action: Selector?) {
        super.init(target: target, action: action)
        allowedTouchTypes = [.direct]
        delaysPrimaryMouseButtonEvents = false
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    override func touchesBegan(with event: NSEvent) {
        guard let v = view, let t = event.touches(matching: .began, in: v).first else { return }
        onDown?(t.location(in: v))
        if state == .possible { state = .began }
    }

    override func touchesEnded(with event: NSEvent) {
        guard let v = view, let t = event.touches(matching: .ended, in: v).first else {
            onUp?(.zero, true)
            state = .ended
            return
        }
        onUp?(t.location(in: v), false)
        state = .ended
    }

    override func touchesCancelled(with event: NSEvent) {
        onUp?(.zero, true)
        state = .cancelled
    }
}

@MainActor
final class OPDTopBarView: NSView {
    weak var delegate: OPDTopBarDelegate?

    var isDarkAppearance: Bool = true {
        didSet {
            if oldValue != isDarkAppearance {
                symbolCache.removeAll(keepingCapacity: true)
                ctLineCache.removeAll(keepingCapacity: true)
                chipImageCache.removeAll(keepingCapacity: true)
                needsDisplay = true
            }
        }
    }
    var isFloating: Bool = false {
        didSet {
            if oldValue != isFloating {
                ctLineCache.removeAll(keepingCapacity: true)
                chipImageCache.removeAll(keepingCapacity: true)
                rebuildItems()
            }
        }
    }
    var isSplitLayout = false { didSet { if oldValue != isSplitLayout { rebuildItems() } } }
    var contextKind: OPDInputContextKind = .normal { didSet { if oldValue != contextKind { rebuildItems() } } }
    var highlightUndo: Bool = false { didSet { if oldValue != highlightUndo { rebuildItems() } } }

    // Read-only telemetry for Gate C performance & cache regression assertions
    private(set) var symbolCacheMissCount: Int = 0
    private(set) var drawCount: Int = 0

    private struct CachedCTLine {
        let line: CTLine
        let width: CGFloat
        let ascent: CGFloat
        let descent: CGFloat
    }
    private struct LaidOutItem {
        let item: OPDTopBarItem
        let frame: NSRect
    }

    private var laidOutItems: [LaidOutItem] = []

    // Bounded caches: eliminate repeated CoreText layout, chip rasterization & SF Symbol tinting
    private var ctLineCache: [String: CachedCTLine] = [:]
    private var symbolCache: [String: NSImage] = [:]
    private var chipImageCache: [String: CGImage] = [:]
    private(set) var chipCacheMissCount: Int = 0

    // Pure GPU sublayer pool (eliminates 1.07 MB full-bar bitmap upload & RGBA->BGRA swizzle per keystroke!)
    private static let noImplicitActions: [String: CAAction] = [
        "position": NSNull(),
        "bounds": NSNull(),
        "contents": NSNull(),
        "contentsScale": NSNull(),
        "hidden": NSNull(),
        "opacity": NSNull(),
        "backgroundColor": NSNull(),
        "sublayers": NSNull(),
    ]
    private static let nativeBgraBitmapInfo: UInt32 =
        CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue

    private let dividerLayer: CALayer = {
        let l = CALayer()
        l.actions = noImplicitActions
        return l
    }()
    private let contextItemLayers: [CALayer] = (0..<12).map { _ in
        let l = CALayer()
        l.actions = noImplicitActions
        l.contentsGravity = .resize
        l.isHidden = true
        return l
    }
    private var activeItemLayerCount: Int = 0

    private func ensureSublayersAttached() {
        guard let root = layer else { return }
        if dividerLayer.superlayer !== root {
            root.actions = Self.noImplicitActions
            root.addSublayer(dividerLayer)
            for il in contextItemLayers {
                root.addSublayer(il)
            }
        }
    }

    // Cached fonts (zero per-frame NSFont allocation)
    private static let fontItemDocked      = NSFont.systemFont(ofSize: 13.0, weight: .medium)
    private static let fontItemFloating    = NSFont.systemFont(ofSize: 12.0, weight: .medium)

    func debugItemSnapshots() -> [(id: String, label: String, frame: NSRect)] {
        laidOutItems.map { ($0.item.id, $0.item.label, $0.frame) }
    }

    private var pressedID: String?
    private var lastDirectTouchTime: CFTimeInterval = 0

    override var isFlipped: Bool { true }
    override var isOpaque: Bool { false }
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

        let gr = OPDTopBarDirectTouchGR()
        gr.onDown = { [weak self] pt in
            self?.lastDirectTouchTime = CACurrentMediaTime()
            self?.handlePointerDown(at: pt)
        }
        gr.onUp = { [weak self] pt, cancelled in
            self?.lastDirectTouchTime = CACurrentMediaTime()
            self?.handlePointerUp(at: pt, cancelled: cancelled)
        }
        addGestureRecognizer(gr)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        rebuildItems()
    }

    func rebuildItems() {
        let specs = OPDKeyboardLayoutBuilder.topBarItems(
            context: contextKind,
            compact: isFloating,
            highlightUndo: highlightUndo
        )
        laidOutItems.removeAll(keepingCapacity: true)
        if isSplitLayout {
            let buttons = specs.filter { $0.action != .spacer }
            let middle = (buttons.count + 1) / 2
            let wing = round(bounds.width * OPDKeyboardLayoutBuilder.splitWingFraction)
            layoutItems(buttons[..<middle], start: 0, width: wing)
            layoutItems(buttons[middle...], start: bounds.width - wing, width: wing)
        } else {
            layoutItems(specs[...], start: 0, width: bounds.width)
        }
        needsDisplay = true
    }

    private func layoutItems(_ specs: ArraySlice<OPDTopBarItem>, start: CGFloat, width: CGFloat) {
        let padX: CGFloat = isFloating ? 7 : 10
        let h = max(24, bounds.height - 6)
        let y = (bounds.height - h) * 0.5
        let fixedSum = specs.filter { !$0.isFlexible }.reduce(CGFloat(0)) { $0 + $1.minWidth }
        let spaces = CGFloat(max(0, specs.count - 1))
        var gap: CGFloat = isFloating ? 4 : 6
        if isSplitLayout, spaces > 0 {
            gap = min(gap, max(0, (width - padX * 2 - fixedSum) / spaces))
        }
        let availW = max(0, width - padX * 2 - gap * spaces)
        let flexCount = specs.filter { $0.isFlexible }.count
        let scale = (fixedSum > availW && fixedSum > 0) ? (availW / fixedSum) : 1.0
        let leftover = max(0, availW - fixedSum * scale)
        let flexW = flexCount > 0 ? (leftover / CGFloat(flexCount)) : 0

        var x = start + padX + (isSplitLayout ? leftover * 0.5 : 0)
        for sp in specs {
            let w = sp.isFlexible ? max(sp.minWidth, flexW) : (sp.minWidth * scale)
            if sp.action != .spacer {
                laidOutItems.append(LaidOutItem(item: sp, frame: NSRect(x: round(x), y: round(y), width: round(w), height: round(h))))
            }
            x += w + gap
        }
    }

    // MARK: - Pointer Handling (Direct Touch + Mouse Fallback)

    override func mouseDown(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        handlePointerDown(at: convert(event.locationInWindow, from: nil))
    }

    override func mouseUp(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        handlePointerUp(at: convert(event.locationInWindow, from: nil), cancelled: false)
    }

    private func handlePointerDown(at pt: NSPoint) {
        let hit = laidOutItems.first(where: { $0.frame.contains(pt) })?.item.id
        if pressedID != hit {
            pressedID = hit
            needsDisplay = true
        }
    }

    private func handlePointerUp(at pt: NSPoint, cancelled: Bool) {
        guard let pid = pressedID else { return }
        pressedID = nil
        needsDisplay = true
        guard !cancelled,
              let hit = laidOutItems.first(where: { $0.item.id == pid && $0.frame.insetBy(dx: -4, dy: -4).contains(pt) }) else { return }
        let screenRect = window.map { $0.convertToScreen(convert(hit.frame, to: nil)) } ?? hit.frame
        delegate?.topBarDidTriggerAction(hit.item.action, anchorRectInScreen: screenRect)
    }

    // MARK: - Pure Sublayer Rendering (Per-Chip Native BGRA8 Cache, Zero 1 MB Full-Bar Upload!)

    override func updateLayer() {
        syncSublayers()
    }

    /// Synchronously updates top bar sublayers (used by offscreen tests & updateLayer).
    func syncLayerNow() {
        syncSublayers()
    }

    private func syncSublayers() {
        ensureSublayersAttached()
        guard bounds.width > 4, bounds.height > 4 else { return }
        drawCount &+= 1
        let scale = max(1.0, window?.backingScaleFactor ?? 2.0)
        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isFloating)

        dividerLayer.frame = CGRect(x: 10, y: bounds.height - 1.0, width: max(0, bounds.width - 20), height: 0.75)
        dividerLayer.backgroundColor = isDarkAppearance ? CGColor(gray: 1.0, alpha: 0.12) : CGColor(gray: 0.0, alpha: 0.08)

        syncContextItemSublayers(pal: pal, scale: scale)
    }

    private func syncContextItemSublayers(pal: OPDKeyboardPalette, scale: CGFloat) {
        let font = isFloating ? Self.fontItemFloating : Self.fontItemDocked
        let fontTag = isFloating ? "if" : "id"
        let scaleTag = Int((scale * 10).rounded())
        var slot = 0
        for lo in laidOutItems {
            guard slot < contextItemLayers.count, lo.frame.width > 1, lo.frame.height > 1 else { break }
            let isPressed = (lo.item.id == pressedID)
            let isEmph = lo.item.isEmphasized
            let bg: OPDRGBA
            let fg: OPDRGBA
            let bgTag: Int
            if isPressed || isEmph {
                bg = isPressed ? pal.accentKeyPressedBg : pal.accentKeyBg
                fg = pal.accentFg
                bgTag = isPressed ? 3 : 2
            } else {
                bg = pal.shortcutKeyBg
                fg = pal.primaryFg
                bgTag = 0
            }

            let img: CGImage?
            if let sym = lo.item.symbol, !lo.item.label.isEmpty, lo.frame.width >= 56 {
                let symSize: CGFloat = isFloating ? 11 : 12
                let key = "is|\(sym)|\(lo.item.label)|\(bgTag)|\(isDarkAppearance ? 1 : 0)|\(isFloating ? 1 : 0)|\(Int(lo.frame.width))x\(Int(lo.frame.height))@\(scaleTag)"
                img = cachedSymbolChipImage(cacheKey: key, size: lo.frame.size, bg: bg, symbol: sym, symSize: symSize, label: lo.item.label, font: font, fontTag: fontTag, fg: fg, scale: scale)
            } else if let sym = lo.item.symbol {
                let symSize: CGFloat = isFloating ? 12.5 : 13.5
                let key = "so|\(sym)|\(bgTag)|\(isDarkAppearance ? 1 : 0)|\(isFloating ? 1 : 0)|\(Int(lo.frame.width))x\(Int(lo.frame.height))@\(scaleTag)"
                img = cachedSymbolChipImage(cacheKey: key, size: lo.frame.size, bg: bg, symbol: sym, symSize: symSize, label: nil, font: font, fontTag: fontTag, fg: fg, scale: scale)
            } else {
                let key = "tx|\(lo.item.label)|\(bgTag)|\(isDarkAppearance ? 1 : 0)|\(isFloating ? 1 : 0)|\(Int(lo.frame.width))x\(Int(lo.frame.height))@\(scaleTag)"
                img = cachedTextChipImage(cacheKey: key, size: lo.frame.size, bg: bg, text: lo.item.label, insetX: 4, font: font, fontTag: fontTag, fg: fg, truncate: true, scale: scale)
            }

            let il = contextItemLayers[slot]
            il.frame = lo.frame
            il.contentsScale = scale
            if (il.contents as AnyObject?) !== (img as AnyObject?) {
                il.contents = img
            }
            if il.isHidden { il.isHidden = false }
            slot += 1
        }
        if slot < activeItemLayerCount {
            for i in slot..<activeItemLayerCount {
                contextItemLayers[i].isHidden = true
            }
        }
        activeItemLayerCount = slot
    }

    private func makeNativeBgraContext(size: NSSize, scale: CGFloat) -> CGContext? {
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
        return ctx
    }

    private func cachedTextChipImage(
        cacheKey: String,
        size: NSSize,
        bg: OPDRGBA?,
        text: String,
        insetX: CGFloat,
        font: NSFont,
        fontTag: String,
        fg: OPDRGBA,
        truncate: Bool,
        scale: CGFloat
    ) -> CGImage? {
        if let hit = chipImageCache[cacheKey] { return hit }
        chipCacheMissCount &+= 1
        guard let ctx = makeNativeBgraContext(size: size, scale: scale) else { return nil }
        let localRect = NSRect(origin: .zero, size: size)
        if let bg {
            fillRoundedRect(localRect, radius: 9, color: cgColor(bg), in: ctx)
        }
        drawCenteredCTLine(text, in: localRect.insetBy(dx: insetX, dy: 0), font: font, fontTag: fontTag, color: fg, truncate: truncate, in: ctx)
        guard let img = ctx.makeImage() else { return nil }
        if chipImageCache.count >= 256 {
            chipImageCache.removeAll(keepingCapacity: true)
        }
        chipImageCache[cacheKey] = img
        return img
    }

    private func cachedSymbolChipImage(
        cacheKey: String,
        size: NSSize,
        bg: OPDRGBA,
        symbol: String,
        symSize: CGFloat,
        label: String?,
        font: NSFont,
        fontTag: String,
        fg: OPDRGBA,
        scale: CGFloat
    ) -> CGImage? {
        if let hit = chipImageCache[cacheKey] { return hit }
        chipCacheMissCount &+= 1
        guard let ctx = makeNativeBgraContext(size: size, scale: scale) else { return nil }
        let localRect = NSRect(origin: .zero, size: size)
        fillRoundedRect(localRect, radius: 9, color: cgColor(bg), in: ctx)
        NSGraphicsContext.saveGraphicsState()
        NSGraphicsContext.current = NSGraphicsContext(cgContext: ctx, flipped: true)
        if let label, !label.isEmpty, let tinted = cachedTintedSymbol(symbol, size: symSize, color: fg) {
            let cl = cachedCTLine(label, font: font, fontTag: fontTag, color: fg)
            let totalW = tinted.size.width + 4 + cl.width
            let x0 = round(localRect.midX - totalW * 0.5)
            tinted.draw(in: NSRect(
                x: x0,
                y: round(localRect.midY - tinted.size.height * 0.5),
                width: tinted.size.width,
                height: tinted.size.height
            ))
            let baselineY = round(localRect.midY + (cl.ascent - cl.descent) * 0.5)
            ctx.saveGState()
            ctx.textMatrix = CGAffineTransform(scaleX: 1.0, y: -1.0)
            ctx.textPosition = CGPoint(x: round(x0 + tinted.size.width + 4), y: baselineY)
            CTLineDraw(cl.line, ctx)
            ctx.restoreGState()
        } else {
            drawCachedSymbol(symbol, size: symSize, in: localRect, color: fg)
        }
        NSGraphicsContext.restoreGraphicsState()
        guard let img = ctx.makeImage() else { return nil }
        if chipImageCache.count >= 256 {
            chipImageCache.removeAll(keepingCapacity: true)
        }
        chipImageCache[cacheKey] = img
        return img
    }

    override func draw(_ dirtyRect: NSRect) {
        // Not invoked when wantsUpdateLayer == true; kept as fallback only.
        syncSublayers()
    }

    private func fillRoundedRect(_ rect: CGRect, radius: CGFloat, color: CGColor, in ctx: CGContext) {
        let r = min(radius, min(rect.width, rect.height) * 0.5)
        ctx.setFillColor(color)
        ctx.addPath(CGPath(roundedRect: rect, cornerWidth: r, cornerHeight: r, transform: nil))
        ctx.fillPath()
    }

    private func colorKey(_ c: OPDRGBA) -> String {
        "\(Int((c.r * 255).rounded())),\(Int((c.g * 255).rounded())),\(Int((c.b * 255).rounded())),\(Int((c.a * 255).rounded()))"
    }

    private func cachedCTLine(_ text: String, font: NSFont, fontTag: String, color: OPDRGBA) -> CachedCTLine {
        let key = "\(fontTag)|\(colorKey(color))|\(text)"
        if let hit = ctLineCache[key] { return hit }
        let attr = NSAttributedString(string: text, attributes: [.font: font, .foregroundColor: nsColor(color)])
        let line = CTLineCreateWithAttributedString(attr)
        var ascent: CGFloat = 0
        var descent: CGFloat = 0
        var leading: CGFloat = 0
        let width = CGFloat(CTLineGetTypographicBounds(line, &ascent, &descent, &leading))
        let cl = CachedCTLine(line: line, width: width, ascent: ascent, descent: descent)
        if ctLineCache.count >= 256 {
            ctLineCache.removeAll(keepingCapacity: true)
        }
        ctLineCache[key] = cl
        return cl
    }

    private func drawCenteredCTLine(
        _ text: String,
        in rect: NSRect,
        font: NSFont,
        fontTag: String,
        color: OPDRGBA,
        truncate: Bool,
        in ctx: CGContext
    ) {
        guard !text.isEmpty, rect.width > 1 else { return }
        let cl = cachedCTLine(text, font: font, fontTag: fontTag, color: color)
        var lineToDraw = cl.line
        var drawWidth = cl.width
        if truncate && drawWidth > rect.width {
            let ellip = cachedCTLine("…", font: font, fontTag: fontTag, color: color)
            if let trunc = CTLineCreateTruncatedLine(cl.line, Double(rect.width), .middle, ellip.line) {
                lineToDraw = trunc
                drawWidth = CGFloat(CTLineGetTypographicBounds(trunc, nil, nil, nil))
            }
        }
        let x = round(rect.midX - min(drawWidth, rect.width) * 0.5)
        let baselineY = round(rect.midY + (cl.ascent - cl.descent) * 0.5)
        ctx.saveGState()
        if drawWidth > rect.width {
            ctx.clip(to: rect)
        }
        ctx.textMatrix = CGAffineTransform(scaleX: 1.0, y: -1.0)
        ctx.textPosition = CGPoint(x: x, y: baselineY)
        CTLineDraw(lineToDraw, ctx)
        ctx.restoreGState()
    }

    private func cachedTintedSymbol(_ name: String, size: CGFloat, color: OPDRGBA) -> NSImage? {
        let key = "\(name)|\(Int((size * 10).rounded()))|\(colorKey(color))"
        if let hit = symbolCache[key] { return hit }
        symbolCacheMissCount &+= 1
        let cfg = NSImage.SymbolConfiguration(pointSize: size, weight: .semibold)
        guard let base = NSImage(systemSymbolName: name, accessibilityDescription: name)?.withSymbolConfiguration(cfg) else { return nil }
        let c = nsColor(color)
        let tinted = NSImage(size: base.size, flipped: false) { r in
            base.draw(in: r)
            c.set()
            r.fill(using: .sourceAtop)
            return true
        }
        tinted.isTemplate = false
        if symbolCache.count >= 128 {
            symbolCache.removeAll(keepingCapacity: true)
        }
        symbolCache[key] = tinted
        return tinted
    }

    private func drawCachedSymbol(_ name: String, size: CGFloat, in rect: NSRect, color: OPDRGBA) {
        guard let t = cachedTintedSymbol(name, size: size, color: color) else { return }
        t.draw(in: NSRect(x: round(rect.midX - t.size.width * 0.5), y: round(rect.midY - t.size.height * 0.5), width: t.size.width, height: t.size.height))
    }

    private func nsColor(_ c: OPDRGBA) -> NSColor {
        NSColor(srgbRed: c.r, green: c.g, blue: c.b, alpha: c.a)
    }

    private func cgColor(_ c: OPDRGBA) -> CGColor {
        CGColor(srgbRed: c.r, green: c.g, blue: c.b, alpha: c.a)
    }
}
