// SPDX-License-Identifier: BSD-2-Clause-Patent
// What opd-unlockd writes to kern.opd2515.promotion: whether the built-in display's current macOS mode is SkyLight's
// variable-rate (ProMotion) mode. Without APT the fixed 120 Hz mode sends the same timing, and with APT the kernel still runs
// automatic refresh only on this report (board/opd2515/package/Opd2515DisplayProto.h).
//
// The reading needs a WindowServer connection. A helper process does it, the same opd-unlockd binary started with kHelperArg:
// a connection that WindowServer drops (it restarts at logout) or a SkyLight call that blocks while WindowServer starts then
// ends or holds up the helper only, and opd-unlockd starts it again.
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
