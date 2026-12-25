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
        /// The login window and the lock screen: OPDLockScreenCoordinator decides there.
        var isLockScreen: Bool
        /// A connected hardware keyboard keeps the keyboard down.
        var isSilenced: Bool
        /// The user put the keyboard away and has not touched anything else since.
        var isDismissed: Bool
    }

    enum Action {
        case none, show, hide
    }

    static func action(for event: Event, in state: State) -> Action {
        guard state.autoPopup, state.signalEnabled, !state.accessibilityTrusted, !state.isLockScreen, !state.isSilenced else {
            return .none
        }
        switch event {
        case .began: return state.isDismissed ? .none : .show
        case .ended: return .hide
        }
    }

    static func post(_ event: Event) {
        DistributedNotificationCenter.default().postNotificationName(
            notification, object: event.rawValue, userInfo: nil, deliverImmediately: true)
    }
}
