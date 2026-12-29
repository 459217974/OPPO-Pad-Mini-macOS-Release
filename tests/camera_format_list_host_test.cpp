// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../tools/tablet/OPDCamera/OPDCameraFormatList.h"

#include <cstdio>

int main() {
    struct Case { uint32_t w, h; bool rear; uint32_t count, native, hd, sd; };
    constexpr Case cases[] = {
        {816u, 612u, false, 3u, 2u, 0u, 1u}, {1052u, 780u, true, 3u, 0u, 1u, 2u},
        {1280u, 720u, false, 2u, 0u, 0u, 1u}, {1280u, 720u, true, 2u, 0u, 0u, 1u},
        {640u, 480u, false, 2u, 1u, 0u, 1u}, {640u, 480u, true, 2u, 1u, 0u, 1u},
        {720u, 1280u, false, 3u, 2u, 0u, 1u}, {720u, 1280u, true, 3u, 0u, 1u, 2u},
    };
    for (const auto &c : cases) {
        uint32_t out[3][2] = {};
        const uint32_t n = opdcamera::opdCameraFormatOrder(c.w, c.h, c.rear, out);
        if (n != c.count || out[c.native][0] != c.w || out[c.native][1] != c.h ||
            out[c.hd][0] != 1280u || out[c.hd][1] != 720u ||
            out[c.sd][0] != 640u || out[c.sd][1] != 480u) {
            std::fprintf(stderr, "format order failed for %s %ux%u\n", c.rear ? "rear" : "front", c.w, c.h);
            return 1;
        }
    }
    std::puts("camera_format_list_host_test: PASS (8 cases)");
    return 0;
}
