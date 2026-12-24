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

    CHECK(tdmConfigForAddr(kLeftAddr, &left));
    CHECK(tdmConfigForAddr(kRightAddr, &right));

    // Stock ColorOS tfa98xx.cnt (Issue #105): left 0x21[11:8]=0 [15:12]=1 0x22[3:0]=0, right 0x21[11:8]=1 [15:12]=0
    // 0x22[3:0]=1. TDMSPKS, the played slot, is 0x21[11:8] in the public tfa9866n3_tfafieldnames.h (0x2183).
    CHECK(left.i2cAddr == 0x34u);
    CHECK(left.rxSlot == 0u);
    CHECK(left.reg20 == 0x0f21u);
    CHECK(left.reg21 == 0x1007u);
    CHECK(((left.reg21 >> 8) & 0xfu) == 0u);
    CHECK(left.reg22 == 0x0210u);
    CHECK(rxSlotFromReg21(left.reg21) == left.rxSlot);

    CHECK(right.i2cAddr == 0x35u);
    CHECK(right.rxSlot == 1u);
    CHECK(right.reg20 == 0x0f21u);
    CHECK(right.reg21 == 0x0107u);
    CHECK(((right.reg21 >> 8) & 0xfu) == 1u);
    CHECK(right.reg22 == 0x0211u);
    CHECK(rxSlotFromReg21(right.reg21) == right.rxSlot);

    // The two amplifiers must never play the same slot; the low byte is common to both.
    CHECK(rxSlotFromReg21(left.reg21) != rxSlotFromReg21(right.reg21));
    CHECK((left.reg21 & 0xffu) == (right.reg21 & 0xffu));
    CHECK((left.reg22 & 0xfff0u) == (right.reg22 & 0xfff0u));
}

static void testFailClosedOnInvalidInputs() {
    using namespace opd2515_tfa9866;

    Tfa9866TdmConfig cfg{};
    CHECK(!tdmConfigForAddr(kLeftAddr, nullptr));
    CHECK(!tdmConfigForAddr(0x00u, &cfg));
    CHECK(!tdmConfigForAddr(0x36u, &cfg));
    CHECK(!tdmConfigForAddr(0x42u, &cfg)); // WAS4783 shares I2C20 bus; must never match TFA9866
}

int main() {
    testDualTfa9866StereoSlotMapping();
    testFailClosedOnInvalidInputs();
    std::printf("PASS: tfa9866_host_test (2/2 suites: stereo L/R I2S slot mapping 0x34->0x1007 / 0x35->0x0107, fail-closed invalid addr)\n");
    return 0;
}
