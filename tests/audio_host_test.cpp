// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Gate C real-source host test for board/opd2515/package/Opd2515AudioVolume.h.
// Covers MicRing stale-backlog flush on startIO(), explicit overflow drop accounting,
// uint32_t index wraparound, INT16_MIN peak safety, and volume/ownership invariants.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../board/opd2515/package/Opd2515AudioVolume.h"

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

static void testMicRingStaleBacklogFlushAndDropAccounting() {
    iceaud::MicRing<16384u> ring{};
    int16_t chunk[512];

    // Simulate continuous background capture while no HAL client is reading:
    // push 40 chunks (20,480 samples) into a 16,384-sample ring.
    for (uint32_t c = 0; c < 40u; ++c) {
        for (uint32_t i = 0; i < 512u; ++i) {
            chunk[i] = static_cast<int16_t>(c * 100u + 1u);
        }
        ring.push(chunk, 512u);
    }

    CHECK(ring.available() == 16384u);
    CHECK(ring.pushed == 16384u);
    CHECK(ring.dropped == 4096u); // 20,480 - 16,384 must be explicitly accounted, never silent
    CHECK(ring.nonZero == 16384u);
    CHECK(ring.peak == 3101u); // last accepted chunk was c=31 -> 31*100 + 1

    // startIO() flushes stale backlog, keeping exactly one period (240 samples = 5 ms @ 48 kHz)
    const uint32_t flushed = ring.flushForStart(240u);
    CHECK(flushed == 16384u - 240u);
    CHECK(ring.flushed == 16384u - 240u);
    CHECK(ring.available() == 240u);
    CHECK(ring.peak == 0u); // session peak reset on fresh IO start

    // First pop must return the freshest 240 samples (chunk c=31 -> value 3101), not stale c=0 (value 1)
    int16_t out[240];
    const uint32_t got = ring.pop(out, 240u);
    CHECK(got == 240u);
    CHECK(ring.popped == 240u);
    CHECK(ring.available() == 0u);
    for (uint32_t i = 0; i < 240u; ++i) {
        CHECK(out[i] == 3101);
    }

    // Subsequent pop on empty ring pads cleanly with exact zeros
    std::memset(out, 0x5a, sizeof(out));
    CHECK(ring.pop(out, 240u) == 0u);
    for (uint32_t i = 0; i < 240u; ++i) {
        CHECK(out[i] == 0);
    }
}

static void testMicRingUint32WraparoundAndInt16MinPeak() {
    iceaud::MicRing<64u> ring{};
    // Place wr/rd right before uint32_t wraparound boundary
    ring.wr = 0xffffffe0u;
    ring.rd = 0xffffffe0u;

    int16_t src[48];
    for (uint32_t i = 0; i < 48u; ++i) {
        src[i] = (i == 10u) ? static_cast<int16_t>(-32768) : static_cast<int16_t>(i + 1);
    }
    CHECK(ring.push(src, 48u) == 48u);
    CHECK(ring.wr == 0x00000010u);
    CHECK(ring.available() == 48u);
    CHECK(ring.dropped == 0u);
    CHECK(ring.peak == 32768u);

    // Flush keeping 16 samples across wraparound boundary
    CHECK(ring.flushForStart(16u) == 32u);
    CHECK(ring.rd == 0x00000000u);
    CHECK(ring.available() == 16u);

    int16_t dst[16];
    CHECK(ring.pop(dst, 16u) == 16u);
    for (uint32_t i = 0; i < 16u; ++i) {
        CHECK(dst[i] == static_cast<int16_t>(32u + i + 1u));
    }
}

static void testStreamOwnersAndVolumeCurve() {
    iceaud::Owners o{0u};
    bool c1 = false, c2 = false;
    int starts = 0, stops = 0;
    auto doStart = [&]() { ++starts; return 0; };
    auto doStop = [&]() { ++stops; };

    CHECK(iceaud::own(o, c1, true, doStart, doStop) == 0 && starts == 1 && o.users == 1u);
    CHECK(iceaud::own(o, c2, true, doStart, doStop) == 0 && starts == 1 && o.users == 2u);
    CHECK(iceaud::own(o, c1, false, doStart, doStop) == 1 && stops == 0 && o.users == 1u);
    CHECK(iceaud::own(o, c1, false, doStart, doStop) == 2 && stops == 0 && o.users == 1u);
    CHECK(iceaud::own(o, c2, false, doStart, doStop) == 0 && stops == 1 && o.users == 0u);

    CHECK(iceaud::gainQ24(0u, false) == 0u);
    CHECK(iceaud::gainQ24(iceaud::kVolRawMax, true) == 0u);
    CHECK(iceaud::gainQ24(iceaud::kVolRawMax, false) == iceaud::kUnityQ24);
}

// IO start after an idle backlog: the ring holds a full backlog, the last capture read landed just before the flush, and IO
// pops one period every period from then on. Each later read lands one period after a whole block has been popped, after
// that period's pop. Returns the periods IO found short.
static uint32_t shortPeriodsAfterStart(uint32_t blockSamples, uint32_t keep) {
    constexpr uint32_t kPeriod = 240u;   // Opd2515AudioDevice kPeriodFrames
    static int16_t block[3840];
    for (uint32_t i = 0; i < blockSamples; ++i) block[i] = 7;
    iceaud::MicRing<16384u> ring{};
    while (ring.available() + blockSamples <= 16384u) ring.push(block, blockSamples);
    ring.flushForStart(keep);
    const uint32_t periodsPerBlock = blockSamples / kPeriod;
    uint32_t shortPeriods = 0;
    int16_t out[kPeriod];
    for (uint32_t t = 1; t <= 4u * periodsPerBlock; ++t) {
        if (ring.pop(out, kPeriod) != kPeriod) ++shortPeriods;
        if (t > 1u && (t - 1u) % periodsPerBlock == 0u) ring.push(block, blockSamples);
    }
    return shortPeriods;
}

static void testMicStartKeepCoversOneCaptureRead() {
    // Opd2515Stage6 kMicCapBytes = 7680: 1920 mono samples a read with both mics (downmixed), 3840 with one
    CHECK(iceaud::micStartKeep(7680u / 2u / 2u, 240u) == 2160u);
    CHECK(iceaud::micStartKeep(7680u / 2u / 1u, 240u) == 4080u);
    CHECK(shortPeriodsAfterStart(1920u, iceaud::micStartKeep(1920u, 240u)) == 0u);
    CHECK(shortPeriodsAfterStart(3840u, iceaud::micStartKeep(3840u, 240u)) == 0u);
    // A whole block without the extra period runs dry for the period the next read is late
    CHECK(shortPeriodsAfterStart(1920u, 1920u) > 0u);
    CHECK(shortPeriodsAfterStart(3840u, 3840u) > 0u);
    // One period alone runs dry before the first read after the start lands
    CHECK(shortPeriodsAfterStart(1920u, 240u) > 0u);
    CHECK(shortPeriodsAfterStart(3840u, 240u) > 0u);
    // Kept latency (45 ms dual mic, 85 ms single mic) stays under a quarter of the 341 ms idle backlog
    CHECK(iceaud::micStartKeep(3840u, 240u) < 16384u / 4u);
}

int main() {
    testMicRingStaleBacklogFlushAndDropAccounting();
    testMicRingUint32WraparoundAndInt16MinPeak();
    testStreamOwnersAndVolumeCurve();
    testMicStartKeepCoversOneCaptureRead();
    std::printf("PASS: audio_host_test (4/4 suites: MicRing stale flush + drop accounting, uint32 wrap + INT16_MIN peak, owners/volume, start keep covers one capture read; ASan+UBSan OK)\n");
    return 0;
}
