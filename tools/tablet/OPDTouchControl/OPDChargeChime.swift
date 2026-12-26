// SPDX-License-Identifier: BSD-2-Clause-Patent
// The sound of a charger being plugged in. macOS has PowerChime for it, which asks a Mac's SMC and ends at once on this
// tablet. The control center waits for the same notification (no polling) and plays the same file from the system, in
// the user's session and on the login window. The switch is kept by opd-unlockd (power_prefs.json, chargeChime).

import AudioToolbox
import Foundation
import IOKit.ps
import notify
import SystemConfiguration

final class OPDChargeChime {
    private static let soundPath = "/System/Library/CoreServices/PowerChime.app/Contents/Resources/connect_power.aif"
    private let queue = DispatchQueue(label: "org.unixnu.opd-touch-ui.charge-chime", qos: .utility)
    private var sound: SystemSoundID = 0
    private var token: Int32 = 0
    private var wasAC = -1

    func start() {
        queue.async { [self] in
            let url = URL(fileURLWithPath: Self.soundPath) as CFURL
            guard sound == 0, AudioServicesCreateSystemSoundID(url, &sound) == noErr else { return }
            wasAC = Self.onAC()
            _ = notify_register_dispatch(kIOPSNotifyPowerSource, &token, queue) { [weak self] _ in self?.changed() }
        }
    }

    private func changed() {
        let ac = Self.onAC()
        guard ac >= 0 else { return }
        defer { wasAC = ac }
        guard opdShouldChime(wasAC: wasAC, isAC: ac, onScreen: Self.sessionOnScreen()) else { return }
        guard opdChargeChimeOn(OPDUnlockDaemonClient.send(["cmd": "status"], timeout: 1)) else { return }
        AudioServicesPlaySystemSound(sound)
    }

    private static func onAC() -> Int {
        guard let info = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
              let type = IOPSGetProvidingPowerSourceType(info)?.takeUnretainedValue() else { return -1 }
        return (type as String) == kIOPMACPowerKey ? 1 : 0
    }

    /// The user on the console is this process's user; nobody (uid 0) is the login window's.
    private static func sessionOnScreen() -> Bool {
        var uid: uid_t = 0
        if SCDynamicStoreCopyConsoleUser(nil, &uid, nil) == nil { uid = 0 }
        return uid == geteuid() || (uid == 0 && geteuid() < 500)
    }
}
