// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS Carbon Text Input Source (TIS) manager for OPD2515 Virtual Keyboard.
// Zero polling: strictly driven by kTISNotifySelectedKeyboardInputSourceChanged,
// kTISNotifyEnabledKeyboardInputSourcesChanged, and global flagsChanged events.

import AppKit
import Carbon
import Combine
import Foundation
import IOKit.hidsystem

@MainActor
final class OPDInputSourceManager: ObservableObject {
    @Published private(set) var sources: [OPDInputSourceItem] = []
    @Published private(set) var currentSourceID: String = ""
    @Published private(set) var currentSourceName: String = "ABC"
    @Published private(set) var isChineseActive: Bool = false
    @Published private(set) var isCapsLockOn: Bool = false

    var onChange: (() -> Void)?

    private var flagsMonitor: Any?
    private var dncObservers: [NSObjectProtocol] = []
    private var globeHopGeneration: UInt64 = 0

    init() {
        refresh()
    }

    func start() {
        refresh()
        let dnc = DistributedNotificationCenter.default()
        let names = [
            Notification.Name(kTISNotifySelectedKeyboardInputSourceChanged as String),
            Notification.Name(kTISNotifyEnabledKeyboardInputSourcesChanged as String),
        ]
        for name in names {
            let obs = dnc.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor [weak self] in
                    self?.refresh()
                }
            }
            dncObservers.append(obs)
        }
        flagsMonitor = NSEvent.addGlobalMonitorForEvents(matching: .flagsChanged) { [weak self] ev in
            let caps = ev.modifierFlags.contains(.capsLock)
            Task { @MainActor [weak self] in
                guard let self, self.isCapsLockOn != caps else { return }
                self.isCapsLockOn = caps
                self.onChange?()
            }
        }
    }

    func stop() {
        let dnc = DistributedNotificationCenter.default()
        for obs in dncObservers { dnc.removeObserver(obs) }
        dncObservers.removeAll()
        if let m = flagsMonitor {
            NSEvent.removeMonitor(m)
            flagsMonitor = nil
        }
    }

    var isSecureEventInputEnabled: Bool {
        IsSecureEventInputEnabled()
    }

    // The login window can stall while polling the event source. Query only its lock indicator.
    private static func capsLockIndicator() -> Bool? {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOHIDSystem"))
        guard service != 0 else { return nil }
        defer { IOObjectRelease(service) }
        var connection: io_connect_t = 0
        guard IOServiceOpen(service, mach_task_self_, UInt32(kIOHIDParamConnectType), &connection) == KERN_SUCCESS else {
            return nil
        }
        defer { IOServiceClose(connection) }
        var locked = false
        guard IOHIDGetModifierLockState(connection, Int32(kIOHIDCapsLockState), &locked) == KERN_SUCCESS else {
            return nil
        }
        return locked
    }

    @discardableResult
    func refreshCapsLock() -> Bool {
        let caps = OPDKeyboardRemote.capsLockState(
            uid: geteuid(), cached: isCapsLockOn,
            readIndicator: { Self.capsLockIndicator() },
            readDesktop: { CGEventSource.flagsState(.hidSystemState).contains(.maskAlphaShift) }
        )
        if isCapsLockOn != caps { isCapsLockOn = caps }
        return caps
    }

    func refresh() {
        let curRef = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue()
        let curID = curRef.flatMap { stringProperty($0, key: kTISPropertyInputSourceID) } ?? ""

        let filter: [CFString: Any] = [
            kTISPropertyInputSourceCategory: kTISCategoryKeyboardInputSource as Any,
            kTISPropertyInputSourceIsEnabled: kCFBooleanTrue as Any,
            kTISPropertyInputSourceIsSelectCapable: kCFBooleanTrue as Any,
        ]
        var list: [OPDInputSourceItem] = []
        if let rawList = TISCreateInputSourceList(filter as CFDictionary, false)?.takeRetainedValue() as? [TISInputSource] {
            for src in rawList {
                guard let sid = stringProperty(src, key: kTISPropertyInputSourceID) else { continue }
                let fullName = stringProperty(src, key: kTISPropertyLocalizedName) ?? sid
                let isZh = isChineseSource(id: sid, src: src)
                let item = OPDInputSourceItem(
                    id: sid,
                    localizedName: fullName,
                    shortName: OPDInputSourcePolicy.shortName(id: sid, localizedName: fullName, isChinese: isZh),
                    isChinese: isZh,
                    isSelected: sid == curID
                )
                list.append(item)
            }
        }

        sources = OPDInputSourcePolicy.offeredSources(list)
        currentSourceID = curID
        if let active = sources.first(where: { $0.isSelected }) {
            currentSourceName = active.shortName
            isChineseActive = active.isChinese
        } else if let curRef {
            let fullName = stringProperty(curRef, key: kTISPropertyLocalizedName) ?? "ABC"
            let isZh = isChineseSource(id: curID, src: curRef)
            currentSourceName = OPDInputSourcePolicy.shortName(id: curID, localizedName: fullName, isChinese: isZh)
            isChineseActive = isZh
        }

        refreshCapsLock()
        onChange?()
    }

    /// Reaches a chosen source with Globe presses, so that the frontmost app activates its input
    /// method; selects it through TIS only when a full round did not land on it.
    func switchViaGlobeTo(targetID: String, hidGlobe: @escaping () -> Void) {
        globeHopGeneration &+= 1
        let gen = globeHopGeneration
        stepGlobeHop(targetID: targetID, remainingHops: OPDInputSourcePolicy.globeHopLimit(sourceCount: sources.count), gen: gen, hidGlobe: hidGlobe)
    }

    private func stepGlobeHop(targetID: String, remainingHops: Int, gen: UInt64, hidGlobe: @escaping () -> Void) {
        guard globeHopGeneration == gen else { return }
        if remainingHops <= 0 {
            _ = selectInputSource(id: targetID)
            return
        }
        hidGlobe()
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.30) { [weak self] in
            guard let self, self.globeHopGeneration == gen else { return }
            let curRef = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue()
            let curID = curRef.flatMap { self.stringProperty($0, key: kTISPropertyInputSourceID) } ?? ""
            if curID == targetID {
                self.refresh()
                return
            }
            self.stepGlobeHop(targetID: targetID, remainingHops: remainingHops - 1, gen: gen, hidGlobe: hidGlobe)
        }
    }

    /// Stops a walk started by `switchViaGlobeTo`, so that it cannot override a newer choice.
    func cancelGlobeWalk() {
        globeHopGeneration &+= 1
    }

    @discardableResult
    func selectInputSource(id targetID: String) -> Bool {
        cancelGlobeWalk()
        let filter: [CFString: Any] = [
            kTISPropertyInputSourceID: targetID,
        ]
        guard let rawList = TISCreateInputSourceList(filter as CFDictionary, false)?.takeRetainedValue() as? [TISInputSource],
              let target = rawList.first else {
            return false
        }
        let status = TISSelectInputSource(target)
        if status == noErr {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.04) { [weak self] in
                self?.refresh()
            }
            return true
        }
        return false
    }

    private func stringProperty(_ src: TISInputSource, key: CFString) -> String? {
        guard let ptr = TISGetInputSourceProperty(src, key) else { return nil }
        return Unmanaged<CFString>.fromOpaque(ptr).takeUnretainedValue() as String
    }

    private func isChineseSource(id: String, src: TISInputSource) -> Bool {
        var languages: [String] = []
        if let ptr = TISGetInputSourceProperty(src, kTISPropertyInputSourceLanguages) {
            languages = Unmanaged<CFArray>.fromOpaque(ptr).takeUnretainedValue() as? [String] ?? []
        }
        return OPDInputSourcePolicy.isChinese(id: id, languages: languages)
    }
}
