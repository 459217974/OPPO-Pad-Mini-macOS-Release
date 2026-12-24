// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Zero-kernel-dependency TFA9866 dual-speaker I2S/TDM slot configuration shared by:
//   - board/opd2515/package/Opd2515Rproc.cpp (runTfaInit)
//   - tests/tfa9866_host_test.cpp (Gate C Mac host ASan+UBSan real-source test)
#pragma once

#include <stdint.h>

namespace opd2515_tfa9866 {

constexpr uint8_t  kLeftAddr      = 0x34u;
constexpr uint8_t  kRightAddr     = 0x35u;
constexpr uint16_t kChipRev9866   = 0x9866u;

constexpr uint8_t  kRegControl0   = 0x00u;
constexpr uint8_t  kRegRev        = 0x03u;
constexpr uint8_t  kRegStatus0    = 0x10u;
constexpr uint8_t  kRegTdm0       = 0x20u;
constexpr uint8_t  kRegTdm1       = 0x21u;
constexpr uint8_t  kRegTdm2       = 0x22u;
constexpr uint8_t  kRegIntClear   = 0x44u;

// TDME = 1, TDMFSPOL = 1, 32 bit clocks per frame, 2 slots. TDMSLLN (bits[9:8]) and TDMSSIZE (bits[11:10]) are 0, which is
// 16 bits, the width of one slot on MI2S1. At 3 (32 bits) the amplifier takes the whole frame as one sample: it plays the
// left channel, and the right one is 96 dB down in the low half.
constexpr uint16_t kTdm0Val32fs2s = 0x0021u;
// 2-slot mode (clears TDMERR). Bits[11:8] = TDMSPKS, the I2S slot the amplifier plays (0=Left, 1=Right); bits[15:12] = the
// other slot, as in the stock tfa98xx.cnt.
constexpr uint16_t kTdm1Base      = 0x0007u;
constexpr uint16_t kTdm1SpkShift  = 8u;
constexpr uint16_t kTdm1OtherShift = 12u;
constexpr uint16_t kTdm1SlotMask  = 0x000fu;
// Bits[3:0] = TDMSRC0S, the slot of the data the amplifier sends back. It does not select what is played.
constexpr uint16_t kTdm2Base      = 0x0210u;
constexpr uint16_t kTdm2SlotMask  = 0x000fu;

struct Tfa9866TdmConfig {
    uint8_t  i2cAddr;
    uint8_t  rxSlot;   // 0 = I2S Slot 0 (Left), 1 = I2S Slot 1 (Right)
    uint16_t reg20;
    uint16_t reg21;
    uint16_t reg22;
};

static inline uint8_t rxSlotFromReg21(uint16_t reg21) {
    return static_cast<uint8_t>((reg21 >> kTdm1SpkShift) & kTdm1SlotMask);
}

// The speaker of 0x34 is on the short edge opposite the USB-C port, that of 0x35 on the edge with the port. At a display
// rotation of 270 degrees (3) the first one is on the left of the picture. At 90 degrees (1) it is on the right, so the
// amplifiers swap channels. In portrait neither speaker is on the left or right.
static inline bool channelsSwapped(uint32_t displayRot) {
    return (displayRot & 3u) == 1u;
}

// Resolve per-amplifier I2S/TDM registers for OPD2515's dual TFA9866 speakers.
// Same 0x21 and 0x22 slots as the stock ColorOS tfa98xx.cnt quoted in Issue #105 (0x34 speaker -> slot 0,
// 0x35 speakerR -> slot 1); `swapped` exchanges them. Fails closed for unknown addresses.
static inline bool tdmConfigForAddr(uint8_t i2cAddr, bool swapped, Tfa9866TdmConfig *out) {
    if (!out) {
        return false;
    }
    uint8_t slot = 0u;
    if (i2cAddr == kLeftAddr) {
        slot = 0u;
    } else if (i2cAddr == kRightAddr) {
        slot = 1u;
    } else {
        return false;
    }
    if (swapped) slot ^= 1u;
    out->i2cAddr = i2cAddr;
    out->rxSlot  = slot;
    out->reg20   = kTdm0Val32fs2s;
    out->reg21   = static_cast<uint16_t>(kTdm1Base | (static_cast<uint32_t>(slot) << kTdm1SpkShift) |
                                          ((slot ^ 1u) << kTdm1OtherShift));
    out->reg22   = static_cast<uint16_t>(kTdm2Base | (slot & kTdm2SlotMask));
    return true;
}

} // namespace opd2515_tfa9866
