// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import CoreAudio
import SwiftUI

enum OPDOutputKind: Sendable {
    case checking, unavailable, builtIn, usb, display, external, bluetooth, remote, virtual, other

    var title: String {
        switch self {
        case .checking:    return OPDL10n.s(en: "Checking…", zh: "正在读取…")
        case .unavailable: return OPDL10n.s(en: "Unavailable", zh: "暂时无法读取")
        case .builtIn:     return OPDL10n.s(en: "Built-in", zh: "内置")
        case .usb:         return "USB"
        case .display:     return OPDL10n.s(en: "Display audio", zh: "显示器音频")
        case .external:    return OPDL10n.s(en: "External", zh: "外接")
        case .bluetooth:   return OPDL10n.s(en: "Bluetooth", zh: "蓝牙")
        case .remote:      return OPDL10n.s(en: "Network or remote", zh: "网络或远程")
        case .virtual:     return OPDL10n.s(en: "Virtual or aggregate", zh: "虚拟或聚合")
        case .other:       return OPDL10n.s(en: "Other or unknown", zh: "其他或未知")
        }
    }

    static func classify(_ transport: UInt32) -> Self {
        switch transport {
        case kAudioDeviceTransportTypeBuiltIn: return .builtIn
        case kAudioDeviceTransportTypeBluetooth, kAudioDeviceTransportTypeBluetoothLE: return .bluetooth
        case kAudioDeviceTransportTypeUSB: return .usb
        case kAudioDeviceTransportTypeHDMI, kAudioDeviceTransportTypeDisplayPort: return .display
        case kAudioDeviceTransportTypeFireWire, kAudioDeviceTransportTypeThunderbolt: return .external
        case kAudioDeviceTransportTypeVirtual, kAudioDeviceTransportTypeAggregate: return .virtual
        case kAudioDeviceTransportTypeAirPlay, kAudioDeviceTransportTypeAVB,
             kAudioDeviceTransportTypeRemoteScreen, kAudioDeviceTransportTypeRemoteStreaming: return .remote
        default: return .other
        }
    }

    private static func readProperty(_ object: AudioObjectID,
                                     _ selector: AudioObjectPropertySelector) -> UInt32? {
        var address = AudioObjectPropertyAddress(mSelector: selector,
                                                 mScope: kAudioObjectPropertyScopeGlobal,
                                                 mElement: kAudioObjectPropertyElementMain)
        var value: UInt32 = 0
        var size = UInt32(MemoryLayout.size(ofValue: value))
        guard AudioObjectGetPropertyData(object, &address, 0, nil, &size, &value) == noErr,
              size == MemoryLayout.size(ofValue: value) else { return nil }
        return value
    }

    // A hot plug can change the default device between the two property reads.
    static func snapshot(read: (AudioObjectID, AudioObjectPropertySelector) -> UInt32? = readProperty) -> Self {
        func current() -> UInt32? {
            read(AudioObjectID(kAudioObjectSystemObject), kAudioHardwarePropertyDefaultOutputDevice)
        }
        for _ in 0..<2 {
            guard let id = current(), id != kAudioObjectUnknown else { return .unavailable }
            let transport = read(id, kAudioDevicePropertyTransportType)
            if current() == id { return transport.map(classify) ?? .unavailable }
        }
        return .unavailable
    }
}

// The HAL matches the same C function and client data on removal. One listener
// serves the visible pages. Only the serial queue touches their callbacks.
final class OPDOutputListener: @unchecked Sendable {
    typealias Callback = @MainActor @Sendable () -> Void
    typealias Change = @Sendable (Bool, AudioObjectPropertyListenerProc) -> OSStatus
    static let shared = OPDOutputListener()
    private static let changed: AudioObjectPropertyListenerProc = { _, _, _, _ in
        OPDOutputListener.shared.notify()
        return noErr
    }

    private let queue = DispatchQueue(label: "org.unixnu.opd-touch-ui.media-output", qos: .utility)
    private let change: Change
    private var callbacks = [UUID: Callback]()
    private var installed = false

    init(change: @escaping Change = { adding, callback in
        var address = AudioObjectPropertyAddress(mSelector: kAudioHardwarePropertyDefaultOutputDevice,
                                                 mScope: kAudioObjectPropertyScopeGlobal,
                                                 mElement: kAudioObjectPropertyElementMain)
        let system = AudioObjectID(kAudioObjectSystemObject)
        return adding ? AudioObjectAddPropertyListener(system, &address, callback, nil)
                      : AudioObjectRemovePropertyListener(system, &address, callback, nil)
    }) {
        self.change = change
    }

    // Only the listener queue updates the registration. A successful add needs a fresh snapshot
    // for every active page, including those already open when registration failed.
    private func updateRegistration() -> Bool {
        let wanted = !callbacks.isEmpty
        guard wanted != installed, change(wanted, Self.changed) == noErr else { return false }
        installed = wanted
        return wanted
    }

    func observe(_ id: UUID, _ callback: Callback?) {
        queue.async { [self] in
            callbacks[id] = callback
            if updateRegistration() {
                notify()
            } else if let callback {
                DispatchQueue.main.async(execute: callback)
            }
        }
    }

    func retryRegistration() {
        queue.async { [self] in
            if !installed, updateRegistration() { notify() }
        }
    }

    func notify() {
        queue.async { [self] in
            for callback in callbacks.values {
                DispatchQueue.main.async(execute: callback)
            }
        }
    }
}

@MainActor
final class OPDOutputStore: ObservableObject {
    @Published private(set) var kind: OPDOutputKind = .unavailable
    private var serial = 0
    private var reading = false
    private var again = false
    private let observerID = UUID()
    private let listener: OPDOutputListener
    private let snapshot: @Sendable () -> OPDOutputKind
    private var observing = false
    private var session = 0

    init(listener: OPDOutputListener = .shared,
         snapshot: @escaping @Sendable () -> OPDOutputKind = { OPDOutputKind.snapshot() }) {
        self.listener = listener
        self.snapshot = snapshot
    }

    deinit { listener.observe(observerID, nil) }

    func setMonitoring(_ enabled: Bool) {
        guard enabled != observing else { return }
        observing = enabled
        session &+= 1
        guard enabled else {
            listener.observe(observerID, nil)
            again = false
            kind = .unavailable
            return
        }
        let active = session
        listener.observe(observerID) { [weak self] in
            guard let self, self.session == active else { return }
            self.readSnapshot()
        }
    }

    func refresh() {
        if observing { listener.retryRegistration() }
        readSnapshot()
    }

    // Allow at most one pending snapshot during output changes.
    private func readSnapshot(retryAfterTimeout: Bool = true) {
        guard !reading else { again = true; return }
        reading = true
        serial &+= 1
        let ticket = serial, active = session, read = snapshot
        kind = .checking
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let value = read()
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.reading = false
                if self.again {
                    self.again = false
                    self.readSnapshot()
                } else if self.session == active {
                    if self.kind == .checking {
                        self.kind = value
                    } else if self.observing, retryAfterTimeout, value != .unavailable {
                        // A late success can be stale. Read once more while the page is visible.
                        self.readSnapshot(retryAfterTimeout: false)
                    }
                }
            }
        }
        // A stalled HAL must not block the settings link or leave the view showing stale data.
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { [weak self] in
            guard let self, self.reading, self.serial == ticket, self.session == active else { return }
            self.kind = .unavailable
        }
    }
}

@available(macOS 26.0, *)
struct OPDOutputSection: View {
    @ObservedObject var output: OPDOutputStore
    @State private var failed = false

    var body: some View {
        Section(OPDL10n.s(en: "Sound Output", zh: "声音输出")) {
            LabeledContent(OPDL10n.s(en: "Default media output type", zh: "默认媒体输出类型"),
                           value: output.kind.title)
            HStack {
                Button(OPDL10n.s(en: "Open Sound Settings…", zh: "打开系统声效设置…")) {
                    let url = URL(string: "x-apple.systempreferences:com.apple.Sound-Settings.extension")
                    failed = !(url.map { NSWorkspace.shared.open($0) } ?? false)
                }
                Button(OPDL10n.s(en: "Refresh", zh: "刷新")) { output.refresh() }
            }
            .buttonStyle(.bordered)
            Text(failed ? OPDL10n.s(en: "Couldn’t open Sound. Go to System Settings → Sound → Output.",
                                    zh: "未能打开声效设置。请手动前往“系统设置”→“声效”→“输出”。")
                        : OPDL10n.s(en: "Choose a device in System Settings → Sound → Output. If the type does not update, click Refresh.",
                                    zh: "在“系统设置”→“声效”→“输出”中选择设备。若类型未更新，点“刷新”。"))
                .font(.caption)
                .foregroundStyle(failed ? Color.red : Color.secondary)
        }
    }
}
