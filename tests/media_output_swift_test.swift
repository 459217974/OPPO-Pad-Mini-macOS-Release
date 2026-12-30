// SPDX-License-Identifier: BSD-2-Clause-Patent
// Deterministic HAL property sequences without a running audio service.
import CoreAudio
import Foundation

@main
struct MediaOutputTest {
    typealias Reply = (object: UInt32, selector: UInt32, result: UInt32?)

    static func fourCC(_ code: String) -> UInt32 {
        precondition(code.utf8.count == 4)
        return code.utf8.reduce(0) { ($0 << 8) | UInt32($1) }
    }

    static func device(_ id: UInt32?) -> Reply {
        (AudioObjectID(kAudioObjectSystemObject), kAudioHardwarePropertyDefaultOutputDevice, id)
    }

    static func transport(_ id: UInt32, _ code: String?) -> Reply {
        (id, kAudioDevicePropertyTransportType, code.map(fourCC))
    }

    static func expect(_ expected: OPDOutputKind, _ replies: [Reply], line: UInt = #line) {
        var pending = replies[...]
        let result = OPDOutputKind.snapshot { object, selector in
            guard let reply = pending.popFirst() else { fatalError("Unexpected read at test line \(line)") }
            precondition(reply.object == object && reply.selector == selector, "Wrong read at test line \(line)")
            return reply.result
        }
        precondition(pending.isEmpty && result == expected, "Unexpected route at test line \(line)")
    }

    @MainActor static func main() async {
        let fixtures: [(String, OPDOutputKind)] = [
            ("bltn", .builtIn), ("usb ", .usb), ("blue", .bluetooth), ("blea", .bluetooth),
            ("hdmi", .display), ("dprt", .display), ("1394", .external), ("thun", .external),
            ("virt", .virtual), ("grup", .virtual), ("airp", .remote), ("eavb", .remote),
            ("rscr", .remote), ("rstr", .remote), ("pci ", .other), ("ccwd", .other),
            ("ccwl", .other), ("????", .other)
        ]
        for (code, kind) in fixtures {
            expect(kind, [device(17), transport(17, code), device(17)])
        }
        expect(.other, [device(17), (17, kAudioDevicePropertyTransportType, 0), device(17)])
        expect(.unavailable, [device(nil)])
        expect(.unavailable, [device(0)])
        expect(.unavailable, [device(17), transport(17, nil), device(17)])
        expect(.unavailable, [device(17), transport(17, "bltn"), device(nil), device(nil)])
        expect(.usb, [device(17), transport(17, "bltn"), device(92),
                      device(92), transport(92, "usb "), device(92)])
        expect(.bluetooth, [device(17), transport(17, nil), device(0),
                            device(54), transport(54, "blue"), device(54)])
        expect(.unavailable, [device(17), transport(17, "bltn"), device(54),
                              device(54), transport(54, "blue"), device(17)])
        await checkMonitoring()
        print("PASS: media_output_swift_test")
    }
}

private final class OutputFixture: @unchecked Sendable {
    private let lock = NSLock()
    private var route: OPDOutputKind = .builtIn
    private var changes: [Bool] = []

    var history: [Bool] { lock.withLock { changes } }
    func select(_ next: OPDOutputKind) { lock.withLock { route = next } }
    func read() -> OPDOutputKind { lock.withLock { route } }

    func register(_ add: Bool) -> OSStatus {
        lock.withLock { changes.append(add) }
        return noErr
    }
}

extension MediaOutputTest {
    @MainActor static func checkMonitoring() async {
        func waitFor(_ condition: () -> Bool) async {
            for _ in 0..<200 {
                if condition() { return }
                try? await Task.sleep(nanoseconds: 5_000_000)
            }
            preconditionFailure("Default media output did not follow the active page")
        }
        let fixture = OutputFixture()
        let listener = OPDOutputListener { add, _ in fixture.register(add) }
        let first = OPDOutputStore(listener: listener, snapshot: { fixture.read() })
        var second: OPDOutputStore? = OPDOutputStore(listener: listener, snapshot: { fixture.read() })
        first.setMonitoring(true)
        first.setMonitoring(true)
        second?.setMonitoring(true)
        await waitFor { first.kind == .builtIn && second?.kind == .builtIn }
        fixture.select(.bluetooth)
        listener.notify()
        await waitFor { first.kind == .bluetooth && second?.kind == .bluetooth }
        first.setMonitoring(false)
        first.setMonitoring(false)
        fixture.select(.builtIn)
        listener.notify()
        await waitFor { second?.kind == .builtIn }
        precondition(fixture.history == [true] && first.kind == .unavailable)
        let released = { [weak second] in second == nil }
        second = nil
        await waitFor { released() && fixture.history == [true, false] }
        first.setMonitoring(true)
        await waitFor { first.kind == .builtIn }
        first.setMonitoring(false)
        await waitFor { fixture.history == [true, false, true, false] }
    }
}
