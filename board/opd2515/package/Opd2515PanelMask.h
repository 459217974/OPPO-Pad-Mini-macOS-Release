// SPDX-License-Identifier: BSD-2-Clause-Patent
// The four corners of the panel and the ring around the front camera, blacked out by the display controller: the rounded corner units (RC 1.1) of
// DSPP0 and DSPP1, behind the two mixers of 840 pixels each. They work on the picture as it goes to the panel, so pictures in memory, screenshots
// and the external display do not contain the mask.
//
// Registers, values and order: sde_hw_rc.c, sde_hw_color_proc_common_v4.h and sde_hw_ctl.c of OPPO's published SM8845 display driver;
// addresses: qcom,sde-dspp-off + qcom,sde-dspp-rc-off of this tablet's device tree. The shape comes from Opd2515PanelMaskData.h.
//
// Registers written here count from the next frame after their flush bits. The units and their memory lose everything with the display's power;
// Opd2515DispColdProto.h does not keep them, back() writes them again.
//
// No kernel types: compiled by Opd2515DpuProbe.cpp and by tests/panel_mask_host_test.cpp, which runs it on a model of the units.
#pragma once
#include <stdint.h>
#include "Opd2515PanelMaskData.h"

namespace opd2515_mask {

constexpr uint32_t kUnits = 2u, kRc[kUnits] = {0x109800u, 0x111800u}, kRcSize = 0x5cu, kMemoryWords = 2720u;
constexpr uint32_t kIdle = 0u, kConfig = 0x04u, kRows = 0x08u, kWidths = 0x0cu, kPlaces = 0x14u, kMerge = 0x24u, kData = 0x28u, kFirstLine = 0x34u;
constexpr uint32_t kKept[] = {0x04u, 0x08u, 0x0cu, 0x10u, 0x14u, 0x18u, 0x1cu, 0x20u, 0x24u, 0x34u};
constexpr uint32_t kKeptWords = sizeof(kKept) / sizeof(kKept[0]);
constexpr uint32_t kIdleValue = 0x20000000u;                       // of the first word, with the unit off
constexpr uint32_t kOn = (1u << 0) | (1u << 4) | (0xfu << 8);      // top, bottom, all four columns
constexpr uint32_t kCtlFlush = 0x20018u, kFlushDspp = 1u << 29;
constexpr uint32_t kDsppFlush[kUnits] = {0x2013cu, 0x20140u}, kFlushRc = 1u << 10;
constexpr uint32_t kFrames = 0x18f0acu;                            // INTF1's frame counter

// The one arrangement the mask is made for: controller 0 sends mixers 0 and 1 to INTF1, half of the panel each.
constexpr uint32_t kWidth = 4u * kSliceWidth, kHeight = 2520u;
constexpr uint32_t kExpected[][2] = {{0x20130u, 3u}, {0x200f4u, 2u}, {0x104004u, kHeight << 16 | kWidth / 2u}, {0x10c004u, kHeight << 16 | kWidth / 2u}};
static_assert(kStreamWords <= kMemoryWords && kWidth == 1680u && kOffsets[7] < kStreamWords && sizeof(kStream) * 8u >= kStreamWords * 36u);

constexpr uint32_t halfWord(uint32_t i) {   // 18 bits, as the data port takes them
    const uint32_t bit = 18u * i, at = bit / 32u, shift = bit % 32u;
    const uint32_t low = kStream[at] >> shift;
    return (shift > 14u ? low | kStream[at + 1u] << (32u - shift) : low) & 0x3ffffu;
}

enum Result : uint32_t { kNever, kActive, kPutAway, kOtherSetup, kInUse, kNoFrame };
constexpr const char *kResults[] = {"not tried", "on", "off", "other mixer setup", "units in use", "not taken by a frame"};

// Reads and writes go through Io: rd(offset), wr(offset, value), sleepMs(ms), us(). The caller sees to it that the display has power.
template <class Io> struct Mask {
    Io io;
    uint32_t found[kUnits][kKeptWords];   // what the boot chain left
    bool known, on;                       // found[] is filled in; the units hold the mask
    Result last;
    uint32_t oddAt, oddValue;             // the word that spoke against it
    uint32_t writes, writeUs;             // how often the mask was written, and how long the last time took

    Result odd(Result why, uint32_t at, uint32_t value) {
        oddAt = at;
        oddValue = value;
        return last = why;
    }
    // Only reads. kActive: may be used.
    Result look() {
        for (const auto &e : kExpected) {
            const uint32_t v = io.rd(e[0]);
            if (v != e[1]) return odd(kOtherSetup, e[0], v);
        }
        if (known) return kActive;
        for (uint32_t base : kRc) {
            const uint32_t idle = io.rd(base + kIdle), config = io.rd(base + kConfig);
            if (idle != kIdleValue) return odd(kInUse, base + kIdle, idle);
            if (config != 0u) return odd(kInUse, base + kConfig, config);
        }
        for (uint32_t u = 0; u < kUnits; ++u) for (uint32_t i = 0; i < kKeptWords; ++i) found[u][i] = io.rd(kRc[u] + kKept[i]);
        known = true;
        return kActive;
    }
    void flush() {
        for (uint32_t at : kDsppFlush) io.wr(at, kFlushRc);
        io.wr(kCtlFlush, kFlushDspp);   // the bits of a picture on its way stay
    }
    void write() {
        const uint32_t since = io.us();
        // Both units read one memory, filled through the first. Bit 30 with the address above the data; it counts on by itself.
        for (uint32_t i = 0; i < 2u * kStreamWords; ++i) io.wr(kRc[0] + kData, (i == 0u ? 1u << 30 : 0u) | halfWord(i));
        for (uint32_t base : kRc) {
            io.wr(base + kFirstLine, 0u);
            io.wr(base + kMerge, 1u);   // two mixers side by side
            io.wr(base + kRows, kTopEnd | kBottomStart << 16);
            for (uint32_t i = 0; i < 2u; ++i) io.wr(base + kWidths + 4u * i, kSliceWidth | kSliceWidth << 16);
            for (uint32_t i = 0; i < 4u; ++i) io.wr(base + kPlaces + 4u * i, kOffsets[2u * i] | static_cast<uint32_t>(kOffsets[2u * i + 1u]) << 16);
            io.wr(base + kConfig, kOn);
        }
        flush();
        ++writes;
        writeUs = io.us() - since;
    }
    void unwrite() {
        for (uint32_t u = 0; u < kUnits; ++u) for (uint32_t i = 0; i < kKeptWords; ++i) io.wr(kRc[u] + kKept[i], found[u][i]);
        flush();
    }
    // A frame began, took the flush and left the configuration as written.
    bool taken(uint32_t frame, bool want) {
        for (uint32_t ms = 0; ms < 45u; ++ms) {
            io.sleepMs(1);
            if (io.rd(kFrames) == frame || (io.rd(kCtlFlush) & kFlushDspp) != 0u) continue;
            if (io.rd(kRc[0] + kConfig) == (want ? kOn : found[0][0]) && io.rd(kRc[1] + kConfig) == (want ? kOn : found[1][0])) return true;
        }
        return false;
    }

    // frames: the panel takes pictures. Without them the change waits for the panel's wake and nothing is checked.
    Result set(bool want, bool frames) {
        if (want == on) return want ? kActive : kPutAway;
        if (want && look() != kActive) return last;
        const uint32_t frame = io.rd(kFrames);
        if (want) write(); else unwrite();
        on = want;
        last = want ? kActive : kPutAway;
        if (!frames || taken(frame, want)) return last;
        if (want) unwrite();
        on = false;
        return odd(kNoFrame, kRc[0] + kConfig, io.rd(kRc[0] + kConfig));
    }
    // The display was built up again and the panel still sleeps: the mask counts from the first picture.
    void back() { if (on) write(); }
    // Direct scan-out ends, also just before a restart: no waiting. If it ends without power, this is called once the display is built up again.
    void leave() {
        if (!on) return;
        unwrite();
        on = false;
        last = kPutAway;
    }
};

}  // namespace opd2515_mask
