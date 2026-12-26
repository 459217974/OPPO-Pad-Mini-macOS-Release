// SPDX-License-Identifier: BSD-2-Clause-Patent
// What opd-unlockd writes to kern.opd2515.mac_display. The display driver sees a black frame both when macOS turns the
// display off and when the login window and the desktop change places; only powerd's display state tells them apart.
#pragma once
#include <stdint.h>

namespace opd_display_state {

// powerd posts it when the display state changes, and only then. The state is 0 for on and 3 for off.
constexpr char kPolicyNotification[] = "com.apple.powerd.assertionpolicy";
constexpr char kSysctl[] = "kern.opd2515.mac_display";

constexpr int kOff = 0, kOn = 1, kNothing = -1;

// `starting`: read when the daemon starts, not after a notification. A display that is off then went off some time ago;
// written now, it would look like a request to turn the panel off.
constexpr int valueToWrite(uint64_t policy, bool starting) {
    return policy == 0 ? kOn : policy == 3 && !starting ? kOff : kNothing;
}

void start();

} // namespace opd_display_state
