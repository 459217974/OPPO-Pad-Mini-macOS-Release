// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-unlockd — root LaunchDaemon for OPPO Pad Mini (OPD2515), always installed.
//
// Independent of the PIN lock screen: display orientation and scale for the login window, power preferences (long press,
// automatic brightness, charge limit, cover), idle display-off, the audiomxd spin guard, making the login password
// changeable, bringing /etc/kcpassword up to date after the password was changed, and checking and keeping "Require password
// after display is turned off" (OPDScreenLockDelay.h), and starting the virtual keyboard on the lock screen of a restored
// session (OPDSessionAgents.h).
//
// For the optional OPDUnlockPlugin.bundle: vault.json + lockout.json (0600 root:wheel), PIN and pattern checks, the login
// rights, the HID trackpad<->touch switch on the lock screen, and installing and removing the plugin itself.
//
// The control center talks to the Mach service in OPDUnlockXpc.h, everyone else to /var/run/org.unixnu.opdunlock.sock.
// OPDPeerTrust.h decides who is calling, OPDServiceCommands.h what they may do.

#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import <os/log.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include "OPDIdleDisplayMonitor.h"
#include "OPDPowerStateRelay.h"
#include "OPDScreenLockDelay.h"
#include "OPDSessionAgents.h"
#include "OPDIdleDisplayPreferences.h"
#include <pwd.h>
#include <signal.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <chrono>
#include <cstring>
#include <ctime>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "OPDAudioSpinGuard.h"
#include "OPDPeerIdentity.h"
#include "OPDServiceCommands.h"
#include "OPDUnlockCore.h"
#include "OPDUnlockSystem.h"
#include "OPDUnlockXpc.h"

using namespace opd_unlock;
using namespace opd_unlock_sys;

namespace {

std::mutex gStateMutex;
std::mutex gPowerPrefsMutex; // power_prefs.json and the kernel switches it holds
HidTouchModeGuard gHidGuard;
volatile sig_atomic_t gRunning = 1;

void onSignal(int) {
    gRunning = 0;
}

class AudioSpinGuardRuntime {
public:
    void start() {
        mach_timebase_info(&tb_);
        if (tb_.numer == 0 || tb_.denom == 0) {
            tb_.numer = 1;
            tb_.denom = 1;
        }
        queue_ = dispatch_queue_create("org.unixnu.opdunlock.audioguard", DISPATCH_QUEUE_SERIAL);

        SCDynamicStoreContext ctx = {0, this, nullptr, nullptr, nullptr};
        store_ = SCDynamicStoreCreate(kCFAllocatorDefault, CFSTR("org.unixnu.opd-unlockd.audioguard"),
                                      &AudioSpinGuardRuntime::onStoreCallback, &ctx);
        if (store_) {
            CFStringRef consoleKey = SCDynamicStoreKeyCreateConsoleUser(kCFAllocatorDefault);
            if (consoleKey) {
                CFArrayRef keys = CFArrayCreate(kCFAllocatorDefault,
                                                reinterpret_cast<const void **>(&consoleKey),
                                                1, &kCFTypeArrayCallBacks);
                if (keys) {
                    SCDynamicStoreSetNotificationKeys(store_, keys, nullptr);
                    CFRelease(keys);
                }
                CFRelease(consoleKey);
            }
            SCDynamicStoreSetDispatchQueue(store_, queue_);
        }

        timer_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue_);
        dispatch_source_set_timer(timer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        dispatch_source_set_event_handler(timer_, ^{
            this->onTimerTickLocked();
        });
        dispatch_resume(timer_);

        dispatch_sync(queue_, ^{
            started_ = true;
            consoleIsUid0_ = queryConsoleIsUid0Locked(/*fallbackValue=*/false);
            AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
            AudioSpinDecision d = guard_.onDaemonStartup(consoleIsUid0_, p.pid, p.isStopped);
            applyDecisionLocked(d, "startup");
            reconcileTimerLocked();
        });
    }

    void notifyTouchAcquire() {
        if (!queue_) return;
        dispatch_sync(queue_, ^{
            if (!started_) return;
            touchAcquired_ = true;
            consoleIsUid0_ = queryConsoleIsUid0Locked(consoleIsUid0_);
            reconcileTimerLocked();
        });
    }

    void notifyTouchRelease() {
        if (!queue_) return;
        dispatch_sync(queue_, ^{
            if (!started_) return;
            touchAcquired_ = false;
            AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
            AudioSpinDecision d = guard_.onTouchRelease(p.pid, p.isStopped);
            applyDecisionLocked(d, "touch_release");
            consoleIsUid0_ = queryConsoleIsUid0Locked(/*fallbackValue=*/false);
            reconcileTimerLocked();
        });
    }

    void shutdown() {
        if (!queue_) return;
        dispatch_sync(queue_, ^{
            if (!started_) return;
            started_ = false;
            touchAcquired_ = false;
            if (timer_) {
                dispatch_source_cancel(timer_);
                timer_ = nullptr;
                timerMode_ = TimerMode::Off;
            }
            if (store_) {
                SCDynamicStoreSetDispatchQueue(store_, nullptr);
                CFRelease(store_);
                store_ = nullptr;
            }
            AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
            AudioSpinDecision d = guard_.onDaemonShutdown(p.pid, p.isStopped);
            applyDecisionLocked(d, "shutdown");
        });
    }

private:
    struct AudioMxdProbe {
        int32_t  pid        = -1;
        uint64_t cpuTimeNs  = 0;
        bool     hasCpuTime = false;
        bool     isStopped  = false;
    };

    static void onStoreCallback(SCDynamicStoreRef, CFArrayRef, void *info) {
        auto *self = static_cast<AudioSpinGuardRuntime *>(info);
        if (self) self->onConsoleStoreChangedLocked();
    }

    bool queryConsoleIsUid0Locked(bool fallbackValue) const {
        uid_t uid = 0;
        gid_t gid = 0;
        CFStringRef cfUser = SCDynamicStoreCopyConsoleUser(store_, &uid, &gid);
        if (!cfUser) {
            const int scErr = SCError();
            if (scErr == kSCStatusOK || scErr == kSCStatusNoKey) {
                return isConsoleAtLoginWindow(false, 0u, "");
            }
            return fallbackValue;
        }
        char buf[256] = {};
        std::string user;
        if (CFStringGetCString(cfUser, buf, sizeof(buf), kCFStringEncodingUTF8)) {
            user = buf;
        }
        CFRelease(cfUser);
        return isConsoleAtLoginWindow(true, static_cast<uint32_t>(uid), user);
    }

    bool verifyAudioMxdPid(int32_t pid, bool *outStopped = nullptr) const {
        if (pid <= 1) return false;
        struct proc_bsdshortinfo si = {};
        if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &si, sizeof(si)) != static_cast<int>(sizeof(si))) {
            return false;
        }
        char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
        const int pathLen = proc_pidpath(pid, pathBuf, sizeof(pathBuf));
        const std::string path = (pathLen > 0) ? std::string(pathBuf) : std::string();
        if (!isExpectedAudioMxdProcess(si.pbsi_comm, path)) {
            return false;
        }
        if (outStopped) {
            *outStopped = (si.pbsi_status == SSTOP);
        }
        return true;
    }

    AudioMxdProbe probeAudioMxdLocked(bool needCpuTime) {
        AudioMxdProbe out;
        bool stopped = false;
        if (cachedPid_ > 1 && verifyAudioMxdPid(cachedPid_, &stopped)) {
            out.pid = cachedPid_;
            out.isStopped = stopped;
        } else {
            cachedPid_ = -1;
            const int count = proc_listallpids(nullptr, 0);
            if (count > 0) {
                std::vector<pid_t> pids(static_cast<size_t>(count) + 64u, 0);
                const int n = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
                for (int i = 0; i < n; ++i) {
                    const pid_t pid = pids[static_cast<size_t>(i)];
                    if (pid <= 1) continue;
                    struct proc_bsdshortinfo si = {};
                    if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &si, sizeof(si)) != static_cast<int>(sizeof(si))) {
                        continue;
                    }
                    if (std::strcmp(si.pbsi_comm, "audiomxd") != 0) continue;
                    char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
                    const int pathLen = proc_pidpath(pid, pathBuf, sizeof(pathBuf));
                    const std::string path = (pathLen > 0) ? std::string(pathBuf) : std::string();
                    if (!isExpectedAudioMxdProcess(si.pbsi_comm, path)) continue;
                    cachedPid_ = static_cast<int32_t>(pid);
                    out.pid = cachedPid_;
                    out.isStopped = (si.pbsi_status == SSTOP);
                    break;
                }
            }
        }
        if (needCpuTime && out.pid > 1) {
            struct proc_taskinfo ti = {};
            if (proc_pidinfo(out.pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) == static_cast<int>(sizeof(ti))) {
                out.cpuTimeNs = machTicksToNs(ti.pti_total_user + ti.pti_total_system, tb_.numer, tb_.denom);
                out.hasCpuTime = true;
            }
        }
        return out;
    }

    void onConsoleStoreChangedLocked() {
        if (!started_) return;
        consoleIsUid0_ = queryConsoleIsUid0Locked(consoleIsUid0_);
        if (!consoleIsUid0_) {
            touchAcquired_ = false;
        }
        AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
        AudioSpinDecision d = guard_.onConsoleUserChanged(consoleIsUid0_, p.pid, p.isStopped);
        applyDecisionLocked(d, "console_user_changed");
        reconcileTimerLocked();
    }

    void onTimerTickLocked() {
        if (!started_) return;
        consoleIsUid0_ = queryConsoleIsUid0Locked(consoleIsUid0_);
        if (!consoleIsUid0_) {
            touchAcquired_ = false;
        }
        AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/consoleIsUid0_);
        AudioSpinSample s;
        s.nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        s.consoleIsUid0 = consoleIsUid0_;
        s.touchAcquired = touchAcquired_;
        s.targetPid = p.pid;
        s.targetCpuTimeNs = p.cpuTimeNs;
        s.targetCpuTimeValid = p.hasCpuTime;
        s.targetIsStopped = p.isStopped;
        AudioSpinDecision d = guard_.evaluateSample(s);
        applyDecisionLocked(d, "tick");
        reconcileTimerLocked();
    }

    void applyDecisionLocked(const AudioSpinDecision &d, const char *reason) {
        if (d.action == AudioSpinAction::StopTarget && d.actionPid > 1) {
            if (!verifyAudioMxdPid(d.actionPid) || kill(d.actionPid, SIGSTOP) != 0) {
                guard_.onStopSignalFailed();
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] audio_spin_guard SIGSTOP skipped/failed pid=%d reason=%{public}s",
                       d.actionPid, reason);
            } else if (d.throttleChanged) {
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] audio_spin_guard throttle on: audiomxd pid=%d cpu=%.1f%% reason=%{public}s",
                       d.actionPid, static_cast<double>(d.cpuPermille) / 10.0, reason);
            }
        } else if (d.action == AudioSpinAction::ResumeTarget && d.actionPid > 1) {
            if (verifyAudioMxdPid(d.actionPid)) {
                const int rc = kill(d.actionPid, SIGCONT);
                // One line per resume that is not part of a throttle cycle, or that failed.
                if (rc != 0 || !guard_.isThrottling()) {
                    os_log(OS_LOG_DEFAULT,
                           "[opd-unlockd] audio_spin_guard SIGCONT audiomxd pid=%d rc=%d reason=%{public}s",
                           d.actionPid, rc, reason);
                }
            }
        } else if (d.throttleChanged) {
            os_log(OS_LOG_DEFAULT,
                   "[opd-unlockd] audio_spin_guard throttle off reason=%{public}s", reason);
        }
    }

    void reconcileTimerLocked() {
        if (!timer_) return;
        if (guard_.isThrottling()) {
            // One shot at the end of the current window; the tick re-arms it for the next one.
            const uint64_t left = guard_.windowRemainingNs(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
            dispatch_source_set_timer(timer_,
                                      dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(left)),
                                      DISPATCH_TIME_FOREVER,
                                      5ULL * NSEC_PER_MSEC);
            timerMode_ = TimerMode::Window;
            return;
        }
        const TimerMode want = guard_.shouldPoll(consoleIsUid0_, touchAcquired_) ? TimerMode::Poll
                                                                                : TimerMode::Off;
        if (want == timerMode_) return;
        if (want == TimerMode::Poll) {
            dispatch_source_set_timer(timer_,
                                      dispatch_time(DISPATCH_TIME_NOW, 100LL * NSEC_PER_MSEC),
                                      1ULL * NSEC_PER_SEC,
                                      100ULL * NSEC_PER_MSEC);
        } else {
            dispatch_source_set_timer(timer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        }
        timerMode_ = want;
    }

    enum class TimerMode : uint8_t { Off, Poll, Window };

    dispatch_queue_t          queue_         = nullptr;
    dispatch_source_t         timer_         = nullptr;
    SCDynamicStoreRef         store_         = nullptr;
    mach_timebase_info_data_t tb_            = {1, 1};
    AudioSpinGuard            guard_;
    bool                      touchAcquired_ = false;
    bool                      consoleIsUid0_ = false;
    TimerMode                 timerMode_     = TimerMode::Off;
    bool                      started_       = false;
    int32_t                   cachedPid_     = -1;
};

AudioSpinGuardRuntime gAudioSpinGuard;

const std::string &daemonTeam() {
    static const std::string team = ownTeam();
    return team;
}

struct PeerInfo {
    pid_t pid = -1;
    uid_t uid = 65534;
    uint32_t audit = 0;
    std::string path;
    audit_token_t token{};
    bool hasToken = false;
    bool namedByMessage = false;
    PeerRole role = PeerRole::None;
    bool isRoot = false;
    bool isSecurityAgentHelper = false;
    bool isTrustedUi = false;
};

void setRole(PeerInfo &p, PeerRole role) {
    p.role = role;
    p.isRoot = role == PeerRole::Root;
    p.isSecurityAgentHelper = role == PeerRole::SecurityAgentHelper;
    p.isTrustedUi = role != PeerRole::None;
}

void identify(PeerInfo &p) {
    if (p.hasToken) {
        p.pid = audit_token_to_pid(p.token);
        p.audit = static_cast<uint32_t>(audit_token_to_asid(p.token));
        char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath_audittoken(&p.token, pathBuf, sizeof(pathBuf)) > 0) {
            p.path = pathBuf;
        }
    }
    const std::string ui = controlCenterRequirement(daemonTeam(), daemonTeam().empty() ? loadConfirmedControlCenter() : "");
    setRole(p, classifyPeer({p.uid, p.namedByMessage}, ui, [&](const std::string &req, bool needsLv) {
        return p.hasToken && runningCodeSatisfies(p.token, req, needsLv);
    }));
}

PeerInfo messagePeer(const audit_token_t &sender) {
    PeerInfo p;
    p.token = sender;
    p.hasToken = p.namedByMessage = true;
    p.uid = audit_token_to_euid(sender);
    identify(p);
    return p;
}

PeerInfo socketPeer(int fd) {
    PeerInfo p;
    struct xucred cred = {};
    socklen_t clen = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) == 0 &&
        cred.cr_version == XUCRED_VERSION) {
        p.uid = cred.cr_uid;
    }
    p.hasToken = readPeerToken(fd, p.token) && audit_token_to_euid(p.token) == p.uid;
    identify(p);
    return p;
}

std::string jsonBool(bool b) { return b ? "true" : "false"; }

std::string idleDisplayFields() {
    bool available = false;
    const int mode = idleDisplayMode(available);
    return ",\"idleDisplayMode\":" + std::to_string(mode) +
           ",\"idleDisplayEnabled\":" + jsonBool(mode == 2) +
           ",\"idleDisplayAvailable\":" + jsonBool(available);
}

// Never coerce strings, numeric booleans, floats or conflicting fields into
// a privileged change. Check the top-level command as well as the payload.
int requestedIdleMode(const std::string &req) {
    NSData *data = [NSData dataWithBytes:req.data() length:req.size()];
    NSDictionary *dict = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![dict isKindOfClass:NSDictionary.class] ||
        ![dict[@"cmd"] isEqual:@"set_idle_display_enable"]) return -1;
    NSNumber *enabled = dict[@"enabled"], *mode = dict[@"mode"];
    if (enabled) {
        if (mode || CFGetTypeID((__bridge CFTypeRef)enabled) != CFBooleanGetTypeID()) return -1;
        return opd_idle::modeForEnabled(enabled.boolValue);
    }
    if (![mode isKindOfClass:NSNumber.class] ||
        CFGetTypeID((__bridge CFTypeRef)mode) != CFNumberGetTypeID() ||
        CFNumberIsFloatType((__bridge CFNumberRef)mode) ||
        mode.longLongValue < 0 || mode.unsignedLongLongValue > 2) return -1;
    return mode.intValue;
}

// What the control center has to know about itself: "ok", "confirm" (self-built, waits for confirm_control_center) or
// "mismatch" (signed by someone else than opd-unlockd).
const char *controlCenterTrust(const PeerInfo &peer) {
    if (peer.isTrustedUi) return "ok";
    return daemonTeam().empty() ? "confirm" : "mismatch";
}

std::string buildStatusJson(const PeerInfo &peer) {
    VaultEnvelope env;
    bool vaultExists = (access(kVaultPath, F_OK) == 0);
    bool vaultOk = vaultExists && loadVault(env);
    bool vaultCorrupt = vaultExists && !vaultOk;
    LockoutState lst = loadLockout();
    LockoutDecision dec = evaluateLockout(lst, static_cast<int64_t>(std::time(nullptr)));
    DisplayAlignState dst;
    bool dstPresent = loadDisplayState(dst);
    PowerPrefs prefs;
    (void)loadPowerPrefs(prefs);

    const bool authdb = isAuthDbEnabled();

    std::string resp = "{";
    resp += "\"ok\":true";
    resp += ",\"authdbEnabled\":" + jsonBool(authdb);
    resp += ",\"autoLoginBlocked\":" +
            jsonBool(autoLoginBlockedByUnlock(authdb, vaultOk && env.pinSlot.enabled, vaultOk && env.patternSlot.enabled));
    resp += ",\"autoLoginEnabled\":" + jsonBool(isAutoLoginEnabled());
    if (peer.role == PeerRole::ControlCenter || peer.isRoot) {
        const NextBootAutoLogin next = checkNextBootAutoLogin();
        resp += ",\"autoLoginNextBoot\":" + jsonBool(next == NextBootAutoLogin::On);
        resp += ",\"autoLoginOldPassword\":" + jsonBool(next == NextBootAutoLogin::OldPassword);
    } else {
        resp += ",\"autoLoginNextBoot\":" + jsonBool(isAutoLoginOnAtNextBoot());
    }
    resp += ",\"devAutoLoginBootArg\":" + jsonBool(isDevAutoLoginBootArgEnabled());
    resp += ",\"bootAutoLoginDone\":" + jsonBool(hasBootAutoLoginMarker());
    resp += ",\"vaultPresent\":" + jsonBool(vaultOk);
    resp += ",\"vaultCorrupt\":" + jsonBool(vaultCorrupt);
    resp += ",\"username\":\"" + json_detail::escape(vaultOk ? env.username : "macos") + "\"";
    resp += ",\"pinEnabled\":" + jsonBool(vaultOk && env.pinSlot.enabled);
    resp += ",\"pinLength\":" + std::to_string(vaultOk && env.pinSlot.enabled ? env.pinSlot.pinLength : 4u);
    resp += ",\"patternEnabled\":" + jsonBool(vaultOk && env.patternSlot.enabled);
    resp += ",\"defaultMode\":\"" + json_detail::escape(vaultOk ? env.defaultMode : "pin") + "\"";
    resp += ",\"handedness\":\"" + json_detail::escape(vaultOk ? env.handedness : "center") + "\"";
    resp += ",\"hidePattern\":" + jsonBool(vaultOk && env.hidePattern);
    resp += ",\"failCount\":" + std::to_string(dec.failCount);
    resp += ",\"cooldownRemaining\":" + std::to_string(dec.cooldownRemaining);
    resp += ",\"triesUntilNextLock\":" + std::to_string(dec.triesUntilNextLock);
    resp += ",\"forceNativePassword\":" + jsonBool(dec.forceNativePassword);
    resp += ",\"displayStatePresent\":" + jsonBool(dstPresent);
    resp += ",\"displayRotationDeg\":" + std::to_string(dstPresent ? dst.rotationDeg : 0u);
    resp += ",\"displayScaleMilli\":" + std::to_string(dstPresent ? dst.scaleMilli : kDefaultDisplayScaleMilli);
    resp += ",\"autoRotateEnable\":" + jsonBool(dstPresent ? dst.autoRotateEnable : true);
    resp += ",\"autoRotateLandscapeOnly\":" + jsonBool(dstPresent && dst.autoRotateLandscapeOnly);
    resp += ",\"rotationLocked\":" + jsonBool(dstPresent ? dst.rotationLocked : false);
    resp += ",\"dynamicVolumeKeys\":" + jsonBool(dstPresent ? dst.dynamicVolumeKeys : true);
    resp += idleDisplayFields();
    resp += ",\"savedSwitches\":" + savedSwitchesJson(prefs);
    resp += ",\"chargeChime\":" + jsonBool(chargeChimeOn(prefs));
    resp += ",\"pluginInstalled\":" + jsonBool(isPluginBundle(kPluginBundle));
    resp += ",\"pluginAvailable\":" + jsonBool(isPluginBundle(kPackagedPlugin));
    resp += std::string(",\"controlCenterTrust\":\"") + controlCenterTrust(peer) + "\"";
    resp += "}";
    return resp;
}

std::string buildDisplayStateJson() {
    DisplayAlignState dst;
    bool present = loadDisplayState(dst);
    std::string resp = "{";
    resp += "\"ok\":true";
    resp += ",\"present\":" + jsonBool(present);
    resp += ",\"rotationDeg\":" + std::to_string(present ? dst.rotationDeg : 0u);
    resp += ",\"scaleMilli\":" + std::to_string(present ? dst.scaleMilli : kDefaultDisplayScaleMilli);
    resp += ",\"autoRotateEnable\":" + jsonBool(present ? dst.autoRotateEnable : true);
    resp += ",\"autoRotateLandscapeOnly\":" + jsonBool(present && dst.autoRotateLandscapeOnly);
    resp += ",\"rotationLocked\":" + jsonBool(present ? dst.rotationLocked : false);
    resp += ",\"dynamicVolumeKeys\":" + jsonBool(present ? dst.dynamicVolumeKeys : true);
    resp += "}";
    return resp;
}

std::string errJson(const std::string &code, const std::string &detail = "") {
    std::string r = "{\"ok\":false,\"error\":\"" + json_detail::escape(code) + "\"";
    if (!detail.empty()) r += ",\"detail\":\"" + json_detail::escape(detail) + "\"";
    r += "}";
    return r;
}

// Caller holds gStateMutex. While the PIN or pattern screen is in use, automatic login and the addon that turns it on at
// every boot stay off, so a cold boot always ends at that screen.
void keepAutoLoginOffLocked(const char *when) {
    bool changed = false;
    std::string err;
    const bool ok = keepAutoLoginOffWhileBlocked(changed, err);
    if (!ok) {
        os_log_error(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s: automatic login stays on with the PIN screen: %{public}s",
                     when, err.c_str());
    } else if (changed) {
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s: automatic login turned off, the PIN screen is in use", when);
    }
}

// The request carries the user's name and the macOS password of that user.
bool carriesMacOSPassword(const std::string &req) {
    std::string user, pass;
    const bool ok = json_detail::findJsonString(req, "username", user) && json_detail::findJsonString(req, "password", pass) &&
                    verifyMacOSPassword(user, pass);
    secureZeroString(pass);
    return ok;
}

std::string handleRequest(const std::string &req, const PeerInfo &peer) {
    std::string cmd;
    if (!json_detail::findJsonString(req, "cmd", cmd)) {
        return errJson("bad_request", "missing cmd");
    }
    if (const char *refusal = commandRefusal(cmd, peer.role, isPluginBundle(kPluginBundle))) {
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s refused: %{public}s (pid=%d uid=%u xpc=%d path=%{public}s)",
               cmd.c_str(), refusal, peer.pid, peer.uid, (int)peer.namedByMessage, peer.path.c_str());
        return errJson(refusal, cmd);
    }
    if (takesLockScreenAway(cmd) && !mayTakeLockScreenAway(peer.role, peer.isRoot || carriesMacOSPassword(req))) {
        return errJson("invalid_macos_password");
    }

    if (cmd == "claim_idle_lock") {
        return claimIdleLock(peer.uid, peer.pid, peer.audit, peer.path);
    }
    if (cmd == "set_idle_display_enable") {
        @autoreleasepool {
            if (!peer.isRoot && !idleDisplayPeerAllowed(peer.uid, peer.pid, peer.audit, peer.path))
                return errJson("unauthorized");
            const int mode = requestedIdleMode(req);
            if (mode < 0) return errJson("bad_request", "expected enabled: bool or mode: 0, 1, 2");
            if (const char *error = setIdleDisplayMode(mode)) return errJson(error);
            return "{\"ok\":true" + idleDisplayFields() + "}";
        }
    }
    std::lock_guard<std::mutex> lock(gStateMutex);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));

    if (cmd == "status") {
        return buildStatusJson(peer);
    }

    if (cmd == "get_display_state") {
        return buildDisplayStateJson();
    }

    if (cmd == "sync_display_state") {
        DisplayAlignState prev;
        bool hadPrev = loadDisplayState(prev);
        DisplayAlignState next = hadPrev ? prev : DisplayAlignState{};

        uint64_t u64 = 0;
        bool b = false;
        if (json_detail::findJsonU64(req, "rotationDeg", u64)) {
            next.rotationDeg = normalizeDisplayRotationDeg(static_cast<int>(u64));
        }
        if (json_detail::findJsonU64(req, "scaleMilli", u64)) {
            next.scaleMilli = clampDisplayScaleMilli(static_cast<uint32_t>(u64));
        }
        if (json_detail::findJsonBool(req, "autoRotateEnable", b)) {
            next.autoRotateEnable = b;
        }
        if (json_detail::findJsonBool(req, "autoRotateLandscapeOnly", b)) {
            next.autoRotateLandscapeOnly = b;
        }
        if (json_detail::findJsonBool(req, "rotationLocked", b)) {
            next.rotationLocked = b;
        }
        if (json_detail::findJsonBool(req, "dynamicVolumeKeys", b)) {
            next.dynamicVolumeKeys = b;
        }
        std::string builtinUuid;
        if (json_detail::findJsonString(req, "builtinDisplayUuid", builtinUuid) && !builtinUuid.empty()) {
            next.builtinDisplayUuid = builtinUuid;
        } else if (next.builtinDisplayUuid.empty()) {
            next.builtinDisplayUuid = resolveBuiltinDisplayUuidFromIORegistry();
        }
        next.hasSaved = true;

        if (!hadPrev || !displayAlignStatesEqual(prev, next)) {
            if (!saveDisplayState(next)) {
                return errJson("display_state_save_failed");
            }
            os_log(OS_LOG_DEFAULT,
                   "[opd-unlockd] sync_display_state rot=%u scale=%u autoRot=%d landscapeOnly=%d locked=%d dynVol=%d (pid=%d)",
                   next.rotationDeg, next.scaleMilli, (int)next.autoRotateEnable,
                   (int)next.autoRotateLandscapeOnly, (int)next.rotationLocked, (int)next.dynamicVolumeKeys, peer.pid);
        }
        bool wsChanged = false;
        bool wsOk = syncSystemWindowServerDisplayRotation(next.rotationDeg, next.scaleMilli, &wsChanged, next.builtinDisplayUuid);
        if (wsChanged || !wsOk) {
            os_log(OS_LOG_DEFAULT,
                   "[opd-unlockd] sync_windowserver_displays rot=%u scale=%u ok=%d changed=%d",
                   next.rotationDeg, next.scaleMilli, wsOk ? 1 : 0, wsChanged ? 1 : 0);
        }
        return buildDisplayStateJson();
    }

    if (cmd == "set_power_prefs") {
        std::lock_guard<std::mutex> prefsLock(gPowerPrefsMutex);
        PowerPrefs next;
        (void)loadPowerPrefs(next);
        uint32_t bad = 0u;
        const uint32_t fields = mergePowerPrefsJson(req, next, &bad);
        if (fields == 0u || bad != 0u) {
            return errJson("bad_request", "no usable power preference");
        }
        const PowerPrefs before = readKernelPowerPrefs();
        if (applyPowerPrefs(next, fields) != 0u) {
            (void)applyPowerPrefs(before, fields & powerPrefsStoredFields(before));
            return errJson("kernel_unsupported");
        }
        if (!savePowerPrefs(next)) {
            (void)applyPowerPrefs(before, fields & powerPrefsStoredFields(before));
            return errJson("power_prefs_save_failed");
        }
        os_log(OS_LOG_DEFAULT,
               "[opd-unlockd] set_power_prefs fields=0x%x longPressShutdown=%d autoBrightness=%d chargeLimit=%d hallCover=%d "
               "autoRefresh=%d wifiAutoRejoin=%d gpuRecover=%d chargeChime=%d (pid=%d)",
               fields, (int)next.longPressShutdown, next.autoBrightness, next.chargeLimit, next.hallCover,
               next.autoRefresh, next.wifiAutoRejoin, next.gpuRecover, next.chargeChime, peer.pid);
        return "{\"ok\":true,\"longPressShutdown\":" + jsonBool(next.longPressShutdown) + "}";
    }

    if (cmd == "apply_kernel_rot") {
        DisplayAlignState dst;
        bool hasSaved = loadDisplayState(dst);
        uint64_t u64 = 0;
        uint32_t rotDeg = hasSaved ? dst.rotationDeg : 0u;
        if (json_detail::findJsonU64(req, "rotationDeg", u64)) {
            rotDeg = normalizeDisplayRotationDeg(static_cast<int>(u64));
        }
        bool ok = gHidGuard.writeRotation(rotDeg,
                                          hasSaved ? dst.autoRotateEnable : true,
                                          hasSaved ? dst.rotationLocked : false,
                                          hasSaved ? dst.dynamicVolumeKeys : true);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] apply_kernel_rot rot=%u ok=%d (pid=%d)",
               rotDeg, ok ? 1 : 0, peer.pid);
        return std::string("{\"ok\":") + (ok ? "true" : "false") +
               ",\"rotationDeg\":" + std::to_string(rotDeg) + "}";
    }

    if (cmd == "try_boot_autologin") {
        const bool bootArgOn = isDevAutoLoginBootArgEnabled();
        const bool autoLoginOn = isAutoLoginEnabled();
        const bool markerDone = hasBootAutoLoginMarker();
        // Only the plugin's mechanism, run by SecurityAgentHelper, asks for this, so the PIN screen counts as in use
        // without reading the login rights.
        const bool blocked = isAutoLoginBlockedByUnlock(peer.isSecurityAgentHelper);
        if (!shouldAllowColdBootAutoLogin(bootArgOn, autoLoginOn, markerDone, peer.isSecurityAgentHelper, blocked)) {
            const char *why = !bootArgOn ? "boot_arg_disabled"
                            : !autoLoginOn ? "autologin_disabled"
                            : blocked ? "unlock_screen_in_use"
                            : "already_used_this_boot";
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin skipped: %{public}s", why);
            return errJson(why);
        }
        std::string user;
        if (!getAutoLoginUser(user)) {
            return errJson("autologin_user_missing");
        }
        std::string plainPass;
        if (!readKcPasswordFile(plainPass)) {
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin skipped: /etc/kcpassword unreadable");
            return errJson("kcpassword_missing");
        }
        if (!verifyMacOSPassword(user, plainPass)) {
            secureZeroString(plainPass);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin skipped: /etc/kcpassword password mismatch");
            return errJson("kcpassword_mismatch");
        }
        // Mark BEFORE returning so subsequent power-button locks / logouts ALWAYS show lockscreen UI.
        (void)markBootAutoLoginDone();
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin OK for user=%{public}s (autologin=1 cold boot)",
               user.c_str());

        std::string resp = "{\"ok\":true,\"username\":\"" + json_detail::escape(user) +
                           "\",\"password\":\"" + json_detail::escape(plainPass) + "\"}";
        secureZeroString(plainPass);
        return resp;
    }

    if (cmd == "touch_acquire") {
        uint32_t prev = gHidGuard.acquireDirectTouch();
        gAudioSpinGuard.notifyTouchAcquire();
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] touch_acquire prevMode=%u (pid=%d)", prev, peer.pid);
        return "{\"ok\":true,\"prevMode\":" + std::to_string(prev) + "}";
    }

    if (cmd == "touch_release") {
        gAudioSpinGuard.notifyTouchRelease();
        uint32_t restored = gHidGuard.releaseDirectTouch();
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] touch_release restoredMode=%u (pid=%d)", restored, peer.pid);
        return "{\"ok\":true,\"restoredMode\":" + std::to_string(restored) + "}";
    }

    if (cmd == "verify_pin" || cmd == "verify_pattern") {
        std::string rawSecret;
        if (!json_detail::findJsonString(req, "secret", rawSecret)) {
            return errJson("bad_request", "missing secret");
        }
        LockoutState lst = loadLockout();
        LockoutDecision pre = evaluateLockout(lst, now);
        if (!pre.allowed) {
            secureZeroString(rawSecret);
            std::string r = "{\"ok\":false,\"error\":\"locked_out\"";
            r += ",\"failCount\":" + std::to_string(pre.failCount);
            r += ",\"cooldownRemaining\":" + std::to_string(pre.cooldownRemaining);
            r += ",\"triesUntilNextLock\":" + std::to_string(pre.triesUntilNextLock);
            r += ",\"forceNativePassword\":" + jsonBool(pre.forceNativePassword) + "}";
            return r;
        }

        VaultEnvelope env;
        if (!loadVault(env)) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"vault_corrupt\",\"forceNativePassword\":true}";
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"hw_uuid_missing\",\"forceNativePassword\":true}";
        }

        std::string canonical;
        const VaultSlot *slot = nullptr;
        const char *slotName = nullptr;
        if (cmd == "verify_pin") {
            if (!normalizePin(rawSecret, canonical)) {
                secureZeroString(rawSecret);
                return errJson("invalid_pin_format");
            }
            slot = &env.pinSlot;
            slotName = "pin";
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(rawSecret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(rawSecret);
                return errJson("invalid_pattern_format");
            }
            canonical = patternToCanonicalString(normNodes);
            slot = &env.patternSlot;
            slotName = "pattern";
        }
        secureZeroString(rawSecret);

        std::string plainPass;
        bool decOk = decryptSlot(*slot, canonical, env.username, hwUuid, env.version, slotName, plainPass);
        secureZeroString(canonical);

        if (!decOk) {
            LockoutDecision after = recordFailedAttempt(lst, now);
            saveLockout(lst);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s failed (failCount=%u cooldown=%us forceNative=%d)",
                   cmd.c_str(), after.failCount, after.cooldownRemaining, (int)after.forceNativePassword);
            std::string r = "{\"ok\":false,\"error\":\"wrong_secret\"";
            r += ",\"failCount\":" + std::to_string(after.failCount);
            r += ",\"cooldownRemaining\":" + std::to_string(after.cooldownRemaining);
            r += ",\"triesUntilNextLock\":" + std::to_string(after.triesUntilNextLock);
            r += ",\"forceNativePassword\":" + jsonBool(after.forceNativePassword) + "}";
            return r;
        }

        // Verify decrypted password still matches live macOS OpenDirectory password (self-healing!)
        if (!verifyMacOSPassword(env.username, plainPass)) {
            secureZeroString(plainPass);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] Vault decrypted OK but macOS password has changed!");
            return "{\"ok\":false,\"error\":\"system_password_changed\",\"forceNativePassword\":true}";
        }

        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s OK for user=%{public}s (peer=%{public}s)",
               cmd.c_str(), env.username.c_str(), peer.isSecurityAgentHelper ? "SecurityAgentHelper" : (peer.isRoot ? "root" : "user"));

        std::string resp = "{\"ok\":true,\"username\":\"" + json_detail::escape(env.username) + "\"";
        // ONLY release decrypted password to verified SecurityAgentHelper-arm64 (never to normal userland apps!)
        if (peer.isSecurityAgentHelper) {
            resp += ",\"password\":\"" + json_detail::escape(plainPass) + "\"";
        }
        resp += "}";
        secureZeroString(plainPass);
        return resp;
    }

    if (cmd == "verify_native") {
        std::string user, pass;
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass)) {
            secureZeroString(pass);
            return errJson("bad_request");
        }
        bool ok = verifyMacOSPassword(user, pass);
        secureZeroString(pass);
        if (ok) {
            LockoutState lst = loadLockout();
            recordSuccessfulAuth(lst, now);
            saveLockout(lst);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] verify_native OK for user=%{public}s; lockout cleared", user.c_str());
            return "{\"ok\":true}";
        }
        return errJson("wrong_password");
    }

    // ---- Admin / Configuration Mutations ----
    if (cmd == "confirm_control_center") {
        std::string pass;
        (void)json_detail::findJsonString(req, "password", pass);
        auto finish = [&](const std::string &resp) {
            secureZeroString(pass);
            return resp;
        };
        if (!daemonTeam().empty()) return finish(errJson("control_center_mismatch"));
        if (!peer.namedByMessage) return finish(errJson("unauthorized"));
        const std::string user = administratorName(peer.uid);
        if (user.empty()) return finish(errJson("administrator_required"));
        if (!verifyMacOSPassword(user, pass)) return finish(errJson("invalid_macos_password"));
        secureZeroString(pass);
        const std::string hash = runningCodeHash(peer.token, std::string("identifier \"") + kControlCenterId + "\"", true);
        if (hash.empty()) return errJson("unauthorized");
        if (!saveConfirmedControlCenter(hash)) return errJson("confirm_save_failed");
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] control center %{public}s confirmed by %{public}s", hash.c_str(), user.c_str());
        PeerInfo confirmed = peer;
        setRole(confirmed, PeerRole::ControlCenter);
        return buildStatusJson(confirmed);
    }

    if (cmd == "install_plugin" || cmd == "remove_plugin") {
        const bool install = cmd == "install_plugin";
        const PluginSteps steps = pluginSteps(daemonTeam());
        std::string err;
        const SetupLock setup(err);
        const bool ok = setup && (install ? installPlugin(steps, err) : removePlugin(steps, err));
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s ok=%d %{public}s", cmd.c_str(), (int)ok, err.c_str());
        return ok ? buildStatusJson(peer) : errJson(cmd + "_failed", err);
    }

    if (cmd == "setup_pin" || cmd == "setup_pattern") {
        std::string user, pass, secret;
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass) ||
            !json_detail::findJsonString(req, "secret", secret)) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("bad_request");
        }
        if (!verifyMacOSPassword(user, pass)) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("invalid_macos_password");
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("hw_uuid_missing");
        }

        VaultEnvelope env;
        if (!loadVault(env)) {
            env = VaultEnvelope{};
            env.username = user;
        } else {
            env.username = user;
        }

        uint8_t salt[kSaltLen], iv[kIvLen];
        if (!randomBytes(salt, sizeof(salt)) || !randomBytes(iv, sizeof(iv))) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("rng_failed");
        }

        bool encOk = false;
        if (cmd == "setup_pin") {
            std::string normPin;
            if (!normalizePin(secret, normPin)) {
                secureZeroString(pass);
                secureZeroString(secret);
                return errJson("invalid_pin_format");
            }
            encOk = encryptSlot(normPin, pass, user, hwUuid, "pin", salt, iv, kDefaultPbkdf2Iters, env.pinSlot);
            env.pinSlot.pinLength = static_cast<uint32_t>(normPin.size());
            if (!env.patternSlot.enabled) env.defaultMode = "pin";
            secureZeroString(normPin);
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(secret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(pass);
                secureZeroString(secret);
                return errJson("invalid_pattern_format");
            }
            std::string canonical = patternToCanonicalString(normNodes);
            encOk = encryptSlot(canonical, pass, user, hwUuid, "pattern", salt, iv, kDefaultPbkdf2Iters, env.patternSlot);
            if (!env.pinSlot.enabled) env.defaultMode = "pattern";
            secureZeroString(canonical);
        }
        secureZeroString(pass);
        secureZeroString(secret);

        if (!encOk || !saveVault(env)) {
            return errJson("vault_save_failed");
        }
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s saved for user=%{public}s", cmd.c_str(), user.c_str());
        keepAutoLoginOffLocked(cmd.c_str());
        return buildStatusJson(peer);
    }

    // After the login password was changed elsewhere: bring /etc/kcpassword and the stored PIN and pattern up to date.
    // Automatic login is never turned on here.
    if (cmd == "sync_login_password") {
        std::string user, pass, pin, pattern;
        auto finish = [&](const std::string &resp) {
            secureZeroString(pass);
            secureZeroString(pin);
            secureZeroString(pattern);
            return resp;
        };
        const bool complete = json_detail::findJsonString(req, "username", user) &&
                              json_detail::findJsonString(req, "password", pass);
        (void)json_detail::findJsonString(req, "pinSecret", pin);
        (void)json_detail::findJsonString(req, "patternSecret", pattern);
        if (!complete) return finish(errJson("bad_request"));
        if (!verifyMacOSPassword(user, pass)) return finish(errJson("invalid_macos_password"));

        std::string autoUser;
        const bool autoLogin = (getAutoLoginUser(autoUser) ||
                                (isAutoLoginAddonActive() && getNextBootAutoLoginUser(autoUser))) && autoUser == user;
        VaultEnvelope env;
        // Without the plugin nothing uses a stored PIN, so none is asked for.
        const bool vault = isPluginBundle(kPluginBundle) && loadVault(env) && (env.pinSlot.enabled || env.patternSlot.enabled);
        if (vault) {
            if (env.username != user) return finish(errJson("vault_user_mismatch"));
            const std::string hwUuid = getHardwareUuid();
            if (hwUuid.empty()) return finish(errJson("hw_uuid_missing"));
            uint8_t salt[kSaltLen], iv[kIvLen];
            if (env.pinSlot.enabled) {
                std::string norm;
                if (!normalizePin(pin, norm)) return finish(errJson("invalid_pin_format"));
                if (!randomBytes(salt, sizeof(salt)) || !randomBytes(iv, sizeof(iv))) return finish(errJson("rng_failed"));
                const bool ok = rekeySlot(env.pinSlot, norm, pass, user, hwUuid, env.version, "pin", salt, iv);
                secureZeroString(norm);
                if (!ok) return finish(errJson("wrong_pin"));
            }
            if (env.patternSlot.enabled) {
                std::vector<uint8_t> rawNodes, normNodes;
                if (!parsePatternString(pattern, rawNodes) || !normalizePattern(rawNodes, normNodes))
                    return finish(errJson("invalid_pattern_format"));
                if (!randomBytes(salt, sizeof(salt)) || !randomBytes(iv, sizeof(iv))) return finish(errJson("rng_failed"));
                std::string norm = patternToCanonicalString(normNodes);
                const bool ok = rekeySlot(env.patternSlot, norm, pass, user, hwUuid, env.version, "pattern", salt, iv);
                secureZeroString(norm);
                if (!ok) return finish(errJson("wrong_pattern"));
            }
        }

        if (autoLogin && !writeKcPasswordFile(pass)) return finish(errJson("kcpassword_save_failed"));
        if (vault) {
            if (!saveVault(env)) return finish(errJson("vault_save_failed"));
            LockoutState lst = loadLockout();
            recordSuccessfulAuth(lst, now);
            saveLockout(lst);
        }
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] sync_login_password OK autoLogin=%d vault=%d", (int)autoLogin, (int)vault);
        return finish("{\"ok\":true,\"autoLoginUpdated\":" + jsonBool(autoLogin) +
                      ",\"vaultUpdated\":" + jsonBool(vault) + "}");
    }

    // Turning it on takes the login password, which the user enters in System Settings.
    if (cmd == "turn_off_autologin") {
        std::string err;
        if (!turnOffAutoLogin(err)) return errJson("turn_off_autologin_failed", err);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] turn_off_autologin OK");
        return buildStatusJson(peer);
    }

    if (cmd == "set_prefs") {
        VaultEnvelope env;
        if (!loadVault(env)) {
            return errJson("vault_missing");
        }
        std::string dm, hand;
        bool hp = false;
        if (json_detail::findJsonString(req, "defaultMode", dm)) {
            if ((dm == "pin" && env.pinSlot.enabled) || (dm == "pattern" && env.patternSlot.enabled)) {
                env.defaultMode = dm;
            }
        }
        if (json_detail::findJsonString(req, "handedness", hand)) {
            if (hand == "center" || hand == "left" || hand == "right") {
                env.handedness = hand;
            }
        }
        if (json_detail::findJsonBool(req, "hidePattern", hp)) {
            env.hidePattern = hp;
        }
        if (!saveVault(env)) return errJson("vault_save_failed");
        return buildStatusJson(peer);
    }

    if (cmd == "enable_authdb") {
        if (!peer.isRoot) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) ||
                !json_detail::findJsonString(req, "password", pass) ||
                !verifyMacOSPassword(user, pass)) {
                secureZeroString(pass);
                return errJson("invalid_macos_password");
            }
            secureZeroString(pass);
        }
        std::string err;
        const SetupLock setup(err);
        if (!setup || !enableAuthDb(err)) return errJson("enable_authdb_failed", err);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] enable_authdb OK");
        keepAutoLoginOffLocked(cmd.c_str());
        return buildStatusJson(peer);
    }

    if (cmd == "disable_authdb") {
        bool reAuto = false;
        (void)json_detail::findJsonBool(req, "reenableAutoLogin", reAuto);
        std::string err;
        const SetupLock setup(err);
        if (!setup || !disableAuthDb(reAuto, err)) return errJson("disable_authdb_failed", err);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] disable_authdb OK (autoLogin=%d)", (int)reAuto);
        return buildStatusJson(peer);
    }

    if (cmd == "reset_lockout") {
        if (!peer.isRoot) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) ||
                !json_detail::findJsonString(req, "password", pass) ||
                !verifyMacOSPassword(user, pass)) {
                secureZeroString(pass);
                return errJson("invalid_macos_password");
            }
            secureZeroString(pass);
        }
        LockoutState lst;
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        return buildStatusJson(peer);
    }

    return errJson("unknown_cmd", cmd);
}

std::string readRequest(int fd) {
    std::string req;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        req.append(buf, static_cast<size_t>(n));
        if (req.find('\n') != std::string::npos || req.size() > kMaxRequest) break;
    }
    secureZero(buf, sizeof(buf));
    return req;
}

bool writeAll(int fd, const std::string &data) {
    size_t off = 0;
    while (off < data.size()) {
        const ssize_t w = write(fd, data.data() + off, data.size() - off);
        if (w <= 0) return false;
        off += static_cast<size_t>(w);
    }
    return true;
}

// A request is one line of JSON.
void handleClient(int cfd) {
    int one = 1;
    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 5, 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    std::string req = readRequest(cfd);
    const PeerInfo peer = socketPeer(cfd);

    std::string resp = handleRequest(req, peer);
    secureZeroString(req);
    resp.push_back('\n');

    (void)writeAll(cfd, resp);
    secureZeroString(resp);
    close(cfd);
}

// The sensor and battery drivers can come up after this daemon, so fields that did not take are tried again for two
// minutes. Each round reads the file again and so never puts back a value the user has changed meanwhile.
void restorePowerPrefs() {
    uint32_t pending = ~0u;
    for (int round = 0; round < 60 && gRunning; ++round) {
        if (round > 0) std::this_thread::sleep_for(std::chrono::seconds(2));
        std::lock_guard<std::mutex> prefsLock(gPowerPrefsMutex);
        PowerPrefs prefs;
        if (!loadPowerPrefs(prefs)) return;
        const uint32_t failed = applyPowerPrefs(prefs, pending & powerPrefsStoredFields(prefs));
        if (failed == 0u || round == 0 || round == 59) {
            os_log(OS_LOG_DEFAULT,
                   "[opd-unlockd] startup power_prefs longPressShutdown=%d autoBrightness=%d chargeLimit=%d hallCover=%d "
                   "autoRefresh=%d wifiAutoRejoin=%d gpuRecover=%d failed=0x%x round=%d",
                   (int)prefs.longPressShutdown, prefs.autoBrightness, prefs.chargeLimit, prefs.hallCover,
                   prefs.autoRefresh, prefs.wifiAutoRejoin, prefs.gpuRecover, failed, round);
        }
        if (failed == 0u) return;
        pending = failed;
    }
}

// Makes the login window ask for the login rights again. Only the login window itself runs as root; the loginwindow
// process of a logged-in user runs as that user.
void reloadLoginWindow() {
    uid_t uid = 0;
    NSString *user = CFBridgingRelease(SCDynamicStoreCopyConsoleUser(nullptr, &uid, nullptr));
    if (!shouldReloadLoginWindow(true, isConsoleAtLoginWindow(user != nil, uid, user ? user.UTF8String : ""))) return;
    (void)runTask(@"/usr/bin/killall", @[@"-KILL", @"-u", @"_securityagent", @"SecurityAgent"], nil, nullptr);
    const bool ok = runTask(@"/usr/bin/killall", @[@"-HUP", @"-u", @"root", @"loginwindow"], nil, nullptr);
    os_log(OS_LOG_DEFAULT, "[opd-unlockd] login window reloaded ok=%d", (int)ok);
}

// Repairs a login window whose plugin is gone or damaged. authd and the signature check may not work yet, so that is
// tried again for two minutes.
void repairLoginAtStartup() {
    const PluginSteps steps = pluginSteps(daemonTeam());
    std::string err;
    bool ok = false, reloaded = false;
    for (int round = 0; round < 60 && gRunning && !ok; ++round) {
        if (round > 0) std::this_thread::sleep_for(std::chrono::seconds(2));
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(gStateMutex);
            const SetupLock setup(err);
            ok = setup && repairLogin(steps, changed, err);
        }
        if (changed) os_log(OS_LOG_DEFAULT, "[opd-unlockd] login repaired after a missing or damaged plugin");
        if (changed && !reloaded) {
            reloadLoginWindow();
            reloaded = true;
        }
    }
    if (!ok) os_log_error(OS_LOG_DEFAULT, "[opd-unlockd] startup login repair failed: %{public}s", err.c_str());
}

// opendirectoryd can come up after this daemon, so a failure is tried again for two minutes.
void restorePasswordChange() {
    int added = 0;
    bool ok = false;
    for (int round = 0; round < 60 && gRunning && !ok; ++round) {
        if (round > 0) std::this_thread::sleep_for(std::chrono::seconds(2));
        ok = ensureLocalPasswordsUsable(added);
    }
    if (added || !ok) {
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] startup password support ok=%d added=%d", (int)ok, added);
    }
}

// System Settings can turn automatic login on at any time: it writes autoLoginUser to /Library/Preferences and the
// password to /etc/kcpassword. Each change there is checked a second later. The check also runs at startup and once more a
// minute later, when authd answers for certain.
dispatch_queue_t gAutoLoginQueue;
dispatch_source_t gAutoLoginWatch[2];
std::atomic<bool> gAutoLoginCheckQueued{false};

void checkAutoLoginSoon(int64_t delayNs) {
    if (gAutoLoginCheckQueued.exchange(true)) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayNs), gAutoLoginQueue, ^{
        gAutoLoginCheckQueued = false;
        std::lock_guard<std::mutex> lock(gStateMutex);
        keepAutoLoginOffLocked("watch");
    });
}

void watchAutoLogin() {
    gAutoLoginQueue = dispatch_queue_create("org.unixnu.opd-unlockd.autologin", DISPATCH_QUEUE_SERIAL);
    const char *dirs[] = {"/Library/Preferences", "/private/etc"};
    for (size_t i = 0; i < 2; ++i) {
        const int fd = open(dirs[i], O_EVTONLY | O_CLOEXEC);
        if (fd < 0) {
            os_log_error(OS_LOG_DEFAULT, "[opd-unlockd] cannot watch %{public}s for automatic login: %{public}s", dirs[i],
                         strerror(errno));
            continue;
        }
        gAutoLoginWatch[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, fd, DISPATCH_VNODE_WRITE, gAutoLoginQueue);
        dispatch_source_set_event_handler(gAutoLoginWatch[i], ^{ checkAutoLoginSoon(NSEC_PER_SEC); });
        dispatch_source_set_cancel_handler(gAutoLoginWatch[i], ^{ close(fd); });
        dispatch_resume(gAutoLoginWatch[i]);
    }
    checkAutoLoginSoon(0);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), gAutoLoginQueue, ^{ checkAutoLoginSoon(0); });
}

} // namespace

int main() {
    if (getuid() != 0) {
        fprintf(stderr, "opd-unlockd must run as root\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // No SA_RESTART so SIGTERM/SIGINT wakes accept() for clean SIGCONT shutdown
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    ensureBaseDir();
    {
        DisplayAlignState bootDst;
        if (loadDisplayState(bootDst)) {
            bool wsChanged = false;
            bool wsOk = syncSystemWindowServerDisplayRotation(bootDst.rotationDeg, bootDst.scaleMilli, &wsChanged, bootDst.builtinDisplayUuid);
            if (wsChanged || !wsOk) {
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] startup sync_windowserver_displays rot=%u scale=%u ok=%d changed=%d",
                       bootDst.rotationDeg, bootDst.scaleMilli, wsOk ? 1 : 0, wsChanged ? 1 : 0);
            }
        }
    }
    std::thread(restorePowerPrefs).detach();
    std::thread(restorePasswordChange).detach();
    std::thread(repairLoginAtStartup).detach();
    gAudioSpinGuard.start();

    unlink(kSockPath);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kSockPath, sizeof(addr.sun_path));
    if (bind(sfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        perror("bind");
        close(sfd);
        return 1;
    }
    chmod(kSockPath, 0666);
    if (listen(sfd, 16) != 0) {
        perror("listen");
        close(sfd);
        return 1;
    }

    os_log(OS_LOG_DEFAULT, "[opd-unlockd] Listening on %{public}s (pid=%d)", kSockPath, getpid());

    startIdleDisplayMonitor();
    opd_power_state::start();
    opd_screen_lock::start();
    opd_session_agents::start();
    watchAutoLogin();
    serveXpc(xpc_connection_create_mach_service(kMachService, nullptr, XPC_CONNECTION_MACH_SERVICE_LISTENER),
             [](std::string &request, const audit_token_t &sender) { return handleRequest(request, messagePeer(sender)); },
             ^(const char *why) {
        os_log_error(OS_LOG_DEFAULT, "[opd-unlockd] Mach service unusable, the control center is not recognized: %{public}s", why);
    });
    while (gRunning) {
        int cfd = accept(sfd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        std::thread(handleClient, cfd).detach();
    }

    gAudioSpinGuard.shutdown();
    close(sfd);
    unlink(kSockPath);
    return 0;
}
