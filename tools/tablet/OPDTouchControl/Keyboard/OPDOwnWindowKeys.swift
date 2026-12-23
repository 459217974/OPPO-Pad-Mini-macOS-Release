// SPDX-License-Identifier: BSD-2-Clause-Patent
// Keys for text fields in this app's own windows.
//
// HID key events do not reach a text field of this process while a finger rests on the keyboard panel. Delete and
// arrows are sent on touch-down, and fast typing sends a letter as soon as the next finger lands, so those keys
// would be lost. The app has no Edit menu either, so Cmd shortcuts do nothing. All of them are handed to the
// focused text view directly. Other apps keep getting HID reports.

import AppKit
import Carbon

@MainActor
enum OPDOwnWindowKeys {
    /// The text view being edited in the key window of this app; nil while another app has the keyboard focus.
    static var focusedTextView: NSTextView? {
        guard let window = NSApp.keyWindow, window.isKeyWindow else { return nil }
        return window.firstResponder as? NSTextView
    }

    /// Returns false when the key has to travel as a HID report.
    static func deliver(mods: UInt8, usage: UInt8) -> Bool {
        guard let textView = focusedTextView else { return false }
        return deliver(mods: mods, usage: usage, to: textView, usesInputMethod: usesInputMethod(textView))
    }

    static func deliver(mods: UInt8, usage: UInt8, to textView: NSTextView, usesInputMethod: Bool) -> Bool {
        if mods == OPDHidMod.cmd {
            return sendEditAction(usage: usage, to: textView)
        }
        if mods & ~OPDHidMod.shift == 0, let key = characterKeys[usage] {
            return typeCharacter(key, mods: mods, into: textView, usesInputMethod: usesInputMethod)
        }
        guard mods & ~(OPDHidMod.opt | OPDHidMod.shift) == 0, let key = editingKeys[usage],
              let event = textView.hasMarkedText() ? inputMethodEvent(keyCode: key.keyCode, mods: mods)
                                                   : plainEvent(key, mods: mods, window: textView.window) else { return false }
        textView.keyDown(with: event)
        return true
    }

    /// Password fields bypass input methods, whatever input source is selected.
    private static func usesInputMethod(_ textView: NSTextView) -> Bool {
        guard !IsSecureEventInputEnabled(), let source = textView.inputContext?.selectedKeyboardInputSource else { return false }
        return !source.hasPrefix("com.apple.keylayout.")
    }

    private static func typeCharacter(_ key: CharacterKey, mods: UInt8, into textView: NSTextView,
                                      usesInputMethod: Bool) -> Bool {
        if usesInputMethod || textView.hasMarkedText() {
            guard let event = inputMethodEvent(keyCode: key.keyCode, mods: mods) else { return false }
            textView.keyDown(with: event)
            return true
        }
        let capsLock = CGEventSource.flagsState(.hidSystemState).contains(.maskAlphaShift)
        let shifted = mods & OPDHidMod.shift != 0 || (capsLock && key.plain.isLetter)
        textView.insertText(String(shifted ? key.shifted : key.plain),
                            replacementRange: NSRange(location: NSNotFound, length: 0))
        return true
    }

    /// Input methods only see events backed by a CGEvent. A plain NSEvent would edit an unfinished pinyin
    /// composition behind the input method's back and leave stale candidates.
    private static func inputMethodEvent(keyCode: UInt16, mods: UInt8) -> NSEvent? {
        guard let event = CGEvent(keyboardEventSource: CGEventSource(stateID: .hidSystemState),
                                  virtualKey: keyCode, keyDown: true) else { return nil }
        if mods & OPDHidMod.opt != 0 { event.flags.insert(.maskAlternate) }
        if mods & OPDHidMod.shift != 0 { event.flags.insert(.maskShift) }
        return NSEvent(cgEvent: event)
    }

    private static func plainEvent(_ key: EditingKey, mods: UInt8, window: NSWindow?) -> NSEvent? {
        var flags: NSEvent.ModifierFlags = key.isFunctionKey ? [.function, .numericPad] : []
        if mods & OPDHidMod.opt != 0 { flags.insert(.option) }
        if mods & OPDHidMod.shift != 0 { flags.insert(.shift) }
        let characters = String(key.character)
        return NSEvent.keyEvent(
            with: .keyDown, location: .zero, modifierFlags: flags,
            timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window?.windowNumber ?? 0,
            context: nil, characters: characters, charactersIgnoringModifiers: characters,
            isARepeat: false, keyCode: key.keyCode)
    }

    private struct EditingKey {
        let keyCode: UInt16
        let character: Character
        var isFunctionKey = true
    }

    private static func functionKey(_ code: UInt16, _ value: Int) -> EditingKey {
        EditingKey(keyCode: code, character: Character(UnicodeScalar(UInt16(value)) ?? "\0"))
    }

    /// HID usage to macOS virtual key code.
    private static let editingKeys: [UInt8: EditingKey] = [
        OPDHidKey.backspace: EditingKey(keyCode: 51, character: "\u{7F}", isFunctionKey: false),
        OPDHidKey.forwardDelete: functionKey(117, NSDeleteFunctionKey),
        0x4F: functionKey(124, NSRightArrowFunctionKey),
        0x50: functionKey(123, NSLeftArrowFunctionKey),
        0x51: functionKey(125, NSDownArrowFunctionKey),
        0x52: functionKey(126, NSUpArrowFunctionKey),
    ]

    private struct CharacterKey {
        let keyCode: UInt16
        let plain: Character
        let shifted: Character
    }

    /// HID usages 0x04...0x38 on a US layout, the layout the keyboard panel draws.
    private static let characterKeys: [UInt8: CharacterKey] = {
        var keys: [UInt8: CharacterKey] = [:]
        func add(_ first: UInt8, _ plain: String, _ shifted: String, _ keyCodes: [UInt16]) {
            for (offset, item) in zip(zip(plain, shifted), keyCodes).enumerated() {
                keys[first + UInt8(offset)] = CharacterKey(keyCode: item.1, plain: item.0.0, shifted: item.0.1)
            }
        }
        add(0x04, "abcdefghijklmnopqrstuvwxyz", "ABCDEFGHIJKLMNOPQRSTUVWXYZ",
            [0, 11, 8, 2, 14, 3, 5, 4, 34, 38, 40, 37, 46, 45, 31, 35, 12, 15, 1, 17, 32, 9, 13, 7, 16, 6])
        add(0x1E, "1234567890", "!@#$%^&*()", [18, 19, 20, 21, 23, 22, 26, 28, 25, 29])
        add(0x2C, " -=[]\\", " _+{}|", [49, 27, 24, 33, 30, 42])
        add(0x33, ";'`,./", ":\"~<>?", [41, 39, 50, 43, 47, 44])
        return keys
    }()

    private static func sendEditAction(usage: UInt8, to textView: NSTextView) -> Bool {
        switch usage {
        case OPDHidKey.a: textView.selectAll(nil)
        case OPDHidKey.c: textView.copy(nil)
        case OPDHidKey.v: textView.paste(nil)
        case OPDHidKey.x: textView.cut(nil)
        case OPDHidKey.z: textView.undoManager?.undo()
        default: return false
        }
        return true
    }
}
