// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-dependency C++17 state machine & policy for guarding `audiomxd` against
// the macOS UID 0 lock-screen 0ms-backoff spin bug (GitHub Issue #48).
//
// Compiled identically by both production `opd-unlockd.mm` and Gate C host unit
// tests (`tests/unlock_host_test.cpp`).
//
// The loop (AudioAccessoryServices + MediaExperience, both loaded by audiomxd):
//   -[BTAudioRoutingRequest _ensureXPCStarted] finds no console user (UID 0), so it
//   returns kUnexpectedErr and also calls -_handleServerDied. The notification makes
//   -[MXAudioAccessoryServices handleServerDeath] rebuild the connection, which sends
//   updateAudioState:withState: at once and fails the same way, with no delay. It costs
//   ~70% CPU in `audiomxd` and ~40% in `configd` until a user is on the console.
//
// The `_ensureXPCStarted` entry of text_fixups in board/opd2515/board.toml removes that
// call. This guard covers a kernel without the entry or a build whose bytes differ.
//
// Policy:
//   - Engage ONLY while console user is UID 0 (`loginwindow` / no Aqua user).
//   - Zero polling overhead when unlocked and not throttling (`shouldPoll == false`).
//   - Throttle only after `audiomxd` sustains >= 30% CPU (300 permille) across
//     >= 2 consecutive valid sample intervals while at UID 0.
//   - Throttling alternates SIGSTOP for `stopWindowNs` with SIGCONT for `runWindowNs`.
//     Clients of com.apple.audio.AudioSession wait on `audiomxd` without a timeout, and
//     systemsoundserverd holds PreventUserIdleSystemSleep while it waits, so one stop
//     never exceeds `kMaxStopWindowNs` and every cycle lets pending requests progress.
//   - A run window below the threshold ends the throttling.
//   - Fail-safe `SIGCONT` guarantees:
//       1) Immediate resume on `touch_release`
//       2) Immediate resume on console user transition to UID != 0
//       3) Startup self-heal if `audiomxd` is found stopped (`SSTOP`)
//       4) Unconditional resume on daemon shutdown (`SIGTERM` / `SIGINT` / exit)
//       5) PID verification before every signal to prevent PID reuse races.

#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>

namespace opd_unlock {

// Hard limits that AudioSpinGuard applies to any configuration.
inline constexpr uint64_t kMaxStopWindowNs = 1000000000ULL; // 1 s
inline constexpr uint64_t kMinRunWindowNs  = 50000000ULL;   // 50 ms

struct AudioSpinGuardConfig {
    uint32_t spinThresholdPermille    = 300u;               // >= 30.0% of 1 CPU core
    uint32_t consecutiveSamplesToStop = 2u;                 // >= 2 consecutive intervals above threshold
    uint64_t minSampleIntervalNs      = 250000000ULL;       // 250 ms minimum delta window
    uint64_t maxSampleIntervalNs      = 30000000000ULL;     // 30 s max delta window (sleep/stall reset)
    uint64_t stopWindowNs             = 900000000ULL;       // SIGSTOP part of a throttle cycle
    uint64_t runWindowNs              = 100000000ULL;       // SIGCONT part of a throttle cycle
};

enum class AudioSpinAction : uint8_t {
    None = 0,
    StopTarget,     // Verify PID is still audiomxd, then send SIGSTOP
    ResumeTarget,   // Verify PID is still audiomxd, then send SIGCONT
};

struct AudioSpinSample {
    uint64_t nowNs              = 0;      // Monotonic clock in ns
    bool     consoleIsUid0      = false;  // True ONLY when console user is UID 0 / loginwindow / no Aqua user
    bool     touchAcquired      = false;  // True between touch_acquire and touch_release
    int32_t  targetPid          = -1;     // Live verified PID of audiomxd (-1 if absent)
    uint64_t targetCpuTimeNs    = 0;      // Cumulative user+system CPU time in ns
    bool     targetCpuTimeValid = true;   // False if PROC_PIDTASKINFO failed for this tick
    bool     targetIsStopped    = false;  // True if proc bsdinfo reports pbi_status == SSTOP
};

struct AudioSpinDecision {
    AudioSpinAction action          = AudioSpinAction::None;
    int32_t         actionPid       = -1;
    uint32_t        cpuPermille     = 0;
    uint32_t        consecutiveHigh = 0;
    bool            pausedByGuard   = false;
    bool            throttleChanged = false;  // True when throttling starts or ends, not on each cycle
};

// Classify SCDynamicStoreCopyConsoleUser() result into UID-0 lockscreen vs Aqua user.
inline bool isConsoleAtLoginWindow(bool hasConsoleUser, uint32_t consoleUid, const std::string &consoleUser) {
    if (!hasConsoleUser || consoleUser.empty()) return true;
    if (consoleUser == "loginwindow") return true;
    return consoleUid == 0u;
}

// Strict process identity verification before signaling a PID (prevents PID reuse races).
// Requires comm == "audiomxd" AND executable path basename == "audiomxd".
inline bool isExpectedAudioMxdProcess(const std::string &comm, const std::string &execPath) {
    if (comm != "audiomxd") return false;
    if (execPath.empty()) return false;
    const size_t slash = execPath.find_last_of('/');
    const std::string base = (slash == std::string::npos) ? execPath : execPath.substr(slash + 1);
    return base == "audiomxd";
}

// Overflow-safe conversion of Mach absolute time ticks (from PROC_PIDTASKINFO) to nanoseconds.
inline uint64_t machTicksToNs(uint64_t ticks, uint32_t numer, uint32_t denom) {
    if (ticks == 0 || numer == 0 || denom == 0) return 0;
    const unsigned __int128 prod = static_cast<unsigned __int128>(ticks) * static_cast<unsigned __int128>(numer);
    const unsigned __int128 ns = prod / static_cast<unsigned __int128>(denom);
    if (ns > static_cast<unsigned __int128>(std::numeric_limits<uint64_t>::max())) {
        return std::numeric_limits<uint64_t>::max();
    }
    return static_cast<uint64_t>(ns);
}

class AudioSpinGuard {
public:
    explicit AudioSpinGuard(const AudioSpinGuardConfig &cfg = AudioSpinGuardConfig{}) : cfg_(cfg) {
        if (cfg_.consecutiveSamplesToStop == 0u) {
            cfg_.consecutiveSamplesToStop = 1u;
        }
        cfg_.stopWindowNs = std::min(cfg_.stopWindowNs, kMaxStopWindowNs);
        cfg_.runWindowNs = std::max(cfg_.runWindowNs, kMinRunWindowNs);
    }

    const AudioSpinGuardConfig &config() const { return cfg_; }
    bool isPausedByGuard() const { return pausedByGuard_; }
    int32_t pausedPid() const { return pausedPid_; }
    uint32_t consecutiveHighSamples() const { return consecutiveHigh_; }
    uint32_t lastCpuPermille() const { return lastCpuPermille_; }

    bool isThrottling() const { return pausedByGuard_ || inRunWindow_; }

    // Zero polling overhead when unlocked, touch is not acquired, and guard is not throttling.
    bool shouldPoll(bool consoleIsUid0, bool touchAcquired) const {
        return consoleIsUid0 || touchAcquired || isThrottling();
    }

    // Time until the current stop or run window ends (0 when it has ended).
    // Meaningful only while isThrottling(); the caller must evaluate a sample then.
    uint64_t windowRemainingNs(uint64_t nowNs) const {
        const uint64_t window = pausedByGuard_ ? cfg_.stopWindowNs : cfg_.runWindowNs;
        if (nowNs < windowStartNs_) return 0;
        const uint64_t elapsed = nowNs - windowStartNs_;
        return elapsed >= window ? 0 : window - elapsed;
    }

    // Called once on `opd-unlockd` startup to self-heal after any daemon crash/restart.
    // Unconditionally resumes `audiomxd` if it is currently stopped (`SSTOP`).
    AudioSpinDecision onDaemonStartup(bool /*consoleIsUid0*/, int32_t liveTargetPid, bool liveTargetStopped) {
        resetSamplingState();
        clearThrottle();
        AudioSpinDecision d;
        if (liveTargetPid > 0 && liveTargetStopped) {
            d.action = AudioSpinAction::ResumeTarget;
            d.actionPid = liveTargetPid;
        }
        return d;
    }

    // Called immediately on `touch_release` IPC from OPDUnlockPlugin.
    // Always clears sampling baseline and immediately resumes any paused/stopped `audiomxd`.
    AudioSpinDecision onTouchRelease(int32_t liveTargetPid, bool liveTargetStopped = false) {
        resetSamplingState();
        AudioSpinDecision d;
        const bool wasPausedSamePid = (pausedByGuard_ && liveTargetPid > 0 && liveTargetPid == pausedPid_);
        clearThrottle();
        if (wasPausedSamePid || (liveTargetPid > 0 && liveTargetStopped)) {
            d.action = AudioSpinAction::ResumeTarget;
            d.actionPid = liveTargetPid;
        }
        return d;
    }

    // Called immediately when SCDynamicStore notifies a console user transition.
    AudioSpinDecision onConsoleUserChanged(bool consoleIsUid0, int32_t liveTargetPid, bool liveTargetStopped = false) {
        AudioSpinDecision d;
        if (!consoleIsUid0) {
            resetSamplingState();
            const bool wasPausedSamePid = (pausedByGuard_ && liveTargetPid > 0 && liveTargetPid == pausedPid_);
            clearThrottle();
            if (wasPausedSamePid || (liveTargetPid > 0 && liveTargetStopped)) {
                d.action = AudioSpinAction::ResumeTarget;
                d.actionPid = liveTargetPid;
            }
            return d;
        }
        d.pausedByGuard = pausedByGuard_;
        d.consecutiveHigh = consecutiveHigh_;
        d.cpuPermille = lastCpuPermille_;
        return d;
    }

    // Called on SIGTERM / SIGINT / daemon exit: unconditionally resume any paused/stopped `audiomxd`.
    AudioSpinDecision onDaemonShutdown(int32_t liveTargetPid, bool liveTargetStopped = false) {
        resetSamplingState();
        AudioSpinDecision d;
        const bool wasPausedSamePid = (pausedByGuard_ && liveTargetPid > 0 && liveTargetPid == pausedPid_);
        clearThrottle();
        if (wasPausedSamePid || (liveTargetPid > 0 && liveTargetStopped)) {
            d.action = AudioSpinAction::ResumeTarget;
            d.actionPid = liveTargetPid;
        }
        return d;
    }

    // Called if sending SIGSTOP failed (e.g. ESRCH/EPERM or pre-signal PID mismatch)
    // so internal state stays consistent with actual process state.
    void onStopSignalFailed() {
        clearThrottle();
        resetSamplingState();
    }

    // Periodic tick evaluation (invoked ~1s while `shouldPoll` is true, and at each window end while throttling).
    AudioSpinDecision evaluateSample(const AudioSpinSample &s) {
        AudioSpinDecision d;

        // 1. Unlocked (Aqua user on console): NEVER pause; immediately resume if paused or stopped.
        if (!s.consoleIsUid0) {
            resetSamplingState();
            const bool wasPausedSamePid = (pausedByGuard_ && s.targetPid > 0 && s.targetPid == pausedPid_);
            clearThrottle();
            if (wasPausedSamePid || (s.targetPid > 0 && s.targetIsStopped)) {
                d.action = AudioSpinAction::ResumeTarget;
                d.actionPid = s.targetPid;
            }
            return d;
        }

        // 2. Locked (consoleIsUid0 == true), but target process is absent.
        if (s.targetPid <= 0) {
            resetSamplingState();
            clearThrottle();
            return d;
        }

        // 3. Throttling while locked.
        if (isThrottling()) {
            if (s.targetPid != pausedPid_) {
                // Old audiomxd exited and a new PID appeared; re-track cleanly from baseline.
                clearThrottle();
                d.throttleChanged = true;
                rebaseline(s);
                return d;
            }
            if (windowRemainingNs(s.nowNs) != 0) {
                d.pausedByGuard = pausedByGuard_;
                d.cpuPermille = lastCpuPermille_;
                return d;
            }
            if (pausedByGuard_) {
                // Stop window over: always let the target run, whatever its CPU counter says.
                pausedByGuard_ = false;
                inRunWindow_ = true;
                windowStartNs_ = s.nowNs;
                rebaseline(s);
                d.action = AudioSpinAction::ResumeTarget;
                d.actionPid = s.targetPid;
                return d;
            }
            // Run window over: stop again only if the target still spins.
            if (s.targetCpuTimeValid && hasBaseline_ && s.nowNs > lastSampleNs_ &&
                s.targetCpuTimeNs >= lastCpuTimeNs_) {
                const uint32_t permille = cpuPermille(s.targetCpuTimeNs - lastCpuTimeNs_,
                                                      s.nowNs - lastSampleNs_);
                if (permille >= cfg_.spinThresholdPermille) {
                    enterStopWindow(s, permille, d);
                    return d;
                }
            }
            clearThrottle();
            d.throttleChanged = true;
            rebaseline(s);
            return d;
        }

        // A stop that the guard did not make (or whose state it lost) must not outlive one tick.
        if (s.targetIsStopped) {
            rebaseline(s);
            d.action = AudioSpinAction::ResumeTarget;
            d.actionPid = s.targetPid;
            return d;
        }

        // 4. Not throttling; need valid CPU time sample to compute delta.
        if (!s.targetCpuTimeValid) {
            return d;
        }

        // Establish fresh baseline on first sample, PID change, clock anomaly, or CPU counter reset.
        if (!hasBaseline_ || s.targetPid != trackedPid_ ||
            s.nowNs <= lastSampleNs_ || s.targetCpuTimeNs < lastCpuTimeNs_) {
            setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
            return d;
        }

        const uint64_t dtNs = s.nowNs - lastSampleNs_;
        if (dtNs < cfg_.minSampleIntervalNs) {
            d.consecutiveHigh = consecutiveHigh_;
            d.cpuPermille = lastCpuPermille_;
            return d;
        }
        if (dtNs > cfg_.maxSampleIntervalNs) {
            // Host sleep or long stall: re-baseline without triggering.
            setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
            return d;
        }

        const uint64_t dCpuNs = s.targetCpuTimeNs - lastCpuTimeNs_;
        const uint32_t permille = cpuPermille(dCpuNs, dtNs);

        lastSampleNs_ = s.nowNs;
        lastCpuTimeNs_ = s.targetCpuTimeNs;
        lastCpuPermille_ = permille;

        if (permille >= cfg_.spinThresholdPermille) {
            ++consecutiveHigh_;
            if (consecutiveHigh_ >= cfg_.consecutiveSamplesToStop) {
                enterStopWindow(s, permille, d);
                d.throttleChanged = true;
                return d;
            }
        } else {
            consecutiveHigh_ = 0u;
        }

        d.cpuPermille = permille;
        d.consecutiveHigh = consecutiveHigh_;
        d.pausedByGuard = false;
        return d;
    }

private:
    static uint32_t cpuPermille(uint64_t cpuNs, uint64_t wallNs) {
        const unsigned __int128 v =
            (static_cast<unsigned __int128>(cpuNs) * 1000u) / static_cast<unsigned __int128>(wallNs);
        return (v > static_cast<unsigned __int128>(std::numeric_limits<uint32_t>::max()))
            ? std::numeric_limits<uint32_t>::max()
            : static_cast<uint32_t>(v);
    }

    void enterStopWindow(const AudioSpinSample &s, uint32_t permille, AudioSpinDecision &d) {
        pausedByGuard_ = true;
        inRunWindow_ = false;
        pausedPid_ = s.targetPid;
        windowStartNs_ = s.nowNs;
        consecutiveHigh_ = 0u;
        lastCpuPermille_ = permille;
        d.action = AudioSpinAction::StopTarget;
        d.actionPid = s.targetPid;
        d.cpuPermille = permille;
        d.pausedByGuard = true;
    }

    void clearThrottle() {
        pausedByGuard_ = false;
        inRunWindow_ = false;
        pausedPid_ = -1;
        windowStartNs_ = 0;
    }

    void rebaseline(const AudioSpinSample &s) {
        if (s.targetCpuTimeValid) {
            setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
        } else {
            resetSamplingState();
        }
    }

    void setBaseline(int32_t pid, uint64_t nowNs, uint64_t cpuTimeNs) {
        trackedPid_ = pid;
        lastSampleNs_ = nowNs;
        lastCpuTimeNs_ = cpuTimeNs;
        hasBaseline_ = true;
        consecutiveHigh_ = 0u;
        lastCpuPermille_ = 0u;
    }

    void resetSamplingState() {
        trackedPid_ = -1;
        lastSampleNs_ = 0;
        lastCpuTimeNs_ = 0;
        hasBaseline_ = false;
        consecutiveHigh_ = 0u;
        lastCpuPermille_ = 0u;
    }

    AudioSpinGuardConfig cfg_;
    int32_t  trackedPid_      = -1;
    uint64_t lastSampleNs_    = 0;
    uint64_t lastCpuTimeNs_   = 0;
    bool     hasBaseline_     = false;
    uint32_t consecutiveHigh_ = 0u;
    uint32_t lastCpuPermille_ = 0u;
    bool     pausedByGuard_   = false;
    bool     inRunWindow_     = false;   // Between two stop windows, target running
    int32_t  pausedPid_       = -1;      // Target of the current throttling
    uint64_t windowStartNs_   = 0;
};

} // namespace opd_unlock
