// SPDX-License-Identifier: BSD-2-Clause-Patent
// Messages between the keyboard and the OPDTouchControl settings page. Commands travel to the
// keyboard as short strings; the keyboard answers with its visible state and settings as JSON.

import CoreGraphics
import Foundation

enum OPDKeyboardRemote {
    static let commandNotification = Notification.Name("org.unixnu.opdkbd.Command")
    static let statusNotification = Notification.Name("org.unixnu.opdkbd.Status")
    /// The keyboard saw the native lock screen; OPDTouchControl decides whether OPDUnlock takes over.
    static let screenLockedNotification = Notification.Name("org.unixnu.opdkbd.ScreenLocked")

    static func post(_ name: Notification.Name, _ object: String? = nil) {
        DistributedNotificationCenter.default().postNotificationName(name, object: object, userInfo: nil, deliverImmediately: true)
    }

    static func toggleCommand(_ name: String, _ on: Bool) -> String {
        "\(name):\(on ? "on" : "off")"
    }

    private static let shortcutsPrefix = "shortcuts:"

    static func shortcutsCommand(_ ids: [String]) -> String {
        shortcutsPrefix + ids.joined(separator: ",")
    }

    static func shortcutIDs(from command: String) -> [String]? {
        guard command.hasPrefix(shortcutsPrefix) else { return nil }
        return command.dropFirst(shortcutsPrefix.count).split(separator: ",").map(String.init)
    }

    /// Any process in the session can post commands, so none may steer the keyboard while a
    /// password is being typed for login or unlock.
    static func acceptsCommands(isLoginWindow: Bool, isScreenLocked: Bool, isLockScreenKeyboard: Bool) -> Bool {
        !isLoginWindow && !isScreenLocked && !isLockScreenKeyboard
    }

    /// True for the login window's own processes, which run as a system user.
    static func isLoginWindowUser(_ uid: uid_t) -> Bool {
        uid < 500
    }

    static func isScreenLocked(_ session: [String: Any]?) -> Bool {
        (session?["CGSSessionScreenIsLocked"] as? NSNumber)?.boolValue ?? false
    }

    static func isOnConsole(_ session: [String: Any]?) -> Bool {
        (session?["kCGSSessionOnConsoleKey"] as? NSNumber)?.boolValue ?? true
    }

    static var currentSession: [String: Any]? {
        CGSessionCopyCurrentDictionary() as? [String: Any]
    }
}

struct OPDKeyboardStatus: Codable, Equatable {
    struct Frame: Codable, Equatable {
        var x, y, w, h: Double

        init(_ r: CGRect) {
            x = r.origin.x
            y = r.origin.y
            w = r.width
            h = r.height
        }

        var rect: CGRect { CGRect(x: x, y: y, width: w, height: h) }
    }

    var isVisible: Bool
    /// Every on-screen window of the keyboard, in AppKit screen coordinates.
    var frames: [Frame]
    var isAccessibilityTrusted: Bool

    var presentationMode: Int
    var landscapeLayoutStyle: Int
    var themeMode: Int
    var showEdgeCapsule: Bool
    var autoPopupEnabled: Bool
    var doubleTapToShowEnabled: Bool
    var silenceOnExternalKeyboard: Bool
    var keySoundEnabled: Bool
    var dynamicHitBiasEnabled: Bool
    var keyFlickEnabled: Bool
    var longPressVariantsEnabled: Bool
    var spaceCursorEnabled: Bool
    /// The optional settings are missing in the reports of a keyboard that does not have them.
    var slideToChangeKeyEnabled: Bool?
    var backspaceSwipeEnabled: Bool?
    var textSessionSignalEnabled: Bool?
    var windowAvoidanceEnabled: Bool?
    var customShortcuts: [String]
    /// This keyboard has neither feature. An OPDTouchControl that has the two switches rejects a report
    /// without them, and the two apps are installed separately.
    var quickTypeEnabled: Bool? = false
    var quickPathEnabled: Bool? = false

    func encoded() -> String? {
        guard let data = try? JSONEncoder().encode(self) else { return nil }
        return String(data: data, encoding: .utf8)
    }

    static func decode(_ text: String?) -> OPDKeyboardStatus? {
        guard let data = text?.data(using: .utf8) else { return nil }
        return try? JSONDecoder().decode(Self.self, from: data)
    }
}

/// Copies the keyboard settings of OPDTouchControl on the first launch of the standalone app.
enum OPDKeyboardSettingsImport {
    static let sourceDomain = "org.unixnu.OPDTouchControl"
    static let doneKey = "KbdSettingsImported"
    /// Session state of the process that wrote it, not a setting.
    private static let excluded: Set<String> = ["KbdLockScreenRestoreTrackpadMode", doneKey]

    static func settings(in source: [String: Any]) -> [String: Any] {
        source.filter { $0.key.hasPrefix("Kbd") && !excluded.contains($0.key) }
    }

    static func runIfNeeded(defaults: UserDefaults = .standard) {
        guard !defaults.bool(forKey: doneKey) else { return }
        let source = defaults.persistentDomain(forName: sourceDomain) ?? [:]
        for (key, value) in settings(in: source) where defaults.object(forKey: key) == nil {
            defaults.set(value, forKey: key)
        }
        defaults.set(true, forKey: doneKey)
    }
}
