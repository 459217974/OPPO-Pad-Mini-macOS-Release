// SPDX-License-Identifier: BSD-2-Clause-Patent
// The two macOS display states opd-unlockd passes to the display driver: powerd's on/off (kern.opd2515.mac_display) and
// whether the current mode is ProMotion (kern.opd2515.promotion, OPDProMotionRelay.h).
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach/mach.h>
#include <notify.h>
#include <os/lock.h>
#include <os/log.h>
#include <poll.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <string>
#include <thread>

#include "OPDDisplayStateRelay.h"
#include "OPDProMotionRelay.h"

namespace opd_display_state {
namespace {

// The driver turns the panel off 40 ms after a black frame when a report is there, and waits up to 2 s for a late one,
// so the relay has a queue that no other work of the daemon holds up.
dispatch_queue_t gQueue;
int gToken = NOTIFY_TOKEN_INVALID;

bool relay(bool starting) {
    uint64_t policy = 0;
    if (notify_get_state(gToken, &policy) != NOTIFY_STATUS_OK) return false;
    int value = valueToWrite(policy, starting);
    return value == kNothing || sysctlbyname(kSysctl, nullptr, nullptr, &value, sizeof(value)) == 0;
}

// The driver counts an off at once only after an on. Its sysctl may appear after the daemon starts, or never on an older
// kernel.
void relayFirst(int triesLeft) {
    if (relay(true) || triesLeft == 0) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), gQueue, ^{ relayFirst(triesLeft - 1); });
}

} // namespace

void start() {
    gQueue = dispatch_queue_create("org.unixnu.opdunlock.display-state",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    dispatch_async(gQueue, ^{
        const uint32_t rc = notify_register_dispatch(kPolicyNotification, &gToken, gQueue, ^(int) { relay(false); });
        if (rc == NOTIFY_STATUS_OK) relayFirst(12);
        else os_log_error(OS_LOG_DEFAULT, "[display-state] no display state from powerd (%u)", rc);
    });
}

} // namespace opd_display_state

extern char **environ;

namespace opd_promotion {
namespace {

// ---- In the helper. SkyLight is called on the main queue only, which CFRunLoopRun drains with the display callbacks; the
// heartbeat comes from the same queue. The exits of WindowServer and opd-unlockd are handled on gWatchQueue. ----

typedef int32_t (*CurrentModeFn)(uint32_t display, int32_t *mode);
typedef bool (*ModeIsVRRFn)(uint32_t display, int32_t mode);
CurrentModeFn gCurrentMode;
ModeIsVRRFn gModeIsVRR;
dispatch_source_t gTimer;
dispatch_source_t gBeat;
dispatch_queue_t gWatchQueue;
bool gTimerRunning = false;
int gLastLogged = kNothing;
// Held around every write of the sysctl. endHelper keeps it until _exit, so no look writes after its 0.
os_unfair_lock gWriteLock = OS_UNFAIR_LOCK_INIT;

int readKernel() {
    int value = kNothing;
    size_t size = sizeof(value);
    return sysctlbyname(kSysctl, &value, &size, nullptr, 0) == 0 ? value : kNothing;
}

int writeKernel(int value) {
    return sysctlbyname(kSysctl, nullptr, nullptr, &value, sizeof(value));
}

// The pipe to opd-unlockd is non-blocking and SIGPIPE is ignored: a heartbeat never holds up the main queue.
void beat() {
    const char b = 0;
    (void)write(kHeartbeatFd, &b, 1);
}

// SkyLight's mode number of the current mode, the index SLSIsDisplayModeVRR takes. A display that is off is still online.
int currentModeVRR() {
    if (!gCurrentMode || !gModeIsVRR) return kNothing;
    CGDirectDisplayID ids[8] = {};
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(8, ids, &count) != kCGErrorSuccess) return kNothing;
    for (uint32_t i = 0; i < count && i < 8; ++i) {
        if (!CGDisplayIsBuiltin(ids[i])) continue;
        int32_t mode = -1;
        if (gCurrentMode(ids[i], &mode) != 0 || mode < 0) return kNothing;
        return gModeIsVRR(ids[i], mode) ? 1 : 0;
    }
    return kNothing;
}

void look() {
    const int vrr = currentModeVRR();
    os_unfair_lock_lock(&gWriteLock);
    const int value = valueToWrite(vrr, readKernel());
    const int rc = value == kNothing ? 0 : writeKernel(value);
    os_unfair_lock_unlock(&gWriteLock);
    if (value == kNothing) return;
    if (value != gLastLogged || rc != 0) {
        os_log(OS_LOG_DEFAULT, "[promotion] current mode %{public}s, written rc=%d", value ? "ProMotion" : "fixed", rc);
        gLastLogged = value;
    }
}

void runTimer(bool on) {
    if (on == gTimerRunning) return;
    gTimerRunning = on;
    if (on) {
        look();
        dispatch_resume(gTimer);
    } else {
        dispatch_suspend(gTimer);
    }
}

// Every mode change ends with a call without kCGDisplayBeginConfigurationFlag, once WindowServer has set the mode.
void reconfigured(CGDirectDisplayID, CGDisplayChangeSummaryFlags flags, void *) {
    if (!(flags & kCGDisplayBeginConfigurationFlag)) dispatch_async(dispatch_get_main_queue(), ^{ look(); });
}

pid_t windowServerPid() {
    // proc_listallpids counts processes, not bytes.
    const int running = proc_listallpids(nullptr, 0);
    if (running <= 0) return 0;
    const int cap = running + 64;
    pid_t *pids = static_cast<pid_t *>(calloc(static_cast<size_t>(cap), sizeof(pid_t)));
    if (!pids) return 0;
    const int n = proc_listallpids(pids, cap * static_cast<int>(sizeof(pid_t)));
    pid_t found = 0;
    for (int i = 0; i < n && !found; ++i) {
        char name[2 * MAXCOMLEN + 1] = {};
        if (pids[i] > 0 && proc_name(pids[i], name, sizeof(name)) > 0 && strcmp(name, "WindowServer") == 0) found = pids[i];
    }
    free(pids);
    return found;
}

bool windowServerCheckedIn() {
    mach_port_t port = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, kWindowServerService, &port) != KERN_SUCCESS) return false;
    mach_port_deallocate(mach_task_self(), port);
    return true;
}

// The next WindowServer may start in another mode, and without opd-unlockd no helper follows the mode: no ProMotion until
// a helper reads it.
[[noreturn]] void endHelper(const char *who, pid_t pid, int status) {
    os_unfair_lock_lock(&gWriteLock);
    const int rc = writeKernel(0);
    os_log(OS_LOG_DEFAULT, "[promotion] %{public}s %d exited, 0 written rc=%d", who, pid, rc);
    _exit(status);
}

void exitWhenGone(pid_t pid, int status, const char *who) {
    void (^gone)(void) = ^{ endHelper(who, pid, status); };
    dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, static_cast<uintptr_t>(pid), DISPATCH_PROC_EXIT,
                                                 gWatchQueue);
    if (s) {
        dispatch_source_set_event_handler(s, gone);
        dispatch_resume(s);
    }
    // A process that ended before the source was armed is not reported by it.
    if (!s || (kill(pid, 0) != 0 && errno == ESRCH)) dispatch_async(gWatchQueue, gone);
}

// ---- In opd-unlockd. ----

std::string selfPath() {
    std::string path(PROC_PIDPATHINFO_MAXSIZE, '\0');
    const int n = proc_pidpath(getpid(), &path[0], static_cast<uint32_t>(path.size()));
    path.resize(n > 0 ? static_cast<size_t>(n) : 0u);
    return path;
}

uint64_t monotonicSeconds() {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC) / NSEC_PER_SEC;
}

// Starts a helper with stdin, stdout, stderr and the write end of a heartbeat pipe at kHeartbeatFd, not the daemon's socket
// or other descriptors. Returns the read end, -1 when nothing was started.
int spawnHelper(const std::string &path, pid_t *pid) {
    int fds[2] = {-1, -1};
    if (pipe(fds) != 0) return -1;
    // Above kHeartbeatFd, so the dup2 below always moves it and the copy at kHeartbeatFd is inherited.
    const int w = fcntl(fds[1], F_DUPFD_CLOEXEC, kHeartbeatFd + 1);
    close(fds[1]);
    (void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    if (w < 0) {
        close(fds[0]);
        return -1;
    }
    char *argv[] = {const_cast<char *>(path.c_str()), const_cast<char *>(kHelperArg), nullptr};
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t files;
    posix_spawnattr_init(&attr);
    posix_spawn_file_actions_init(&files);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
    for (int fd = 0; fd <= 2; ++fd) posix_spawn_file_actions_addinherit_np(&files, fd);
    posix_spawn_file_actions_adddup2(&files, w, kHeartbeatFd);
    const int rc = posix_spawn(pid, path.c_str(), &files, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attr);
    close(w);
    if (rc != 0) {
        os_log_error(OS_LOG_DEFAULT, "[promotion] helper not started (%d)", rc);
        close(fds[0]);
        return -1;
    }
    return fds[0];
}

// Reads heartbeats until the helper closes the pipe by ending. A helper silent for kHangSeconds is killed: it is a child
// not yet waited for, so pid is still that helper.
int waitHelper(pid_t pid, int fd, bool *hung) {
    struct pollfd p = {fd, POLLIN, 0};
    for (;;) {
        const int r = poll(&p, 1, kHangSeconds * 1000);
        if (r < 0 && errno == EINTR) continue;
        if (r == 0) {
            *hung = true;
            kill(pid, SIGKILL);
        }
        if (r <= 0) break;
        char buf[16];
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0 || (n < 0 && errno == EINTR)) continue;
        break;
    }
    close(fd);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return status;
}

void superviseHelper() {
    const std::string path = selfPath();
    if (path.empty()) {
        os_log_error(OS_LOG_DEFAULT, "[promotion] own path unknown, no ProMotion reports");
        return;
    }
    uint32_t quickExits = 0u;
    for (;;) {
        pid_t pid = 0;
        bool hung = false;
        int status = 0;
        const uint64_t started = monotonicSeconds();
        const int fd = spawnHelper(path, &pid);
        if (fd >= 0) status = waitHelper(pid, fd, &hung);
        const int exitStatus = fd >= 0 && !hung && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (!shouldRestartHelper(exitStatus)) {
            os_log(OS_LOG_DEFAULT, "[promotion] the kernel has no %{public}s, no ProMotion reports", kSysctl);
            return;
        }
        int off = 0;
        const int wrc = sysctlbyname(kSysctl, nullptr, nullptr, &off, sizeof(off));
        quickExits = monotonicSeconds() - started < static_cast<uint64_t>(kQuickExitSeconds) ? quickExits + 1u : 0u;
        const int delay = restartDelaySeconds(quickExits);
        os_log(OS_LOG_DEFAULT, "[promotion] helper ended (%{public}s, status=0x%x), 0 written rc=%d, again in %d s",
               hung ? "no heartbeat, killed" : fd < 0 ? "not started" : "exited", status, wrc, delay);
        sleep(static_cast<unsigned>(delay));
    }
}

} // namespace

void start() {
    std::thread(superviseHelper).detach();
}

int runHelper() {
    @autoreleasepool {
        int probe = 0;
        size_t size = sizeof(probe);
        if (sysctlbyname(kSysctl, &probe, &size, nullptr, 0) != 0 && errno == ENOENT) return kExitNoKernel;
        signal(SIGPIPE, SIG_IGN);
        const int fl = fcntl(kHeartbeatFd, F_GETFL);
        if (fl >= 0) (void)fcntl(kHeartbeatFd, F_SETFL, fl | O_NONBLOCK);
        gWatchQueue = dispatch_queue_create("org.unixnu.opdunlock.promotion-watch",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        // opd-unlockd gone: so is the helper, and the next opd-unlockd starts its own.
        const pid_t parent = getppid();
        if (parent <= 1) return 0;
        exitWhenGone(parent, 0, "opd-unlockd");

        // No SkyLight call before WindowServer is up: it would wait for it.
        pid_t ws = 0;
        while (!(ws = windowServerPid()) || !windowServerCheckedIn()) {
            beat();
            sleep(static_cast<unsigned>(kLookSeconds));
        }
        exitWhenGone(ws, kExitWindowServerGone, "WindowServer");

        gBeat = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(gBeat, DISPATCH_TIME_NOW, kLookSeconds * NSEC_PER_SEC, NSEC_PER_SEC / 2);
        dispatch_source_set_event_handler(gBeat, ^{ beat(); });
        dispatch_resume(gBeat);

        void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        gCurrentMode = sl ? reinterpret_cast<CurrentModeFn>(dlsym(sl, "SLSGetCurrentDisplayMode")) : nullptr;
        gModeIsVRR = sl ? reinterpret_cast<ModeIsVRRFn>(dlsym(sl, "SLSIsDisplayModeVRR")) : nullptr;
        if (!gCurrentMode || !gModeIsVRR) os_log_error(OS_LOG_DEFAULT, "[promotion] SkyLight functions missing");

        gTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(gTimer, dispatch_time(DISPATCH_TIME_NOW, kLookSeconds * NSEC_PER_SEC),
                                  kLookSeconds * NSEC_PER_SEC, NSEC_PER_SEC / 2);
        dispatch_source_set_event_handler(gTimer, ^{ look(); });

        // powerd's display state: 0 on, 3 off. Looking is pointless while the display is off.
        int token = NOTIFY_TOKEN_INVALID;
        const uint32_t nrc = notify_register_dispatch(opd_display_state::kPolicyNotification, &token, dispatch_get_main_queue(),
                                                      ^(int t) {
            uint64_t policy = 0;
            if (notify_get_state(t, &policy) == NOTIFY_STATUS_OK) runTimer(policy != 3u);
        });
        uint64_t policy = 0;
        runTimer(nrc != NOTIFY_STATUS_OK || notify_get_state(token, &policy) != NOTIFY_STATUS_OK || policy != 3u);

        const CGError crc = CGDisplayRegisterReconfigurationCallback(reconfigured, nullptr);
        os_log(OS_LOG_DEFAULT, "[promotion] WindowServer %d, callback rc=%d, display state rc=%u", ws, crc, nrc);
        CFRunLoopRun();
    }
    return 0;
}

} // namespace opd_promotion
