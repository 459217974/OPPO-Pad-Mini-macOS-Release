// SPDX-License-Identifier: BSD-2-Clause-Patent
// Text sessions reported by OPDFocusHelper, a palette input method that macOS activates together with
// the text input of the focused app. The report only says that a session began or ended. It needs no
// permission, and it is used only while Accessibility is not granted.

import Foundation

enum OPDTextSession {
    static let notification = Notification.Name("org.unixnu.opdkbd.TextSession")
    static let helperBundleID = "org.unixnu.inputmethod.OPDFocus"
    static let helperURL = URL(fileURLWithPath: "/Library/Input Methods/OPDFocusHelper.app")

    enum Event: String {
        case began, ended
    }

    struct State {
        var autoPopup: Bool
        var signalEnabled: Bool
        /// Accessibility reports the focused field itself and knows whether it can be edited.
        var accessibilityTrusted: Bool
        /// A connected hardware keyboard keeps the keyboard down.
        var isSilenced: Bool
        /// The user put the keyboard away and has not touched anything else since.
        var isDismissed: Bool
    }

    enum Action {
        case none, show, hide
    }

    /// Whether the client of an input method has a text field in the focus. Without one InputMethodKit reports a
    /// length of INT_MAX. The Finder's icons take text too, to select a file by its name, and ask for the floating
    /// input window. The test comes from userland/osk/TouchKeyboard.m of onepluspad-2pro-macos
    /// (BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors).
    static func takesText(length: Int, markedTextAttributes: [String]) -> Bool {
        length != Int(Int32.max) && !markedTextAttributes.contains("__NSUsesFloatingInputWindow")
    }

    static func action(for event: Event, in state: State) -> Action {
        guard state.autoPopup, state.signalEnabled, !state.accessibilityTrusted, !state.isSilenced else {
            return .none
        }
        switch event {
        case .began: return state.isDismissed ? .none : .show
        case .ended: return .hide
        }
    }

    /// Tells which end counts. The sessions of two apps belong to different processes, so the end of the
    /// old one can arrive after the start of the new one.
    struct Tracker {
        private var active: ObjectIdentifier?

        mutating func began(_ controller: AnyObject) {
            active = ObjectIdentifier(controller)
        }

        /// False when another session has begun since.
        mutating func ended(_ controller: AnyObject) -> Bool {
            guard active == ObjectIdentifier(controller) else { return false }
            active = nil
            return true
        }
    }

    enum HideStep {
        case hide, wait, keep
    }

    /// The end of a session is reported once, so a hide that comes too early is put off, not dropped.
    /// Secure input can stay on for long, for example in the password field the user went to.
    static func hideStep(isTyping: Bool, isSecureInput: Bool, waited: TimeInterval) -> HideStep {
        if isSecureInput { return waited < 2 ? .wait : .keep }
        return isTyping ? .wait : .hide
    }

    static func post(_ event: Event) {
        DistributedNotificationCenter.default().postNotificationName(
            notification, object: event.rawValue, userInfo: nil, deliverImmediately: true)
    }
}
