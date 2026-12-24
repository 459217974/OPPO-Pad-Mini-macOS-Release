// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Gate C real-source host test for board/opd2515/package/Opd2515Tfa9866Proto.h.
// Regression coverage for Issue #105: dual TFA9866 speakers MUST map to distinct
// I2S playback slots in 0x21 bits[11:8] (0x34 -> Slot 0 / 0x1007 Left, 0x35 -> Slot 1 / 0x0107 Right).

#include <cstdio>
#include <cstdlib>

#include "../board/opd2515/package/Opd2515Tfa9866Proto.h"

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

static void testDualTfa9866StereoSlotMapping() {
    using namespace opd2515_tfa9866;

    Tfa9866TdmConfig left{};
    Tfa9866TdmConfig right{};

    CHECK(tdmConfigForAddr(kLeftAddr, false, &left));
    CHECK(tdmConfigForAddr(kRightAddr, false, &right));

    // Stock ColorOS tfa98xx.cnt (Issue #105): left 0x21[11:8]=0 [15:12]=1 0x22[3:0]=0, right 0x21[11:8]=1 [15:12]=0
    // 0x22[3:0]=1. TDMSPKS, the played slot, is 0x21[11:8] in the public tfa9866n3_tfafieldnames.h (0x2183).
    CHECK(left.i2cAddr == 0x34u);
    CHECK(left.rxSlot == 0u);
    CHECK(left.reg20 == 0x0021u);
    CHECK(left.reg21 == 0x1007u);
    CHECK(((left.reg21 >> 8) & 0xfu) == 0u);
    CHECK(left.reg22 == 0x0210u);
    CHECK(rxSlotFromReg21(left.reg21) == left.rxSlot);

    CHECK(right.i2cAddr == 0x35u);
    CHECK(right.rxSlot == 1u);
    CHECK(right.reg20 == 0x0021u);
    CHECK(right.reg21 == 0x0107u);
    CHECK(((right.reg21 >> 8) & 0xfu) == 1u);
    CHECK(right.reg22 == 0x0211u);
    CHECK(rxSlotFromReg21(right.reg21) == right.rxSlot);

    // The two amplifiers must never play the same slot; the low byte is common to both.
    CHECK(rxSlotFromReg21(left.reg21) != rxSlotFromReg21(right.reg21));
    CHECK((left.reg21 & 0xffu) == (right.reg21 & 0xffu));
    CHECK((left.reg22 & 0xfff0u) == (right.reg22 & 0xfff0u));
}

// What an amplifier plays from one 32-bit MI2S1 frame (left sample first), after the TFA9866 fields TDMSLLN and TDMSSIZE
// in 0x20 and TDMSPKS in 0x21. The result is scaled to 32 bits full scale.
static int32_t playedSample(const opd2515_tfa9866::Tfa9866TdmConfig &cfg, int16_t l, int16_t r) {
    static const unsigned kBits[4] = {16u, 20u, 24u, 32u};
    const uint32_t frame = (static_cast<uint32_t>(static_cast<uint16_t>(l)) << 16) | static_cast<uint16_t>(r);
    const unsigned slotBits = kBits[(cfg.reg20 >> 8) & 3u];
    const unsigned sampleBits = kBits[(cfg.reg20 >> 10) & 3u];
    const unsigned at = slotBits * ((cfg.reg21 >> 8) & 0xfu);
    if (at >= 32u) return 0;
    return static_cast<int32_t>((frame << at) & (0xffffffffu << (32u - sampleBits)));
}

static void testEachAmplifierPlaysItsOwnChannel() {
    using namespace opd2515_tfa9866;
    Tfa9866TdmConfig left{}, right{};
    CHECK(tdmConfigForAddr(kLeftAddr, false, &left) && tdmConfigForAddr(kRightAddr, false, &right));
    CHECK(playedSample(left, 6000, 0) == 6000 * 65536);
    CHECK(playedSample(left, 0, 6000) == 0);
    CHECK(playedSample(right, 0, 6000) == 6000 * 65536);
    CHECK(playedSample(right, 6000, 0) == 0);
}

// The left channel must come from the speaker on the left of the picture in both landscape rotations.
static void testChannelsFollowDisplayRotation() {
    using namespace opd2515_tfa9866;
    for (uint32_t rot = 0; rot < 4u; ++rot) {
        Tfa9866TdmConfig far{}, port{}; // far: opposite the USB-C port
        CHECK(tdmConfigForAddr(kLeftAddr, channelsSwapped(rot), &far) && tdmConfigForAddr(kRightAddr, channelsSwapped(rot), &port));
        const bool farPlaysLeft = rot != 1u;
        CHECK((playedSample(far, 6000, 0) != 0) == farPlaysLeft && (playedSample(far, 0, 6000) != 0) != farPlaysLeft);
        CHECK((playedSample(port, 6000, 0) != 0) != farPlaysLeft && (playedSample(port, 0, 6000) != 0) == farPlaysLeft);
        CHECK(far.reg21 == (farPlaysLeft ? 0x1007u : 0x0107u));
    }
}

static void testFailClosedOnInvalidInputs() {
    using namespace opd2515_tfa9866;

    Tfa9866TdmConfig cfg{};
    CHECK(!tdmConfigForAddr(kLeftAddr, false, nullptr));
    CHECK(!tdmConfigForAddr(0x00u, false, &cfg));
    CHECK(!tdmConfigForAddr(0x36u, false, &cfg));
    CHECK(!tdmConfigForAddr(0x42u, false, &cfg)); // WAS4783 shares I2C20 bus; must never match TFA9866
}

int main() {
    testDualTfa9866StereoSlotMapping();
    testEachAmplifierPlaysItsOwnChannel();
    testChannelsFollowDisplayRotation();
    testFailClosedOnInvalidInputs();
    std::printf("PASS: tfa9866_host_test (4/4 suites: display rotation, stereo L/R I2S slot mapping 0x34->0x1007 / 0x35->0x0107, fail-closed invalid addr)\n");
    return 0;
}
