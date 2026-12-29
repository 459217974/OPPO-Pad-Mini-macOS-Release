// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <cstdint>

namespace opdcamera {

// Rear 1052x780 preserves the full landscape frame and more portrait detail.
// Front 720p keeps 540x720 active pixels in portrait, versus 458x612 at 816x612.
// A standard native size needs no extra entry. In that case 720p stays first.
inline uint32_t opdCameraFormatOrder(uint32_t w, uint32_t h, bool rear, uint32_t out[3][2]) {
    const bool extra = (w != 1280u || h != 720u) && (w != 640u || h != 480u);
    const uint32_t hd = extra && rear ? 1u : 0u;
    out[hd][0] = 1280u;
    out[hd][1] = 720u;
    out[hd + 1u][0] = 640u;
    out[hd + 1u][1] = 480u;
    if (!extra) return 2u;
    const uint32_t native = rear ? 0u : 2u;
    out[native][0] = w;
    out[native][1] = h;
    return 3u;
}

}  // namespace opdcamera
