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

    static func main() {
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
        print("PASS: media_output_swift_test")
    }
}
