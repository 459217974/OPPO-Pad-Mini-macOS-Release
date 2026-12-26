// SPDX-License-Identifier: BSD-2-Clause-Patent
// Whether the panel finished its sleep transition: DCS display off and sleep in, all five DSI lanes in ULPS.
#pragma once

#include <stdint.h>

namespace opd_idle {

inline bool fiveLanes(uint32_t mask) { return mask == 0x1fu; }
inline bool panelSleepComplete(uint32_t dcsMask, uint32_t enterMask, uint32_t activeMask) {
    return dcsMask == 7u && fiveLanes(enterMask) && fiveLanes(activeMask);
}

} // namespace opd_idle
