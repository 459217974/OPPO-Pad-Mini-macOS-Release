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
    private var reads = 0
    private var changes: [Bool] = []
    private var rejectNextAdd: Bool

    init(rejectNextAdd: Bool = false) { self.rejectNextAdd = rejectNextAdd }

    var history: [Bool] { lock.withLock { changes } }
    func select(_ next: OPDOutputKind) { lock.withLock { route = next } }
    var readCount: Int { lock.withLock { reads } }
    func read() -> OPDOutputKind {
        lock.withLock {
            reads += 1
            return route
        }
    }

    func register(_ add: Bool) -> OSStatus {
        lock.withLock {
            changes.append(add)
            if add && rejectNextAdd {
                rejectNextAdd = false
                return OSStatus(-1)
            }
            return noErr
        }
    }
}

extension MediaOutputTest {
    @MainActor static func checkMonitoring() async {
        func waitFor(_ attempts: Int = 200, _ condition: () -> Bool) async {
            for _ in 0..<attempts {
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

        // Both an explicit refresh and a second page can restore a failed listener.
        for openAnotherPage in [false, true] {
            let transient = OutputFixture(rejectNextAdd: true)
            let recoverable = OPDOutputListener { add, _ in transient.register(add) }
            func makePage() -> OPDOutputStore {
                OPDOutputStore(listener: recoverable, snapshot: { transient.read() })
            }
            let page = makePage(), peer = makePage()
            page.setMonitoring(true)
            await waitFor { page.kind == .builtIn }
            precondition(transient.history == [true])
            transient.select(.usb)
            if openAnotherPage { peer.setMonitoring(true) } else { page.refresh() }
            await waitFor { page.kind == .usb && transient.history == [true, true] }
            transient.select(.bluetooth)
            recoverable.notify()
            await waitFor { page.kind == .bluetooth && (!openAnotherPage || peer.kind == .bluetooth) }
            peer.setMonitoring(false)
            page.setMonitoring(false)
            await waitFor { transient.history == [true, true, false] }
        }

        // A late USB result must neither replace a newer route nor keep retrying.
        enum Recovery { case switched, stalledAgain, reopened }
        for action in [Recovery.switched, .stalledAgain, .reopened] {
            let stalled = OutputFixture()
            let source = OPDOutputListener { add, _ in stalled.register(add) }
            let started = DispatchSemaphore(value: 0), resume = DispatchSemaphore(value: 0)
            let visible = OPDOutputStore(listener: source, snapshot: {
                let route = stalled.read()
                if route == .usb {
                    started.signal()
                    precondition(resume.wait(timeout: .now() + 5) == .success)
                }
                return route
            })
            visible.setMonitoring(true)
            await waitFor { visible.kind == .builtIn }
            stalled.select(.usb)
            source.notify()
            await waitFor { started.wait(timeout: .now()) == .success }
            await waitFor(500) { visible.kind == .unavailable }
            if action == .switched { stalled.select(.bluetooth) }
            resume.signal()

            if action != .switched {
                await waitFor { started.wait(timeout: .now()) == .success }
                if action == .reopened {
                    visible.setMonitoring(false)
                    visible.setMonitoring(true)
                    await waitFor { stalled.history == [true, false, true] }
                } else {
                    await waitFor(500) { visible.kind == .unavailable }
                }
                stalled.select(.bluetooth)
                resume.signal()
            }
            if action == .stalledAgain {
                try? await Task.sleep(nanoseconds: 250_000_000)
                precondition(visible.kind == .unavailable && stalled.readCount == 3)
                visible.refresh()
            }
            await waitFor { visible.kind == .bluetooth }
            precondition(stalled.readCount == (action == .switched ? 3 : 4))
            visible.setMonitoring(false)
            let registrations = action == .reopened ? [true, false, true, false] : [true, false]
            await waitFor { stalled.history == registrations }
        }
    }
}
