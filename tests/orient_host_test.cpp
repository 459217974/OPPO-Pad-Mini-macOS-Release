// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac-host ASan+UBSan unit test suite for Opd2515OrientProto.h
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

#include "Opd2515OrientProto.h"

using namespace opd2515_orient;

static int gFails = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        gFails++; \
    } \
} while (0)

static void testSmmuGuard() {
    const uint32_t forbidden[] = { 0, 3, 7, 8, 78, 79, 80, 127 };
    for (uint32_t b : forbidden) {
        CHECK(isForbiddenSmmuBank(b), "forbidden CB must be blocked");
    }
    for (uint32_t b = 9; b <= 77; ++b) {
        CHECK(!isForbiddenSmmuBank(b), "CB9..77 must be allowed");
    }
    CHECK(!isValidFastRpcSmrStart(0, 128), "SMR 0 blocked");
    CHECK(!isValidFastRpcSmrStart(13, 128), "SMR 13 blocked");
    CHECK(isValidFastRpcSmrStart(14, 128), "SMR 14 allowed");
    CHECK(!isValidFastRpcSmrStart(127, 128), "SMR 127 out of pair bounds");
}

static void testPathMappingAndArchive() {
    char vpath[128];
    bool isDir = false;

    CHECK(!mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/../etc/passwd", vpath, sizeof(vpath), &isDir),
          "traversal must be rejected");
    CHECK(mapDspPathToVirtual(nullptr, "/vendor/etc/sensors/sns_reg_config", vpath, sizeof(vpath), &isDir),
          "sns_reg_config maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/sns_reg.conf") == 0, "sns_reg.conf exact");

    CHECK(mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/sensors/registry/registry/icm456xx_0_platform.config",
                              vpath, sizeof(vpath), &isDir), "registry file maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/registry/icm456xx_0_platform.config") == 0, "registry path exact");

    CHECK(mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/sensors/registry/sns_reg_version",
                              vpath, sizeof(vpath), &isDir), "regroot file maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/regroot/sns_reg_version") == 0, "regroot path exact");

    CHECK(mapDspPathToVirtual(nullptr, "/sys/devices/soc0/soc_id", vpath, sizeof(vpath), &isDir), "soc_id maps");
    CHECK(!isDir && std::strcmp(vpath, "socinfo/soc_id") == 0, "socinfo path exact");

    CHECK(mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/sensors/registry/registry/", vpath, sizeof(vpath), &isDir),
          "registry dir maps");
    CHECK(isDir, "registry dir marked isDir");

    // If local packed archive exists, verify live binary lookup against real OPD2515 archive
    std::ifstream ifs("inputs/sensors-registry/sensors_registry.bin", std::ios::binary);
    if (ifs.good()) {
        std::vector<uint8_t> blob((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        const uint8_t *data = nullptr;
        uint32_t sz = 0;
        CHECK(lookupSensorRegFile(blob.data(), blob.size(), "sensors/sns_reg.conf", &data, &sz) && sz > 100,
              "archive contains sns_reg.conf");
        CHECK(lookupSensorRegFile(blob.data(), blob.size(), "sensors/regroot/sns_reg_version", &data, &sz) && sz == 9,
              "archive contains sns_reg_version");
        CHECK(lookupSensorRegFile(blob.data(), blob.size(), "sensors/registry/icm456xx_0_platform.orient", &data, &sz) && sz > 50,
              "archive contains icm456xx_0_platform.orient");
        CHECK(lookupSensorRegFile(blob.data(), blob.size(), "sensors/registry/sns_device_orient_platform.config", &data, &sz) && sz > 50,
              "archive contains sns_device_orient_platform.config");
        CHECK(lookupSensorRegFile(blob.data(), blob.size(), "socinfo/soc_id", &data, &sz) && sz == 4 &&
              std::memcmp(data, "727\n", 4) == 0, "archive contains soc_id=727");
        CHECK(!lookupSensorRegFile(blob.data(), blob.size(), "sensors/registry/does_not_exist", &data, &sz),
              "missing file returns false");
    }
}

static void testFastRpcEncDec() {
    uint32_t a = 0x12345678u;
    const char *s = "apps_std";
    const void *ptrs[3] = { &a, nullptr, s };
    uint32_t sizes[3]   = { 4u, 0u, 9u };
    uint8_t buf[128];
    uint32_t encLen = frpcEnc(buf, sizeof(buf), ptrs, sizes, 3u);
    CHECK(encLen > 20u, "frpcEnc non-zero");

    const uint8_t *outP[8] = {};
    uint32_t outS[8] = {};
    uint32_t got = frpcDec(buf, encLen, 3u, outP, outS);
    CHECK(got == 3u, "frpcDec got 3 buffers");
    CHECK(outS[0] == 4u && rdLe32(outP[0]) == 0x12345678u, "buf0 round-trip");
    CHECK(outS[1] == 0u, "buf1 zero-len round-trip");
    CHECK(outS[2] == 9u && std::strcmp(reinterpret_cast<const char *>(outP[2]), "apps_std") == 0, "buf2 round-trip");
}

static void testQrtrAndServloc() {
    uint8_t rtx[52];
    CHECK(buildQrtrResumeTx(5u, 0x1au, 0x42d1u, rtx) == 52u, "RESUME_TX 52B");
    QrtrHdr h = {};
    CHECK(decodeQrtrHdr(rtx, sizeof(rtx), h), "decode RESUME_TX hdr");
    CHECK(h.type == kQrtrTypeResume && h.srcNode == 1u && h.srcPort == 0x42d1u &&
          h.dstNode == 5u && h.dstPort == 0x1au && h.size == 20u, "RESUME_TX fields");
    CHECK(rdLe32(rtx + 32) == kQrtrTypeResume && rdLe32(rtx + 36) == 1u && rdLe32(rtx + 40) == 0x42d1u,
          "RESUME_TX ctrl matches stock OPD2515");

    uint8_t resp[256];
    uint32_t n = buildServlocDomainListResp(0x1234u, 0u, resp, sizeof(resp));
    CHECK(n > 60u, "SERVLOC resp built");
    CHECK(resp[0] == kQmiFlagResp && rdLe16(resp + 1) == 0x1234u && rdLe16(resp + 3) == kServlocGetDomainList,
          "SERVLOC QMI header");
    bool foundSensorPd = false;
    for (uint32_t i = 0; i + 18u <= n; ++i) {
        if (std::memcmp(resp + i, "msm/adsp/sensor_pd", 18) == 0) {
            foundSensorPd = true;
            break;
        }
    }
    CHECK(foundSensorPd, "SERVLOC lists msm/adsp/sensor_pd");
}

static void testSnsQmiAndProtobuf() {
    // IEEE-754 integer helpers
    CHECK(floatBitsFromUint(10u) == 0x41200000u, "10.0f bits");
    CHECK(floatBitsFromUint(5u)  == 0x40a00000u, "5.0f bits");
    CHECK(floatBitsToMilli(0x411ce80au) >= 9800 && floatBitsToMilli(0x411ce80au) <= 9810, "9.80665f -> ~9807");
    CHECK(floatBitsToMilli(0xc11ce80au) <= -9800 && floatBitsToMilli(0xc11ce80au) >= -9810, "-9.80665f -> ~-9807");
    CHECK(floatBitsToMilli(0x3f800000u) == 1000, "1.0f -> 1000");
    CHECK(floatBitsToMilli(0x40800000u) == 4000, "4.0f -> 4000");
    CHECK(floatBitsToMilli(0x7fc00000u) == 0, "NaN safe -> 0");

    // Request builders
    uint8_t qmi[200];
    uint32_t n1 = buildSnsSuidQuery(7u, "accel", qmi, sizeof(qmi));
    CHECK(n1 > 40u && qmi[0] == kQmiFlagReq && rdLe16(qmi + 3) == kSnsMsgControl, "SUID query valid");
    uint32_t n2 = buildSnsStreamReq(8u, 0x1122334455667788ULL, 0x99aabbccddeeff00ULL, 10u, qmi, sizeof(qmi));
    CHECK(n2 > 40u && rdLe16(qmi + 1) == 8u, "Stream req valid");
    uint32_t n3 = buildSnsOnChangeReq(9u, 1u, 2u, qmi, sizeof(qmi));
    CHECK(n3 > 35u, "OnChange req valid");
    uint32_t n4 = buildSnsDisableReq(10u, 1u, 2u, qmi, sizeof(qmi));
    CHECK(n4 > 35u, "Disable req valid");

    // Synthetic QMI IND (0x0022 LARGE) carrying a packed measurement (ax=0.35, ay=0.02, az=9.84)
    uint8_t measPay[32];
    uint32_t mp = 0;
    measPay[mp++] = 0x0au; measPay[mp++] = 12u; // f1 packed 3 floats
    wrLe32(measPay + mp, 0x3eb33333u); mp += 4; // 0.35f
    wrLe32(measPay + mp, 0x3ca3d70au); mp += 4; // 0.02f
    wrLe32(measPay + mp, 0x411d70a4u); mp += 4; // 9.84f
    measPay[mp++] = 0x10u; measPay[mp++] = 3u;  // f2 accuracy=3

    uint8_t evBuf[64];
    uint32_t ep = 0;
    evBuf[ep++] = 0x0du; wrLe32(evBuf + ep, kSnsEventMeasurement); ep += 4;
    evBuf[ep++] = 0x11u; wrLe64(evBuf + ep, 123456789ULL); ep += 8;
    evBuf[ep++] = 0x1au; evBuf[ep++] = (uint8_t)mp;
    memcpy(evBuf + ep, measPay, mp); ep += mp;

    uint8_t pb[128];
    uint32_t pp = 0;
    pb[pp++] = 0x0au; pb[pp++] = 18u;
    pb[pp++] = 0x09u; wrLe64(pb + pp, 0xdeadbeef12345678ULL); pp += 8;
    pb[pp++] = 0x11u; wrLe64(pb + pp, 0xcafebabe87654321ULL); pp += 8;
    pb[pp++] = 0x12u; pb[pp++] = (uint8_t)ep;
    memcpy(pb + pp, evBuf, ep); pp += ep;

    uint8_t ind[200];
    uint32_t ip = 0;
    ind[ip++] = kQmiFlagInd;
    wrLe16(ind + ip, 42u); ip += 2;
    wrLe16(ind + ip, kSnsMsgIndLarge); ip += 2;
    wrLe16(ind + ip, (uint16_t)(11u + 5u + pp)); ip += 2;
    // TLV 0x01 client_id
    ind[ip++] = 0x01u; wrLe16(ind + ip, 8u); ip += 2; wrLe64(ind + ip, 1ULL); ip += 8;
    // TLV 0x02 pb
    ind[ip++] = 0x02u; wrLe16(ind + ip, (uint16_t)(2u + pp)); ip += 2;
    wrLe16(ind + ip, (uint16_t)pp); ip += 2;
    memcpy(ind + ip, pb, pp); ip += pp;

    uint64_t lo = 0, hi = 0;
    SnsIndEvent evs[4];
    uint32_t nEv = parseSnsQmiIndication(ind, ip, &lo, &hi, evs, 4u);
    CHECK(nEv == 1u, "parsed 1 measurement event");
    CHECK(lo == 0xdeadbeef12345678ULL && hi == 0xcafebabe87654321ULL, "SUID matched");
    CHECK(evs[0].isMeas && evs[0].meas.count == 3u && evs[0].meas.accuracy == 3u, "3 floats + acc=3");
    CHECK(evs[0].meas.milli[0] >= 340 && evs[0].meas.milli[0] <= 360, "ax ~ 0.35");
    CHECK(evs[0].meas.milli[1] >= 15 && evs[0].meas.milli[1] <= 25, "ay ~ 0.02");
    CHECK(evs[0].meas.milli[2] >= 9830 && evs[0].meas.milli[2] <= 9850, "az ~ 9.84");
}

static void testOrientDebounceStateMachine() {
    OrientFilterState st;
    orientFilterInit(st);

    // 1. Flat on table -> never commits an orientation
    for (uint64_t t = 0; t <= 1000; t += 100) {
        CHECK(!orientFilterUpdateAccel(st, 350, 20, 9840, t), "flat holds");
    }
    CHECK(st.currentOrient == -1 && st.rejectedFlat > 0, "flat deadzone rejected");

    // 2. Portrait upright (+Y = 9807) -> commits 0 after >= 350ms dwell
    bool changed = false;
    for (uint64_t t = 1100; t <= 1600; t += 100) {
        if (orientFilterUpdateAccel(st, 0, 9807, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 0 && st.seq == 1u, "portrait 0 committed");

    // 3. 45-degree diagonal wiggle (35 deg to 55 deg) -> MUST NOT oscillate!
    for (int i = 0; i < 20; ++i) {
        uint64_t t = 2000 + (uint64_t)i * 100;
        // Alternate ~40 deg (x=6300, y=7500) and ~50 deg (x=7500, y=6300)
        int32_t ax = (i & 1) ? 7500 : 6300;
        int32_t ay = (i & 1) ? 6300 : 7500;
        CHECK(!orientFilterUpdateAccel(st, ax, ay, 0, t), "45 deg diagonal hysteresis blocks flip");
    }
    CHECK(st.currentOrient == 0 && st.seq == 1u, "still portrait after diagonal wiggle");

    // Default OPD2515 hardware config bridges Android CCW sensor frame to macOS CW CGDisplayRotation.
    CHECK(st.cfg.swapLr == 1u, "OPD2515 default swapLr=1 (Android CCW <-> macOS CW)");

    // 4. Clean 90 deg CCW rotation (+X = +9807, physical right edge up) -> commits macOS 270 deg (q=3)
    changed = false;
    for (uint64_t t = 5000; t <= 5800; t += 100) {
        if (orientFilterUpdateAccel(st, 9807, 0, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 3 && st.seq == 2u, "landscape +X -> macOS 270 committed");

    // 5. Lay flat on desk -> MUST KEEP 270 deg (no snap back to portrait!)
    for (uint64_t t = 6000; t <= 7000; t += 100) {
        CHECK(!orientFilterUpdateAccel(st, 100, 100, 9800, t), "flat keeps 270 deg");
    }
    CHECK(st.currentOrient == 3 && st.seq == 2u, "flat preserved 270 deg");

    // 6. Violent shake (18000 mm/s^2) / freefall (1000 mm/s^2) -> MUST NOT flip
    for (uint64_t t = 7100; t <= 7600; t += 100) {
        CHECK(!orientFilterUpdateAccel(st, 0, -18000, 0, t), "shake rejected");
    }
    for (uint64_t t = 7700; t <= 8200; t += 100) {
        CHECK(!orientFilterUpdateAccel(st, 0, -1000, 0, t), "freefall rejected");
    }
    CHECK(st.currentOrient == 3 && st.rejectedShake > 0, "shake/freefall ignored");

    // 7. 180 deg (-Y = -9807) and 90 deg CW (-X = -9807, physical left edge up -> macOS 90 deg q=1)
    changed = false;
    for (uint64_t t = 9000; t <= 10000; t += 100) {
        if (orientFilterUpdateAccel(st, 0, -9807, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 2, "180 deg committed");

    changed = false;
    for (uint64_t t = 11000; t <= 12000; t += 100) {
        if (orientFilterUpdateAccel(st, -9807, 0, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 1, "landscape -X -> macOS 90 committed");

    // 8. device_orient 0-based QSH mapping with OPD2515 default swapLr=1 (Android CCW -> macOS CW)
    CHECK(mapDeviceOrientMilli(0, false, st.cfg.swapLr) == 0, "DO 0 -> macOS 0 deg");
    CHECK(mapDeviceOrientMilli(1000, false, st.cfg.swapLr) == 3, "DO 1 (90 CCW) -> macOS 270 deg");
    CHECK(mapDeviceOrientMilli(2000, false, st.cfg.swapLr) == 2, "DO 2 (180) -> macOS 180 deg");
    CHECK(mapDeviceOrientMilli(3000, false, st.cfg.swapLr) == 1, "DO 3 (90 CW) -> macOS 90 deg");
    CHECK(mapDeviceOrientMilli(4000, false, st.cfg.swapLr) == -1, "DO 4 = UNKNOWN/FLAT -> -1");
    // Explicit swapLr=0 identity mode
    CHECK(mapDeviceOrientMilli(1000, false, 0) == 1, "swapLr=0 identity 1 -> 1");
    CHECK(mapDeviceOrientMilli(3000, false, 0) == 3, "swapLr=0 identity 3 -> 3");
    // Legacy 1-based compatibility
    CHECK(mapDeviceOrientMilli(0, true, 0) == -1, "legacy 1-based 0 = unknown");
    CHECK(mapDeviceOrientMilli(1000, true, 0) == 0, "legacy 1-based 1 = 0 deg");
    CHECK(mapDeviceOrientMilli(2000, true, 0) == 1, "legacy 1-based 2 = 90 deg");
    CHECK(mapDeviceOrientMilli(3000, true, 0) == 2, "legacy 1-based 3 = 180 deg");
    CHECK(mapDeviceOrientMilli(4000, true, 0) == 3, "legacy 1-based 4 = 270 deg");
    CHECK(mapDeviceOrientMilli(2000, true, 1) == 3, "swapLr flips 90 <-> 270");
}

static void testWiseRgbLux() {
    // tcs3720 sample: CCT 4750 K, R/G/B/C counts, lux 350 at index 9, flag at index 15.
    const uint32_t vals[16] = {4750u, 25298u, 14179u, 9036u, 44976u, 0u, 0u, 0u, 0u, 350u,
                               0u, 2u, 0u, 0u, 8u, 131072u};
    uint8_t pay[80];
    uint32_t n = 0;
    pay[n++] = 0x0au; pay[n++] = 64u;
    for (uint32_t v : vals) { wrLe32(pay + n, floatBitsFromUint(v)); n += 4u; }
    SnsParsedMeas m;
    parseSnsMeasPayload(pay, n, m);
    CHECK(m.count == 16u, "wise_rgb keeps all 16 values");
    int32_t mlux = -1;
    CHECK(wiseRgbMilliLux(m, &mlux) && mlux == 350000, "lux comes from index 9, not CCT");

    pay[1] = 12u;
    parseSnsMeasPayload(pay, 14u, m);
    mlux = -1;
    CHECK(!wiseRgbMilliLux(m, &mlux) && mlux == -1, "short event has no lux");
}

static void testAutoOrientFailover() {
    // 1. Auto mode + device_orient subscribed but NEVER emitted a valid 0..3 event -> accel takes over immediately!
    CHECK(shouldPublishAccelOrient(0u, true, false, -1, 0ULL, 1, 1000ULL, 0ULL),
          "auto mode fails over to accel when device_orient never emitted valid orient");
    // 2. Auto mode + device_orient inactive -> accel allowed immediately
    CHECK(shouldPublishAccelOrient(0u, false, false, -1, 0ULL, 0, 1000ULL, 0ULL),
          "auto mode uses accel when device_orient inactive");
    // 3. Stationary on-change device_orient (last emitted 0 at t=1000, quiet for 10s), then user rotates to 1 at t=11000:
    //    must NOT immediately override device_orient just because the tablet was stationary >2s!
    CHECK(!shouldPublishAccelOrient(0u, true, true, 0, 1000ULL, 1, 11000ULL, 0ULL),
          "on-change device_orient idle time does not trigger immediate accel override");
    CHECK(!shouldPublishAccelOrient(0u, true, true, 0, 1000ULL, 1, 11000ULL, 1999ULL),
          "auto mode lets device_orient respond during 2s failover window");
    // 4. If device_orient stays silent >= 2s after accel commit, accel fails over 0 -> 1!
    CHECK(shouldPublishAccelOrient(0u, true, true, 0, 1000ULL, 1, 11000ULL, 2000ULL),
          "auto mode fails over to accel 0 -> 1 when device_orient misses rotation for 2s");
    // 5. Once pubOrient=1, same accelOrient=1 does not re-publish; rotating BACK 1 -> 0 MUST recover!
    CHECK(!shouldPublishAccelOrient(0u, true, true, 1, 1000ULL, 1, 11000ULL, 2100ULL),
          "no duplicate publish when accelOrient already equals pubOrient");
    CHECK(!shouldPublishAccelOrient(0u, true, true, 1, 1000ULL, 0, 15000ULL, 1500ULL),
          "rotating back 1 -> 0 waits full failover window before accel takeover");
    CHECK(shouldPublishAccelOrient(0u, true, true, 1, 1000ULL, 0, 15000ULL, 2000ULL),
          "rotating back 1 -> 0 recovers cleanly when compared against pubOrient");
    // 6. If device_orient emitted a newer valid event at/after accelCommitMs, old accel never reverts it
    CHECK(!shouldPublishAccelOrient(0u, true, true, 2, 16000ULL, 0, 15000ULL, 5000ULL),
          "older accel commit never overrides newer device_orient verdict");
    // 7. Explicit mode overrides (1 = do-only, 2 = accel-only) + invalid accel bounds
    CHECK(!shouldPublishAccelOrient(1u, false, false, -1, 0ULL, 1, 1000ULL, 9000ULL),
          "do-only mode never publishes accel");
    CHECK(shouldPublishAccelOrient(2u, true, true, 0, 5000ULL, 1, 5000ULL, 0ULL),
          "accel-only mode immediately publishes when accelOrient != pubOrient");
    CHECK(!shouldPublishAccelOrient(2u, true, true, 1, 5000ULL, 1, 5000ULL, 0ULL),
          "accel-only mode skips duplicate publish when accelOrient == pubOrient");
    CHECK(!shouldPublishAccelOrient(2u, false, false, -1, 0ULL, -1, 5000ULL, 0ULL),
          "invalid accel orient rejected");
    // 8. A direction that accel does not show now has been held for 0 ms.
    CHECK(!shouldPublishAccelOrient(0u, true, true, 0, 1000ULL, 1, 11000ULL, 0ULL),
          "auto mode does not publish a direction the tablet has left");
}

// The filter and the arbitration together, fed at 10 Hz like handleSnsQmiData.
struct OrientSim {
    OrientFilterState f;
    int32_t  pub = 0;
    uint64_t devMs = 0ULL, commitMs = 0ULL, t = 1000ULL, publishedMs = 0ULL;
    OrientSim() { orientFilterInit(f); }
    void feed(int32_t x, int32_t y, int32_t z, uint32_t ms) {
        for (uint32_t k = 0u; k < ms / 100u; ++k) {
            t += 100ULL;
            if (orientFilterUpdateAccel(f, x, y, z, t)) commitMs = t;
            if (shouldPublishAccelOrient(0u, true, true, pub, devMs, f.currentOrient, commitMs, orientFilterHeldMs(f, t))) {
                pub = f.currentOrient;
                publishedMs = t;
            }
        }
    }
    void devOrient(int32_t q) { pub = q; devMs = t; }
    void screenOff(uint64_t ms) { t += ms; orientFilterResume(f); }
};

static void testAutoOrientHeldDirection() {
    const int32_t g = 9807;
    {   // Turned on its side and kept there, device_orient silent: accel takes over 2 s after its commit.
        OrientSim s;
        s.feed(0, g, 0, 3000u); s.devOrient(0);
        s.feed(g, 0, 0, 4000u);
        CHECK(s.pub == 3 && s.publishedMs == s.commitMs + 2000ULL, "a held direction is published after 2 s");
    }
    {   // On its side for 0.9 s, then flat: the picture stays. Picked up on its side again, the 2 s start anew.
        OrientSim s;
        s.feed(0, g, 0, 3000u); s.devOrient(0);
        s.feed(g, 0, 0, 900u);
        CHECK(s.f.currentOrient == 3, "accel committed the side direction");
        s.feed(0, 0, g, 10000u);
        CHECK(s.pub == 0, "a tablet laid flat keeps its picture");
        const uint64_t up = s.t;
        s.feed(g, 0, 0, 1500u);
        CHECK(s.pub == 0, "the time before the tablet lay flat does not count");
        s.feed(g, 0, 0, 1500u);
        CHECK(s.pub == 3 && s.publishedMs >= up + 2000ULL, "a direction held again is published");
    }
    {   // On its side, then between two directions.
        OrientSim s;
        s.feed(0, g, 0, 3000u); s.devOrient(0);
        s.feed(g, 0, 0, 900u);
        s.feed(6300, 7500, 0, 10000u);
        CHECK(s.f.currentOrient == 3 && s.pub == 0, "the angle between two directions does not count as held");
    }
    {   // On its side, screen off for 600 s, screen on while flat.
        OrientSim s;
        s.feed(0, g, 0, 3000u); s.devOrient(0);
        s.feed(g, 0, 0, 900u);
        s.screenOff(600000ULL);
        s.feed(0, 0, g, 10000u);
        CHECK(s.pub == 0, "a wake while flat does not bring back the direction from before the pause");
    }
    {   // On its side, screen off, screen on while still on its side: device_orient gets the full 2 s, then accel follows.
        OrientSim s;
        s.feed(0, g, 0, 3000u); s.devOrient(0);
        s.feed(g, 0, 0, 900u);
        s.screenOff(600000ULL);
        const uint64_t on = s.t;
        s.feed(g, 0, 0, 4000u);
        CHECK(s.pub == 3 && s.publishedMs == on + 2100ULL, "the time before the pause does not count");
    }
    {   // device_orient's answer after the resume wins over the direction committed before the pause.
        OrientSim s;
        s.feed(0, g, 0, 3000u); s.devOrient(0);
        s.feed(g, 0, 0, 900u);
        s.screenOff(600000ULL);
        s.feed(g, 0, 0, 100u); s.devOrient(0);
        s.feed(g, 0, 0, 5000u);
        CHECK(s.pub == 0, "device_orient's answer after the resume wins");
        // Flat and back does not make the overruled direction new.
        s.feed(0, 0, g, 1000u);
        s.feed(g, 0, 0, 5000u);
        CHECK(s.pub == 0, "a direction that device_orient overruled stays overruled");
    }
}

static void testMultiDisplayOrientationSync() {
    // 1. Built-in display selection MUST ignore CGMainDisplayID() when an external DP monitor
    //    becomes Main Display (live QA Config 1: DELL D2421H at Origin=(0,0) = Main, BOE OLED secondary)
    //    or when Built-in is a mirror slave ("Optimize for External Display").
    {
        const OnlineDisplayInfo extIsMain[2] = {
            // displayId, isBuiltin, isMain, isInMirrorSet, mirrorsDisplayId, rotDeg, nativeW, nativeH
            { 2u, false, true,  false, 0u, 0u,   1920u, 1080u }, // DELL D2421H (Main!)
            { 1u, true,  false, false, 0u, 270u, 1680u, 2520u }, // Built-in BOE OLED
        };
        CHECK(selectBuiltinDisplayId(extIsMain, 2u, 2u) == 1u,
              "selects builtin display even when external DP is Main");

        const OnlineDisplayInfo mirrorExtMaster[2] = {
            { 2u, false, true,  true, 0u, 0u,   1920u, 1080u }, // External mirror master
            { 1u, true,  false, true, 2u, 270u, 1680u, 2520u }, // Built-in mirror slave
        };
        CHECK(selectBuiltinDisplayId(mirrorExtMaster, 2u, 2u) == 1u,
              "selects builtin display when builtin mirrors external");

        // Fallback when isBuiltin is unavailable: match OPD2515 native 1680x2520 geometry
        const OnlineDisplayInfo geomFallback[2] = {
            { 2u, false, true,  false, 0u, 0u,   1920u, 1080u },
            { 3u, false, false, false, 0u, 270u, 1680u, 2520u },
        };
        CHECK(selectBuiltinDisplayId(geomFallback, 2u, 2u) == 3u,
              "falls back to 1680x2520 native panel geometry");

        // Defensive: even if macOS reports isBuiltin=true on both NativeLegacyDisplay instances,
        // native 1680x2520 geometry STILL picks the tablet OLED and marks DELL 1920x1080 as external!
        const OnlineDisplayInfo bothFlaggedBuiltin[2] = {
            { 2u, true, true,  true, 0u, 270u, 1920u, 1080u }, // DELL D2421H mistakenly flagged builtin
            { 1u, true, false, true, 2u, 270u, 1680u, 2520u }, // Built-in BOE OLED
        };
        const uint32_t pickedBoth = selectBuiltinDisplayId(bothFlaggedBuiltin, 2u, 2u);
        CHECK(pickedBoth == 1u, "geometry tiebreaker beats duplicate isBuiltin flag");
        CHECK(isExternalOnlineDisplay(bothFlaggedBuiltin[0], pickedBoth), "DELL treated as external by ID");
        CHECK(!isExternalOnlineDisplay(bothFlaggedBuiltin[1], pickedBoth), "OLED not external");
        const ExternalRotationPlan healBoth = planExternalDisplayPostRotation(270u, bothFlaggedBuiltin[0], 0u, pickedBoth);
        CHECK(healBoth.shouldApply && healBoth.targetDeg == 0u,
              "heals external display even if macOS flagged it isBuiltin=true");

        // At 2.5x the active mode renders 1344x2016 pixels. The panel is still known by its other modes, also when the
        // external main display is flagged builtin and listed first.
        const DisplayPixelSize panelModes[] = {
            { 2016u, 1344u }, { 2520u, 1680u }, { 3360u, 2240u }, { 1008u, 672u },
        };
        const DisplayPixelSize dellModes[] = { { 1920u, 1080u }, { 1600u, 900u }, { 1280u, 720u } };
        OnlineDisplayInfo scaled[2] = {
            { 2u, true, true,  false, 0u, 0u,   0u, 0u },
            { 1u, true, false, false, 0u, 270u, 0u, 0u },
        };
        resolveNativeDisplayDims(dellModes, 3u, 1920u, 1080u, 0u, &scaled[0].nativeWidth, &scaled[0].nativeHeight);
        resolveNativeDisplayDims(panelModes, 4u, 2016u, 1344u, 270u, &scaled[1].nativeWidth, &scaled[1].nativeHeight);
        CHECK(scaled[0].nativeWidth == 1920u && scaled[0].nativeHeight == 1080u, "external keeps its active size");
        CHECK(scaled[1].nativeWidth == 1680u && scaled[1].nativeHeight == 2520u, "2.5x panel reports its own size");
        CHECK(selectBuiltinDisplayId(scaled, 2u, 2u) == 1u, "2.5x panel selected over an external flagged builtin");

        uint32_t bareW = 0u, bareH = 0u;
        resolveNativeDisplayDims(nullptr, 0u, 2016u, 1344u, 90u, &bareW, &bareH);
        CHECK(bareW == 1344u && bareH == 2016u, "without a mode list the active size is used");

        // Standalone single built-in display
        const OnlineDisplayInfo standalone[1] = {
            { 1u, true, true, false, 0u, 270u, 1680u, 2520u },
        };
        CHECK(selectBuiltinDisplayId(standalone, 1u, 1u) == 1u,
              "standalone builtin display preserved");
    }

    // 2. Un-rotating active display dimensions back to physical panel space across all 4 angles
    {
        uint32_t nw = 0u, nh = 0u;
        // DELL D2421H (1920x1080 physical) reported as 1080x1920 when rotated 90/270
        unrotateDisplayDims(1920u, 1080u, 0u,   &nw, &nh);
        CHECK(nw == 1920u && nh == 1080u, "unrotate 0 deg landscape");
        unrotateDisplayDims(1080u, 1920u, 90u,  &nw, &nh);
        CHECK(nw == 1920u && nh == 1080u, "unrotate 90 deg landscape -> 1920x1080");
        unrotateDisplayDims(1920u, 1080u, 180u, &nw, &nh);
        CHECK(nw == 1920u && nh == 1080u, "unrotate 180 deg landscape");
        unrotateDisplayDims(1080u, 1920u, 270u, &nw, &nh);
        CHECK(nw == 1920u && nh == 1080u, "unrotate 270 deg landscape -> 1920x1080");

        // Built-in BOE OLED (1680x2520 physical) reported as 2520x1680 at 270 deg
        unrotateDisplayDims(2520u, 1680u, 270u, &nw, &nh);
        CHECK(nw == 1680u && nh == 2520u, "unrotate 270 deg portrait panel -> 1680x2520");
    }

    // 3. All 4 tablet angles (0/90/180/270): Extended mode + Mirror mode external DELL 1920x1080
    //    External standing 16:9 monitor MUST stay upright (0 deg), NEVER inherit 90/180/270 from tablet!
    const uint32_t kAngles[4] = { 0u, 90u, 180u, 270u };
    for (uint32_t deg : kAngles) {
        // 3a. Extended mode: external monitor at 0 deg -> no change needed at any tablet angle
        const OnlineDisplayInfo extUpright = { 2u, false, false, false, 0u, 0u, 1920u, 1080u };
        const ExternalRotationPlan extExt = planExternalDisplayPostRotation(deg, extUpright, 0u);
        CHECK(!extExt.shouldApply && extExt.targetDeg == 0u,
              "extended upright external stays untouched for all 4 tablet angles");

        // 3b. Extended mode with user-configured vertical pivot monitor (90 deg): untouched if not mutated
        const OnlineDisplayInfo extPivot = { 2u, false, false, false, 0u, 90u, 1920u, 1080u };
        const ExternalRotationPlan pivotPlan = planExternalDisplayPostRotation(deg, extPivot, 90u);
        CHECK(!pivotPlan.shouldApply && pivotPlan.targetDeg == 90u,
              "extended intentional pivot monitor preserved across all 4 tablet angles");

        // 3c. Mirror mode: SkyLight propagates tablet's rotation onto external monitor (0 -> deg)
        //     -> MUST immediately restore external monitor back to 0 deg!
        const OnlineDisplayInfo extProp = { 2u, false, false, true, 1u, deg, 1920u, 1080u };
        const ExternalRotationPlan propPlan = planExternalDisplayPostRotation(deg, extProp, 0u);
        if (deg == 0u) {
            CHECK(!propPlan.shouldApply && propPlan.targetDeg == 0u,
                  "mirror 0 deg needs no restore");
        } else {
            CHECK(propPlan.shouldApply && propPlan.targetDeg == 0u,
                  "mirror propagation restores external monitor to upright 0 deg");
        }

        // 3d. Mirror mode hot-plug / initial drift: landscape external monitor starts already
        //     corrupted at tablet's non-zero rotation (90/180/270) -> MUST heal to 0 deg!
        const ExternalRotationPlan hotplugHeal = planExternalDisplayPostRotation(deg, extProp, deg);
        if (deg == 0u) {
            CHECK(!hotplugHeal.shouldApply, "mirror hotplug 0 deg already upright");
        } else {
            CHECK(hotplugHeal.shouldApply && hotplugHeal.targetDeg == 0u,
                  "mirror hotplug heals corrupted non-zero rotation on landscape external to 0 deg");
        }

        // 3e. Built-in display is NEVER touched by external post-rotation guard
        const OnlineDisplayInfo builtinInfo = { 1u, true, true, true, 0u, deg, 1680u, 2520u };
        const ExternalRotationPlan builtinPlan = planExternalDisplayPostRotation(deg, builtinInfo, 0u);
        CHECK(!builtinPlan.shouldApply, "builtin display ignored by external guard");
    }

    // 4. Built-in HiDPI scale preservation guard (never apply 1680x2520 math to external monitor)
    CHECK(shouldPreserveBuiltinHiDpiScale(1u, 1u), "preserve HiDPI on builtin");
    CHECK(!shouldPreserveBuiltinHiDpiScale(2u, 1u), "never apply 1680x2520 HiDPI math to external");
}

int main() {
    testSmmuGuard();
    testPathMappingAndArchive();
    testFastRpcEncDec();
    testQrtrAndServloc();
    testSnsQmiAndProtobuf();
    testOrientDebounceStateMachine();
    testWiseRgbLux();
    testAutoOrientFailover();
    testAutoOrientHeldDirection();
    testMultiDisplayOrientationSync();
    if (gFails == 0) {
        std::printf("orient_host_test: ALL 10 SUITES PASS\n");
        return 0;
    }
    std::fprintf(stderr, "orient_host_test: %d FAILURES\n", gFails);
    return 1;
}
