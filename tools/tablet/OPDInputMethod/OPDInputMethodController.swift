// SPDX-License-Identifier: BSD-2-Clause-Patent
// InputMethodKit controller for OPDInputMethod.app (librime + rime-ice). It takes keys from any keyboard
// and shows its candidates in the standard IMKCandidates window at the text caret.

import Cocoa
import InputMethodKit

@MainActor
final class OPDRimeRuntime {
    static let shared = OPDRimeRuntime()

    let bridge: OPDRimeBridge
    var candidatesPanel: IMKCandidates?
    private(set) var currentState: OPDRimeState = OPDRimeState()

    private init() {
        let bundle = Bundle.main
        let sharedDir = bundle.sharedSupportPath ?? (bundle.bundlePath + "/Contents/SharedSupport")
        let home = FileManager.default.homeDirectoryForCurrentUser.path
        let userDir = home + "/Library/RimeOPD"
        let logDir = "/tmp/opd-rime-logs"

        // Seed default.custom.yaml on first launch if user hasn't customized it
        let fm = FileManager.default
        try? fm.createDirectory(atPath: userDir, withIntermediateDirectories: true)
        let userCustom = userDir + "/default.custom.yaml"
        let bundledCustom = sharedDir + "/default.custom.yaml"
        if !fm.fileExists(atPath: userCustom), fm.fileExists(atPath: bundledCustom) {
            try? fm.copyItem(atPath: bundledCustom, toPath: userCustom)
        }

        // Copy pre-built rime-ice compiled binaries on first launch for instant cold start
        let bundledBuild = sharedDir + "/build"
        let userBuild = userDir + "/build"
        if !fm.fileExists(atPath: userBuild), fm.fileExists(atPath: bundledBuild) {
            try? fm.copyItem(atPath: bundledBuild, toPath: userBuild)
        }

        bridge = OPDRimeBridge(sharedDataDir: sharedDir, userDataDir: userDir, logDir: logDir)
        _ = bridge.start()
        _ = bridge.selectSchema("rime_ice")
    }

    func publishState(_ st: OPDRimeState) {
        currentState = st
        if st.isComposing && !st.candidates.isEmpty {
            candidatesPanel?.update()
            candidatesPanel?.show(kIMKLocateCandidatesBelowHint)
        } else {
            candidatesPanel?.hide()
        }
    }
}

// X11 KeySym constants expected by librime
private enum RimeKeySym {
    static let backSpace: Int32 = 0xff08
    static let tab: Int32       = 0xff09
    static let returnKey: Int32 = 0xff0d
    static let escape: Int32    = 0xff1b
    static let left: Int32      = 0xff51
    static let up: Int32        = 0xff52
    static let right: Int32     = 0xff53
    static let down: Int32      = 0xff54
    static let pageUp: Int32    = 0xff55
    static let pageDown: Int32  = 0xff56
    static let shiftMask: Int32 = 1 << 0
    static let ctrlMask: Int32  = 1 << 2
    static let altMask: Int32   = 1 << 3
}

@objc(OPDInputMethodController)
@MainActor
final class OPDInputMethodController: IMKInputController {
    override func deactivateServer(_ sender: Any!) {
        commitComposition(sender)
        OPDRimeRuntime.shared.candidatesPanel?.hide()
        super.deactivateServer(sender)
    }

    override func handle(_ event: NSEvent!, client sender: Any!) -> Bool {
        guard let event, event.type == .keyDown else { return false }
        let flags = event.modifierFlags
        // Let Command shortcuts pass straight through to macOS / host app
        if flags.contains(.command) { return false }
        if flags.contains(.control) || flags.contains(.option) { return false }

        let keySym: Int32
        switch event.keyCode {
        case 51:  keySym = RimeKeySym.backSpace
        case 48:  keySym = RimeKeySym.tab
        case 36, 76: keySym = RimeKeySym.returnKey
        case 53:  keySym = RimeKeySym.escape
        case 123: keySym = RimeKeySym.left
        case 126: keySym = RimeKeySym.up
        case 124: keySym = RimeKeySym.right
        case 125: keySym = RimeKeySym.down
        case 116: keySym = RimeKeySym.pageUp
        case 121: keySym = RimeKeySym.pageDown
        default:
            guard let chars = event.characters, let scalar = chars.unicodeScalars.first, scalar.value >= 0x20, scalar.value <= 0x7e else {
                return false
            }
            keySym = Int32(scalar.value)
        }

        var rimeMods: Int32 = 0
        if flags.contains(.shift) { rimeMods |= RimeKeySym.shiftMask }

        var outState: OPDRimeState?
        let handled = OPDRimeRuntime.shared.bridge.processKeyCode(keySym, modifiers: rimeMods, state: &outState)
        if let st = outState {
            applyState(st, client: sender)
        }
        return handled
    }

    override func candidates(_ sender: Any!) -> [Any]! {
        OPDRimeRuntime.shared.currentState.candidates
    }

    override func candidateSelected(_ candidateString: NSAttributedString!) {
        guard let text = candidateString?.string,
              let idx = OPDRimeRuntime.shared.currentState.candidates.firstIndex(of: text) else { return }
        selectCandidate(at: idx)
    }

    override func commitComposition(_ sender: Any!) {
        var outState: OPDRimeState?
        _ = OPDRimeRuntime.shared.bridge.commitComposition(&outState)
        if let st = outState {
            applyState(st, client: sender)
        }
    }

    private func selectCandidate(at index: Int) {
        var outState: OPDRimeState?
        _ = OPDRimeRuntime.shared.bridge.selectCandidate(onCurrentPage: UInt(index), state: &outState)
        if let st = outState {
            applyState(st, client: client())
        }
    }

    private func applyState(_ st: OPDRimeState, client sender: Any?) {
        if let c = (sender as? IMKTextInput) ?? client() {
            if let commit = st.commitText, !commit.isEmpty {
                c.insertText(commit, replacementRange: NSRange(location: NSNotFound, length: 0))
            }
            if st.isComposing {
                let attr = NSAttributedString(string: st.preedit, attributes: [
                    .underlineStyle: NSUnderlineStyle.single.rawValue,
                ])
                c.setMarkedText(attr, selectionRange: NSRange(location: st.preedit.utf16.count, length: 0), replacementRange: NSRange(location: NSNotFound, length: 0))
            } else {
                c.setMarkedText("", selectionRange: NSRange(location: 0, length: 0), replacementRange: NSRange(location: NSNotFound, length: 0))
            }
        }
        OPDRimeRuntime.shared.publishState(st)
    }
}
