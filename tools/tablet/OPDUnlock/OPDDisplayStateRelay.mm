// SPDX-License-Identifier: BSD-2-Clause-Patent
// The two macOS display states opd-unlockd passes to the display driver: powerd's on/off (kern.opd2515.mac_display) and
// whether the current mode is ProMotion (kern.opd2515.promotion, OPDProMotionRelay.h).
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <libproc.h>
#include <mach/mach.h>
#include <notify.h>
#include <os/log.h>
#include <servers/bootstrap.h>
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

// ---- In the helper. All of it runs on the main queue, which CFRunLoopRun drains with the display callbacks. ----

typedef int32_t (*CurrentModeFn)(uint32_t display, int32_t *mode);
typedef bool (*ModeIsVRRFn)(uint32_t display, int32_t mode);
CurrentModeFn gCurrentMode;
ModeIsVRRFn gModeIsVRR;
dispatch_source_t gTimer;
bool gTimerRunning = false;
int gLastLogged = kNothing;

int readKernel() {
    int value = kNothing;
    size_t size = sizeof(value);
    return sysctlbyname(kSysctl, &value, &size, nullptr, 0) == 0 ? value : kNothing;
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
    const int value = valueToWrite(vrr, readKernel());
    if (value == kNothing) return;
    int out = value;
    const int rc = sysctlbyname(kSysctl, nullptr, nullptr, &out, sizeof(out));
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

void exitWhenGone(pid_t pid, int status, bool reportFixed) {
    void (^gone)(void) = ^{
        if (reportFixed) {
            // The next WindowServer may start in another mode: no ProMotion until it is read.
            int off = 0;
            (void)sysctlbyname(kSysctl, nullptr, nullptr, &off, sizeof(off));
            os_log(OS_LOG_DEFAULT, "[promotion] WindowServer %d exited", pid);
        }
        exit(status);
    };
    dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, static_cast<uintptr_t>(pid), DISPATCH_PROC_EXIT,
                                                 dispatch_get_main_queue());
    if (s) {
        dispatch_source_set_event_handler(s, gone);
        dispatch_resume(s);
    }
    // A process that ended before the source was armed is not reported by it.
    if (!s || (kill(pid, 0) != 0 && errno == ESRCH)) dispatch_async(dispatch_get_main_queue(), gone);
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

void superviseHelper() {
    const std::string path = selfPath();
    if (path.empty()) {
        os_log_error(OS_LOG_DEFAULT, "[promotion] own path unknown, no ProMotion reports");
        return;
    }
    uint32_t quickExits = 0u;
    for (;;) {
        char *argv[] = {const_cast<char *>(path.c_str()), const_cast<char *>(kHelperArg), nullptr};
        pid_t pid = 0;
        const uint64_t started = monotonicSeconds();
        int status = 0;
        // Only stdin, stdout and stderr: not the daemon's socket or other descriptors.
        posix_spawnattr_t attr;
        posix_spawn_file_actions_t files;
        posix_spawnattr_init(&attr);
        posix_spawn_file_actions_init(&files);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
        for (int fd = 0; fd <= 2; ++fd) posix_spawn_file_actions_addinherit_np(&files, fd);
        const int rc = posix_spawn(&pid, path.c_str(), &files, &attr, argv, environ);
        posix_spawn_file_actions_destroy(&files);
        posix_spawnattr_destroy(&attr);
        if (rc == 0) {
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
        const int exitStatus = rc == 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (!shouldRestartHelper(exitStatus)) {
            os_log(OS_LOG_DEFAULT, "[promotion] the kernel has no %{public}s, no ProMotion reports", kSysctl);
            return;
        }
        quickExits = monotonicSeconds() - started < static_cast<uint64_t>(kQuickExitSeconds) ? quickExits + 1u : 0u;
        const int delay = restartDelaySeconds(quickExits);
        os_log(OS_LOG_DEFAULT, "[promotion] helper ended (spawn=%d status=0x%x), again in %d s", rc, status, delay);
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
        // opd-unlockd gone: so is the helper, and the next opd-unlockd starts its own.
        const pid_t parent = getppid();
        if (parent <= 1) return 0;
        exitWhenGone(parent, 0, false);

        // No SkyLight call before WindowServer is up: it would wait for it.
        pid_t ws = 0;
        while (!(ws = windowServerPid()) || !windowServerCheckedIn()) {
            if (getppid() != parent) return 0;
            sleep(static_cast<unsigned>(kLookSeconds));
        }
        exitWhenGone(ws, kExitWindowServerGone, true);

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
