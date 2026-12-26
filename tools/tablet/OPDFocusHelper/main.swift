// SPDX-License-Identifier: BSD-2-Clause-Patent
// Palette input method that tells OPDKeyboard when a text session begins and ends. It asks for no
// events, reads no text and shows no window.

import Cocoa
import InputMethodKit

@objc(OPDFocusHelperController)
final class OPDFocusHelperController: IMKInputController {
    /// InputMethodKit calls the controllers on the main thread.
    private nonisolated(unsafe) static var tracker = OPDTextSession.Tracker()

    /// Between activateServer and deactivateServer.
    private var isActive = false

    override func activateServer(_ sender: Any!) {
        super.activateServer(sender)
        isActive = true
        let client = sender as? IMKTextInput
        // The client is still busy with the focus change it reports.
        DispatchQueue.main.async { [self] in
            guard isActive else { return }
            let length = client?.length() ?? Int(Int32.max)
            let attributes = client?.validAttributesForMarkedText() as? [String] ?? []
            guard OPDTextSession.takesText(length: length, markedTextAttributes: attributes) else { return }
            Self.tracker.began(self)
            OPDTextSession.post(.began)
        }
    }

    override func deactivateServer(_ sender: Any!) {
        isActive = false
        if Self.tracker.ended(self) { OPDTextSession.post(.ended) }
        super.deactivateServer(sender)
    }

    override func recognizedEvents(_ sender: Any!) -> Int { 0 }

    override func handle(_ event: NSEvent!, client sender: Any!) -> Bool { false }
}

let connectionName = Bundle.main.object(forInfoDictionaryKey: "InputMethodConnectionName") as? String
let server = IMKServer(name: connectionName, bundleIdentifier: Bundle.main.bundleIdentifier)

let app = NSApplication.shared
app.setActivationPolicy(.prohibited)
withExtendedLifetime(server) { app.run() }
