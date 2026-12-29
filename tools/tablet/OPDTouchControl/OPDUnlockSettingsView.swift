// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDUnlockSettingsView — Integrated "触控解锁" Liquid Glass settings module inside OPDTouchControl.app.
// Talks directly to root LaunchDaemon opd-unlockd over its Mach service (OPDUnlockServiceRequest)
// (zero sudo popups, zero plaintext storage, zero extra menu bar icons, 100% native SF Symbols).

import AppKit
import Carbon
import Combine
import Darwin
import Foundation
import SwiftUI

private let kUnlockBlue = Color(red: 0.04, green: 0.52, blue: 1.0)
/// opd-unlockd waits for another installation to end, and then for the disk.
private let kUnlockSetupTimeout: TimeInterval = 60
private let kUnlockGlassTint = Color.black.opacity(0.18)

// MARK: - Client to opd-unlockd + Path 2B Lock Trigger

final class OPDUnlockDaemonClient {
    static func send(_ payload: [String: Any], timeout: TimeInterval = 4) -> [String: Any]? {
        guard let request = try? JSONSerialization.data(withJSONObject: payload),
              let reply = OPDUnlockServiceRequest(request, timeout) else { return nil }
        let obj = try? JSONSerialization.jsonObject(with: reply) as? [String: Any]
        if let enabled = obj?["authdbEnabled"] as? Bool {
            setCachedAuthDBEnabled(enabled)
        }
        return obj
    }

    /// Keeps locking on the stock lock screen of the desktop session, so that remote desktop clients stay connected.
    /// Off unless set with `defaults write org.unixnu.OPDTouchControl`; the panel has no switch for it. While it is on,
    /// a locked session needs the account password from a remote or hardware keyboard.
    private static var prefersNativeLockScreen: Bool {
        UserDefaults.standard.bool(forKey: "org.unixnu.opdunlock.preferNativeAquaLockScreen")
    }

    private static let cacheLock = NSLock()
    private static var cachedAuthDBEnabled: Bool?
    /// Latched `true` once per lock cycle so `SACSwitchToLoginWindow()` can NEVER be
    /// re-entered while a prior 3–5 s Fast User Switching transition is still in flight.
    /// Cleared only on `com.apple.screenIsUnlocked` or `sessionDidBecomeActiveNotification`.
    private static var switchedForCurrentLock: Bool = false

    typealias SACVoidFn = @convention(c) () -> Void
    private static let loginFrameworkHandle: UnsafeMutableRawPointer? =
        dlopen("/System/Library/PrivateFrameworks/login.framework/Versions/A/login", RTLD_LAZY)
    private static let sacSwitchToLoginWindowFn: SACVoidFn? = {
        guard let h = loginFrameworkHandle, let ptr = dlsym(h, "SACSwitchToLoginWindow") else { return nil }
        return unsafeBitCast(ptr, to: SACVoidFn.self)
    }()
    private static let sacLockScreenImmediateFn: SACVoidFn? = {
        guard let h = loginFrameworkHandle, let ptr = dlsym(h, "SACLockScreenImmediate") else { return nil }
        return unsafeBitCast(ptr, to: SACVoidFn.self)
    }()
    /// Returns a dictionary that the caller releases.
    typealias MKBGracePeriodFn = @convention(c) (CFDictionary?) -> Unmanaged<CFDictionary>?
    private static let mkbGetGracePeriodFn: MKBGracePeriodFn? = {
        guard let h = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", RTLD_LAZY),
              let ptr = dlsym(h, "MKBDeviceGetGracePeriod") else { return nil }
        return unsafeBitCast(ptr, to: MKBGracePeriodFn.self)
    }()

    /// "Require password after screen saver begins or display is turned off" of this account, read as
    /// `sysadminctl -screenLock status` reads it. nil when it cannot be read.
    static func screenLockGracePeriod() -> Int? {
        guard let get = mkbGetGracePeriodFn, let dict = get(nil)?.takeRetainedValue() else { return nil }
        return OPDScreenOffLockCore.gracePeriod(from: dict as NSDictionary)
    }

    /// Posted on the main thread when the cached state of OPDUnlock changes.
    static let authDBChangedNotification = Notification.Name("org.unixnu.opdunlock.AuthDBChanged")

    static func setCachedAuthDBEnabled(_ enabled: Bool) {
        cacheLock.lock()
        let changed = cachedAuthDBEnabled != enabled
        cachedAuthDBEnabled = enabled
        cacheLock.unlock()
        guard changed else { return }
        DispatchQueue.main.async { NotificationCenter.default.post(name: authDBChangedNotification, object: nil) }
    }

    static func getCachedAuthDBEnabled() -> Bool? {
        cacheLock.lock()
        let v = cachedAuthDBEnabled
        cacheLock.unlock()
        return v
    }

    static func resetLockSwitchLatch(source: String = "unlock") {
        cacheLock.lock()
        let was = switchedForCurrentLock
        switchedForCurrentLock = false
        cacheLock.unlock()
        if was {
            print(String(format: "[%.3f] [kbd-lock] resetLockSwitchLatch src=%@", CACurrentMediaTime(), source))
            fflush(stdout)
        }
    }

    private static func tryAcquireLockSwitchLatch() -> Bool {
        cacheLock.lock()
        defer { cacheLock.unlock() }
        if switchedForCurrentLock { return false }
        switchedForCurrentLock = true
        return true
    }

    /// Warms `authdbEnabled` cache and `login.framework` symbol off the main thread so
    /// subsequent `com.apple.screenIsLocked` / Power-key lock triggers incur 0 ms I/O.
    /// `completion` runs on the main thread, also when the daemon does not answer.
    static func primeCacheAsync(completion: @escaping @MainActor () -> Void) {
        _ = sacSwitchToLoginWindowFn
        DispatchQueue.global(qos: .utility).async {
            _ = send(["cmd": "status"])
            DispatchQueue.main.async { MainActor.assumeIsolated { completion() } }
        }
    }

    // Invoked when the driver turns the panel off (kGestKeyLockScreen: power key, cover, idle blank; screenOff true)
    // and by the "立即锁屏" button. OPDScreenOffLockCore.decide picks:
    //   - OPDUnlock AuthDB active -> Path 2B SACSwitchToLoginWindow() (zero double-lock!)
    //   - screen off, OPDUnlock off and macOS screen lock "Never" -> no lock
    //   - otherwise -> stock SACLockScreenImmediate()
    static func triggerLockScreen(screenOff: Bool = false) {
        // Guard: NEVER call SACSwitchToLoginWindow() if session is already off-console (prevents stacked loginwindows)
        if let dict = CGSessionCopyCurrentDictionary() as? [String: Any],
           let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool,
           !onConsole {
            return
        }
        var authdb = getCachedAuthDBEnabled() ?? (send(["cmd": "status"])?["authdbEnabled"] as? Bool)
        let grace = screenOff && authdb == false ? screenLockGracePeriod() : nil
        // Leaving the session unlocked goes by what opd-unlockd answers now: another client or opd-unlock-ctl may have
        // turned OPDUnlock on since this process cached it.
        if OPDScreenOffLockCore.decide(authdbEnabled: authdb, prefersNativeLockScreen: prefersNativeLockScreen,
                                       gracePeriod: grace, screenOff: screenOff) == .stayUnlocked {
            authdb = send(["cmd": "status"])?["authdbEnabled"] as? Bool
        }
        let decision = OPDScreenOffLockCore.decide(authdbEnabled: authdb, prefersNativeLockScreen: prefersNativeLockScreen,
                                                   gracePeriod: grace, screenOff: screenOff)
        print(String(format: "[%.3f] [kbd-lock] screenOff=%d authdb=%@ grace=%@ native=%d -> %@", CACurrentMediaTime(),
                     screenOff ? 1 : 0, authdb.map { $0 ? "1" : "0" } ?? "nil", grace.map { String($0) } ?? "nil",
                     prefersNativeLockScreen ? 1 : 0, String(describing: decision)))
        fflush(stdout)
        switch decision {
        case .loginWindow:
            guard tryAcquireLockSwitchLatch() else { return }
            OPDKeySoundAudioCore.suspendAllSync(timeout: 0.5)
            sacSwitchToLoginWindowFn?()
        case .lockScreen:
            OPDKeySoundAudioCore.suspendAllSync(timeout: 0.5)
            sacLockScreenImmediateFn?()
        case .stayUnlocked:
            print(String(format: "[%.3f] [kbd-lock] screen off without lock: macOS screen lock is Never",
                         CACurrentMediaTime()))
            fflush(stdout)
        }
    }

    // Invoked on `Ctrl+Cmd+Q` and by OPDLockHandoverController:
    // OPDUnlock lives in the login window session, so a native lock has to switch over to it.
    // Strictly latched ONCE per lock cycle (`tryAcquireLockSwitchLatch`) so we never
    // re-enter `SACSwitchToLoginWindow()` and cause SecurityAgent respawn storms.
    static func switchToLoginWindowIfAuthDBEnabled(source: String = "unknown") {
        if let dict = CGSessionCopyCurrentDictionary() as? [String: Any],
           let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool,
           !onConsole {
            return
        }
        let wasCached = getCachedAuthDBEnabled() != nil
        let enabled: Bool
        if let cached = getCachedAuthDBEnabled() {
            enabled = cached
        } else {
            let status = send(["cmd": "status"])
            enabled = (status?["authdbEnabled"] as? Bool) ?? false
        }
        guard enabled, !prefersNativeLockScreen else { return }
        guard tryAcquireLockSwitchLatch() else { return }
        OPDKeySoundAudioCore.suspendAllSync(timeout: 0.5)
        let now = CACurrentMediaTime()
        let wallMs = Int64(Date().timeIntervalSince1970 * 1000.0)
        print(String(format: "[%.3f] [kbd-lock] switchToLoginWindow src=%@ wall_ms=%lld cached=%d",
                     now, source, wallMs, wasCached ? 1 : 0))
        fflush(stdout)
        sacSwitchToLoginWindowFn?()
    }
}

// MARK: - Handover from the stock lock screen

/// Runs OPDLockHandover while macOS covers the desktop session with its own lock screen and OPDUnlock is on.
@MainActor
final class OPDLockHandoverController {
    /// The notification can arrive before the session dictionary reports the lock.
    private static let settleTime: TimeInterval = 1

    private var handover = OPDLockHandover()
    private var source = ""
    private var startedAt: TimeInterval?
    private var round = 0
    private var wakeObserver: NSObjectProtocol?
    private var returnedAt: TimeInterval?
    /// The stock lock screen came up right after OPDUnlock let the user in, and takes the password for this lock.
    private(set) var isStockLockScreenInUse = false
    /// The session was seen behind the stock lock screen with loginwindow asking for a password.
    var onLockSeen: (() -> Void)?
    private var watchTimer: Timer?
    private var authDBObserver: NSObjectProtocol?
    private var wasPromptSeen = false

    /// A second way to learn about a lock, beside com.apple.screenIsLocked: loginwindow takes Secure Event Input
    /// as soon as it covers the session. The once-a-second look runs only while opd-unlockd last reported OPDUnlock
    /// on (OPDUnlockDaemonClient.getCachedAuthDBEnabled), and starts and stops with each report that changes it.
    func startWatching() {
        guard authDBObserver == nil else { return }
        authDBObserver = NotificationCenter.default.addObserver(
            forName: OPDUnlockDaemonClient.authDBChangedNotification, object: nil, queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated { self?.updateWatchTimer() }
        }
        updateWatchTimer()
    }

    private func updateWatchTimer() {
        guard OPDLockHandover.watchesForLock(authDBEnabled: OPDUnlockDaemonClient.getCachedAuthDBEnabled()) else {
            watchTimer?.invalidate()
            watchTimer = nil
            wasPromptSeen = false
            return
        }
        guard watchTimer == nil else { return }
        let t = Timer(timeInterval: 1, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated { self?.watch() }
        }
        t.tolerance = 0.5
        RunLoop.main.add(t, forMode: .common)
        watchTimer = t
    }

    private func watch() {
        let seen = Self.isCovered && Self.isPrompting()
        if seen && !wasPromptSeen { onLockSeen?() }
        wasPromptSeen = seen
    }

    func begin(source: String) {
        guard startedAt == nil, !isStockLockScreenInUse,
              OPDUnlockDaemonClient.getCachedAuthDBEnabled() != false else { return }
        // returned() looks at this lock.
        guard !OPDLockHandover.staysOnStockLockScreen(returnedAt: returnedAt, now: ProcessInfo.processInfo.systemUptime)
        else { return }
        handover = OPDLockHandover()
        self.source = source
        startedAt = ProcessInfo.processInfo.systemUptime
        wakeObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.screensDidWakeNotification, object: nil, queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated { self?.look() }
        }
        look()
    }

    /// The session is on the console again.
    func returned() {
        end()
        returnedAt = ProcessInfo.processInfo.systemUptime
        DispatchQueue.main.asyncAfter(deadline: .now() + OPDLockHandover.returnPeriod) { [weak self, round] in
            MainActor.assumeIsolated {
                guard let self, self.round == round, Self.isCovered else { return }
                self.isStockLockScreenInUse = true
            }
        }
    }

    func end() {
        isStockLockScreenInUse = false
        startedAt = nil
        round += 1
        if let wakeObserver { NSWorkspace.shared.notificationCenter.removeObserver(wakeObserver) }
        wakeObserver = nil
    }

    private func look() {
        guard let startedAt else { return }
        let now = ProcessInfo.processInfo.systemUptime
        if now - startedAt >= Self.settleTime && !Self.isCovered {
            end()
            return
        }
        round += 1
        switch handover.step(Self.sessionLock(), isDisplayAwake: CGDisplayIsAsleep(CGMainDisplayID()) == 0,
                             isPrompting: Self.isPrompting(), now: now) {
        case .switchNow:
            end()
            OPDUnlockDaemonClient.switchToLoginWindowIfAuthDBEnabled(source: source)
        case .wait(let seconds):
            // Wall time goes on while the system sleeps, like the delay in the kernel.
            DispatchQueue.main.asyncAfter(wallDeadline: .now() + seconds) { [weak self, round] in
                MainActor.assumeIsolated {
                    guard let self, self.round == round else { return }
                    self.look()
                }
            }
        case .waitForDisplay:
            break
        }
    }

    private static func isPrompting() -> Bool {
        guard IsSecureEventInputEnabled() else { return false }
        let session = CGSessionCopyCurrentDictionary() as? [String: Any]
        var holder: String?
        if let pid = session?["kCGSSessionSecureInputPID"] as? Int32, pid > 0 {
            var path = [CChar](repeating: 0, count: Int(MAXPATHLEN))
            if proc_pidpath(pid, &path, UInt32(path.count)) > 0 { holder = String(cString: path) }
        }
        return OPDLockHandover.isPrompting(secureInput: true, holder: holder)
    }

    /// This session is on the console, behind the stock lock screen.
    private static var isCovered: Bool {
        guard let session = CGSessionCopyCurrentDictionary() as? [String: Any] else { return false }
        return session[kCGSessionOnConsoleKey as String] as? Bool == true
            && session["CGSSessionScreenIsLocked"] as? Bool == true
    }

    private static func sessionLock() -> OPDSessionLock {
        var values = [Int32](repeating: 0, count: 4)
        var size = values.count * MemoryLayout<Int32>.size
        guard sysctlbyname("kern.opd2515_screen_lock_state", &values, &size, nil, 0) == 0 else { return .unavailable }
        return OPDSessionLock(Array(values.prefix(size / MemoryLayout<Int32>.size)))
    }
}

// MARK: - Observable Store for Unlock Settings

@MainActor
final class OPDUnlockSettingsStore: ObservableObject {
    @Published var daemonReachable: Bool = false
    @Published var page: OPDTouchUnlockPage = .notInstalled(canInstall: false)
    @Published var authdbEnabled: Bool = false
    @Published var autoLogin: OPDAutoLoginState = .unknown
    /// The PIN or pattern screen is in use, so opd-unlockd keeps automatic login off.
    @Published var autoLoginBlocked: Bool = false
    @Published var autoLoginError: String = ""
    @Published var username: String = NSUserName()
    @Published var pinEnabled: Bool = false
    @Published var pinLength: Int = 4
    @Published var patternEnabled: Bool = false
    @Published var defaultMode: String = "pin"     // "pin" | "pattern"
    @Published var handedness: String = "center"   // "left" | "center" | "right"
    @Published var hidePattern: Bool = false
    @Published var failCount: Int = 0
    @Published var cooldownRemaining: Int = 0
    @Published var forceNativePassword: Bool = false
    @Published var feedbackText: String = ""
    @Published var feedbackIsError: Bool = false
    @Published var busy: Bool = false

    func refresh() {
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(["cmd": "status"])
            await MainActor.run {
                self.apply(resp)
            }
        }
    }

    private func apply(_ resp: [String: Any]?) {
        guard let resp, (resp["ok"] as? Bool) == true else {
            daemonReachable = false
            autoLogin = .unknown
            autoLoginBlocked = false
            return
        }
        daemonReachable = true
        page = opdTouchUnlockPage(status: resp)
        authdbEnabled = (resp["authdbEnabled"] as? Bool) ?? false
        autoLogin = opdAutoLoginState(status: resp)
        autoLoginBlocked = opdAutoLoginBlocked(status: resp)
        username = opdUnlockAccount(
            reported: resp["username"] as? String,
            vaultPresent: (resp["vaultPresent"] as? Bool) ?? false,
            exists: { getpwnam($0) != nil },
            current: NSUserName()
        )
        pinEnabled = (resp["pinEnabled"] as? Bool) ?? false
        pinLength = (resp["pinLength"] as? Int) ?? 4
        patternEnabled = (resp["patternEnabled"] as? Bool) ?? false
        defaultMode = (resp["defaultMode"] as? String) ?? "pin"
        handedness = (resp["handedness"] as? String) ?? "center"
        hidePattern = (resp["hidePattern"] as? Bool) ?? false
        failCount = (resp["failCount"] as? Int) ?? 0
        cooldownRemaining = (resp["cooldownRemaining"] as? Int) ?? 0
        forceNativePassword = (resp["forceNativePassword"] as? Bool) ?? false
    }

    private static func errorText(_ resp: [String: Any]?) -> String {
        opdUnlockErrorText(error: resp?["error"] as? String, detail: resp?["detail"] as? String)
    }

    func updatePrefs(defaultMode: String? = nil, handedness: String? = nil, hidePattern: Bool? = nil) {
        var req: [String: Any] = ["cmd": "set_prefs"]
        if let dm = defaultMode { req["defaultMode"] = dm; self.defaultMode = dm }
        if let h = handedness { req["handedness"] = h; self.handedness = h }
        if let hp = hidePattern { req["hidePattern"] = hp; self.hidePattern = hp }
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(req)
            await MainActor.run {
                if (resp?["ok"] as? Bool) == true {
                    self.feedbackText = ""
                    self.apply(resp)
                } else {
                    self.feedbackIsError = true
                    self.feedbackText = OPDL10n.s(en: "Couldn’t apply the setting. \(Self.errorText(resp))", zh: "设置失败：\(Self.errorText(resp))")
                    self.refresh()
                }
            }
        }
    }

    /// Removing switches the PIN lock screen off first: the service wants the macOS password for it.
    func setInstalled(_ install: Bool, password: String? = nil, completion: @escaping (Bool, String) -> Void) {
        var req: [String: Any] = ["cmd": install ? "install_plugin" : "remove_plugin"]
        if let password {
            req["username"] = username
            req["password"] = password
        }
        busy = true
        feedbackText = ""
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(req, timeout: kUnlockSetupTimeout)
            await MainActor.run {
                self.busy = false
                let ok = (resp?["ok"] as? Bool) == true
                self.feedbackIsError = !ok
                if ok {
                    self.apply(resp)
                    self.feedbackText = install ? OPDL10n.s(en: "Installed. Set a PIN or pattern to enable touch unlock.", zh: "已安装，设置 PIN 或手势后即可启用") : OPDL10n.s(en: "Removed. The system Lock Screen is active.", zh: "已移除，正在使用系统锁屏")
                } else {
                    self.feedbackText = OPDL10n.s(en: "\(install ? "Installation" : "Removal") failed. \(Self.errorText(resp))", zh: "\(install ? "安装" : "移除")失败：\(Self.errorText(resp))")
                    // A failed removal can already have turned the PIN lock screen off.
                    self.refresh()
                }
                completion(ok, self.feedbackText)
            }
        }
    }

    func confirmControlCenter(password: String, completion: @escaping (Bool, String) -> Void) {
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(["cmd": "confirm_control_center", "password": password])
            await MainActor.run {
                self.busy = false
                let ok = (resp?["ok"] as? Bool) == true
                if ok { self.apply(resp) }
                self.feedbackIsError = !ok
                self.feedbackText = ok ? OPDL10n.s(en: "Control Center confirmed", zh: "已确认这个控制中心") : OPDL10n.s(en: "Couldn’t confirm Control Center. \(Self.errorText(resp))", zh: "确认失败：\(Self.errorText(resp))")
                completion(ok, self.feedbackText)
            }
        }
    }

    /// The service wants the macOS password for this, as for switching on.
    func disableUnlock(password: String, reenableAutoLogin: Bool = false, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "disable_authdb",
                "username": user,
                "password": password,
                "reenableAutoLogin": reenableAutoLogin,
            ], timeout: kUnlockSetupTimeout)
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "Native login screen restored", zh: "已安全还原原生登录界面")
                    completion(true, self.feedbackText)
                } else {
                    let msg = OPDL10n.s(en: "Couldn’t deactivate. \(Self.errorText(resp))", zh: "停用失败：\(Self.errorText(resp))")
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func turnOffAutoLogin() {
        busy = true
        autoLoginError = ""
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(["cmd": "turn_off_autologin"], timeout: 15)
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                } else {
                    self.autoLoginError = OPDL10n.s(en: "Couldn’t turn off. \(Self.errorText(resp))", zh: "关闭失败：\(Self.errorText(resp))")
                    self.refresh()
                }
            }
        }
    }

    func enableUnlock(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "enable_authdb",
                "username": user,
                "password": password,
            ], timeout: kUnlockSetupTimeout)
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "Touch PIN/pattern lock enabled", zh: "已启用触控 PIN / 手势锁屏")
                    completion(true, self.feedbackText)
                } else {
                    let err = Self.errorText(resp)
                    let msg = OPDL10n.s(en: "Couldn’t enable. \(err)", zh: "启用失败：\(err)")
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func savePin(pin: String, password: String, autoEnable: Bool, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "setup_pin",
                "username": user,
                "password": password,
                "secret": pin,
            ])
            if (resp?["ok"] as? Bool) == true && autoEnable {
                let enResp = OPDUnlockDaemonClient.send([
                    "cmd": "enable_authdb",
                    "username": user,
                    "password": password,
                ], timeout: kUnlockSetupTimeout)
                await MainActor.run {
                    self.busy = false
                    if (enResp?["ok"] as? Bool) == true {
                        self.apply(enResp)
                        self.feedbackIsError = false
                        self.feedbackText = OPDL10n.s(en: "\(pin.count)-digit PIN saved and touch unlock enabled", zh: "已保存 \(pin.count) 位 PIN 并启用触控解锁")
                        completion(true, self.feedbackText)
                    } else {
                        self.apply(resp)
                        if enResp == nil { self.daemonReachable = false }
                        let err = Self.errorText(enResp)
                        let msg = OPDL10n.s(en: "Saved the \(pin.count)-digit PIN. Couldn’t enable the touch Lock Screen. \(err)", zh: "已保存 \(pin.count) 位 PIN，但未能启用触控锁屏：\(err)")
                        self.feedbackIsError = true
                        self.feedbackText = msg
                        completion(false, msg)
                    }
                }
                return
            }
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "\(pin.count)-digit PIN updated", zh: "已更新 \(pin.count) 位 PIN 密码")
                    completion(true, self.feedbackText)
                } else {
                    let err = Self.errorText(resp)
                    let msg = OPDL10n.s(en: "Couldn’t save. \(err)", zh: "保存失败：\(err)")
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func savePattern(nodes: [Int], password: String, autoEnable: Bool, completion: @escaping (Bool, String) -> Void) {
        let user = username
        let patStr = nodes.map(String.init).joined(separator: "-")
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "setup_pattern",
                "username": user,
                "password": password,
                "secret": patStr,
            ])
            if (resp?["ok"] as? Bool) == true && autoEnable {
                let enResp = OPDUnlockDaemonClient.send([
                    "cmd": "enable_authdb",
                    "username": user,
                    "password": password,
                ], timeout: kUnlockSetupTimeout)
                await MainActor.run {
                    self.busy = false
                    if (enResp?["ok"] as? Bool) == true {
                        self.apply(enResp)
                        self.feedbackIsError = false
                        self.feedbackText = OPDL10n.s(en: "Gesture saved and touch unlock enabled", zh: "已保存手势并启用触控解锁")
                        completion(true, self.feedbackText)
                    } else {
                        self.apply(resp)
                        if enResp == nil { self.daemonReachable = false }
                        let err = Self.errorText(enResp)
                        let msg = OPDL10n.s(en: "Saved the pattern. Couldn’t enable the touch Lock Screen. \(err)", zh: "已保存手势，但未能启用触控锁屏：\(err)")
                        self.feedbackIsError = true
                        self.feedbackText = msg
                        completion(false, msg)
                    }
                }
                return
            }
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "Updated 3×3 pattern", zh: "已更新 3×3 九宫格手势")
                    completion(true, self.feedbackText)
                } else {
                    let err = Self.errorText(resp)
                    let msg = OPDL10n.s(en: "Couldn’t save. \(err)", zh: "保存失败：\(err)")
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    /// `pin` and `pattern` are the ones in use, nil when not set.
    func syncPassword(password: String, pin: String?, pattern: [Int]?, completion: @escaping (Bool, String) -> Void) {
        var req: [String: Any] = ["cmd": "sync_login_password", "username": username, "password": password]
        if let pin { req["pinSecret"] = pin }
        if let pattern { req["patternSecret"] = pattern.map(String.init).joined(separator: "-") }
        busy = true
        Task.detached(priority: .userInitiated) { [req] in
            let resp = OPDUnlockDaemonClient.send(req)
            await MainActor.run {
                self.busy = false
                let ok = (resp?["ok"] as? Bool) == true
                self.feedbackIsError = !ok
                self.feedbackText = ok
                    ? opdPasswordSyncText(autoLogin: (resp?["autoLoginUpdated"] as? Bool) ?? false,
                                          vault: (resp?["vaultUpdated"] as? Bool) ?? false)
                    : OPDL10n.s(en: "Couldn’t sync. \(Self.errorText(resp))", zh: "同步失败：\(Self.errorText(resp))")
                completion(ok, self.feedbackText)
                self.refresh()
            }
        }
    }

    func resetLockout(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "reset_lockout",
                "username": user,
                "password": password,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = OPDL10n.s(en: "Error count reset", zh: "已重置错误计数")
                    completion(true, self.feedbackText)
                } else {
                    let err = Self.errorText(resp)
                    self.feedbackIsError = true
                    self.feedbackText = OPDL10n.s(en: "Couldn’t reset. \(err)", zh: "重置失败：\(err)")
                    completion(false, self.feedbackText)
                }
            }
        }
    }
}

// MARK: - Interactive 3x3 Pattern Recorder (for OPDTouchControl Settings)

@available(macOS 26.0, *)
struct OPDMiniPatternRecorder: View {
    @Binding var recordedNodes: [Int]
    @State private var currentPoint: CGPoint? = nil
    @State private var dragging = false

    private let size: CGFloat = 192
    private var spacing: CGFloat { size / 3.0 }

    private func center(for i: Int) -> CGPoint {
        CGPoint(x: spacing * (CGFloat(i % 3) + 0.5), y: spacing * (CGFloat(i / 3) + 0.5))
    }

    private func midpoint(_ a: Int, _ b: Int) -> Int? {
        let ar = a / 3, ac = a % 3, br = b / 3, bc = b % 3
        let dr = ar - br, dc = ac - bc
        if (dr == 0 && abs(dc) == 2) || (dc == 0 && abs(dr) == 2) || (abs(dr) == 2 && abs(dc) == 2) {
            return ((ar + br) / 2) * 3 + ((ac + bc) / 2)
        }
        return nil
    }

    private func hit(_ pt: CGPoint) -> Int? {
        for i in 0..<9 {
            let c = center(for: i)
            let dx = pt.x - c.x, dy = pt.y - c.y
            if dx * dx + dy * dy <= 24 * 24 { return i }
        }
        return nil
    }

    var body: some View {
        ZStack {
            Canvas { ctx, _ in
                guard !recordedNodes.isEmpty else { return }
                var p = Path()
                p.move(to: center(for: recordedNodes[0]))
                for n in recordedNodes.dropFirst() { p.addLine(to: center(for: n)) }
                if dragging, let cp = currentPoint { p.addLine(to: cp) }
                ctx.stroke(p, with: .color(kUnlockBlue.opacity(0.9)),
                           style: StrokeStyle(lineWidth: 3.5, lineCap: .round, lineJoin: .round))
            }
            ForEach(0..<9, id: \.self) { i in
                let on = recordedNodes.contains(i)
                Circle()
                    .fill(on ? Color.white : Color.white.opacity(0.18))
                    .frame(width: 34, height: 34)
                    .overlay(
                        Circle()
                            .fill(on ? kUnlockBlue : Color.white.opacity(0.75))
                            .frame(width: on ? 12 : 8, height: on ? 12 : 8)
                    )
                    .position(center(for: i))
            }
        }
        .frame(width: size, height: size)
        .background(Color.white.opacity(0.06), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
        .contentShape(Rectangle())
        .gesture(
            DragGesture(minimumDistance: 0)
                .onChanged { v in
                    if !dragging {
                        dragging = true
                        recordedNodes = []
                    }
                    currentPoint = v.location
                    if let h = hit(v.location), !recordedNodes.contains(h) {
                        if let prev = recordedNodes.last, let m = midpoint(prev, h), !recordedNodes.contains(m) {
                            recordedNodes.append(m)
                        }
                        recordedNodes.append(h)
                    }
                }
                .onEnded { _ in
                    dragging = false
                    currentPoint = nil
                }
        )
    }
}

// MARK: - Inline Liquid Glass "触控解锁" Card inside OPDControlCenterPanelView

enum OPDUnlockEditorMode {
    case none
    case pin
    case pattern
    case enableAuth
    case disableAuth
    case removePlugin
    case syncPassword
    case confirmControlCenter
}

@available(macOS 26.0, *)
struct OPDUnlockControlCard: View {
    private enum FocusField: Hashable {
        case macosPassword
        case newPin
    }

    @ObservedObject var unlockStore: OPDUnlockSettingsStore
    @Binding var expanded: Bool
    let onDismissPanel: () -> Void
    var onRequestKeyboard: ((Bool) -> Void)? = nil

    @State private var editor: OPDUnlockEditorMode = .none
    @State private var macosPassword: String = ""
    @State private var newPin: String = ""
    @State private var recordedPattern: [Int] = []
    @State private var localMsg: String = ""
    @State private var localErr: Bool = false
    @FocusState private var focusedField: FocusField?

    /// opd-unlockd keeps these choices next to the PIN or pattern, so there has to be one.
    private var configured: Bool { unlockStore.pinEnabled || unlockStore.patternEnabled }
    private var installed: Bool { unlockStore.page == .installed }

    private var asksForPin: Bool { editor == .pin || (editor == .syncPassword && installed && unlockStore.pinEnabled) }
    private var asksForPattern: Bool {
        editor == .pattern || (editor == .syncPassword && installed && unlockStore.patternEnabled)
    }

    private var subtitleText: String {
        if !unlockStore.daemonReachable { return OPDL10n.s(en: "Background service disconnected", zh: "后台服务未连接") }
        switch unlockStore.page {
        case .confirmControlCenter: return OPDL10n.s(en: "Confirm Control Center", zh: "需要确认控制中心")
        case .otherSigner: return OPDL10n.s(en: "Control Center and the background service have different signatures", zh: "控制中心和后台服务的签名不同")
        case .notInstalled: return OPDL10n.s(en: "Not installed", zh: "没有安装")
        case .installed: break
        }
        if !unlockStore.authdbEnabled {
            if unlockStore.pinEnabled || unlockStore.patternEnabled { return OPDL10n.s(en: "Configured · Off", zh: "已配置 · 未启用") }
            return OPDL10n.s(en: "Not configured", zh: "未配置")
        }
        let modeName = unlockStore.defaultMode == "pattern" ? OPDL10n.s(en: "3×3 Pattern", zh: "九宫格手势") : OPDL10n.s(en: "\(unlockStore.pinLength)-digit PIN", zh: "\(unlockStore.pinLength) 位 PIN")
        return OPDL10n.s(en: "On · \(modeName)", zh: "已启用 · \(modeName)")
    }

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                Button {
                    withAnimation(.snappy(duration: 0.22)) {
                        expanded.toggle()
                        if expanded { unlockStore.refresh() }
                    }
                } label: {
                    HStack(spacing: 10) {
                        ZStack {
                            Circle()
                                .fill(unlockStore.authdbEnabled ? Color.white : Color.white.opacity(0.18))
                                .frame(width: 32, height: 32)
                            Image(systemName: unlockStore.authdbEnabled ? "lock.shield.fill" : "lock.fill")
                                .font(.system(size: 14.5, weight: .semibold))
                                .foregroundStyle(unlockStore.authdbEnabled ? kUnlockBlue : Color.white.opacity(0.92))
                        }
                        VStack(alignment: .leading, spacing: 1) {
                            Text(OPDL10n.s(en: "Touch to unlock", zh: "触控解锁"))
                                .font(.system(size: 12.5, weight: .semibold))
                                .foregroundStyle(.white)
                                .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                            Text(subtitleText)
                                .font(.system(size: 10.5, weight: .medium))
                                .foregroundStyle(.white.opacity(unlockStore.authdbEnabled ? 0.92 : 0.72))
                                .lineLimit(1)
                        }
                        Spacer(minLength: 0)
                    }
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)

                // Quick Lock Screen button
                Button {
                    onDismissPanel()
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) {
                        OPDUnlockDaemonClient.triggerLockScreen()
                    }
                } label: {
                    Image(systemName: "lock.fill")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.92))
                        .frame(width: 28, height: 28)
                        .background(Color.white.opacity(0.16), in: Circle())
                }
                .buttonStyle(.plain)
                .help(OPDL10n.s(en: "Lock screen now", zh: "立即锁屏"))

                Button {
                    withAnimation(.snappy(duration: 0.22)) {
                        expanded.toggle()
                        if expanded { unlockStore.refresh() }
                    }
                } label: {
                    Image(systemName: "chevron.right")
                        .font(.system(size: 10.5, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.82))
                        .rotationEffect(.degrees(expanded ? 90 : 0))
                        .frame(width: 24, height: 28)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 9)

            if expanded {
                Rectangle()
                    .fill(Color.white.opacity(0.18))
                    .frame(height: 0.75)
                    .padding(.horizontal, 12)

                VStack(alignment: .leading, spacing: 9) {
                    if unlockStore.daemonReachable {
                        switch unlockStore.page {
                        case .confirmControlCenter: confirmRows
                        case .otherSigner:
                            note(OPDL10n.s(en: "The background service won’t accept requests from this Control Center because their signatures differ. Update both with the same installer.", zh: "控制中心和后台服务的签名不同，后台服务不会执行这里的操作。请用同一份安装包更新两者。"))
                        case .notInstalled(let canInstall): notInstalledRows(canInstall: canInstall)
                        case .installed: installedRows
                        }
                    } else {
                        note(OPDL10n.s(en: "Couldn’t connect to opd-unlockd. Install OPDUnlock and open this page again.", zh: "没有连上后台服务 opd-unlockd。请安装 OPDUnlock 组件，然后重新打开这里。"))
                    }

                    // Inline editor drawer
                    if editor != .none {
                        editorDrawer
                    }

                    if !unlockStore.feedbackText.isEmpty && editor == .none {
                        HStack(spacing: 5) {
                            Image(systemName: unlockStore.feedbackIsError ? "xmark.circle.fill" : "checkmark.circle.fill")
                                .font(.system(size: 11))
                                .foregroundStyle(unlockStore.feedbackIsError ? .red : .green)
                            Text(unlockStore.feedbackText)
                                .font(.system(size: 10.5, weight: .medium))
                                .foregroundStyle(.white.opacity(0.88))
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 10)
            }
        }
        .glassEffect(.clear.tint(kUnlockGlassTint), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
        .onAppear {
            unlockStore.refresh()
        }
        .onChange(of: editor) { _, next in
            if next == .none {
                focusedField = nil
            } else {
                DispatchQueue.main.async {
                    focusedField = .macosPassword
                }
            }
        }
    }

    private func note(_ text: String) -> some View {
        Text(text)
            .font(.system(size: 10.5))
            .foregroundStyle(.white.opacity(0.78))
            .fixedSize(horizontal: false, vertical: true)
    }

    private var syncPasswordPill: some View {
        actionPill(icon: "arrow.triangle.2.circlepath", label: OPDL10n.s(en: "Sync password", zh: "同步密码")) {
            editor = (editor == .syncPassword) ? .none : .syncPassword
            macosPassword = ""
            newPin = ""
            recordedPattern = []
            localMsg = ""
        }
    }

    @ViewBuilder
    private var confirmRows: some View {
        note(OPDL10n.s(en: "An administrator must confirm this custom build of Control Center before the background service accepts its requests. Each new build needs confirmation.", zh: "这个控制中心是自行编译的，后台服务需要管理员确认一次才会执行它的操作。重新编译后要再确认。"))
        actionPill(icon: "checkmark.shield", label: OPDL10n.s(en: "Confirm This Control Center", zh: "确认这个控制中心")) {
            editor = (editor == .confirmControlCenter) ? .none : .confirmControlCenter
            macosPassword = ""
            localMsg = ""
        }
    }

    @ViewBuilder
    private func notInstalledRows(canInstall: Bool) -> some View {
        note(canInstall
             ? OPDL10n.s(en: "The system Lock Screen is active. Tap the locked screen and use the onscreen keyboard to sign in. To use large PIN buttons or a pattern, install touch unlock and set a PIN or pattern.", zh: "大按钮 PIN / 手势锁屏没有安装，正在使用系统锁屏：锁屏后点一下屏幕，用虚拟键盘输入登录密码。安装后还要设置 PIN 或手势才会启用。")
             : OPDL10n.s(en: "The large-button PIN and pattern Lock Screen is missing from the background service package. Update OPDUnlock and install it here.", zh: "大按钮 PIN / 手势锁屏没有安装，后台服务的安装包里也没有它。更新 OPDUnlock 组件后可以在这里安装。"))
        HStack(spacing: 6) {
            if canInstall {
                actionPill(icon: "square.and.arrow.down", label: unlockStore.busy ? OPDL10n.s(en: "Please wait", zh: "请稍候") : OPDL10n.s(en: "Install", zh: "安装")) {
                    editor = .none
                    setInstalled(true)
                }
                .disabled(unlockStore.busy)
            }
            syncPasswordPill
        }
    }

    @ViewBuilder
    private var installedRows: some View {
        // Master Enable / Disable switch
        HStack {
            Text(OPDL10n.s(en: "Enable large-button PIN/pattern lock", zh: "启用大按钮 PIN / 手势锁屏"))
                .font(.system(size: 11.5, weight: .medium))
                .foregroundStyle(.white.opacity(0.95))
            Spacer()
            Toggle("", isOn: Binding(
                get: { unlockStore.authdbEnabled },
                set: { wantOn in
                    if !wantOn {
                        editor = .disableAuth
                        macosPassword = ""
                        localMsg = ""
                    } else if unlockStore.pinEnabled || unlockStore.patternEnabled {
                        editor = .enableAuth
                        macosPassword = ""
                        localMsg = ""
                    } else {
                        editor = .pin
                        macosPassword = ""
                        newPin = ""
                        localMsg = ""
                    }
                }
            ))
            .labelsHidden()
            .toggleStyle(.switch)
            .controlSize(.mini)
        }

        if !unlockStore.authdbEnabled {
            Text(OPDL10n.s(en: "The system Lock Screen is active. Tap the locked screen to show the onscreen keyboard and sign in with your login password.", zh: "正在使用系统锁屏。锁屏后点一下屏幕，虚拟键盘会自动弹出，用登录密码解锁。"))
                .font(.system(size: 10.5))
                .foregroundStyle(.white.opacity(0.78))
                .fixedSize(horizontal: false, vertical: true)
        }

        // Default Unlock Method picker
        HStack {
            Text(OPDL10n.s(en: "Default mode", zh: "默认方式"))
                .font(.system(size: 11.5, weight: .medium))
                .foregroundStyle(.white.opacity(0.92))
            Spacer()
            HStack(spacing: 4) {
                modeChoiceChip(OPDL10n.s(en: "PIN", zh: "PIN 密码"), icon: "circle.grid.3x3.fill",
                               active: unlockStore.defaultMode == "pin",
                               enabled: unlockStore.pinEnabled) {
                    unlockStore.updatePrefs(defaultMode: "pin")
                }
                modeChoiceChip(OPDL10n.s(en: "3×3 Pattern", zh: "九宫格手势"), icon: "point.3.connected.trianglepath.dotted",
                               active: unlockStore.defaultMode == "pattern",
                               enabled: unlockStore.patternEnabled) {
                    unlockStore.updatePrefs(defaultMode: "pattern")
                }
            }
        }

        // One-handed bias picker
        HStack {
            Text(OPDL10n.s(en: "One-handed bias", zh: "单手偏置"))
                .font(.system(size: 11.5, weight: .medium))
                .foregroundStyle(.white.opacity(0.92))
            Spacer()
            HStack(spacing: 4) {
                handChoiceChip(OPDL10n.s(en: "Left", zh: "偏左"), icon: "arrow.left.to.line", key: "left")
                handChoiceChip(OPDL10n.s(en: "Center", zh: "居中"), icon: "align.horizontal.center.fill", key: "center")
                handChoiceChip(OPDL10n.s(en: "Right", zh: "偏右"), icon: "arrow.right.to.line", key: "right")
            }
            .disabled(!configured)
            .opacity(configured ? 1 : 0.45)
        }

        // Hide pattern trail toggle
        HStack {
            Text(OPDL10n.s(en: "Gesture privacy mode (hidden connections)", zh: "手势隐私模式（隐藏连线）"))
                .font(.system(size: 11.5, weight: .medium))
                .foregroundStyle(.white.opacity(0.92))
            Spacer()
            Toggle("", isOn: Binding(
                get: { unlockStore.hidePattern },
                set: { unlockStore.updatePrefs(hidePattern: $0) }
            ))
            .disabled(!configured)
            .labelsHidden()
            .toggleStyle(.switch)
            .controlSize(.mini)
        }

        // Lockout status indicator if non-zero
        if unlockStore.failCount > 0 || unlockStore.forceNativePassword {
            HStack(spacing: 6) {
                Image(systemName: "exclamationmark.triangle.fill")
                    .font(.system(size: 11))
                    .foregroundStyle(.orange)
                Text(unlockStore.forceNativePassword
                     ? OPDL10n.s(en: "Locked: Use your macOS password to unlock", zh: "已锁定：需使用系统密码解锁")
                     : OPDL10n.s(en: "Failed attempts: \(unlockStore.failCount)", zh: "累计错误 \(unlockStore.failCount) 次"))
                    .font(.system(size: 10.5, weight: .medium))
                    .foregroundStyle(.white.opacity(0.88))
                Spacer()
            }
        }

        // Action buttons: Set PIN / Record Pattern / Sync Password
        HStack(spacing: 6) {
            actionPill(icon: "circle.grid.3x3.fill",
                       label: unlockStore.pinEnabled ? OPDL10n.s(en: "Change PIN", zh: "改 PIN") : OPDL10n.s(en: "Set PIN", zh: "设 PIN")) {
                editor = (editor == .pin) ? .none : .pin
                macosPassword = ""
                newPin = ""
                localMsg = ""
            }
            actionPill(icon: "point.3.connected.trianglepath.dotted",
                       label: unlockStore.patternEnabled ? OPDL10n.s(en: "Change gesture", zh: "改手势") : OPDL10n.s(en: "Record gestures", zh: "录手势")) {
                editor = (editor == .pattern) ? .none : .pattern
                macosPassword = ""
                recordedPattern = []
                localMsg = ""
            }
            syncPasswordPill
        }
        if editor != .removePlugin {
            actionPill(icon: "trash", label: OPDL10n.s(en: "Remove Touch Unlock", zh: "移除触控解锁")) {
                editor = .removePlugin
                macosPassword = ""
                localMsg = ""
            }
            .disabled(unlockStore.busy)
        }
    }

    private func setInstalled(_ install: Bool) {
        unlockStore.setInstalled(install) { _, _ in }
    }

    @ViewBuilder
    private var editorDrawer: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(editorTitle)
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(.white.opacity(0.9))

            if editor == .syncPassword, let hint = opdPasswordSyncHint(pin: asksForPin, pattern: asksForPattern) {
                note(hint)
            }
            if editor == .removePlugin {
                note(OPDL10n.s(en: "This restores the system Lock Screen, then removes the PIN and pattern interface and any saved PIN or pattern. Your login password stays the same.", zh: "会先恢复系统锁屏，再删除 PIN / 手势锁屏和已保存的 PIN、手势。登录密码不变。"))
            }

            // Explicit .labelsHidden() + prompt prevents macOS grouped Form from turning the
            // placeholder title into an unclickable left-side static label and hiding the actual
            // plain NSSecureTextField at the trailing edge.
            HStack(spacing: 6) {
                SecureField(
                    "",
                    text: $macosPassword,
                    prompt: Text(OPDL10n.s(en: "Enter your current macOS login password", zh: "输入当前 macOS 登录密码校验")).foregroundStyle(Color.white.opacity(0.55))
                )
                .labelsHidden()
                .textFieldStyle(.plain)
                .font(.system(size: 12))
                .foregroundStyle(.white)
                .frame(maxWidth: .infinity, alignment: .leading)
                .focused($focusedField, equals: .macosPassword)
                .onSubmit {
                    if asksForPin {
                        focusedField = .newPin
                    } else {
                        commitEditor()
                    }
                }

                if !macosPassword.isEmpty {
                    Button {
                        macosPassword = ""
                        focusedField = .macosPassword
                    } label: {
                        Image(systemName: "xmark.circle.fill")
                            .font(.system(size: 12))
                            .foregroundStyle(.white.opacity(0.60))
                    }
                    .buttonStyle(.plain)
                    .help(OPDL10n.s(en: "Clear entered password", zh: "清空已输入密码"))
                }

                if let onRequestKeyboard {
                    Button {
                        focusedField = .macosPassword
                        onRequestKeyboard(true)
                    } label: {
                        Image(systemName: "keyboard")
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(.white.opacity(0.84))
                            .frame(width: 24, height: 22)
                            .background(Color.white.opacity(0.14), in: RoundedRectangle(cornerRadius: 6, style: .continuous))
                    }
                    .buttonStyle(.plain)
                    .help(OPDL10n.s(en: "Bring up the virtual keyboard", zh: "呼出虚拟键盘"))
                }
            }
            .padding(.horizontal, 10)
            .padding(.vertical, 6)
            .background(
                RoundedRectangle(cornerRadius: 8, style: .continuous)
                    .fill(Color.white.opacity(0.14))
                    .overlay(
                        RoundedRectangle(cornerRadius: 8, style: .continuous)
                            .stroke(
                                focusedField == .macosPassword ? kUnlockBlue.opacity(0.95) : Color.white.opacity(0.16),
                                lineWidth: focusedField == .macosPassword ? 1.25 : 0.75
                            )
                    )
            )
            .contentShape(Rectangle())
            .onTapGesture {
                focusedField = .macosPassword
                onRequestKeyboard?(false)
            }

            if asksForPin {
                HStack(spacing: 6) {
                    SecureField(
                        "",
                        text: $newPin,
                        prompt: Text(editor == .syncPassword ? OPDL10n.s(en: "Enter your current PIN", zh: "输入现在使用的 PIN") : OPDL10n.s(en: "Enter a 4–8 digit PIN", zh: "输入 4–8 位数字 PIN")).foregroundStyle(Color.white.opacity(0.55))
                    )
                    .labelsHidden()
                    .textFieldStyle(.plain)
                    .font(.system(size: 12))
                    .foregroundStyle(.white)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .focused($focusedField, equals: .newPin)
                    .onSubmit {
                        commitEditor()
                    }

                    if !newPin.isEmpty {
                        Button {
                            newPin = ""
                            focusedField = .newPin
                        } label: {
                            Image(systemName: "xmark.circle.fill")
                                .font(.system(size: 12))
                                .foregroundStyle(.white.opacity(0.60))
                        }
                        .buttonStyle(.plain)
                        .help(OPDL10n.s(en: "Clear entered PIN", zh: "清空已输入 PIN"))
                    }
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .fill(Color.white.opacity(0.14))
                        .overlay(
                            RoundedRectangle(cornerRadius: 8, style: .continuous)
                                .stroke(
                                    focusedField == .newPin ? kUnlockBlue.opacity(0.95) : Color.white.opacity(0.16),
                                    lineWidth: focusedField == .newPin ? 1.25 : 0.75
                                )
                        )
                )
                .contentShape(Rectangle())
                .onTapGesture {
                    focusedField = .newPin
                    onRequestKeyboard?(false)
                }
            }

            if asksForPattern {
                HStack {
                    Spacer()
                    OPDMiniPatternRecorder(recordedNodes: $recordedPattern)
                    Spacer()
                }
                Text(recordedPattern.count >= 4
                     ? OPDL10n.s(en: "\(recordedPattern.count) nodes recorded", zh: "已录制 \(recordedPattern.count) 个节点")
                     : (editor == .syncPassword ? OPDL10n.s(en: "Draw your current pattern once", zh: "请画一遍现在使用的手势") : OPDL10n.s(en: "Connect at least 4 nodes", zh: "请至少连接 4 个节点")))
                    .font(.system(size: 10.5))
                    .foregroundStyle(.white.opacity(0.75))
            }

            if !localMsg.isEmpty {
                Text(localMsg)
                    .font(.system(size: 10.5, weight: .medium))
                    .foregroundStyle(localErr ? Color.red.opacity(0.95) : Color.green)
            }

            HStack(spacing: 8) {
                Button(OPDL10n.s(en: "Cancel", zh: "取消")) {
                    focusedField = nil
                    editor = .none
                    macosPassword = ""
                    newPin = ""
                    recordedPattern = []
                }
                .buttonStyle(.plain)
                .font(.system(size: 11, weight: .medium))
                .foregroundStyle(.white.opacity(0.82))
                .padding(.horizontal, 10)
                .padding(.vertical, 5)
                .background(Color.white.opacity(0.14), in: Capsule())

                Spacer()

                Button(unlockStore.busy ? OPDL10n.s(en: "Verifying...", zh: "校验中...") : editorAction) {
                    commitEditor()
                }
                .buttonStyle(.plain)
                .disabled(unlockStore.busy)
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(kUnlockBlue)
                .padding(.horizontal, 12)
                .padding(.vertical, 5)
                .background(Color.white, in: Capsule())
            }
        }
        .padding(10)
        .background(Color.black.opacity(0.24), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
    }

    private var editorTitle: String {
        switch editor {
        case .pin:          return OPDL10n.s(en: "Set/modify numeric PIN (4–8 digits)", zh: "设置 / 修改数字 PIN（4–8 位）")
        case .pattern:      return OPDL10n.s(en: "Record 3×3 unlock pattern", zh: "录制 3×3 九宫格解锁手势")
        case .enableAuth:   return OPDL10n.s(en: "Verify your macOS password to enable touch unlock", zh: "校验系统密码以启用触控锁屏")
        case .disableAuth:  return OPDL10n.s(en: "Verify your macOS password to disable touch unlock", zh: "校验系统密码以停用触控锁屏")
        case .removePlugin: return OPDL10n.s(en: "Verify your login password to remove the touch Lock Screen", zh: "校验系统密码以移除触控锁屏")
        case .syncPassword: return OPDL10n.s(en: "Sync automatic login and touch unlock after changing your login password in System Settings", zh: "在系统设置改过登录密码后，更新自动登录和触控解锁")
        case .confirmControlCenter: return OPDL10n.s(en: "Enter your account’s login password to confirm this Control Center", zh: "输入当前账户的登录密码，确认这个控制中心")
        case .none:         return ""
        }
    }

    private var editorAction: String {
        switch editor {
        case .pin, .pattern: return OPDL10n.s(en: "Save", zh: "保存")
        case .enableAuth: return OPDL10n.s(en: "Enable", zh: "启用")
        case .disableAuth: return OPDL10n.s(en: "Disable", zh: "停用")
        case .removePlugin: return OPDL10n.s(en: "Remove", zh: "移除")
        case .syncPassword: return OPDL10n.s(en: "Sync", zh: "同步")
        case .confirmControlCenter, .none: return OPDL10n.s(en: "Confirm", zh: "确认")
        }
    }

    private func commitEditor() {
        localMsg = ""
        localErr = false
        guard !macosPassword.isEmpty else {
            localErr = true; localMsg = OPDL10n.s(en: "Please enter your current macOS login password first", zh: "请先输入当前 macOS 登录密码"); return
        }
        let pw = macosPassword
        switch editor {
        case .syncPassword:
            if asksForPin && newPin.isEmpty {
                localErr = true; localMsg = OPDL10n.s(en: "Enter your current PIN", zh: "请输入现在使用的 PIN"); return
            }
            if asksForPattern && recordedPattern.count < 4 {
                localErr = true; localMsg = OPDL10n.s(en: "Draw your current pattern once", zh: "请画一遍现在使用的手势"); return
            }
            unlockStore.syncPassword(password: pw, pin: asksForPin ? newPin : nil,
                                     pattern: asksForPattern ? recordedPattern : nil) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = ""; newPin = ""; recordedPattern = [] }
                else { localErr = true; localMsg = msg }
            }
        case .pin:
            let digits = newPin.filter(\.isNumber)
            guard digits.count >= 4 && digits.count <= 8 && digits == newPin else {
                localErr = true; localMsg = OPDL10n.s(en: "PIN must be 4–8 digits", zh: "PIN 需为 4–8 位纯数字"); return
            }
            unlockStore.savePin(pin: digits, password: pw, autoEnable: !unlockStore.authdbEnabled) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = ""; newPin = "" }
                else { localErr = true; localMsg = msg }
            }
        case .pattern:
            guard recordedPattern.count >= 4 else {
                localErr = true; localMsg = OPDL10n.s(en: "Gestures need to be connected to at least 4 nodes", zh: "手势至少需连接 4 个节点"); return
            }
            unlockStore.savePattern(nodes: recordedPattern, password: pw, autoEnable: !unlockStore.authdbEnabled) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = ""; recordedPattern = [] }
                else { localErr = true; localMsg = msg }
            }
        case .enableAuth:
            unlockStore.enableUnlock(password: pw) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .disableAuth:
            unlockStore.disableUnlock(password: pw) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .removePlugin:
            unlockStore.setInstalled(false, password: pw) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .confirmControlCenter:
            unlockStore.confirmControlCenter(password: pw) { ok, msg in
                if ok { focusedField = nil; editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .none:
            break
        }
    }

    @ViewBuilder
    private func modeChoiceChip(_ title: String, icon: String, active: Bool, enabled: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 3) {
                Image(systemName: icon).font(.system(size: 9.5, weight: .semibold))
                Text(title).font(.system(size: 10.5, weight: .semibold))
            }
            .foregroundStyle(active ? kUnlockBlue : .white.opacity(enabled ? 0.90 : 0.40))
            .padding(.horizontal, 7)
            .padding(.vertical, 3)
            .background(active ? Color.white : Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
        .disabled(!enabled)
    }

    @ViewBuilder
    private func handChoiceChip(_ title: String, icon: String, key: String) -> some View {
        let on = (unlockStore.handedness == key)
        Button {
            unlockStore.updatePrefs(handedness: key)
        } label: {
            HStack(spacing: 3) {
                Image(systemName: icon).font(.system(size: 9, weight: .semibold))
                Text(title).font(.system(size: 10, weight: .semibold))
            }
            .foregroundStyle(on ? kUnlockBlue : .white.opacity(0.88))
            .padding(.horizontal, 7)
            .padding(.vertical, 3)
            .background(on ? Color.white : Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
    }

    @ViewBuilder
    private func actionPill(icon: String, label: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: icon).font(.system(size: 10, weight: .semibold))
                Text(label).font(.system(size: 10.5, weight: .semibold))
            }
            .foregroundStyle(.white)
            .padding(.horizontal, 8)
            .padding(.vertical, 5)
            .frame(maxWidth: .infinity)
            .background(Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
    }
}
