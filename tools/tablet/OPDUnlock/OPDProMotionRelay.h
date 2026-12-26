// SPDX-License-Identifier: BSD-2-Clause-Patent
// What opd-unlockd writes to kern.opd2515.promotion: whether the built-in display's current macOS mode is SkyLight's
// variable-rate (ProMotion) mode. Without APT the fixed 120 Hz mode sends the same timing, and with APT the kernel still runs
// automatic refresh only on this report (board/opd2515/package/Opd2515DisplayProto.h).
//
// The reading needs a WindowServer connection. A helper process does it, the same opd-unlockd binary started with kHelperArg,
// so a connection that WindowServer drops (it restarts at logout) or a SkyLight call that blocks while WindowServer starts
// stays in the helper:
//   - the helper's main queue makes every SkyLight call and writes a heartbeat byte to kHeartbeatFd every kLookSeconds;
//     opd-unlockd SIGKILLs a helper that has written none for kHangSeconds;
//   - the exits of WindowServer and of opd-unlockd are watched on a serial queue of their own, which writes 0 and ends the
//     helper with _exit even while a SkyLight call holds the main queue;
//   - after every end of a helper opd-unlockd writes 0 and starts another, so a report outlives no helper.
#pragma once
#include <stdint.h>

namespace opd_promotion {

constexpr char kSysctl[] = "kern.opd2515.promotion";
constexpr char kHelperArg[] = "--promotion-relay";
// WindowServer's Mach service, visible once WindowServer has checked in (HideUntilCheckIn).
constexpr char kWindowServerService[] = "com.apple.windowserver.active";

constexpr int kNothing = -1;

// The helper looks at the current mode after every display reconfiguration callback and every kLookSeconds while powerd's
// display state is on, so a mode change is reported even if no callback reaches it.
constexpr int kLookSeconds = 2;

// The helper's write end of the heartbeat pipe, and how long opd-unlockd waits for a heartbeat before it kills the helper.
constexpr int kHeartbeatFd = 3;
constexpr int kHangSeconds = 30;

// Helper exit statuses. kExitNoKernel: the kernel has no kern.opd2515.promotion, and the helper is not started again.
constexpr int kExitWindowServerGone = 0;
constexpr int kExitNoKernel = 3;

// vrr: 1 the current mode is ProMotion, 0 it is not, anything else unknown (no built-in display, no SkyLight function).
// kernel: kern.opd2515.promotion as read back, -1 unreadable. The kernel keeps a 1 only while macOS runs the 120 Hz timing,
// so a 1 written before a mode switch reached the kernel does not stay; it differs from the reading at the next look and is
// written again.
constexpr int valueToWrite(int vrr, int kernel) {
    return (vrr == 0 || vrr == 1) && vrr != kernel ? vrr : kNothing;
}

constexpr bool shouldRestartHelper(int exitStatus) { return exitStatus != kExitNoKernel; }

// Seconds before opd-unlockd starts the helper again. quickExits counts the exits in a row that came within
// kQuickExitSeconds of the start; the wait doubles with each, up to a minute.
constexpr int kQuickExitSeconds = 30;
constexpr int restartDelaySeconds(uint32_t quickExits) {
    return quickExits == 0u ? 2 : quickExits >= 5u ? 60 : 2 << quickExits;
}

// In opd-unlockd: starts the helper and starts it again whenever it exits.
void start();
// The helper's main.
int runHelper();

} // namespace opd_promotion
