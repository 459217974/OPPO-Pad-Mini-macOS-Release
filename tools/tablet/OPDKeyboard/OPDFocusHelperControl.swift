// SPDX-License-Identifier: BSD-2-Clause-Patent
// Turns OPDFocusHelper on and off as an input source. A palette is selected next to the current
// keyboard input source, so the user's input method stays as it is.

import Carbon
import Foundation

@MainActor
enum OPDFocusHelperControl {
    static var isInstalled: Bool {
        FileManager.default.fileExists(atPath: OPDTextSession.helperURL.path)
    }

    /// Returns false when macOS did not accept the change.
    @discardableResult
    static func setActive(_ active: Bool) -> Bool {
        if active {
            guard isInstalled else { return false }
            if source() == nil {
                let err = TISRegisterInputSource(OPDTextSession.helperURL as CFURL)
                guard err == noErr else {
                    opdKbdPerfLog("[kbd-focus] helper not registered: \(err)")
                    return false
                }
            }
        }
        guard let source = source() else { return !active }
        if active {
            let enabled = TISEnableInputSource(source)
            let selected = TISSelectInputSource(source)
            opdKbdPerfLog("[kbd-focus] helper on: enable=\(enabled) select=\(selected)")
            return enabled == noErr && selected == noErr
        }
        let deselected = TISDeselectInputSource(source)
        let disabled = TISDisableInputSource(source)
        opdKbdPerfLog("[kbd-focus] helper off: deselect=\(deselected) disable=\(disabled)")
        return disabled == noErr
    }

    private static func source() -> TISInputSource? {
        let filter = [kTISPropertyInputSourceID as String: OPDTextSession.helperBundleID] as CFDictionary
        return (TISCreateInputSourceList(filter, true)?.takeRetainedValue() as? [TISInputSource])?.first
    }
}
