// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Gate C real-source host test for the audio ring, volume and capture packet encoders.
// Covers MicRing per-session freshness on startIO(), explicit overflow drop accounting,
// uint32_t index wraparound, INT16_MIN peak safety, and volume/ownership invariants.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "../board/opd2515/package/Opd2515AudioVolume.h"
#include "../board/opd2515/package/qcom/ShengAudioReach.c"
#define le32 gpr_host_le32
#include "../board/opd2515/package/qcom/ShengGpr.c"
#undef le32

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

static void testMicRingIdleBacklogDropAccountingAndSessionStart() {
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
    CHECK(ring.peak == 3101u); // the ring stopped taking samples after chunk c=31: what it holds is the oldest backlog

    // A session start discards the whole backlog: all of it was captured before the start
    CHECK(ring.beginSession(1000u) == 16384u);
    CHECK(ring.flushed == 16384u);
    CHECK(ring.available() == 0u);
    CHECK(ring.peak == 0u); // session peak reset on fresh IO start

    // An empty ring pads cleanly with exact zeros
    int16_t out[240];
    std::memset(out, 0x5a, sizeof(out));
    CHECK(ring.pop(out, 240u) == 0u);
    for (uint32_t i = 0; i < 240u; ++i) {
        CHECK(out[i] == 0);
    }
}

static uint64_t samplesPerTick(uint64_t span) {
    return span;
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

    // A session start across the wraparound boundary empties the ring
    CHECK(ring.beginSession(100u) == 48u);
    CHECK(ring.rd == 0x00000010u);
    CHECK(ring.available() == 0u);

    // A read that ended at the start (one sample per tick) is dropped whole
    CHECK(ring.pushSince(src, 48u, 100u, samplesPerTick) == 0u);
    CHECK(ring.available() == 0u);
    // The next read of 48 samples ends at 116, so it started at 68: its first 32 samples predate 100
    CHECK(ring.pushSince(src, 48u, 116u, samplesPerTick) == 16u);
    CHECK(ring.flushed == 48u + 48u + 32u);
    int16_t dst[16];
    CHECK(ring.pop(dst, 16u) == 16u);
    for (uint32_t i = 0; i < 16u; ++i) {
        CHECK(dst[i] == static_cast<int16_t>(32u + i + 1u));
    }
    // The reads after it follow on from it and go in whole
    CHECK(ring.pushSince(src, 16u, 132u, samplesPerTick) == 16u);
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

// One sample per tick. Value of the sample captured at tick t, for a session starting at tick start: -1 for anything older
// than start - 500 (the previous session's tail and the idle backlog), else t - start + 1000.
static int16_t sampleAt(uint64_t t, uint64_t start) {
    return t + 500u < start ? static_cast<int16_t>(-1) : static_cast<int16_t>(t + 1000u - start);
}

struct SessionRun {
    uint32_t leadNonZero;   // non-zero samples in the silent lead
    uint32_t shortPeriods;  // periods after the lead that found the ring short
    uint32_t stale;         // samples from the previous session or the idle backlog
    uint32_t gaps;          // places where a sample of the session is missing
    int32_t firstAge;       // ticks the first sample was captured before the session start
};

// The previous session stopped at tick 48000 with the ring empty; the capture went on, a read of blockSamples ending every
// blockSamples ticks (read j covers [j * block, (j + 1) * block)) and its callback running lateEvery-th reads one period
// late (0: never). The new session starts at 72000 + offset, IO outputs lead frames of silence and then pops a period at
// the end of every period, as Opd2515AudioDevice::run() does.
static SessionRun runSession(uint32_t blockSamples, uint32_t offset, uint32_t lateEvery, uint32_t lead) {
    constexpr uint32_t kPeriod = 240u;   // Opd2515AudioDevice kPeriodFrames
    static iceaud::MicRing<16384u> ring;
    static int16_t block[3840];
    ring = {};
    const uint64_t start = 72000u + offset;
    SessionRun res = {0u, 0u, 0u, 0u, -1};
    uint64_t j = 48000u / blockSamples;
    auto landing = [&](uint64_t n) { return (n + 1u) * blockSamples + ((lateEvery && n % lateEvery == 0u) ? kPeriod : 0u); };
    auto pushReadsUntil = [&](uint64_t now) {
        while (landing(j) <= now) {
            for (uint32_t i = 0; i < blockSamples; ++i) block[i] = sampleAt(j * blockSamples + i, start);
            ring.pushSince(block, blockSamples, landing(j), samplesPerTick);
            ++j;
        }
    };
    pushReadsUntil(start);
    CHECK(ring.available() == 16384u);   // the idle backlog filled the ring
    ring.beginSession(start);
    int16_t out[kPeriod];
    int32_t prev = -1;
    for (uint32_t done = 0; done < 22000u; done += kPeriod) {
        pushReadsUntil(start + done + kPeriod);
        ring.dropPreSession();
        if (done < lead) {
            continue;   // run() writes zeros and pops nothing
        }
        if (ring.pop(out, kPeriod) != kPeriod) ++res.shortPeriods;
        for (uint32_t i = 0; i < kPeriod; ++i) {
            const int32_t v = out[i];
            if (v == -1) {
                ++res.stale;
            } else if (v >= 500) {
                if (prev < 0) res.firstAge = 1000 - v;
                else if (v != prev + 1) ++res.gaps;
                prev = v;
            }
        }
    }
    return res;
}

static void testSessionStartDeliversOnlyItsOwnSamples() {
    // Opd2515Stage6 kMicCapBytes = 7680: 1920 mono samples a read with both mics (downmixed), 3840 with one
    CHECK(iceaud::micStartLead(7680u / 2u / 2u, 240u) == 2160u);   // 45 ms
    CHECK(iceaud::micStartLead(7680u / 2u / 1u, 240u) == 4080u);   // 85 ms
    CHECK(iceaud::micStartLead(0u, 240u) == 240u);
    for (uint32_t blockSamples : {1920u, 3840u}) {
        const uint32_t lead = iceaud::micStartLead(blockSamples, 240u);
        for (uint32_t lateEvery : {0u, 1u, 2u, 3u}) {
            for (uint32_t offset = 0; offset < blockSamples; offset += 48u) {
                const SessionRun r = runSession(blockSamples, offset, lateEvery, lead);
                CHECK(r.stale == 0u);
                CHECK(r.gaps == 0u);
                CHECK(r.shortPeriods == 0u);
                // The first sample is the one captured at the start; a callback running late stamps its read late, which
                // lets through at most the period it is late
                CHECK(r.firstAge >= 0 && r.firstAge <= (lateEvery ? 240 : 0));
            }
        }
        // One period less lead runs dry when a read is late
        bool dry = false;
        for (uint32_t offset = 0; offset < blockSamples && !dry; offset += 48u) {
            dry = runSession(blockSamples, offset, 2u, lead - 240u).shortPeriods > 0u;
        }
        CHECK(dry);
    }
    // The lead stays under a quarter of the 341 ms ring
    CHECK(iceaud::micStartLead(3840u, 240u) < 16384u / 4u);
}

// The consumer's beginSession() lands between the producer's first look at the session start and its store of wr: the
// samples that push wrote from before the start are skipped by dropPreSession().
static iceaud::MicRing<1024u> gRaceRing;
static uint64_t startDuringPush(uint64_t span) {
    static bool started = false;
    if (!started) {
        started = true;
        gRaceRing.beginSession(1000u);
    }
    return span;
}

static void testPushRacingSessionStart() {
    CHECK(gRaceRing.beginSession(10u) == 0u);   // the previous session
    int16_t old[64];
    for (uint32_t i = 0; i < 64u; ++i) old[i] = -1;
    CHECK(gRaceRing.push(old, 64u) == 64u);
    int16_t rd[200];
    for (uint32_t i = 0; i < 200u; ++i) rd[i] = (i < 150u) ? static_cast<int16_t>(-1) : static_cast<int16_t>(i - 149u);
    // Read of 200 samples ending at 1050: under the previous start (10) all of it is new; under 1000 the first 150 are old
    CHECK(gRaceRing.pushSince(rd, 200u, 1050u, startDuringPush) == 200u);
    CHECK(gRaceRing.available() == 200u);   // beginSession() discarded the 64 before it, not this push
    CHECK(gRaceRing.dropPreSession() == 150u);
    CHECK(gRaceRing.dropPreSession() == 0u);   // applied once
    int16_t out[50];
    CHECK(gRaceRing.pop(out, 50u) == 50u);
    for (uint32_t i = 0; i < 50u; ++i) CHECK(out[i] == static_cast<int16_t>(i + 1u));
    CHECK(gRaceRing.flushed == 64u + 150u);
}

// Interleaved stereo counts are frames. Session boundaries, overflow and wrap use the mono ring's units.
static void testStereoRing() {
    iceaud::MicRing<8u> ring{};
    ring.wr = ring.rd = 0xfffffffdu;
    const int16_t stereo[16] = {10,12, -2,1, INT16_MIN,INT16_MIN, INT16_MAX,INT16_MAX, INT16_MIN,INT16_MAX, -3,0, -1,1, 2,3};
    CHECK(ring.beginSession(1000u) == 0u);
    CHECK(ring.pushSince<true>(stereo, 8u, 1006u, samplesPerTick) == 6u);
    CHECK(ring.flushed == 2u && ring.nonZero == 5u && ring.peak == 32768u);
    CHECK(ring.pushSince<true>(stereo, 8u, 1014u, samplesPerTick) == 2u);
    CHECK(ring.wr == 5u && ring.dropped == 6u && ring.pushed == 8u && ring.nonZero == 7u);
    const int16_t expected[8] = {INT16_MIN, INT16_MAX, -1, -2, 0, 2, 11, -1};
    int16_t out[8];
    CHECK(ring.pop(out, 8u) == 8u && !std::memcmp(out, expected, sizeof(out)));

    CHECK(ring.beginSession(10u) == 0u);
    CHECK(ring.push(expected, 4u) == 4u);
    bool moved = false;
    auto restart = [&](uint64_t span) {
        if (!moved) { moved = true; CHECK(ring.beginSession(100u) == 4u); }
        return span;
    };
    CHECK(ring.pushSince<true>(stereo, 8u, 103u, restart) == 8u);
    CHECK(moved && ring.dropPreSession() == 5u && ring.dropPreSession() == 0u);
    CHECK(ring.pop(out, 3u) == 3u && out[0] == -2 && out[1] == 0 && out[2] == 2);
    CHECK(ring.flushed == 11u);
}

// A 7680-byte stereo read supplies 1920 mono frames. A partial first read opens the session.
static void testStereoCapturePeriod() {
    constexpr uint32_t frames = 1920u, tail = 137u;
    iceaud::MicRing<2048u> ring{};
    int16_t stereo[2 * frames], out[frames];
    for (int i = 0; i < int(frames); ++i) {
        stereo[2 * i] = static_cast<int16_t>(i - 1000);
        stereo[2 * i + 1] = static_cast<int16_t>(i - 999);
    }
    CHECK(ring.beginSession(100u) == 0u);
    CHECK(ring.pushSince<true>(stereo, frames, 100u, samplesPerTick) == 0u);
    CHECK(ring.pushSince<true>(stereo, frames, 100u + tail, samplesPerTick) == tail);
    CHECK(ring.flushed == 2u * frames - tail && ring.pop(out, tail) == tail);
    for (uint32_t i = 0; i < tail; ++i) CHECK(out[i] == int(frames - tail + i) - 1000);
    CHECK(ring.pushSince<true>(stereo, frames, 101u + tail, samplesPerTick) == frames);
    CHECK(ring.pop(out, frames) == frames && !ring.available() && !ring.dropped);
    for (uint32_t i = 0; i < frames; ++i) CHECK(out[i] == int(i) - 1000);
}

// Stage6 has 56 bytes for ar_read and 76 for PRM. No encoder may write beyond its capacity.
static void testCapturePacketBounds() {
    auto check = [](uint32_t size, uint32_t limit, auto encode) {
        uint8_t full[GPR_MAX_PACKET], buf[GPR_MAX_PACKET];
        CHECK(size <= limit && limit < sizeof(buf) && encode(full, sizeof(full)) == size);
        for (uint32_t cap = 0; cap <= limit; ++cap) {
            std::memset(buf, 0xa5, sizeof(buf));
            const uint32_t n = encode(buf, cap);
            CHECK(n == (cap < size ? 0u : size));
            CHECK(!n || !std::memcmp(buf, full, n));
            for (uint32_t i = cap; i < sizeof(buf); ++i) CHECK(buf[i] == 0xa5);
        }
    };
    check(56u, 56u, [](uint8_t *p, uint32_t n) {
        return ar_read(p, n, 1u, 2u, 0x300000004ull, 5u, 7680u);
    });
    for (uint32_t hz : {0u, 48000u}) {
        check(60u, 76u, [=](uint8_t *p, uint32_t n) { return ar_prm_vote(p, n, 1u, 2u, 3u, hz != 0u); });
        check(hz ? 76u : 64u, 76u, [=](uint8_t *p, uint32_t n) { return ar_prm_clock(p, n, 1u, 2u, 3u, hz); });
        check(hz ? 76u : 64u, 76u, [=](uint8_t *p, uint32_t n) { return ar_prm_clock_attr(p, n, 1u, 2u, 3u, hz, 4u); });
    }
}

int main() {
    testMicRingIdleBacklogDropAccountingAndSessionStart();
    testMicRingUint32WraparoundAndInt16MinPeak();
    testStreamOwnersAndVolumeCurve();
    testSessionStartDeliversOnlyItsOwnSamples();
    testPushRacingSessionStart();
    testStereoRing();
    testStereoCapturePeriod();
    testCapturePacketBounds();
    std::printf("PASS: audio_host_test (8/8 suites: MicRing idle backlog + drop accounting, uint32 wrap + INT16_MIN peak, owners/volume, session start delivers only its own samples, push racing the start, stereo, capture period + packet bounds; ASan+UBSan OK)\n");
    return 0;
}
