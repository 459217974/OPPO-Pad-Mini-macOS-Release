// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): reading and clearing the status registers of the camera receiver (CSID 1080). No kernel dependency:
// tests/camera_csid_host_test.cpp builds this file too.
//
// Offsets: OPPO's cam_ife_csid_common_reg_v1.h. How they behave: cam_irq_controller.c.
#ifndef OPD2515_CAMERA_CSID_H
#define OPD2515_CAMERA_CSID_H

#include <stdint.h>

namespace opd2515_cam_csid {

constexpr uint32_t kCsidIrqCmd    = 0x110u;   // 1 = the clear registers of all groups count
constexpr uint32_t kCsidTopStatus = 0x180u, kCsidTopMask = 0x184u, kCsidTopClear = 0x188u;
constexpr uint32_t kCsidBufStatus = 0x1a0u, kCsidBufMask = 0x1a4u, kCsidBufClear = 0x1a8u;
constexpr uint32_t kCsidRxStatus  = 0x1b0u, kCsidRxMask  = 0x1b4u, kCsidRxClear  = 0x1b8u;
constexpr uint32_t kCsidRdiStatus = 0x224u, kCsidRdiMask = 0x228u, kCsidRdiClear = 0x22cu;
constexpr uint32_t kBufDoneRdi0   = 1u << 16;   // the write engine has finished a frame

struct Events { uint32_t top, buf, rdi, rx; };

// Reads what has happened since the last time and clears that, not more.
//
// A clear register keeps what was written to it last, and one command makes the clear registers of all groups count at once.
// So every one of them gets exactly what was read, a zero included. If a register is left out because there was nothing to
// clear, it still has the bit from before, and the command then erases an event that came after the read: a frame is finished,
// and the driver learns of it only when the next one is.
template <class Io>
static inline Events acknowledge(Io &io) {
    Events e;
    e.top = io.rd(kCsidTopStatus);
    e.buf = io.rd(kCsidBufStatus);
    e.rdi = io.rd(kCsidRdiStatus);
    e.rx  = io.rd(kCsidRxStatus);
    if ((e.top | e.buf | e.rdi | e.rx) == 0u) return e;
    io.wr(kCsidTopClear, e.top);
    io.wr(kCsidBufClear, e.buf);
    io.wr(kCsidRdiClear, e.rdi);
    io.wr(kCsidRxClear, e.rx);
    io.wr(kCsidIrqCmd, 1u);
    return e;
}

} // namespace opd2515_cam_csid

#endif // OPD2515_CAMERA_CSID_H
