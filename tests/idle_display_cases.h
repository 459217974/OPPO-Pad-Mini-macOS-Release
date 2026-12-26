// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Opd2515IdleDisplayProto.h: when the panel counts as fully asleep. Lane masks from DSI PHY 0x148.
#include "Opd2515IdleDisplayProto.h"
#include "Opd2515DisplayProto.h"
#include <stdio.h>

namespace idle_display_tests {
using namespace opd_idle;

inline int run() {
    int failures = 0;
    auto check = [&](int n, bool ok, const char *name) {
        if (!ok) {
            printf("T%02d FAIL %s\n", n, name);
            ++failures;
        }
    };
    check(1, !fiveLanes(opd2515_disp::dsiPhyLanesInUlps(0x10)) &&
             fiveLanes(opd2515_disp::dsiPhyLanesInUlps(0)) && !fiveLanes(0xff), "0x0f vs 0x1f");
    check(2, !panelSleepComplete(3, 31, 31) && !panelSleepComplete(7, 15, 31) &&
             !panelSleepComplete(7, 31, 15) && panelSleepComplete(7, 31, 31), "DCS off and sleep in, five lanes entered and active");
    printf("idle_display_host_test: %d/2 passed\n", 2 - failures);
    return failures ? 1 : 0;
}

} // namespace idle_display_tests
