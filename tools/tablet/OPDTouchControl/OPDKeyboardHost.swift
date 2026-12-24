// SPDX-License-Identifier: BSD-2-Clause-Patent
// Decides whether this app draws the virtual keyboard. The standalone OPDKeyboard app has
// priority; this app draws the keyboard whenever that one is not running.

import AppKit

extension OPDTouchBridge: OPDKeyboardHID {}

@available(macOS 26.0, *)
@MainActor
final class OPDKeyboardHost {
    private let keyboard: OPDKeyboardController
    private let lease: OPDKeyboardLease?
    private let startKeyboard: () -> Void
    private let stopKeyboard: () -> Void
    private let onScreenLocked: () -> Void
    private var observers: [NSObjectProtocol] = []

    /// This app draws the keyboard.
    private(set) var isDrawing = false

    /// Leaves the standalone app, which is already waiting for the lease, time to take it.
    private static let handoverDelay: TimeInterval = 1.0

    init(
        keyboard: OPDKeyboardController,
        startKeyboard: @escaping () -> Void,
        stopKeyboard: @escaping () -> Void,
        onScreenLocked: @escaping () -> Void
    ) {
        self.keyboard = keyboard
        self.startKeyboard = startKeyboard
        self.stopKeyboard = stopKeyboard
        self.onScreenLocked = onScreenLocked
        lease = OPDKeyboardLease.defaultPath().map(OPDKeyboardLease.init(path:))
    }

    func start() {
        observe(OPDKeyboardLease.yieldNotification) { host, _ in host.yield() }
        observe(OPDKeyboardRemote.statusNotification) { host, text in
            if let status = OPDKeyboardStatus.decode(text) { host.keyboard.applyMirroredStatus(status) }
        }
        observe(OPDKeyboardRemote.screenLockedNotification) { host, _ in
            // Anyone can post this, so the lock is confirmed here.
            guard !host.isDrawing, OPDKeyboardRemote.isScreenLocked(OPDKeyboardRemote.currentSession) else { return }
            host.onScreenLocked()
        }
        keyboard.startLongPressAssist()
        if lease?.tryAcquire() == .held {
            mirror()
            waitForLease()
        } else {
            draw()
        }
    }

    func stop() {
        for o in observers { DistributedNotificationCenter.default().removeObserver(o) }
        observers.removeAll()
        keyboard.stopLongPressAssist()
        stopDrawing()
        keyboard.endMirroring()
        lease?.release()
    }

    private func observe(_ name: Notification.Name, _ handler: @escaping @MainActor (OPDKeyboardHost, String?) -> Void) {
        observers.append(DistributedNotificationCenter.default().addObserver(forName: name, object: nil, queue: .main) { [weak self] note in
            let text = note.object as? String
            MainActor.assumeIsolated {
                if let self { handler(self, text) }
            }
        })
    }

    private func draw() {
        guard !isDrawing else { return }
        isDrawing = true
        keyboard.endMirroring()
        opdKbdPerfLog("[kbd-host] OPDTouchControl draws the keyboard")
        startKeyboard()
    }

    private func stopDrawing() {
        guard isDrawing else { return }
        isDrawing = false
        stopKeyboard()
    }

    private func yield() {
        guard isDrawing, let lease, lease.isHeld else { return }
        opdKbdPerfLog("[kbd-host] handing the keyboard to OPDKeyboard")
        stopDrawing()
        lease.release()
        mirror()
        DispatchQueue.main.asyncAfter(deadline: .now() + Self.handoverDelay) { [weak self] in
            guard let self, !self.observers.isEmpty else { return }
            self.waitForLease()
        }
    }

    private func mirror() {
        keyboard.beginMirroring { OPDKeyboardRemote.post(OPDKeyboardRemote.commandNotification, $0) }
    }

    private func waitForLease() {
        lease?.acquireInBackground { [weak self] _ in
            MainActor.assumeIsolated { self?.draw() }
        }
    }
}
