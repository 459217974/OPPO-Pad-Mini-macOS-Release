// SPDX-License-Identifier: BSD-2-Clause-Patent
// Messages from the touch controller to the pen: waits in the kernel for the next one.
#pragma once
#include <errno.h>
#include <stdint.h>
#include <sys/sysctl.h>
#include <sys/types.h>

// What kern.opd2515_pen_uplink answers to {number seen last, milliseconds to wait (0: no limit)}; sysctlPenUplink in Opd2515PenChg.cpp.
struct opd_pen_uplink {
    uint32_t seq;
    uint32_t age_ms;
    uint32_t len;       // 0: none came
    uint8_t  data[32];
};
_Static_assert(sizeof(struct opd_pen_uplink) == 44, "must be what the kernel writes");

// 0, or an errno. EPERM: this kernel only tells the newest message.
static inline int opd_pen_uplink_wait(uint32_t seen, uint32_t timeout_ms, struct opd_pen_uplink *m) {
    uint32_t ask[2] = {seen, timeout_ms};
    size_t len = sizeof(*m);
    if (sysctlbyname("kern.opd2515_pen_uplink", m, &len, ask, sizeof(ask)) != 0) return errno != 0 ? errno : EIO;
    return len == sizeof(*m) && m->len <= sizeof(m->data) ? 0 : EPERM;
}
