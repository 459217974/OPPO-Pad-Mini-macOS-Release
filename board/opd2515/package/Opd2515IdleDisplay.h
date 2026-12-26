// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal driver hooks for the panel's sleep transition.
#pragma once
#include "Opd2515IdleDisplayProto.h"

struct OpdPanelResult {
    uint32_t dcsMask, activeMask, enterMask, enterCount, exitCount;
    bool sleepIn, valid;
    const char *lastFailure;
    uint64_t epoch;
};

extern "C" {
bool opd2515_dpu_panel_transition(bool sleep, uint64_t epoch);
void opd2515_dpu_screen_on_done(void);
}
