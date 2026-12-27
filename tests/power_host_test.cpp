// Real-source Mac host C++17 unit test (ASan+UBSan) for Stage 7A/7B.1/P2
// Directly #includes production header board/opd2515/package/Opd2515PowerProto.h.

#include <cassert>
#include <initializer_list>
#include <cstdio>
#include <cstring>

#include "../board/opd2515/package/Opd2515PowerProto.h"
#include "../board/opd2515/package/Opd2515ChargeGuard.h"

using namespace opd2515_power;

static void testTsensV2() {
    // Verify OPD2515 SM8845P exact 49-sensor topology (live.dts)
    uint32_t total = 0;
    for (uint32_t c = 0; c < kTsensCtrlCount; ++c) {
        total += kTsensCtrls[c].numSensors;
        assert(kTsensCtrls[c].numSensors <= kTsensMaxSensors);
    }
    assert(total == kTsensTotalSensors && total == 49u);
    assert(kTsensCtrls[0].tmPhys == 0x0c229000ULL && kTsensCtrls[0].numSensors == 5u);
    assert(kTsensCtrls[4].tmPhys == 0x0c22d000ULL && kTsensCtrls[4].numSensors == 5u);
    assert(kTsensCtrls[5].tmPhys == 0x0c22e000ULL && kTsensCtrls[5].numSensors == 8u);
    assert(kTsensCtrls[6].tmPhys == 0x0c22f000ULL && kTsensCtrls[6].numSensors == 8u);

    // 12-bit signed decidegrees decoding
    assert(tsensDecodeDeciC(365u) == 365);          // +36.5 C
    assert(tsensDecodeDeciC(977u) == 977);          // +97.7 C
    assert(tsensDecodeDeciC(0xff6u) == -10);        // -1.0 C
    assert(tsensDecodeDeciC(0xfe7u) == -25);        // -2.5 C

    // 3-read TRDY / consensus resolution
    bool ok = false;
    assert(tsensResolveReads(kTsensTrdyBit | 412u, 0u, 0u, &ok) == 412 && ok);
    assert(tsensResolveReads(400u, kTsensTrdyBit | 405u, 0u, &ok) == 405 && ok);
    assert(tsensResolveReads(388u, 388u, 390u, &ok) == 388 && ok);
    assert(tsensResolveReads(380u, 391u, 391u, &ok) == 391 && ok);
    assert(tsensResolveReads(100u, 200u, 300u, &ok) == kTsensInvalidDeciC && !ok);
    // Out-of-range sanity reject (> 150.0 C)
    assert(tsensResolveReads(kTsensTrdyBit | 1800u, 0u, 0u, &ok) == kTsensInvalidDeciC && !ok);

    // Group summarization (verifying DDR is at tsens6[0], not tsens5)
    int32_t grid[kTsensCtrlCount][kTsensMaxSensors];
    for (uint32_t c = 0; c < kTsensCtrlCount; ++c)
        for (uint32_t i = 0; i < kTsensMaxSensors; ++i)
            grid[c][i] = kTsensInvalidDeciC;

    grid[1][5] = 977; // Perf cpu-0-2-1 = 97.7 C
    grid[3][1] = 965; // Prime cpu-1-0-1 = 96.5 C
    grid[4][4] = 822; // NSP = 82.2 C
    grid[5][7] = 787; // GPU gpuss-7 = 78.7 C
    grid[6][0] = 907; // DDR = 90.7 C
    grid[6][7] = 820; // Video = 82.0 C

    TsensSummary sum = {};
    tsensSummarize(grid, &sum);
    assert(sum.validCount == 6u);
    assert(sum.perfMaxDeciC == 977);
    assert(sum.primeMaxDeciC == 965);
    assert(sum.nspMaxDeciC == 822);
    assert(sum.gpuMaxDeciC == 787);
    assert(sum.ddrDeciC == 907);
    assert(sum.mdmMaxDeciC == 820);
    assert(sum.overallMaxDeciC == 977);
    assert(sum.hotCtrl == 1u && sum.hotSensor == 5u);
}

static void testScmiPerf() {
    uint32_t hdr = scmiBuildHeader(kScmiProtoPerf, kScmiMsgDescLevels, 0x123u);
    assert((hdr & 0xffu) == kScmiMsgDescLevels);
    assert(((hdr >> 10) & 0xffu) == kScmiProtoPerf);
    assert(scmiHeaderToken(hdr) == 0x123u);
    assert(scmiReplyWordCount(4u + 12u * 4u) == 12u);
    assert(scmiReplyWordCount(2u) == 0u);
    assert(scmiReplyWordCount(400u) == kScmiMaxPayloadWords);

    // DOMAIN_ATTRIBUTES reply
    uint32_t domOut[9] = { 0u, (1u << 25), 0u, 3321600u, 23u, 0x30706470u, 0u, 0u, 0u };
    ScmiPerfDomainAttr da = {};
    assert(scmiParseDomainAttr(domOut, 9u, &da));
    assert(da.indexingMode == 1u);
    assert(da.sustainedKhz == 3321600u && da.sustainedLevel == 23u);
    assert(strcmp(da.name, "pdp0") == 0);

    // DESCRIBE_LEVELS v4 reply (2 levels returned, 22 remaining, indexingMode=1 -> level in e[4], khz in e[3])
    uint32_t lvlOut[12] = {
        0u,                          // status = SUCCESS
        (22u << 16) | 2u,            // left=22, got=2
        10u, 100u, 0u, 384000u, 0u,  // entry 0: khz=384000, idx=0
        20u, 200u, 0u, 3321600u, 23u // entry 1: khz=3321600, idx=23
    };
    ScmiPerfLevel lvls[kScmiMaxLevels] = {};
    uint32_t count = 0u;
    ScmiDescribeLevelsBatch batch = {};
    assert(scmiParseDescribeLevels(lvlOut, 12u, 0x40000u, 1u, lvls, &count, kScmiMaxLevels, &batch));
    assert(batch.numReturned == 2u && batch.numRemaining == 22u && batch.parsed == 2u);
    assert(count == 2u);
    assert(lvls[0].level == 0u && lvls[0].khz == 384000u);
    assert(lvls[1].level == 23u && lvls[1].khz == 3321600u);
    assert(scmiLookupLevelKhz(lvls, count, 23u) == 3321600u);
    assert(scmiLookupLevelKhz(lvls, count, 99u) == 0u);

    // DESCRIBE_FASTCHANNEL reply
    uint32_t fcOut[10] = { 0u, 3u, 1000u, 0x19980118u, 0u, 4u, 0x19980104u, 0u, 0xfu, 0u };
    ScmiFastChannelInfo fc = {};
    assert(scmiParseFastChannel(fcOut, 10u, &fc));
    assert(fc.chanAddr == 0x19980118ULL && fc.chanSize == 4u);
    assert(fc.dbAddr == 0x19980104ULL && fc.dbSet == 0xfULL);
}

static void testBatteryAndFbPerf() {
    // Discharging: rawIbatUa = +428000 -> ibatMa = -428, dischg=1, powerMw = 1713
    Opd2515BatteryTelemetry bt = {};
    computeBatteryPower(4003000, 428000, &bt);
    assert(bt.vbatMv == 4003 && bt.ibatMa == -428 && bt.dischg == 1u && bt.powerMw == 1713);

    // Charging: rawIbatUa = -1486000 -> ibatMa = +1486, dischg=0, powerMw = 0 (never polluted!)
    computeBatteryPower(4047000, -1486000, &bt);
    assert(bt.vbatMv == 4047 && bt.ibatMa == 1486 && bt.dischg == 0u && bt.powerMw == 0);

    // Extreme rawIbatUa values must not trigger signed negation overflow UB
    computeBatteryPower(4000000, INT32_MIN, &bt);
    assert(bt.vbatMv == 4000 && bt.ibatMa == 2147483 && bt.dischg == 0u && bt.powerMw == 0);
    computeBatteryPower(4000000, INT32_MAX, &bt);
    assert(bt.vbatMv == 4000 && bt.ibatMa == -2147483 && bt.dischg == 1u && bt.powerMw == 0);

    // fb perf O(1) segmented 3-tier histogram percentiles (0..32ms @250us, 32..100ms @1ms, 100..260ms @5ms)
    uint32_t hist[kFbDtBins] = {};
    // 98 frames at 8.33 ms (bin 33 = 8250..8500 us), 2 frames at 16.5 ms (bin 66)
    for (int i = 0; i < 98; ++i) hist[fbDtToBin(8333u)]++;
    for (int i = 0; i < 2; ++i)  hist[fbDtToBin(16500u)]++;
    uint32_t p50 = fbDtHistPercentileUs(hist, 50u);
    uint32_t p99 = fbDtHistPercentileUs(hist, 99u);
    assert(p50 == 8375u);  // bin 33 midpoint
    assert(p99 == 16625u); // bin 66 midpoint
    assert(fbFpsTenths(1800u, 15000ULL) == 1200u); // 120.0 fps

    // Long-tail stutter verification (V2: no longer right-censored at 31.875 ms!)
    uint32_t tailHist[kFbDtBins] = {};
    for (int i = 0; i < 90; ++i) tailHist[fbDtToBin(8333u)]++;
    for (int i = 0; i < 8; ++i)  tailHist[fbDtToBin(45200u)]++;  // Tier 1: 45.0..46.0 ms -> 45.5 ms
    for (int i = 0; i < 2; ++i)  tailHist[fbDtToBin(212000u)]++; // Tier 2: 210..215 ms -> 212.5 ms
    assert(fbDtHistPercentileUs(tailHist, 50u) == 8375u);
    assert(fbDtHistPercentileUs(tailHist, 95u) == 45500u);
    assert(fbDtHistPercentileUs(tailHist, 99u) == 212500u);
    assert(fbDtToBin(31999u) == 127u && fbDtBinMidUs(127u) == 31875u);
    assert(fbDtToBin(32000u) == 128u && fbDtBinMidUs(128u) == 32500u);
    assert(fbDtToBin(99999u) == 195u && fbDtBinMidUs(195u) == 99500u);
    assert(fbDtToBin(100000u) == 196u && fbDtBinMidUs(196u) == 102500u);
    assert(fbDtToBin(260000u) == kFbDtBins - 1u && fbDtBinMidUs(kFbDtBins - 1u) == 257500u);

    // Monotonicity across [0, 300 ms]
    uint32_t prevBin = 0u;
    uint32_t prevMid = 0u;
    for (uint32_t dt = 0u; dt <= 300000u; dt += 125u) {
        uint32_t b = fbDtToBin(dt);
        uint32_t m = fbDtBinMidUs(b);
        assert(b >= prevBin && b < kFbDtBins);
        assert(m >= prevMid);
        prevBin = b;
        prevMid = m;
    }

    // Widened in2photon histogram (0..255 ms @ 1 ms) captures >64 ms slow first-flip tail
    uint32_t in2p[kFbIn2pBins] = {};
    for (int i = 0; i < 9; ++i) in2p[fbIn2pToBin(14500u)]++;
    in2p[fbIn2pToBin(95200u)]++;
    assert(fbHistPercentileUs(in2p, kFbIn2pBins, 1000u, 50u) == 14500u);
    assert(fbHistPercentileUs(in2p, kFbIn2pBins, 1000u, 95u) == 95500u);
}

static void testThermalProtectionAndShellGears() {
    // 1. Shell gear hysteresis (8.8" OPD2515)
    int32_t g = -1;
    g = shellGearStep(g, 320); // 32.0 C -> gear 2 (<39 C, uncapped)
    assert(g == 2 && shellGearPressure(g) == 0u && kShellCpuCap100Khz[1][g] == 0u);
    g = shellGearStep(g, 355); // 35.5 C (normal 33.5 C battery + 2 C bias) -> gear 4, still uncapped for 3.80 GHz boost!
    assert(g == 4 && shellGearPressure(g) == 0u && kShellCpuCap100Khz[1][g] == 0u);
    g = shellGearStep(g, 395); // 39.5 C -> gear 6, gentle cap begins
    assert(g == 6 && shellGearPressure(g) == 0u && kShellCpuCap100Khz[1][g] == 28416u);
    g = shellGearStep(g, 415); // 41.5 C -> gear 8 (Moderate pressure=1)
    assert(g == 8 && shellGearPressure(g) == 1u && kShellCpuCap100Khz[1][g] == 18624u);
    // Hysteresis: dropping to 40.5 C stays at gear 8 (leave[8] = 40.0 C -> wait leave[8]=410? check!)
    g = shellGearStep(g, 412);
    assert(g == 8);
    g = shellGearStep(g, 455); // 45.5 C -> gear 10 (Heavy pressure=2)
    assert(g == 10 && shellGearPressure(g) == 2u);
    g = shellGearStep(g, 515); // 51.5 C -> gear 13 (Trapping pressure=3)
    assert(g == 13 && shellGearPressure(g) == 3u);
    g = shellGearStep(g, 240); // cooled to 24.0 C -> gear -1
    assert(g == -1 && shellGearPressure(g) == 0u);

    // 2. Die pressure hysteresis (75/88/98 C, 5 C hyst)
    uint8_t dp = 0;
    dp = diePressureStep(740, dp); assert(dp == 0u);
    dp = diePressureStep(760, dp); assert(dp == 1u);
    dp = diePressureStep(710, dp); assert(dp == 1u); // still >= 70.0 C
    dp = diePressureStep(690, dp); assert(dp == 0u); // below 70.0 C
    dp = diePressureStep(890, dp); assert(dp == 2u);
    dp = diePressureStep(840, dp); assert(dp == 2u); // still >= 83.0 C
    dp = diePressureStep(820, dp); assert(dp == 1u); // below 83.0 C
    dp = diePressureStep(990, dp); assert(dp == 3u);
    dp = diePressureStep(940, dp); assert(dp == 3u); // still >= 93.0 C

    // 3. 12 ms predictive thermal ceiling + step trips (8 x 12 ms = 96 ms look-ahead window)
    ThermalDomainCap tc = {};
    tc.init(20u, 11u); // topSustained=20, ceilFloor=11 (~1996 MHz)
    // Cool at 60 C: ceiling stays at topSustained=20
    for (int i = 0; i < 8; ++i) tc.step20ms(600, (i % 8) == 0, static_cast<uint64_t>(i) * 12ULL);
    assert(tc.effectiveCeiling() == 20u);
    // Fast rise from 60 C -> 82 C over ~100 ms: pred = 82 + 22 = 104 C >= 90 C -> pceil drops immediately to 11!
    tc.step20ms(820, false, 96ULL);
    assert(tc.pceilIdx == 11u && tc.effectiveCeiling() == 11u);
    // Cool back to 70 C: pceil recovers smoothly +1 level per 100 ms (NOT instant jump!)
    tc.step20ms(700, false, 200ULL);
    assert(tc.pceilIdx == 12u);
    tc.step20ms(700, false, 212ULL); // only 12 ms elapsed -> no climb yet
    assert(tc.pceilIdx == 12u);
    tc.step20ms(700, false, 300ULL); // +100 ms -> +1 level
    assert(tc.pceilIdx == 13u);
    // Hard step trips: 112 C -> <= top-14 = 6; 114 C -> 0
    tc.step20ms(1120, false, 312ULL);
    assert(tc.capIdx <= 6u);
    tc.step20ms(1140, false, 324ULL);
    assert(tc.capIdx == 0u && tc.effectiveCeiling() == 0u);

    // 4. Hard emergency shutdown guard: transient spikes MUST NOT trigger, sustained MUST trigger
    ThermalShutdownTracker sd = {};
    sd.init();
    for (int i = 0; i < 7; ++i) assert(sd.stepDie(1210) == 0u); // 7 ticks = 84 ms -> not yet
    assert(sd.stepDie(1180) == 0u);                             // dropped -> resets counter!
    for (int i = 0; i < 7; ++i) assert(sd.stepDie(1200) == 0u);
    assert(sd.stepDie(1200) == 1u);                             // 8th consecutive tick (96 ms) -> latched die shutdown!

    ThermalShutdownTracker sdBat = {};
    sdBat.init();
    assert(sdBat.stepBattery(7000, true) == 0u);                // 1st reading -> not yet
    assert(sdBat.stepBattery(6900, true) == 0u);                // cooled -> reset
    assert(sdBat.stepBattery(7050, true) == 0u);
    assert(sdBat.stepBattery(7050, true) == 2u);                // 2nd consecutive -> latched bat shutdown!

    // Charging: slower from 41 and 45 C at the case or 88, 96 and 106 C in the chip, and at once when the chip's temperature is unknown. No profile
    // begins later; "legacy" keeps its own earlier steps, 75, 88 and 98 C.
    const auto charging = [](int32_t caseDeciC, int32_t dieDeciC, uint8_t profile, bool unseen = false) {
        ChargeHeat h = {};
        h.init();
        h.stepCase(caseDeciC);
        h.stepDie(dieDeciC, unseen, profile);
        return h.pressure();
    };
    for (const uint8_t p : { kThermalProfileBalanced, kThermalProfilePerf, kThermalProfileLegacy }) {
        assert(charging(400, 700, p) == 0u && charging(410, 700, p) == 1u && charging(450, 700, p) == 2u);
        assert(charging(450, 890, p) == 2u && charging(300, kTsensInvalidDeciC, p, true) == 3u);
        if (p == kThermalProfileLegacy) continue;
        assert(charging(300, 879, p) == 0u && charging(300, 880, p) == 1u && charging(300, 959, p) == 1u && charging(300, 960, p) == 2u);
        assert(charging(300, 1059, p) == 2u && charging(300, 1060, p) == 3u);
    }
    assert(charging(300, 749, kThermalProfileLegacy) == 0u && charging(300, 750, kThermalProfileLegacy) == 1u && charging(300, 879, kThermalProfileLegacy) == 1u);
    assert(charging(300, 880, kThermalProfileLegacy) == 2u && charging(300, 980, kThermalProfileLegacy) == 3u);
    // Back 5 C below, each by its own limits, also when the profile changes in between.
    ChargeHeat back = {};
    back.init();
    back.stepDie(890, false, kThermalProfilePerf); back.stepDie(840, false, kThermalProfilePerf);
    assert(back.pressure() == 1u);
    back.stepDie(820, false, kThermalProfilePerf);
    assert(back.pressure() == 0u);
    back.stepDie(760, false, kThermalProfileLegacy); back.stepDie(710, false, kThermalProfileLegacy);
    assert(back.pressure() == 1u);
    back.stepDie(710, false, kThermalProfileBalanced);
    assert(back.pressure() == 0u);

    // 5. No sensor answers: lowest clocks after a second, off after a minute, and one good reading ends it. Sensors without power or clock do
    // answer, with all zeros or all ones in every register.
    int32_t grid[kTsensCtrlCount][kTsensMaxSensors];
    const auto all = [&grid](int32_t deciC) {
        for (auto &ctrl : grid) for (int32_t &v : ctrl) v = deciC;
        TsensSummary s = {};
        tsensSummarize(grid, &s);
        return s;
    };
    const auto run = [](const TsensSummary &s, uint32_t forMs) {
        ThermalBlind b = {};
        uint8_t seen = ThermalBlind::kSees;
        for (uint32_t ms = 0u; ms < forMs; ms += 12u) seen = b.step(dieUnseen(s), 12u);
        return seen;
    };
    const int32_t kDead[] = { kTsensInvalidDeciC, tsensResolveReads(0u, 0u, 0u), tsensResolveReads(0xffffffffu, 0xffffffffu, 0xffffffffu) };
    for (const int32_t dead : kDead) {
        TsensSummary s = all(dead);
        assert(run(s, 900u) == ThermalBlind::kSees && run(s, 1100u) == ThermalBlind::kSlow);
        assert(run(s, 59900u) == ThermalBlind::kSlow && run(s, 60100u) == ThermalBlind::kOff);
        grid[4][2] = 412;            // one of them sees something
        tsensSummarize(grid, &s);
        assert(run(s, 70000u) == ThermalBlind::kSees && groupTempDeciC(s.gpuMaxDeciC, s.overallMaxDeciC) == 412);
    }
    // Healthy sensors in the frost: -2 C everywhere, or a few tenths apart around zero.
    assert(run(all(-20), 70000u) == ThermalBlind::kSees);
    TsensSummary frost = all(0);
    grid[0][1] = -2; grid[6][3] = -1;
    tsensSummarize(grid, &frost);
    assert(run(frost, 70000u) == ThermalBlind::kSees);
    ThermalBlind b = {};
    assert(b.step(true, 7200000u) == ThermalBlind::kSees);   // a sleep in between is not counted
    // The GPU goes to its lowest step then, whatever it has to do.
    static const uint32_t kGpuMhz[] = { 0, 195, 301, 403, 500, 589, 646, 714, 732, 795, 826, 891, 925, 975, 1025, 1075, 1150, 1225 };
    GpuDcvsState gpu = {};
    gpu.init(17u);
    assert(gpuDcvsStep(kGpuMhz, gpu, 16000000ULL, 16000000ULL, true, true, kTsensInvalidDeciC, true, 3u, 1000ULL, 50u, 860, 810, kBlindGpuMhz) == 1u);
    assert(groupTempDeciC(kTsensInvalidDeciC, 910) == 910 && groupTempDeciC(700, 910) == 700);

    // 6. The hardware limiter. The message of the stock kernel's qti_dynamic_hw_trip.c: algorithm "dyntj", parameter 1, {cluster, milli-C}.
    // Without a choice it stands at 95 C: trips cpu-hw-trip-0 and -1 of the stock device tree. The firmware takes 105 C at most.
    assert(kWallStockC == 95u && kWallMinC == 80u && kWallMaxC == 105u);
    uint32_t m[6] = {};
    assert(buildWallMsg(m, 0u, 0u) == 5u && buildWallMsg(m, 1u, 100u) == 6u);
    assert(m[0] == 0u && memcmp(&m[1], "dyntj\0\0", 8u) == 0 && m[3] == 1u && m[4] == 1u && m[5] == 100000u);
    assert(buildWallMsg(m, 2u, 90u) == 0u && buildWallMsg(m, 0u, 79u) == 0u && buildWallMsg(m, 0u, 106u) == 0u && buildWallMsg(m, 0u, 105u) == 6u && m[5] == 105000u);
    // It counts as set when the firmware says the same for both groups of cores.
    const uint32_t both[2] = { 95000u, 95000u }, one[2] = { 95000u, 105000u }, none[2] = { 0u, 0u };
    assert(wallNext(both, 95u, 1u) == kWallDone && wallNext(both, 90u, 1u) == kWallAgain);
    assert(wallNext(one, 95u, 1u) == kWallAgain && wallNext(none, 95u, 59u) == kWallAgain && wallNext(none, 95u, 60u) == kWallGiveUp);
}

static void testCpuGovernorAndBoost() {
    // OPD2515 Prime domain (dom1): 25 levels (0..20 sustained up to 3436.8 MHz, 21..24 boost up to 3801.6 MHz)
    static constexpr uint32_t kPrimeKhz[25] = {
        384000, 556800, 768000, 960000, 1113600, 1267200, 1497600, 1651200, 1804800, 1996800,
        2150400, 2323200, 2496000, 2668800, 2841600, 2995200, 3148800, 3244800, 3321600, 3379200,
        3436800, 3532800, 3648000, 3724800, 3801600
    };
    ScmiPerfLevel lvls[25] = {};
    for (uint32_t i = 0; i < 25u; ++i) { lvls[i].level = i; lvls[i].khz = kPrimeKhz[i]; }

    CpuGovConfig cfg = {};
    cfg.headroomPct       = 125u;
    cfg.uiFloorIdx        = scmiLevelAtLeastKhz(lvls, 25u, 1651200u); // idx 7
    cfg.yieldFloorIdx     = scmiLevelAtLeastKhz(lvls, 25u, 1996800u); // idx 9
    cfg.topSustainedIdx   = 20u; // 3436.8 MHz
    cfg.maxBoostIdx       = 24u; // 3801.6 MHz
    cfg.allowBoost        = true;
    cfg.boostMaxTempDeciC = 750; // < 75.0 C

    CpuGovDomainState st = {};
    st.curIdx = 7u; // UEFI initial 1651.2 MHz

    // 1. Idle drops to 384 MHz (idx 0) after 7 consecutive quiet 12 ms ticks (84 ms >= 80 ms)
    for (int t = 0; t < 6; ++t) {
        assert(cpuGovStep(lvls, 25u, cfg, st, 20u, 450, 20u, 20u, 0u, false, false) == 7u);
    }
    assert(cpuGovStep(lvls, 25u, cfg, st, 20u, 450, 20u, 20u, 0u, false, false) == 0u);

    // 2. UI touch/swap immediately raises to UI Floor (1651.2 MHz = idx 7)
    assert(cpuGovStep(lvls, 25u, cfg, st, 50u, 450, 20u, 20u, 0u, true, false) == 7u);

    // 3. Heavy burst (>95% busy) while cool (55 C) unlocks Prime 3.80 GHz Boost (idx 24)!
    assert(cpuGovStep(lvls, 25u, cfg, st, 980u, 550, 20u, 20u, 0u, false, false) == 24u);
    assert(st.boostTicks == 1u);

    // 4. Temp rises to 76 C (>= 75 C boost cap): smoothly drops immediately back to sustained 3436.8 MHz (idx 20)!
    assert(cpuGovStep(lvls, 25u, cfg, st, 980u, 760, 20u, 20u, 0u, false, false) == 20u);

    // 5. Slew-rate guard above 80 C: from idx 5 -> max +2 levels (idx 7) per tick
    st.curIdx = 5u;
    assert(cpuGovStep(lvls, 25u, cfg, st, 980u, 820, 20u, 20u, 0u, false, false) == 7u);

    // 6. Responsive 145% headroom: 75% busy at UI floor ramps UP instead of trapping at floor
    cfg.headroomPct = 145u;
    cfg.uiFloorIdx  = scmiLevelAtLeastKhz(lvls, 25u, 2188000u); // idx 11 (2323.2 MHz)
    st.curIdx       = cfg.uiFloorIdx;
    assert(cpuGovStep(lvls, 25u, cfg, st, 750u, 550, 20u, 20u, 0u, true, false) > cfg.uiFloorIdx);

    // 7. Cold-launch / HEIC-decode burst from 384 MHz idle (no touch): 78% busy snaps to >= UI floor in 1 tick
    st.curIdx = 0u;
    assert(cpuGovStep(lvls, 25u, cfg, st, 780u, 500, 20u, 20u, 0u, false, false) >= cfg.uiFloorIdx);

    // 8. Cool single-core launch burst (89% busy) unlocks Prime 3.80 GHz immediately
    assert(cpuGovStep(lvls, 25u, cfg, st, 890u, 550, 20u, 20u, 0u, false, false) == 24u);

    // 9. UI floor yields to yieldFloorIdx at pressure=1 and exits completely at pressure=2
    cfg.uiFloorIdx    = scmiLevelAtLeastKhz(lvls, 25u, 1651200u); // idx 7
    cfg.yieldFloorIdx = scmiLevelAtLeastKhz(lvls, 25u, 1267200u); // idx 5
    st.curIdx = 0u;
    assert(cpuGovStep(lvls, 25u, cfg, st, 50u, 500, 20u, 20u, 1u, true, false) == 5u);
    st.curIdx = 0u;
    assert(cpuGovStep(lvls, 25u, cfg, st, 50u, 500, 20u, 20u, 2u, true, false) == 0u);

    // 10. Phase 4 T-4.3 non-touch smooth ramp (`nonTouchSmooth=true`):
    //     - Touch/HID (`uiActive=true`) stays 100% unchanged (immediate UI floor & 3.80 GHz boost).
    //     - Non-touch (`uiActive=false`) suppresses 1-tick 2x jump / uiFloor / 3.80 GHz turbo,
    //       uses 125% headroom, and caps upward climb to +2 OPP/tick while still reaching topSustained.
    CpuGovConfig smCfg = cfg;
    smCfg.headroomPct = 145u;
    smCfg.nonTouchSmooth = true;
    smCfg.nonTouchHeadroomPct = 125u;
    smCfg.nonTouchMaxUpStep = 2u;
    smCfg.allowBoost = true;

    // Touch active: still snaps to UI floor from 384 MHz idle and still unlocks 3.80 GHz boost at 89% busy!
    st.curIdx = 0u;
    assert(cpuGovStep(lvls, 25u, smCfg, st, 50u, 500, 20u, 20u, 0u, true, false) == smCfg.uiFloorIdx);
    assert(cpuGovStep(lvls, 25u, smCfg, st, 890u, 550, 20u, 20u, 0u, true, false) == 24u);

    // Non-touch: single 78% tick from 384 MHz (idx 0) climbs <= +2 levels (does NOT snap to uiFloor idx 7!)
    st.curIdx = 0u;
    uint32_t s1 = cpuGovStep(lvls, 25u, smCfg, st, 780u, 500, 20u, 20u, 0u, false, false);
    assert(s1 <= 2u && s1 < smCfg.uiFloorIdx);

    // Non-touch: sustained 95% load smoothly climbs to topSustainedIdx (20), NEVER jumping to boost (24)
    for (int t = 0; t < 20; ++t) {
        uint32_t prev = st.curIdx;
        uint32_t nxt = cpuGovStep(lvls, 25u, smCfg, st, 950u, 550, 20u, 20u, 0u, false, false);
        assert(nxt <= prev + 2u);
        assert(nxt <= 20u);
    }
    assert(st.curIdx == 20u);
}

// The boost of the big cores (normal and elastic burst) and the screen-off clocks above 1.2 GHz go by the cluster's own sensors. Unmapped,
// or 0.0 / -0.1 C (no power or clock): none of them, even with the other sensors cool. Real frost (-5.0 C) is a temperature.
static void testNoHigherClocksWithoutTemp() {
    static constexpr uint32_t kKhz[5] = { 2995200, 3148800, 3244800, 3436800, 3801600 };
    ScmiPerfLevel l[5] = {};
    for (uint32_t i = 0; i < 5u; ++i) { l[i].level = i; l[i].khz = kKhz[i]; }
    CpuGovConfig c = {};
    c.headroomPct = 145u; c.topSustainedIdx = 3u; c.maxBoostIdx = 4u; c.boostMaxTempDeciC = 750; c.allowBoost = true;
    // cpuGovStep at the top sustained step: normal boost (busy 100 %), elastic burst boost (busy 75 %, touch, burst window open).
    const auto normalStep = [&](int32_t domDeciC) {
        CpuGovDomainState st = {};
        st.curIdx = 3u;
        return cpuGovStep(l, 5u, c, st, 1000u, domDeciC, 3u, 3u, 0u, false, false);
    };
    const auto elasticStep = [&](int32_t domDeciC) {
        CpuGovDomainState st = {};
        st.curIdx = 3u;
        return cpuGovStep(l, 5u, c, st, 750u, domDeciC, 3u, 3u, 0u, true, false, true, 950);
    };
    // computeCpuDomainBurstCaps for the prime cores, screen on, turbo, no caps; burst window open or not.
    const auto boostCap = [&](int32_t ownDeciC, bool burst) {
        return computeCpuDomainBurstCaps(l, 5u, 1u, 3u, 3u, 0u, 0u, 4u, 0u, false, false, false, burst, true, false, ownDeciC).allowBoost;
    };

    TsensSummary ts = {};
    ts.perfMaxDeciC = ts.primeMaxDeciC = ts.overallMaxDeciC = 450;
    assert(normalStep(450) == 4u && elasticStep(450) == 4u);
    assert(boostCap(450, false) && boostCap(450, true));
    assert(darkBusyAllowed(ts, 0u, true, true) && darkBusyAllowed(ts, 1u, true, true));
    assert(!darkBusyAllowed(ts, 1u, false, true) && !darkBusyAllowed(ts, 1u, true, false));    // screen on, or cpu.dark 0
    ts.perfMaxDeciC = ts.primeMaxDeciC = -50;
    assert(normalStep(-50) == 4u && elasticStep(-50) == 4u && boostCap(-50, false) && darkBusyAllowed(ts, 0u, true, true));
    // Each cluster by its own sensors: middle cores without a reading, prime cores at 45 C, and the reverse.
    ts.perfMaxDeciC = 0; ts.primeMaxDeciC = 450;
    assert(!darkBusyAllowed(ts, 0u, true, true) && darkBusyAllowed(ts, 1u, true, true) && boostCap(groupOwnDeciC(ts, 1u), false));
    ts.perfMaxDeciC = 450; ts.primeMaxDeciC = 0;
    assert(darkBusyAllowed(ts, 0u, true, true) && !darkBusyAllowed(ts, 1u, true, true) && !boostCap(groupOwnDeciC(ts, 1u), false));

    const int32_t kNoTemp[] = { 0, -1, kTsensInvalidDeciC };
    for (const int32_t none : kNoTemp) {
        ts.perfMaxDeciC = ts.primeMaxDeciC = none;
        ts.overallMaxDeciC = 450;                                                                // other sensors cool
        assert(!boostCap(groupOwnDeciC(ts, 1u), false) && !boostCap(groupOwnDeciC(ts, 1u), true));
        assert(!darkBusyAllowed(ts, 0u, true, true) && !darkBusyAllowed(ts, 1u, true, true));
        // cpuGovStep itself: no boost on such a reading when no other sensor stands in for it.
        const int32_t dom = groupTempDeciC(none, none);
        assert(normalStep(dom) == 3u && elasticStep(dom) == 3u);
    }
}

static void testGpuDcvs() {
    // Adreno 829 17 OPPs (1-indexed: opp 1=195 MHz, opp 5=589 MHz, opp 17=1225 MHz)
    static constexpr uint32_t kOppMhz[18] = {
        0, 195, 301, 403, 500, 589, 646, 714, 732, 795, 826, 891, 925, 975, 1025, 1075, 1150, 1225
    };
    GpuDcvsState g = {};
    g.init(5u, 17u, 5u); // start at 589 MHz, UI floor 589 MHz

    // 1. Idle for >= 80 ms (5 x 16 ms ticks) -> drops to 195 MHz (opp=1)
    for (int i = 0; i < 4; ++i) {
        assert(gpuDcvsStep(kOppMhz, g, 0ULL, 16000000ULL, false, false, 450, false, 0u, i * 16ULL) == 5u);
    }
    assert(gpuDcvsStep(kOppMhz, g, 0ULL, 16000000ULL, false, false, 450, false, 0u, 80ULL) == 1u);

    // 2. UI touch/fast-swap immediately restores UI floor (opp=5, 589 MHz) at pressure < 2,
    //    and yields UI floor at pressure >= 2 when idle
    assert(gpuDcvsStep(kOppMhz, g, 0ULL, 16000000ULL, false, true, 450, false, 1u, 96ULL) == 5u);
    assert(gpuDcvsStep(kOppMhz, g, 0ULL, 16000000ULL, false, true, 450, false, 2u, 112ULL) == 1u);

    // 3. Heavy GPU load (90% busy) jumps straight to max 1225 MHz (opp=17)
    assert(gpuDcvsStep(kOppMhz, g, 14400000ULL, 16000000ULL, true, true, 500, false, 0u, 112ULL) == 17u);

    // 4. Thermal pressure level 2 caps GPU <= 646 MHz (opp=6)
    assert(gpuDcvsStep(kOppMhz, g, 14400000ULL, 16000000ULL, true, true, 500, false, 2u, 128ULL) == 6u);

    // 5. GPU die >= 115 C forces opp=1 (195 MHz)
    assert(gpuDcvsStep(kOppMhz, g, 14400000ULL, 16000000ULL, true, true, 1150, true, 0u, 228ULL) == 1u);

    // 6. Configurable non-touch target utilization (75% vs 50%): 38% busy at 1075 MHz
    //    needMhz@50% = 817 MHz -> opp 10 (826 MHz), while needMhz@75% = 545 MHz -> steps down after hold
    GpuDcvsState g50 = {}, g75 = {};
    g50.init(5u, 17u, 5u);
    g75.init(5u, 17u, 5u);
    // At 589 MHz & 50% busy: needMhz@50%=589 (1.1x=647 -> ramps to opp 7/714), needMhz@75%=392 (no ramp!)
    uint32_t o50 = gpuDcvsStep(kOppMhz, g50, 8000000ULL, 16000000ULL, true, false, 500, false, 0u, 100ULL, 50u);
    uint32_t o75 = gpuDcvsStep(kOppMhz, g75, 8000000ULL, 16000000ULL, true, false, 500, false, 0u, 100ULL, 75u);
    assert(o50 > 5u && o75 == 5u);

    // 7. Non-touch anti-sawtooth: single 16 ms 90% busy tick without uiActive climbs <= +2 OPPs (not 17!),
    //    while sustained fullRunMs >= 50 ms (>=95% for 4 ticks) still unlocks max OPP 17!
    GpuDcvsState gSaw = {};
    gSaw.init(5u, 17u, 5u);
    uint32_t s1 = gpuDcvsStep(kOppMhz, gSaw, 14400000ULL, 16000000ULL, true, false, 500, false, 0u, 100ULL, 75u);
    assert(s1 == 7u); // +2 OPPs max instead of jumping straight to 17
    for (int i = 0; i < 4; ++i) {
        s1 = gpuDcvsStep(kOppMhz, gSaw, 15500000ULL, 16000000ULL, true, false, 500, false, 0u, 116ULL + i * 16ULL, 75u);
    }
    assert(s1 == 17u); // sustained >=95% for >=50 ms unlocks max OPP 17
}

static void testDdrBcmVoting() {
    // Verified OPD2515 cmd_db.txt values:
    //   MC0@0x50000: unit=4700000, width=16, buswidth=4
    //   SH0@0x50004: unit=4800000, width=64, buswidth=16
    uint32_t rel = rpmhBcmVoteWord(0u, 4700000u, 16u, 4u, false);
    assert(rel == (1u << 30)); // commit=1, valid=0

    // Display lit floor: 2500000 kB/s IB-only on MC0 -> floor(2500000 * 4 * 1000 / 4700000) = 2127
    uint32_t mcFloor = rpmhBcmVoteWord(2500000u, 4700000u, 16u, 4u, false);
    assert((mcFloor & (3u << 29)) == (3u << 29));
    assert(((mcFloor >> 14) & 0x3fffu) == 0u);    // AB = 0
    assert((mcFloor & 0x3fffu) == 2127u);         // IB = 2127

    // Active 120Hz / burst: 16500000 kB/s AB=IB on MC0 & SH0
    uint32_t mcHi = rpmhBcmVoteWord(16500000u, 4700000u, 16u, 4u, true);
    uint32_t shHi = rpmhBcmVoteWord(16500000u, 4800000u, 64u, 16u, true);
    assert((mcHi & 0x3fffu) == 14042u && ((mcHi >> 14) & 0x3fffu) == 14042u);
    assert((shHi & 0x3fffu) == 13750u && ((shHi >> 14) & 0x3fffu) == 13750u);
}

static void testChgSuspendGuardrails() {
    uint32_t clamped = 0u;
    assert(chgSuspendValidate(0u, 80u, 30u, &clamped) == -1); // invalid telemetry rejected
    assert(chgSuspendValidate(1u, 19u, 30u, &clamped) == -2); // SOC < 20% hard rejected
    assert(chgSuspendValidate(1u, 20u, 0u, &clamped) == 0 && clamped == 1u);
    assert(chgSuspendValidate(1u, 65u, 45u, &clamped) == 0 && clamped == 45u);
    assert(chgSuspendValidate(1u, 65u, 999u, &clamped) == 0 && clamped == 120u);

    uint8_t pkt[24] = {};
    buildSoccpPropSetPkt(pkt, kSoccpPropInputSuspend, 0);
    auto rd32 = [&](unsigned off) -> uint32_t {
        return static_cast<uint32_t>(pkt[off]) |
               (static_cast<uint32_t>(pkt[off + 1]) << 8) |
               (static_cast<uint32_t>(pkt[off + 2]) << 16) |
               (static_cast<uint32_t>(pkt[off + 3]) << 24);
    };
    assert(rd32(0) == 0x800au && rd32(4) == 1u && rd32(8) == 0x300u);
    assert(rd32(12) == 0u && rd32(16) == 5u && rd32(20) == 0u);

    buildSoccpPropSetPkt(pkt, kSoccpPropInputSuspend, -1);
    assert(rd32(8) == 0x300u && rd32(16) == 5u && rd32(20) == 0xffffffffu);
}

static void testAdrenoPhase4HfiAndAbq() {
    // 1. HFI v5 4-word ACK vs 3-word ACK error extraction
    assert(hfiAckErrorCode(3u, 0u, 0xdeadbeefu) == 0u);
    assert(hfiAckErrorCode(3u, 3u, 0u) == 3u);
    assert(hfiAckErrorCode(4u, 0xffffffffu, 0u) == 0u);  // v5 SET_VALUE ret=-1, err=0 -> OK
    assert(hfiAckErrorCode(4u, 0u, 6u) == 6u);           // v5 err=EINVAL

    // 2. T-4.1a HFI_H2F_MSG_ACD (69 dwords = 276 B) from OPD2515 17-OPP live.dts table
    static constexpr uint32_t kAcd17[17] = {
        0xc82f5ffdu, 0xc82f5ffdu, 0xc8295ffdu, 0xc8295ffdu, 0xc02b5ffdu,
        0x882f5ffdu, 0x882f5ffdu, 0x882e5ffdu, 0x882d5ffdu, 0x882c5ffdu,
        0xa82b5ffdu, 0xa82b5ffdu, 0x882b5ffdu, 0xa82a5ffdu, 0x882a5ffdu,
        0xa8295ffdu, 0x88295ffdu,
    };
    uint32_t msg[kHfiMsgAcdWords];
    for (uint32_t i = 0; i < kHfiMsgAcdWords; ++i) msg[i] = 0x55555555u;
    const uint32_t n = buildAdrenoAcdTableMsg(msg, kAcd17, 17u);
    assert(n == 17u);
    assert(msg[0] == 0u);
    assert(msg[1] == 1u);          // version = 1
    assert(msg[2] == 0x0003fffeu); // bits 1..17 set, bit 0 clear
    assert(msg[3] == 1u);          // stride = 1
    assert(msg[4] == 17u);         // num_levels = 17
    for (uint32_t i = 0; i < 17u; ++i) assert(msg[5u + i] == kAcd17[i]);
    for (uint32_t i = 17u; i < 64u; ++i) assert(msg[5u + i] == 0u);

    // 3. T-4.1c GMU Quantized AB (msm_kgsl.ko adreno_gmu_bus_ab_quantize 0x3ad4 exact vectors)
    assert(adrenoGmuBusAbQuantize(0xffffu) == 0xffff0000u);       // NO_CHANGE
    assert(adrenoGmuBusAbQuantize(0u) == 0x00000100u);            // explicit 0 AB (bit 8 = 1)
    assert(adrenoGmuBusAbQuantize(1u) == 0x00010100u);            // tiny non-zero clamps up to q=1
    assert(adrenoGmuBusAbQuantize(74687u) == 0xfffe0100u);        // >= max_ab_mbps clamps to 0xfffe
    // OPD2515 OPP 1 (IB=2,136,718 -> ab=534 -> q=0x01d4), OPP 5 (6,074,218 -> 1518 -> q=0x0533), OPP 17 (18,671,875 -> 4667 -> q=0x0fff)
    assert(adrenoGmuBwVoteWord(1u, 2136718u, false, true) == ((0x01d4u << 16) | 0x100u | 1u));
    assert(adrenoGmuBwVoteWord(3u, 6074218u, false, true) == ((0x0533u << 16) | 0x100u | 3u));
    assert(adrenoGmuBwVoteWord(7u, 18671875u, false, true) == ((0x0fffu << 16) | 0x100u | 7u));
    // minBw=true -> bwIdx=0, q=0, AB_VALID=1; abqEnable=false -> raw bwIdx only
    assert(adrenoGmuBwVoteWord(3u, 6074218u, true, true) == 0x00000100u);
    assert(adrenoGmuBwVoteWord(3u, 6074218u, false, false) == 3u);
    assert(adrenoGmuBwVoteWord(3u, 6074218u, true, false) == 0u);

    // 4. T-4.2 safe lit-120Hz ddrAutoStep() leaky-bucket hysteresis
    DdrAutoConfig dcfg{};
    DdrAutoState dst{};
    // First idle tick enters safe 4.8 GB/s floor immediately
    uint32_t vote = ddrAutoStep(dcfg, dst, false, 150u, 50u, 0u);
    assert(vote == 4800000u);
    dst.state = 0;
    // Brief single-tick daemon burst (3 ticks < 8) must NOT upshift to 16.5 GB/s
    for (int i = 0; i < 3; ++i) {
        assert(ddrAutoStep(dcfg, dst, false, 900u, 0u, 0u) == 0u);
    }
    // Quiet tick clears upStreak
    assert(ddrAutoStep(dcfg, dst, false, 100u, 0u, 0u) == 0u && dst.upStreak == 0u);
    // Touch/UI immediately boosts to 16.5 GB/s on tick 1
    assert(ddrAutoStep(dcfg, dst, true, 50u, 0u, 0u) == 16500000u);
    dst.state = 1;
    // Sustained idle with periodic 1-tick background spikes still converges down to 4.8 GB/s!
    uint32_t downVote = 0u;
    for (int i = 0; i < 60; ++i) {
        bool spike = (i % 15 == 7); // 1-tick daemon hiccup every ~180ms
        uint32_t v = ddrAutoStep(dcfg, dst, false, spike ? 850u : 120u, 0u, 0u);
        if (v != 0u) { downVote = v; dst.state = 0; break; }
    }
    assert(downVote == 4800000u && dst.state == 0);
    // Sustained GPU busy >= 35% for 8 ticks upshifts to 16.5 GB/s
    uint32_t gpuUp = 0u;
    for (int i = 0; i < 8; ++i) {
        gpuUp = ddrAutoStep(dcfg, dst, false, 100u, 0u, 60u);
    }
    assert(gpuUp == 16500000u);
}

static void testWave1ThermalProfiles() {
    // 1. Verify Balanced / Perf / Legacy presets
    const auto &bal = thermalPolicyParams(kThermalProfileBalanced);
    const auto &prf = thermalPolicyParams(kThermalProfilePerf);
    const auto &leg = thermalPolicyParams(kThermalProfileLegacy);
    assert(bal.gpuDecoupleDie && bal.gpuPassiveDeciC == 860 && bal.gpuCoolDeciC == 810);
    assert(bal.dieSoftDeciC == 860 && bal.dieCoolDeciC == 900 && bal.dieHotDeciC == 940 &&
           bal.mcHotCapKhz[0] == 2800000u && bal.mcHotCapKhz[1] == 2500000u);
    assert(prf.gpuDecoupleDie && prf.gpuPassiveDeciC == 980 && prf.gpuCoolDeciC == 930 && prf.shellOffsetDeciC == -20);
    assert(prf.dieSoftDeciC == 880 && prf.dieCoolDeciC == 920 && prf.dieHotDeciC == 950 &&
           prf.mcHotCapKhz[0] == 0u && prf.mcHotCapKhz[1] == 0u);
    assert(!leg.gpuDecoupleDie && leg.dieSoftDeciC == 750 && leg.mcHotCapKhz[0] == 2500000u && leg.mcHotCapKhz[1] == 2400000u);

    // No round of the GPU clock governor comes late while its heat limit can act or has not let go yet, nor without a reading.
    for (const ThermalPolicyParams *pol : {&bal, &prf, &leg}) {
        for (int32_t t = pol->gpuCoolDeciC; t <= 1300; ++t) assert(!gpuMayPause(t, pol->gpuCoolDeciC));
        assert(!gpuMayPause(kTsensInvalidDeciC, pol->gpuCoolDeciC) && gpuMayPause(pol->gpuCoolDeciC - 1, pol->gpuCoolDeciC) && gpuMayPause(350, pol->gpuCoolDeciC));
    }

    // 2. Profile diePressure hysteresis: Balanced stays p=0 up to 93.9 C (94/100/106 C, 5 C hyst)
    uint8_t dp = 0u;
    dp = diePressureStepProfile(930, dp, bal); assert(dp == 0u);
    dp = diePressureStepProfile(940, dp, bal); assert(dp == 1u);
    dp = diePressureStepProfile(900, dp, bal); assert(dp == 1u); // >= 89 C hyst
    dp = diePressureStepProfile(880, dp, bal); assert(dp == 0u); // < 89 C
    dp = diePressureStepProfile(950, 0u, prf); assert(dp == 0u); // Perf stays p=0 at 95 C
    dp = diePressureStepProfile(960, 0u, prf); assert(dp == 1u);

    // 3. CPU ThermalDomainCap with Balanced (86/90/94 C) vs Legacy (75/85/90 C):
    //    At steady 79 C, Balanced stays fully uncapped (topSustained=20), while Legacy drops!
    ThermalDomainCap tcBal = {}, tcLeg = {};
    tcBal.init(20u, 11u);
    tcLeg.init(20u, 11u);
    for (int i = 0; i < 8; ++i) {
        tcBal.step20ms(790, (i % 8) == 0, static_cast<uint64_t>(i) * 12ULL,
                       bal.dieSoftDeciC, bal.dieCoolDeciC, bal.dieHotDeciC);
        tcLeg.step20ms(790, (i % 8) == 0, static_cast<uint64_t>(i) * 12ULL,
                       leg.dieSoftDeciC, leg.dieCoolDeciC, leg.dieHotDeciC);
    }
    assert(tcBal.effectiveCeiling() == 20u);
    assert(tcLeg.effectiveCeiling() < 20u);
    // Safety net preserved in Perf: 114 C hard floor still forces capIdx=0
    ThermalDomainCap tcSafe = {};
    tcSafe.init(20u, 11u);
    tcSafe.step20ms(1140, true, 100ULL, prf.dieSoftDeciC, prf.dieCoolDeciC, prf.dieHotDeciC);
    assert(tcSafe.effectiveCeiling() == 0u);

    // 4. GPU DCVS decoupling: NO 75 C / 795 MHz sawtooth; smooth 1-OPP glide in deadband
    static constexpr uint32_t kOppMhz[18] = {
        0, 195, 301, 403, 500, 589, 646, 714, 732, 795, 826, 891, 925, 975, 1025, 1075, 1150, 1225
    };
    GpuDcvsState g = {};
    g.init(17u, 17u, 5u);
    // At 83 C GPU die with shellPressure=0 (Balanced decoupled), GPU holds 1225 MHz (OPP 17)
    uint32_t opp = gpuDcvsStep(kOppMhz, g, 15500000ULL, 16000000ULL, true, false, 830, true,
                               0u, 100ULL, 85u, bal.gpuPassiveDeciC, bal.gpuCoolDeciC, bal.gpuShellCapMhz);
    assert(opp == 17u);
    // At 86 C GPU die (Balanced passive trip): steps down smoothly 1 OPP per 100ms (17 -> 16 -> 15)
    opp = gpuDcvsStep(kOppMhz, g, 15500000ULL, 16000000ULL, true, false, 860, true,
                      0u, 200ULL, 85u, bal.gpuPassiveDeciC, bal.gpuCoolDeciC, bal.gpuShellCapMhz);
    assert(opp == 16u);
    opp = gpuDcvsStep(kOppMhz, g, 15500000ULL, 16000000ULL, true, false, 865, true,
                      0u, 300ULL, 85u, bal.gpuPassiveDeciC, bal.gpuCoolDeciC, bal.gpuShellCapMhz);
    assert(opp == 15u);
    // Inside 81..86 C deadband (83.5 C): holds steady at OPP 15 with ZERO sawtooth oscillation!
    for (uint64_t t = 400ULL; t <= 5000ULL; t += 100ULL) {
        opp = gpuDcvsStep(kOppMhz, g, 15500000ULL, 16000000ULL, true, false, 835, true,
                          0u, t, 85u, bal.gpuPassiveDeciC, bal.gpuCoolDeciC, bal.gpuShellCapMhz);
        assert(opp == 15u);
    }
    // 5. Runtime profile switch Balanced -> Perf inside 93..98 C deadband MUST reset thermalCapOpp
    uint32_t gpuGen = 0u;
    assert(!gpuDcvsSyncProfileGen(g, gpuGen, 0u));
    assert(g.thermalCapOpp == 15u);
    assert(gpuDcvsSyncProfileGen(g, gpuGen, 1u)); // switched to Perf!
    assert(g.thermalCapOpp == 17u && gpuGen == 1u);
    // At 95.0 C (inside Perf 93..98 C deadband), GPU immediately runs uncapped OPP 17 instead of trapping at OPP 15
    opp = gpuDcvsStep(kOppMhz, g, 15500000ULL, 16000000ULL, true, false, 950, true,
                      0u, 5100ULL, 85u, prf.gpuPassiveDeciC, prf.gpuCoolDeciC, prf.gpuShellCapMhz);
    assert(opp == 17u);

    // 6. Stage 2 shellPressure=1 caps Balanced to 826 MHz (OPP 10) vs Perf to 891 MHz (OPP 11)
    GpuDcvsState gB = {}, gP = {};
    gB.init(17u, 17u, 5u);
    gP.init(17u, 17u, 5u);
    assert(gpuDcvsStep(kOppMhz, gB, 15500000ULL, 16000000ULL, true, false, 700, false,
                       1u, 100ULL, 85u, bal.gpuPassiveDeciC, bal.gpuCoolDeciC, bal.gpuShellCapMhz) == 10u);
    assert(gpuDcvsStep(kOppMhz, gP, 15500000ULL, 16000000ULL, true, false, 700, false,
                       1u, 100ULL, 85u, prf.gpuPassiveDeciC, prf.gpuCoolDeciC, prf.gpuShellCapMhz) == 11u);
}

static void testWave1CpuOnlyDdrAuto() {
    DdrCpuAutoConfig cfg{};
    DdrAutoState st{};

    // 1. Lazy idle: emits ZERO unsolicited RPMh votes at idle (bit-for-bit identical to ddr=0)
    for (int i = 0; i < 50; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 200u, 50u, 400u, 0u) == 0u);
    }
    assert(st.state == -1);

    // 2. 120 Hz heavy full-screen Metal (opd-bench-120hz: GPU 75%, WS ~65% -> sumBusy 1100):
    //    MUST NOT upshift (zero +462.9 mW docs/33 T-4.2 regression!)
    for (int i = 0; i < 100; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 650u, 100u, 1100u, 75u) == 0u);
    }
    assert(st.state == -1);

    // 3. WorkBuddy / 120 Hz heavy Metal (GPU 65%, 1 core hot 920, sumBusy 2800 < 3200): defers to GMU!
    for (int i = 0; i < 100; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 920u, 150u, 2800u, 65u) == 0u);
    }
    assert(st.state == -1);

    // 4. Wave 4 T4.2: Brief single-core lit-idle daemon burst (9 ticks = 108 ms < 10 ticks = 120 ms)
    //    or sub-900 permille busy at GPU=0: ignored! Eliminates false idle DDR upshifts.
    for (int i = 0; i < 9; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 920u, 0u, 920u, 0u, false) == 0u);
    }
    assert(ddrAutoStepCpuOnly(cfg, st, 150u, 0u, 200u, 0u, false) == 0u && st.upStreak == 0u);
    for (int i = 0; i < 20; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 880u, 0u, 880u, 0u, false) == 0u);
    }

    // 4b. Touch/fast-swap single-core UI spike (uiActive=true): strictly blocked from DDR upshift!
    for (int i = 0; i < 50; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 950u, 0u, 950u, 0u, true) == 0u);
    }
    assert(st.state == -1);

    // 5. Sustained single-core CPU memory sweep (GPU=0%, !uiActive, busiestPerf=920 for 10 ticks = 120 ms):
    //    upshifts cleanly to 16.5 GB/s!
    uint32_t up = 0u;
    for (int i = 0; i < 9; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 920u, 0u, 920u, 0u, false) == 0u);
    }
    up = ddrAutoStepCpuOnly(cfg, st, 920u, 0u, 920u, 0u, false);
    assert(up == 16500000u);
    st.state = 1;

    // 5b. Multi-core pure CPU sweep (GPU=0%, sumBusy=2200 >= 1800) still upshifts fast in 5 ticks (60 ms)!
    DdrAutoState stMc = {};
    uint32_t mcUp = 0u;
    for (int i = 0; i < 4; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, stMc, 800u, 600u, 2200u, 0u, false) == 0u);
    }
    mcUp = ddrAutoStepCpuOnly(cfg, stMc, 800u, 600u, 2200u, 0u, false);
    assert(mcUp == 16500000u);

    // 6. Quiet cooldown (with periodic 1-tick spikes) converges down to safe lit floor 4.8 GB/s
    uint32_t dn = 0u;
    for (int i = 0; i < 60; ++i) {
        bool spike = (i % 15 == 7);
        uint32_t v = ddrAutoStepCpuOnly(cfg, st, spike ? 900u : 150u, 0u, spike ? 900u : 200u, 0u);
        if (v != 0u) { dn = v; st.state = 0; break; }
    }
    assert(dn == 4800000u && st.state == 0);

    // 7. True CPU+GPU dual-burn (GPU 90% + 8-core CPU sumBusy 6500 >= 3200): upshifts to 16.5 GB/s!
    uint32_t dualUp = 0u;
    for (int i = 0; i < 5; ++i) {
        dualUp = ddrAutoStepCpuOnly(cfg, st, 950u, 950u, 6500u, 90u);
    }
    assert(dualUp == 16500000u);

    // 7b. Wave 4B P0 UFS DMA read interconnect guard: ufsActive=true triggers 0-tick upshift
    //     even when CPU is idle and GPU/UI are active, then cleanly decays back to 4.8G after 40 ticks (480 ms)!
    DdrAutoState stUfs = { 0, 0u, 0u };
    assert(ddrAutoStepCpuOnly(cfg, stUfs, 50u, 0u, 80u, 70u, true, true) == 16500000u);
    stUfs.state = 1;
    // Sustained UFS activity holds state=1 with downStreak=0
    assert(ddrAutoStepCpuOnly(cfg, stUfs, 50u, 0u, 80u, 70u, true, true) == 0u && stUfs.downStreak == 0u);
    // Once UFS burst stops, decays back to 4.8 GB/s in exactly downStreakTicks (40 ticks = 480 ms)
    for (uint32_t i = 0; i + 1u < cfg.downStreakTicks; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, stUfs, 50u, 0u, 80u, 0u, false, false) == 0u);
    }
    assert(ddrAutoStepCpuOnly(cfg, stUfs, 50u, 0u, 80u, 0u, false, false) == 4800000u);

    // 7c. K4.2 (docs/36): Active real touch/keyboard input holds state=1 (no mid-burst
    //     16.5 <-> 4.8 GB/s thrashing), never upshifts unsolicited from state=0, and cleanly
    //     downshifts back to 4.8 GB/s in 40 ticks (480 ms) once input stops (0 idle power cost!).
    DdrAutoState stIn = { 0, 0u, 0u };
    for (int i = 0; i < 20; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, stIn, 200u, 100u, 400u, 0u, true, false, true) == 0u);
    }
    assert(stIn.state == 0);
    stIn.state = 1;
    for (int i = 0; i < 60; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, stIn, 200u, 100u, 400u, 0u, true, false, true) == 0u);
        assert(stIn.downStreak == 0u);
    }
    for (uint32_t i = 0; i + 1u < cfg.downStreakTicks; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, stIn, 200u, 100u, 400u, 0u, false, false, false) == 0u);
    }
    assert(ddrAutoStepCpuOnly(cfg, stIn, 200u, 100u, 400u, 0u, false, false, false) == 4800000u);

    // 8. State sync after redundant auto=1 or manual 16.5G vote prevents permanent 16.5G pinning
    DdrAutoState stSync = { -1, 0u, 0u };
    ddrAutoSyncState(cfg, stSync, 16500000u);
    assert(stSync.state == 1);
    uint32_t syncDn = 0u;
    for (int i = 0; i < 45; ++i) {
        uint32_t v = ddrAutoStepCpuOnly(cfg, stSync, 100u, 50u, 200u, 0u);
        if (v != 0u) { syncDn = v; break; }
    }
    assert(syncDn == 4800000u);
    // Sync at 0 kbps preserves lazy idle state=-1
    DdrAutoState stIdle = { -1, 0u, 0u };
    ddrAutoSyncState(cfg, stIdle, 0u);
    assert(stIdle.state == -1);

    // 9. Wave 2 T2.1 one-hot BCM mask encoding & continuous ACV reconciliation
    assert(cfg.acvPerfMask == 4u && cfg.upSumBusyPermille == 3200u);
    assert(rpmhBcmMaskVoteWord(cfg.acvPerfMask, true)  == 0x60000004u);
    assert(rpmhBcmMaskVoteWord(0x8u, true)  == 0x60000008u);
    assert(rpmhBcmMaskVoteWord(0x4u, true)  == 0x60000004u);
    assert(rpmhBcmMaskVoteWord(0x8u, false) == 0x40000000u);
    assert(rpmhBcmMaskVoteWord(0x0u, true)  == 0x40000000u);
    assert(ddrAcvDesiredMask(1, 4u) == 4u);
    assert(ddrAcvDesiredMask(1, 0u) == 0u); // hot-disable `ddr acv auto 0` while state==1
    assert(ddrAcvDesiredMask(1, 8u) == 8u); // live mask switch 4 -> 8 while state==1
    assert(ddrAcvDesiredMask(0, 4u) == 0u); // released at 4.8G low floor
    assert(ddrAcvDesiredMask(-1, 4u) == 0u); // released at unvoted idle
}

static void testWave3AThermalNtcRoDecoders() {
    assert(isAllowedThermalNtcPpid(kSpmiPpidAdcSdam0));
    assert(isAllowedThermalNtcPpid(kSpmiPpidAdcSdam1));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm8550Alarm));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm8550veDAlarm));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm8550veFAlarm));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm8550veGAlarm));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm7550baAlarm));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm8550veIAlarm));
    assert(!isAllowedThermalNtcPpid(0x071u)); // RTC SDAM not in thermal NTC whitelist
    assert(!isAllowedThermalNtcPpid(0x013u)); // PON not in thermal NTC whitelist
    assert(!isAllowedThermalNtcPpid(0x38au)); // BT_EN not in thermal NTC whitelist

    uint8_t sdam[256] = {};
    sdam[0x04] = 0x2eu; // SDAM perph type
    sdam[0x05] = 0x01u;
    sdam[0x44] = 0x04u; // 4 * 32 = 128 B
    sdam[0x45] = 0x01u; // HS ready
    sdam[0x46] = 0x02u;
    sdam[0x4f] = 0x01u; // SID 1 (PM8550)
    sdam[0x50] = 0x00u;
    sdam[0x54] = 0x48u; // board_ntc_usr (0x148)
    sdam[0x55] = 0xc8u; // 200 us settle
    sdam[0x5c] = 0x34u; sdam[0x5d] = 0x12u; // chData[0] = 0x1234
    sdam[0x5e] = 0x78u; sdam[0x5f] = 0x56u; // chData[1] = 0x5678
    sdam[0xe5] = 0x00u; // CONV_REQ idle
    Adc5Gen3SdamSnapshot snap = {};
    decodeAdc5Gen3SdamRo(sdam, snap);
    assert(snap.perphType == 0x2eu && snap.perphSubtype == 0x01u);
    assert(snap.sdamSizeBytes == 128u);
    assert(snap.hs == 0x01u && snap.status1 == 0x02u);
    assert(snap.sid == 0x01u && snap.chSel == 0x48u && snap.delayCtl == 0xc8u);
    assert(snap.chData[0] == 0x1234u && snap.chData[1] == 0x5678u && snap.chData[2] == 0u);
    assert(snap.nonZeroPayloadBytes == 10u);

    assert(decodePmicTempAlarmStage(0x00u) == 0u);
    assert(decodePmicTempAlarmStage(0x81u) == 1u);
    assert(decodePmicTempAlarmStage(0xfau) == 2u);
    assert(decodePmicTempAlarmStage(0xffu) == 3u);
}

static void testWave3BAdc5Gen3Ntc() {
    // 1. Strict adc-sdam0 write offset whitelist (NEVER allows header 0x40..0x44 or TM regs)
    assert(isAllowedAdc5Sdam0WriteOff(0x4bu));
    assert(isAllowedAdc5Sdam0WriteOff(0x4eu));
    for (uint8_t off = 0x4fu; off <= 0x55u; ++off) assert(isAllowedAdc5Sdam0WriteOff(off));
    assert(isAllowedAdc5Sdam0WriteOff(0xe5u));
    assert(!isAllowedAdc5Sdam0WriteOff(0x40u));
    assert(!isAllowedAdc5Sdam0WriteOff(0x44u));
    assert(!isAllowedAdc5Sdam0WriteOff(0x45u));
    assert(!isAllowedAdc5Sdam0WriteOff(0x4cu));
    assert(!isAllowedAdc5Sdam0WriteOff(0x56u));
    assert(!isAllowedAdc5Sdam0WriteOff(0x5cu));

    // 2. Immediate PBS config builder (RMW preserves reserved bits)
    const uint8_t cur[7] = { 0x00u, 0x00u, 0x00u, 0xc3u, 0x78u, 0x00u, 0xf0u };
    Adc5Gen3ImmediateCfg cfg = {};
    buildAdc5Gen3ImmediateCfg(kAdc5ChBoardNtc, cur, cfg);
    assert(cfg.regs[0] == 0x01u); // SID 1
    assert(cfg.regs[1] == 0x80u); // EN_CTL=1, slot 0
    assert(cfg.regs[2] == 0x01u); // immediate timer
    assert(cfg.regs[3] == 0xdbu); // (0xc3 & 0xc3) | 0x18
    assert(cfg.regs[4] == 0xf8u); // (0x78 & 0x78) | 0x80
    assert(cfg.regs[5] == 0x48u); // board_ntc_usr
    assert(cfg.regs[6] == 0xf2u); // (0xf0 & 0xf0) | 0x02

    // 3. Exact live OPD2515 Stock Android Q10 verification vectors (thermal_and_iio_live.txt)
    struct Vec { uint16_t raw; int32_t wantQ10; int32_t wantDeciC; };
    static constexpr Vec kVecs[] = {
        { 0x2000u,  25600,  250 }, // R = 100k exact -> 25.0 C
        { 0x1c71u,  30513,  298 }, // board_ntc_usr live
        { 0x1c02u,  31128,  304 }, // oled_ntc_usr live
        { 0x1b70u,  31939,  312 }, // sys-therm-0 live
        { 0x19d8u,  34257,  335 }, // sys-therm-3 live
        { 0x1b4cu,  32143,  314 }, // wlan_ntc_usr live
        { 0x1a09u,  33972,  332 }, // sys-therm-8 live
        { 0x3e88u, -40960, -400 }, // unpopulated open circuit (-40.0 C)
    };
    for (unsigned i = 0u; i < sizeof(kVecs) / sizeof(kVecs[0]); ++i) {
        int32_t q10 = 0, deci = 0;
        assert(scaleVadc7ThermQ10(kVecs[i].raw, q10));
        assert(q10 == kVecs[i].wantQ10);
        assert(scaleVadc7ThermDeciC(kVecs[i].raw, deci));
        assert(deci == kVecs[i].wantDeciC);
    }
    int32_t dummy = 0;
    assert(!scaleVadc7ThermQ10(0x4000u, dummy));
    assert(!scaleVadc7ThermQ10(0x8000u, dummy));
    assert(!scaleVadc7ThermDeciC(0xffffu, dummy));

    // 4. Stage 2 chassis shell selection (M3-2 calibrated 60/40 blend + 47..48C PCB takeover) & fallback to bat + 2.0 C
    bool usedNtc = false;
    // board < oled: returns oled directly
    assert(selectChassisShellTempDeciC(true, true, 298, true, 304, true, 2960, &usedNtc) == 304 && usedNtc);
    // Dual valid normal zone: 60% OLED + 40% board (rounded)
    assert(selectChassisShellTempDeciC(true, true, 362, true, 339, true, 3500, &usedNtc) == 348 && usedNtc);
    // Stock Android .310 reference (board=37.1C, oled=34.7C -> 35.7C, tracks shell_back=35.9C / shell_frame=36.1C)
    assert(selectChassisShellTempDeciC(true, true, 371, true, 347, true, 3500, &usedNtc) == 357 && usedNtc);
    // Heavy sustained load (board=42.4C, oled=35.8C -> 38.4C, stays < 39.0C gear 6, avoids premature 1862MHz cap!)
    assert(selectChassisShellTempDeciC(true, true, 424, true, 358, true, 3600, &usedNtc) == 384 && usedNtc);
    // Smooth monotonic ramp across 47.0..48.0 C PCB safety zone -> full board_ntc takeover at >= 48.0 C
    const int32_t s470 = selectChassisShellTempDeciC(true, true, 470, true, 380, true, 3700, &usedNtc);
    const int32_t s475 = selectChassisShellTempDeciC(true, true, 475, true, 380, true, 3700, &usedNtc);
    const int32_t s480 = selectChassisShellTempDeciC(true, true, 480, true, 380, true, 3700, &usedNtc);
    const int32_t s505 = selectChassisShellTempDeciC(true, true, 505, true, 390, true, 3800, &usedNtc);
    assert(s470 == 416 && s475 > s470 && s475 < 475 && s480 == 480 && s505 == 505 && usedNtc);
    // Open-circuit (-40 C) rejected -> falls back to other valid NTC or battery + 2.0 C
    assert(selectChassisShellTempDeciC(true, true, -400, true, 304, true, 2960, &usedNtc) == 304 && usedNtc);
    assert(selectChassisShellTempDeciC(true, true, 420, true, -400, true, 3500, &usedNtc) == 420 && usedNtc);
    assert(selectChassisShellTempDeciC(true, true, -400, false, 0, true, 2960, &usedNtc) == 316 && !usedNtc);
    // Disabled via runtime hot-switch -> battery + 2.0 C
    assert(selectChassisShellTempDeciC(false, true, 362, true, 339, true, 3500, &usedNtc) == 370 && !usedNtc);
}

static void testWave3BAlorLlccEncoding() {
    // Verified byte-for-byte against OPD2515 msm_kgsl.ko gen8_start & llcc-qcom.ko alor_data + llcc_v6_reg_offset
    assert(gen8GbifScacheCntl1(kAlorLlccGpuScid) == 0x09249249u);
    assert(gen8GbifScacheCntl0(kAlorLlccGpuScid) == 0x02492500u);
    assert(llccV6Attr3Cap(kAlorLlccCpussMaxCapKb, 4u) == 0x4800u);
    assert(llccV6Attr3Cap(kAlorLlccGpuMaxCapKb, 4u) == 0x4800u);
    assert(llccV6Attr3Cap(kAlorLlccHtwMaxCapKb, 4u) == 0x0400u);
    assert(llccV6Attr3Cap(4608u, 0u) == 0u);

    // Wave 4 T4.1: Exact TRP_ATTR1 (0x41010) & per-SCID global flag sign-off for CPUSS / GPU / GPUHTW
    assert(llccV6Attr1(1u, false) == 0x00001000u); // CPUSS fixed_size=0
    assert(llccV6Attr1(1u, true)  == 0x00001100u); // GPU & GPUHTW fixed_size=1
    assert(kAlorLlccCpussSpec.scid == 1u && kAlorLlccCpussSpec.maxCapKb == 4608u);
    assert(kAlorLlccCpussSpec.resWays == 0u && kAlorLlccCpussSpec.bonusWays == 0x00ffffffu);
    assert(kAlorLlccCpussSpec.attr1 == 0x00001000u);
    assert(kAlorLlccCpussSpec.writeScidEn && !kAlorLlccCpussSpec.writeScidCacheableEn && kAlorLlccCpussSpec.staleEn);
    assert(kAlorLlccCpussSpec.mruUncapEn && kAlorLlccCpussSpec.victPrio);

    assert(kAlorLlccGpuSpec.scid == 9u && kAlorLlccGpuSpec.attr1 == 0x00001100u);
    assert(!kAlorLlccGpuSpec.writeScidEn && kAlorLlccGpuSpec.writeScidCacheableEn && !kAlorLlccGpuSpec.staleEn);

    assert(kAlorLlccHtwSpec.scid == 11u && kAlorLlccHtwSpec.maxCapKb == 256u && kAlorLlccHtwSpec.attr1 == 0x00001100u);
    assert(!kAlorLlccHtwSpec.writeScidEn && !kAlorLlccHtwSpec.writeScidCacheableEn && !kAlorLlccHtwSpec.staleEn);
}

static void testWave3BGen8BwDcvs() {
    // 1. Exact 11-level DT bus table + gpubw_mon cur_ab rounding (66.76 GB/s -> 63,700 MB/s -> q=0xda5c)
    assert(kAlorBusTableDdrCount == 11u);
    assert(kAlorBusTableDdr[6] == 10687500u && kAlorBusTableDdr[10] == 18671875u);
    // 2086 beats/us * 32 B = 66,752 MB/s decimal; (2086 * 32 * 1e6) >> 20 = 63,659 -> rounded up to 63,700
    const uint64_t beats16ms = 2086ULL * 16000ULL;
    assert(adrenoGbifBwMbps(beats16ms, 16000000ULL) == 66752u);
    assert(adrenoGbifCurAbMbps(beats16ms, 16000000ULL) == 63700u);
    const uint32_t voteW = adrenoGmuBwVoteWord(10u, 18671875u, false, true, 18671875u, 63700u);
    assert((voteW & 0x1ffu) == 0x10au); // bwIdx=10 + AB_VALID=1
    assert((voteW >> 16) == 0xda56u);   // (63700 * 65536000) / (4 * 18671875) = 55894 = 0xda56

    // The owner's memory preference: no vote stays no vote, never more than stock, never none where there was one.
    for (uint32_t i = 0u; i < 11u; ++i) {
        const uint32_t less = gpuBwPreferred(i, kGpuMemLess, false);
        assert(less <= i && (i == 0u) == (less == 0u) && i - less <= 2u);
        assert(gpuBwPreferred(i, kGpuMemFollow, false) == i && gpuBwPreferred(i, kGpuMemFollow, true) == less);
        assert(gpuBwPreferred(i, kGpuMemStock, true) == i && gpuBwPreferred(i, kGpuMemLess, true) == less);
    }
    assert(gpuBwPreferred(9u, kGpuMemLess, false) == 7u);
    // The largest clock never rounds up and never means "off" (step 0).
    static constexpr uint32_t kMhz[5] = { 0u, 160u, 403u, 826u, 1225u };
    assert(gpuOppAtMost(kMhz, 5u, 1225u) == 4u && gpuOppAtMost(kMhz, 5u, 1224u) == 3u && gpuOppAtMost(kMhz, 5u, 160u) == 1u && gpuOppAtMost(kMhz, 5u, 1u) == 1u);

    // 2. Disabled mode is strict pass-through (zero behavioral change)
    GpuBwDcvsState st = {};
    st.init();
    uint32_t gxCap = 0u, bwIdx = 0u, abMbps = 0u;
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 60000u, 25u, 57200u, false, false, false, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 17u && bwIdx == 7u && abMbps == 0u && st.lastBwMbps == 60000u);

    // 3. Memory-bound gpu_bw_30s (busy=99%, bw=60 GB/s, !uiActive) -> after 6 ticks caps GX=10 (826 MHz), pins bwIdx=10!
    for (int t = 0; t < 6; ++t) {
        gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 60000u, 25u, 57200u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    }
    assert(gxCap == 10u && bwIdx == 10u && abMbps == 57200u && st.capEntries == 1u);

    // 4. Closed-loop BW regression guard: single-tick jitter spike does NOT ratchet/abort;
    //    3 consecutive ticks >8% drop (60000 -> 54000) steps GX cap back UP!
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 65000u, 25u, 62000u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 59500u, 25u, 56700u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 10u && st.bwGuardAborts == 0u); // no ratchet, stays locked at 826 MHz!
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 54000u, 20u, 51500u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 10u && st.bwGuardAborts == 0u); // 1/3 ticks debounced
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 54000u, 20u, 51500u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 10u && st.bwGuardAborts == 0u); // 2/3 ticks debounced
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 54000u, 20u, 51500u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 11u && st.bwGuardAborts == 1u && bwIdx == 10u); // 3/3 ticks triggers guard!

    // 4b. Step-down re-probe recovery (BLOCK 5 fix): after 125 consecutive stable high-BW ticks (~2.0s)
    //     without dipping, gxCap steps cleanly back down toward floorOpp (11 -> 10) instead of ratcheting forever.
    for (int t = 0; t < 124; ++t) {
        gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 60000u, 25u, 57200u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    }
    assert(gxCap == 11u);
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 60000u, 25u, 57200u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 10u && bwIdx == 10u);

    // 5. uiActive (120 Hz Metal / touch) IMMEDIATELY clears GX cap (zero UI impact)
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 60000u, 25u, 57200u, true, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 17u);

    // 6. Compute-bound gpu_alu_180s (busy=99%, bw=2 GB/s) -> NEVER enters memory-bound cap
    st.init();
    for (int t = 0; t < 20; ++t) {
        gpuBwDcvsStep(st, 10u, 10u, 17u, 99u, 2000u, 1u, 1900u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    }
    assert(gxCap == 17u && bwIdx == 10u && st.capEntries == 0u);
}

static void testWave4BBgCapPolicy() {
    BgCapConfig cfg = {};
    BgCapState st = {};
    st.init();

    // 1. Pure BG on Perf cluster requires enterTicks=2 consecutive ticks (24 ms)
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == 0u && !st.active);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == cfg.capKhz && st.active && st.capTicks == 1u);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == cfg.capKhz && st.capTicks == 2u);

    // 2. Instant 0-tick release when ANY FG/IN/DF/RT/other-KERNEL work arrives (even alongside BG)
    assert(bgCapStep(cfg, st, kQosMaskBg | kQosMaskFg, true, false) == 0u && !st.active);
    // Re-enter cleanly once FG clears
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == 0u && !st.active);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == cfg.capKhz && st.active);

    // 3. Instant 0-tick release on uiActive (touch / HID / 120 Hz fast-swap)
    assert(bgCapStep(cfg, st, kQosMaskBg, true, true) == 0u && !st.active);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == 0u && !st.active);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == cfg.capKhz && st.active);

    // 4. Default includeUtility=false releases immediately on UTILITY; includeUtility=true caps UT
    assert(bgCapStep(cfg, st, kQosMaskBg | kQosMaskUt, true, false) == 0u && !st.active);
    cfg.includeUtility = true;
    assert(bgCapStep(cfg, st, kQosMaskUt, true, false) == 0u && !st.active);
    assert(bgCapStep(cfg, st, kQosMaskUt, true, false) == cfg.capKhz && st.active);
    cfg.includeUtility = false;

    // 5. Idle decay clears cap cleanly after idleExitTicks=2 ticks (24 ms)
    assert(bgCapStep(cfg, st, 0u, true, false) == cfg.capKhz && st.active);
    assert(bgCapStep(cfg, st, 0u, true, false) == 0u && !st.active);

    // 6. Hot-toggle off (`freq bgcap off`) releases immediately
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == 0u);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == cfg.capKhz && st.active);
    assert(bgCapStep(cfg, st, kQosMaskBg, false, false) == 0u && !st.active);
}

static void testGov12msTickTimingContracts() {
    // Independent wall-time contracts for the 12 ms governor tick (`govThreadMain` 12 ms sleep,
    // aligned with `isBase100ms` every 8 ticks = 96 ms and shell refresh every 400 ticks = 4.8 s):
    //   1. CPU governor downshift quiet hold >= 80 ms (7 x 12 ms = 84 ms, must NOT drop at 48 ms).
    //   2. Predictive thermal ceiling look-ahead window ~100 ms (8 x 12 ms = 96 ms, must NOT evict at 60 ms).
    //   3. Die overtemp hard-shutdown debounce ~100 ms (8 x 12 ms = 96 ms, must NOT latch at 60 ms).
    static constexpr uint64_t kTickMs = 12ULL;

    // 1. CPU governor quiet hold >= 80 ms at 12 ms tick
    static constexpr uint32_t kPerfKhz[8] = {
        384000, 556800, 768000, 960000, 1152000, 1324800, 1497600, 1651200
    };
    ScmiPerfLevel lvls[8] = {};
    for (uint32_t i = 0; i < 8u; ++i) { lvls[i].level = i; lvls[i].khz = kPerfKhz[i]; }
    CpuGovConfig cfg = {};
    cfg.headroomPct       = 145u;
    cfg.uiFloorIdx        = 7u;
    cfg.yieldFloorIdx     = 5u;
    cfg.topSustainedIdx   = 7u;
    cfg.maxBoostIdx       = 7u;
    cfg.allowBoost        = false;
    cfg.boostMaxTempDeciC = 860;
    CpuGovDomainState st = {};
    st.curIdx = 7u;

    // Quiet ticks 1..6 (12..72 ms < 80 ms): MUST hold current OPP
    for (uint32_t tick = 1u; tick <= 6u; ++tick) {
        const uint32_t idx = cpuGovStep(lvls, 8u, cfg, st, 20u, 450, 7u, 7u, 0u, false, false);
        assert(idx == 7u && (tick * kTickMs) < 80ULL);
    }
    // Tick 7 (84 ms >= 80 ms): MUST drop to 384 MHz (idx 0)
    assert(cpuGovStep(lvls, 8u, cfg, st, 20u, 450, 7u, 7u, 0u, false, false) == 0u);

    // 2. Predictive thermal ceiling ~100 ms look-ahead window at 12 ms tick
    ThermalDomainCap tc = {};
    tc.init(20u, 11u);
    uint64_t nowMs = 0ULL;
    for (uint32_t i = 0u; i < 8u; ++i) {
        tc.step20ms(600, (i % 8u) == 0u, nowMs);
        nowMs += kTickMs;
    }
    assert(tc.effectiveCeiling() == 20u);
    // Step +16 C (60 -> 76 C) and hold 76 C across the 96 ms (8-tick) look-ahead window:
    // 60 C MUST remain in history for ticks 1..8 (pred = 76 + 16 = 92 C -> pceil stays 11),
    // and once the 8-tick window expires on tick 9 (96 ms later), pceil MUST begin recovering (+1 -> 12).
    for (uint32_t i = 1u; i <= 8u; ++i) {
        tc.step20ms(760, false, nowMs);
        assert(tc.pceilIdx == 11u);
        nowMs += kTickMs;
    }
    tc.step20ms(760, false, nowMs);
    assert(tc.pceilIdx == 12u);

    // 3. Hard die shutdown ~100 ms debounce at 12 ms tick
    ThermalShutdownTracker sd = {};
    sd.init();
    for (uint32_t tick = 1u; tick <= 7u; ++tick) {
        assert(sd.stepDie(1200) == 0u && (tick * kTickMs) < 96ULL);
    }
    assert(sd.stepDie(1200) == 1u); // 8th consecutive 12 ms tick (96 ms) -> latched
}

static void testDiskFloor() {
    DiskFloor f = {};
    uint32_t c = 5000000u;
    assert(f.step(c, 12u, 0u) == 0u);                               // the first look: what was before says nothing
    for (unsigned i = 0u; i < 50u; ++i) assert(f.step(c += 2u, 12u, 0u) == 0u);   // now and then a request, 170 a second
    assert(f.step(c += 3u, 12u, 0u) == 1700000u);
    uint32_t top = 0u;
    for (unsigned i = 0u; i < 40u; ++i) { const uint32_t khz = f.step(c += 15u, 12u, 0u); assert(khz >= top); top = khz; }
    assert(top == 2700000u);                                        // a copy goes on: higher
    // A gap shorter than 60 ms changes little, then it is over.
    for (unsigned i = 0u; i < 4u; ++i) assert(f.step(c, 12u, 0u) == 2700000u);
    assert(f.step(c, 12u, 0u) == 0u);
    assert(f.step(c += 9u, 12u, kDiskFloorOff) == 0u);              // switched off, it still knows
    assert(f.step(c += 9u, 12u, 2000u) == 3000000u);
    // Long looks in the dark: 20 requests in 200 ms are few, 60 are not.
    DiskFloor dark = {};
    (void)dark.step(0u, 200u, 0u);
    assert(dark.step(20u, 200u, 0u) == 0u && dark.step(80u, 200u, 0u) == 1700000u && dark.step(80u, 200u, 0u) == 0u);
    // The cores rest lightly only while the storage works, the screen is on and nothing is hot. A touch asks for 30 ms, never less here.
    assert(diskAwakeMs(1700000u, false, 1u, false) >= 30u && diskAwakeMs(0u, false, 0u, false) == 0u);
    assert(diskAwakeMs(1700000u, true, 0u, false) == 0u && diskAwakeMs(1700000u, false, 2u, false) == 0u && diskAwakeMs(1700000u, false, 0u, true) == 0u);
    // The counter turns over.
    DiskFloor over = {};
    (void)over.step(0xfffffffeu, 12u, 0u);
    assert(over.step(4u, 12u, 0u) == 1700000u);
}

static void testPowerModes() {
    // Until somebody chooses nothing is different: the default profile, and busy threads stay where patch 0033 puts them.
    assert(kPowerAtStart == kPowerNone && powerModeBusyToPrime(kPowerNone) && !powerModeBusyToPrime(kPowerSaver) && powerModeBusyToPrime(kPowerStock));
    // A mode has its own profile; without one, also after one, the profile chosen by hand is in force.
    for (uint8_t own = kThermalProfileBalanced; own <= kThermalProfileLegacy; ++own) {
        assert(powerModeProfile(kPowerNone, own) == own && powerModeProfile(kPowerFree, own) == kThermalProfileFree);
        assert(powerModeProfile(kPowerStock, own) == kThermalProfileBalanced && powerModeProfile(kPowerSaver, own) == kThermalProfileBalanced);
    }
    // Stock: 24 levels, limit at 13. Full speed for 50 ms, then a step every 50..60 ms down to the limit, never below; up again after rest.
    CpuBounce b = {};
    uint32_t cap = 23u, ms = 0u;
    while (cap > 13u && ms < 5000u) { cap = cpuBounceStep(b, 23u, 13u, cap, 12u, false); ms += 12u; if (ms < 48u) assert(cap == 23u); }
    assert(cap == 13u && ms >= 500u && ms <= 700u);   // recorded on Android: 0.6 s
    for (uint32_t i = 0; i < 100u; ++i) assert(cpuBounceStep(b, 23u, 13u, 13u, 12u, false) == 13u);
    ms = 0u;
    while (cap < 23u && ms < 5000u) { cap = cpuBounceStep(b, 23u, 13u, 2u, 12u, false); ms += 12u; }
    assert(cap == 23u && ms >= 500u && ms <= 1000u);
    for (uint32_t i = 0; i < 100u; ++i) cap = cpuBounceStep(b, 23u, 13u, cap, 12u, false);
    assert(cap == 13u && cpuBounceStep(b, 23u, 13u, cap, 12u, true) == 23u && b.accMs == 0u);   // a touch lifts it at once
    assert(cpuBounceStep(b, 10u, 13u, 10u, 12u, false) == 10u);
    // Free: later than every other profile, but the case still counts and the trips stay below the emergency shutdown
    const ThermalPolicyParams &f = thermalPolicyParams(kThermalProfileFree), &n = thermalPolicyParams(kThermalProfileBalanced);
    assert(f.dieSoftDeciC > n.dieSoftDeciC && f.dieHotDeciC <= 960 && f.dieTripDeciC[2] < kThermalShutdownDie && f.shellOffsetDeciC == -60);
    // Its numbers, one by one. Die: the last step down 1 C above the limiter in hardware (95 C, stock device tree), the first 5 C below that limiter, no
    // boost from 94 C on, the pressure levels behind it. Case: 6 C later than balanced (39 C), so 45 C; the stock system tolerates 43 C and takes its
    // first step at 48 C (sys_high_temp_protect_25928.xml). GPU: 98 and 93 C and the two lower caps as in the "perf" profile.
    assert(f.dieSoftDeciC == 900 && f.dieCoolDeciC == 930 && f.dieHotDeciC == 960 && f.boostMaxTempDeciC == 940);
    assert(f.dieTripDeciC[0] == 980 && f.dieTripDeciC[1] == 1040 && f.dieTripDeciC[2] == 1080);
    assert(f.mcHotCapKhz[0] == 0u && f.mcHotCapKhz[1] == 0u && f.gpuDecoupleDie);
    const ThermalPolicyParams &perf = thermalPolicyParams(kThermalProfilePerf);
    assert(f.gpuPassiveDeciC == 980 && f.gpuPassiveDeciC == perf.gpuPassiveDeciC && f.gpuCoolDeciC == 930 && f.gpuCoolDeciC == perf.gpuCoolDeciC);
    assert(f.gpuShellCapMhz[0] == 0u && f.gpuShellCapMhz[1] == 0u && f.gpuShellCapMhz[2] == 732u && f.gpuShellCapMhz[3] == 403u);
    // Charging does not get freer with it.
    ChargeHeat h = {};
    h.init();
    h.stepCase(410);
    assert(h.pressure() == 1u);
    h.stepCase(300);
    h.stepDie(880, false, kThermalProfileFree);
    assert(h.pressure() == 1u);

    // What a lasting full load gets from the governor's own steps, cool and with the case cool: MHz of the middle and the prime cores.
    // Right above each limit there is a level one step of the clock's reference (19.2 MHz) higher, so that no limit can move unnoticed.
    static constexpr uint32_t kKhz[2][11] = {
        { 384000, 1152000, 1536000, 1785600, 1900800, 1920000, 2016000, 2361600, 2380800, 2745600, 3321600 },
        { 384000, 1152000, 1708800, 1862400, 1881600, 2016000, 2227200, 2246400, 2476800, 3436800, 3801600 },
    };
    const auto cpuMhz = [](uint32_t mode, uint32_t d) {
        ScmiPerfLevel l[11] = {};
        for (uint32_t i = 0; i < 11u; ++i) { l[i].level = i; l[i].khz = kKhz[d][i]; }
        CpuGovConfig cfg = {};
        cfg.headroomPct = 145u;
        cfg.topSustainedIdx = d == 0u ? 10u : 9u;
        cfg.maxBoostIdx = 10u;
        cfg.allowBoost = d == 1u;
        cfg.boostMaxTempDeciC = 860;
        CpuGovDomainState st = {};
        CpuBounce bounce = {};
        for (uint32_t i = 0; i < 500u; ++i) {
            const uint32_t top = powerModeTopIdx(mode, l, 11u, d, kStockHoldKhz[d], bounce, st.curIdx, 12u, false);
            cfg.maxBoostIdx = top > cfg.topSustainedIdx ? top : cfg.topSustainedIdx;
            cpuGovStep(l, 11u, cfg, st, 1000u, 500, cfg.topSustainedIdx, top, 0u, false, false);
        }
        return l[st.curIdx].khz / 1000u;
    };
    assert(cpuMhz(kPowerNone, 0u) == 3321u && cpuMhz(kPowerNone, 1u) == 3801u && cpuMhz(kPowerFree, 0u) == 3321u && cpuMhz(kPowerFree, 1u) == 3801u);
    assert(cpuMhz(kPowerStock, 0u) == 2361u && cpuMhz(kPowerStock, 1u) == 2227u);
    assert(cpuMhz(kPowerSaver, 0u) == 1900u && cpuMhz(kPowerSaver, 1u) == 1862u);
    // The same for the GPU, by the pressure of the case: the saver's limit is there without any pressure.
    static constexpr uint32_t kGpuMhz[] = { 0, 195, 301, 403, 500, 589, 646, 714, 732, 795, 826, 891, 925, 975, 1025, 1075, 1150, 1225 };
    const auto gpuMhz = [](const uint32_t *caps, uint8_t pressure) {
        GpuDcvsState st = {};
        st.init(1u);
        for (uint32_t i = 0; i < 200u; ++i) gpuDcvsStep(kGpuMhz, st, 16000000ULL, 16000000ULL, true, false, 500, i % 6u == 0u, pressure, i * 16ULL, 50u, 860, 810, caps);
        return kGpuMhz[st.curOpp];
    };
    assert(gpuMhz(kSaverGpuMhz, 0u) == 826u && gpuMhz(kSaverGpuMhz, 1u) == 826u && gpuMhz(kSaverGpuMhz, 2u) == 646u && gpuMhz(kSaverGpuMhz, 3u) == 403u);
    assert(gpuMhz(n.gpuShellCapMhz, 0u) == 1225u && gpuMhz(n.gpuShellCapMhz, 1u) == 826u && gpuMhz(f.gpuShellCapMhz, 1u) == 1225u);
}

static void testConsoleWords() {
    // kern.opd2515.cmd: only the words on the list. The rest of the console, first of all what switches the protections off, is not reachable.
    const char *w = consoleWordAllowed("s6 wall");
    assert(w && std::strcmp(w, "wall") == 0);
    w = consoleWordAllowed("s6 tune cpu.min 900");
    assert(w && std::strcmp(w, "tune cpu.min 900") == 0);
    for (const char *no : { "", "s", "s6", "s6 ", "s6 wal", "s6 walls", "s6  wall", " s6 wall", "S6 wall", "wall", "thermal gov off", "s6 thermal gov off",
                            "s6 freq gov off", "s6 gpu dcvs off", "s6 pm chg_suspend", "s6 pm", "s6 all", "s6 wifi step power", "swr w 0 0 0", "s6 wall\nthermal gov off" })
        assert(consoleWordAllowed(no) == nullptr);
}

static void testHeatLimits() {
    const ThermalPolicyParams &b = thermalPolicyParams(kThermalProfileBalanced), &f = thermalPolicyParams(kThermalProfileFree);
    ThermalPolicyParams p = thermalPolicyTuned(b, 0u, 0u);
    assert(p.dieHotDeciC == b.dieHotDeciC && p.gpuPassiveDeciC == b.gpuPassiveDeciC && p.boostMaxTempDeciC == b.boostMaxTempDeciC);
    p = thermalPolicyTuned(b, 70u, 75u);
    assert(p.dieSoftDeciC == 660 && p.dieCoolDeciC == 700 && p.dieHotDeciC == 730 && p.gpuPassiveDeciC == 750 && p.gpuCoolDeciC == 700);
    assert(p.dieTripDeciC[2] == b.dieTripDeciC[2] && p.shellOffsetDeciC == b.shellOffsetDeciC);   // the protections stay
    p = thermalPolicyTuned(b, 99u, 120u);   // out of range: the profile's
    assert(p.dieHotDeciC == b.dieHotDeciC && p.gpuPassiveDeciC == b.gpuPassiveDeciC);
    p = thermalPolicyTuned(b, 93u, 98u);
    assert(p.dieHotDeciC <= f.dieHotDeciC && p.gpuPassiveDeciC <= f.gpuPassiveDeciC);
    // A higher limit for the die only together with a higher limiter in hardware, and always below it.
    assert(thermalPolicyTuned(b, 96u, 0u).dieHotDeciC == b.dieHotDeciC);
    p = thermalPolicyTuned(b, 96u, 0u, 100u);
    assert(p.dieCoolDeciC == 960 && p.dieHotDeciC == 990);
    assert(thermalPolicyTuned(b, 97u, 0u, 100u).dieHotDeciC == b.dieHotDeciC && thermalPolicyTuned(b, 96u, 0u, 106u).dieHotDeciC == b.dieHotDeciC);
    for (uint32_t w = 97u; w <= kWallMaxC; ++w) assert(thermalPolicyTuned(b, dieLimitMaxC(w), 0u, w).dieHotDeciC < static_cast<int32_t>(w) * 10);
    p = thermalPolicyTuned(b, 101u, 0u, 105u);
    assert(p.dieHotDeciC == 1040 && p.dieTripDeciC[0] > p.dieHotDeciC && p.dieTripDeciC[0] < p.dieTripDeciC[1] && p.dieTripDeciC[1] < p.dieTripDeciC[2]);
    assert(p.dieTripDeciC[2] < dieOffDeciC(kDieOffMinC));   // braking always comes before the shutdown, however it is set
    // The case: at most 5 C later, for the processor only. Charging still takes its first step down at 41 C.
    assert(caseOffsetDeciC(b, 0u) == b.shellOffsetDeciC && caseOffsetDeciC(b, 5u) == b.shellOffsetDeciC - 50 && caseOffsetDeciC(b, 6u) == b.shellOffsetDeciC);
    ChargeHeat charge = {};
    charge.init();
    charge.stepCase(450);
    assert(shellGearPressure(shellGearStep(-1, 450 + caseOffsetDeciC(b, 5u))) == 0u && charge.pressure() == 2u);
    // Shutdown: 110..125 C, everything else is the stock 120 C, and never as high as the sensors' own power-off at 130 C.
    assert(dieOffDeciC(0u) == 1200 && dieOffDeciC(109u) == 1200 && dieOffDeciC(110u) == 1100 && dieOffDeciC(125u) == 1250);
    assert(dieOffDeciC(126u) == 1200 && dieOffDeciC(150u) == 1200);
    ThermalShutdownTracker sd = {};
    sd.init();
    assert(sd.dieThresholdDeciC == kThermalShutdownDie && sd.batThresholdCentiC == kThermalShutdownBatC);
    sd.dieThresholdDeciC = dieOffDeciC(125u);
    sd.init();   // the governor starts again: the choice stays, the battery's 70 C too
    for (int k = 0; k < 100; ++k) assert(sd.stepDie(1240) == 0u);
    for (int k = 0; k < 7; ++k) assert(sd.stepDie(1250) == 0u);
    assert(sd.stepDie(1250) == 1u && sd.batThresholdCentiC == kThermalShutdownBatC);
}

static void testTunes() {
    // The number of a setting: digits only, 0 for "as the mode says", nothing outside the range. A refused one leaves the value alone.
    uint32_t v = 7u;
    assert(tuneNumber("600", 600u, 2400u, v) && v == 600u && tuneNumber("2400", 600u, 2400u, v) && v == 2400u && tuneNumber("0", 600u, 2400u, v) && v == 0u);
    v = 7u;
    static const char *const kRefused[] = { "", "599", "2401", "-1", "1e3", "900 ", " 900", "900MHz", "4294967896", "99999999999999999999" };   // the ninth is 600 after 32 bits
    for (const char *text : kRefused) assert(!tuneNumber(text, 600u, 2400u, v) && v == 7u);
    uint32_t load = 0u, ms = 0u;
    assert(!cpuHoldLater(load, 0u, true, 12u));   // no delay: the stock rule at once
    for (load = 0u; cpuHoldLater(load, 10000u, true, 12u); ms += 12u) {}
    assert(ms >= 9900u && ms <= 10000u);
    for (int k = 0; k < 100; ++k) assert(!cpuHoldLater(load, 10000u, true, 200u));   // stays down while the load goes on
    for (ms = 0u; ms < 30000u; ms += 12u) (void)cpuHoldLater(load, 10000u, false, 12u);
    assert(load == 0u);
}

static void testGpuLeastClock() {
    // gpu.min under every limit, called as gpuDcvsTick() does: the temperature is read in every sixth tick and is "invalid" in the five between.
    static constexpr uint32_t kMhz[] = { 0, 195, 301, 403, 500, 589, 646, 714, 732, 795, 826, 891, 925, 975, 1025, 1075, 1150, 1225 };
    static constexpr uint32_t kTop = 17u;
    const ThermalPolicyParams &pol = thermalPolicyParams(kThermalProfileBalanced);
    struct Run { GpuDcvsState st; uint32_t highest; };
    const auto run = [&pol](GpuDcvsState st, uint32_t least, int32_t deciC, uint8_t pressure, const uint32_t *caps, uint32_t capOpp, uint64_t busyNs, uint32_t ticks) {
        Run r = { st, 0u };
        for (uint32_t i = 0u; i < ticks; ++i) {
            const bool read = i % 6u == 5u;
            const uint32_t o = gpuDcvsStep(kMhz, r.st, busyNs, 16000000ULL, busyNs != 0ULL, false, read ? deciC : kTsensInvalidDeciC, read, pressure,
                                           i * 16ULL, 80u, pol.gpuPassiveDeciC, pol.gpuCoolDeciC, caps, capOpp, least);
            if (o > r.highest) r.highest = o;
        }
        return r;
    };
    GpuDcvsState cool = {};
    cool.init(1u);
    constexpr uint64_t kLittle = 1600000ULL, kFull = 16000000ULL;   // 10 % busy: without gpu.min the lowest step
    assert(run(cool, 0u, 500, 0u, pol.gpuShellCapMhz, kTop, kLittle, 60u).st.curOpp == 1u);
    assert(run(cool, 646u, 500, 0u, pol.gpuShellCapMhz, kTop, kLittle, 60u).st.curOpp == 6u);
    assert(run(cool, 1225u, 500, 0u, pol.gpuShellCapMhz, kTop, kLittle, 60u).st.curOpp == kTop);
    for (uint32_t cap = 1u; cap <= kTop; ++cap) {   // between "cool" and "too hot" the heat limit stays where it is
        GpuDcvsState warm = cool;
        warm.thermalCapOpp = cap;
        for (const uint64_t busy : { kLittle, kFull }) assert(run(warm, 1225u, 830, 0u, pol.gpuShellCapMhz, kTop, busy, 600u).highest == cap);
        assert(run(cool, 1225u, 500, 0u, pol.gpuShellCapMhz, cap, kFull, 600u).highest == cap);   // gpu.max or the memory rule
    }
    for (const int32_t hot : { 900, 1000, 1160 }) {   // too hot: down to the lowest step and there it stays
        const GpuDcvsState down = run(cool, 1225u, hot, 0u, pol.gpuShellCapMhz, kTop, kFull, 600u).st;
        assert(down.curOpp == 1u && run(down, 1225u, hot, 0u, pol.gpuShellCapMhz, kTop, kFull, 600u).highest == 1u);
    }
    assert(run(cool, 1225u, 500, 0u, kSaverGpuMhz, kTop, kFull, 600u).highest == 10u);                // the saver's 826 MHz
    assert(run(cool, 1225u, 500, 3u, kBlindGpuMhz, kTop, kFull, 600u).highest == 1u);                 // no temperature at all
    assert(run(cool, 1225u, 500, 2u, pol.gpuShellCapMhz, kTop, kLittle, 60u).st.curOpp == 1u);        // warm case: no smallest clock
    assert(run(cool, 1225u, 500, 0u, pol.gpuShellCapMhz, kTop, 0ULL, 60u).st.curOpp == 1u);           // nothing to do
}

static void testBatteryTimeEstimate() {
    static constexpr int32_t kUnk = kBatteryTimeUnknown;

    // 1. Discharging steady-state + EMA spike smoothing + missing-current hold
    BatteryTimeEstimator est = {};
    auto r = est.update(true, false, false, false, true, 50, true, 4000, true, 8059, true, -1000);
    assert(r.timeRemaining == 240 && r.avgTimeToEmpty == 240 && r.avgTimeToFull == kUnk && !r.atWarnLevel);
    assert(est.mode == 1u && est.hasAvg && est.avgMa == 1000);

    // Transient -5000 mA spike is smoothed to (3*1000 + 5000 + 2)/4 = 2000 mA -> 120 min (not 48 min)
    r = est.update(true, false, false, false, true, 50, true, 4000, true, 8059, true, -5000);
    assert(est.avgMa == 2000);
    assert(r.timeRemaining == 120 && r.avgTimeToEmpty == 120 && r.avgTimeToFull == kUnk && !r.atWarnLevel);

    // Missing current sample in same mode retains smoothed EMA
    r = est.update(true, false, false, false, true, 50, true, 4000, true, 8059, false, 0);
    assert(est.avgMa == 2000 && r.timeRemaining == 120 && r.avgTimeToEmpty == 120 && r.avgTimeToFull == kUnk);

    // Return toward -1000 mA: (3*2000 + 1000 + 2)/4 = 1750 mA -> (4000*60 + 875)/1750 = 137 min
    r = est.update(true, false, false, false, true, 50, true, 4000, true, 8059, true, -1000);
    assert(est.avgMa == 1750 && r.timeRemaining == 137 && r.avgTimeToEmpty == 137 && r.avgTimeToFull == kUnk);

    // 2. Discharging low current (< 20 mA) returns 65535; boundary 20 mA estimates normally
    est.reset();
    r = est.update(true, false, false, false, true, 50, true, 100, true, 8059, true, -19);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk && !r.atWarnLevel);
    est.reset();
    r = est.update(true, false, false, false, true, 50, true, 100, true, 8059, true, -20);
    assert(r.timeRemaining == 300 && r.avgTimeToEmpty == 300 && r.avgTimeToFull == kUnk);

    // 3. Discharging upper clamp 1200 min (very low current / large capacity)
    est.reset();
    r = est.update(true, false, false, false, true, 99, true, 8000, true, 8059, true, -20);
    assert(r.timeRemaining == kBatteryTimeMaxMin && r.avgTimeToEmpty == kBatteryTimeMaxMin && r.avgTimeToFull == kUnk);
    est.reset();
    r = est.update(true, false, false, false, true, 99, true, 8000, true, 8059, true, -300);
    assert(r.timeRemaining == kBatteryTimeMaxMin && r.avgTimeToEmpty == kBatteryTimeMaxMin);

    // 4. Discharging lower clamp 1 min when pct > 0 with valid positive capacity
    est.reset();
    r = est.update(true, false, false, false, true, 1, true, 5, true, 8059, true, -1000);
    assert(r.timeRemaining == 1 && r.avgTimeToEmpty == 1 && r.avgTimeToFull == kUnk && r.atWarnLevel);
    est.reset();
    r = est.update(true, false, false, false, true, 1, true, 1, true, 8059, true, -1000);
    assert(r.timeRemaining == 1 && r.avgTimeToEmpty == 1 && r.avgTimeToFull == kUnk && r.atWarnLevel);

    // 4b. Zero / < 1000 uAh curMah conflicting with positive SOC falls back to SOC * maxMah
    assert(batteryResolveCurMah(false, 4000000, true, 50) == -1);
    assert(batteryResolveCurMah(true, -1000, true, 50) == -1);
    assert(batteryResolveCurMah(true, 0, true, 50) == -1);
    assert(batteryResolveCurMah(true, 999, true, 50) == -1);
    assert(batteryResolveCurMah(true, 0, false, 0) == -1);
    assert(batteryResolveCurMah(true, 999, false, 0) == -1);
    assert(batteryResolveCurMah(true, 0, true, 0) == 0);
    assert(batteryResolveCurMah(true, 999, true, 0) == 0);
    assert(batteryResolveCurMah(true, 1000, true, 1) == 1);
    assert(batteryResolveCurMah(true, 4000500, true, 50) == 4000);

    for (int32_t rawCurUah : { 0, 999 }) {
        const int32_t cur50 = batteryResolveCurMah(true, rawCurUah, true, 50);
        assert(cur50 == -1);
        est.reset();
        r = est.update(true, false, false, false, true, 50, cur50 >= 0, cur50, true, 8059, true, -500);
        assert(r.timeRemaining == 484 && r.avgTimeToEmpty == 484 && r.avgTimeToFull == kUnk && !r.atWarnLevel);
        est.reset();
        r = est.update(true, true, true, false, true, 50, cur50 >= 0, cur50, true, 8059, true, 500);
        assert(r.timeRemaining == 483 && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == 483 && !r.atWarnLevel);
        // Without maxMah fallback, returns 65535
        est.reset();
        r = est.update(true, false, false, false, true, 50, cur50 >= 0, cur50, false, 0, true, -500);
        assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk);
        // Genuine 0% SOC preserves empty semantics
        const int32_t cur0 = batteryResolveCurMah(true, rawCurUah, true, 0);
        assert(cur0 == 0);
        est.reset();
        r = est.update(true, false, false, false, true, 0, cur0 >= 0, cur0, true, 8059, true, -500);
        assert(r.timeRemaining == 0 && r.avgTimeToEmpty == 0 && r.avgTimeToFull == kUnk && r.atWarnLevel);
    }
    // Depth-in-defense inside update(): direct hasCurMah=true, curMah=0 with pct=50 also falls back
    est.reset();
    r = est.update(true, false, false, false, true, 50, true, 0, true, 8059, true, -500);
    assert(r.timeRemaining == 484 && r.avgTimeToEmpty == 484 && r.avgTimeToFull == kUnk);
    est.reset();
    r = est.update(true, true, true, false, true, 50, true, 0, true, 8059, true, 500);
    assert(r.timeRemaining == 483 && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == 483);
    est.reset();
    r = est.update(true, false, false, false, true, 50, true, 0, false, 0, true, -500);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk);

    // 4c. Protocol centi-percent SOC decoder (0..10000) validation & rounding boundaries
    int32_t decPct = -99;
    assert(!batteryDecodeSocPct(false, 5000, decPct));
    assert(!batteryDecodeSocPct(true, -1, decPct));
    assert(!batteryDecodeSocPct(true, 10001, decPct));
    assert(batteryDecodeSocPct(true, 0, decPct) && decPct == 0);
    assert(batteryDecodeSocPct(true, 49, decPct) && decPct == 0);
    assert(batteryDecodeSocPct(true, 50, decPct) && decPct == 1);
    assert(batteryDecodeSocPct(true, 1049, decPct) && decPct == 10);
    assert(batteryDecodeSocPct(true, 1050, decPct) && decPct == 11);
    assert(batteryDecodeSocPct(true, 9950, decPct) && decPct == 100);
    assert(batteryDecodeSocPct(true, 10000, decPct) && decPct == 100);

    // 5. Discharging empty (pct == 0 && curMah == 0) returns 0 and resets EMA
    est.reset();
    (void)est.update(true, false, false, false, true, 2, true, 100, true, 8059, true, -500);
    assert(est.hasAvg && est.avgMa == 500);
    r = est.update(true, false, false, false, true, 0, true, 0, true, 8059, true, -500);
    assert(r.timeRemaining == 0 && r.avgTimeToEmpty == 0 && r.avgTimeToFull == kUnk && r.atWarnLevel);
    assert(!est.hasAvg && est.avgMa == 0);
    // Also when curMah missing but pct == 0 and maxMah > 0 -> effCur == 0
    r = est.update(true, false, false, false, true, 0, false, 0, true, 8059, true, -500);
    assert(r.timeRemaining == 0 && r.avgTimeToEmpty == 0 && r.avgTimeToFull == kUnk && r.atWarnLevel);

    // 6. Discharging unplug transient ma >= 0 resets EMA and returns 65535 (while keeping warn)
    est.reset();
    (void)est.update(true, false, false, false, true, 8, true, 600, true, 8059, true, -500);
    assert(est.hasAvg);
    r = est.update(true, false, false, false, true, 8, true, 600, true, 8059, true, 0);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk && r.atWarnLevel);
    assert(!est.hasAvg && est.avgMa == 0);
    (void)est.update(true, false, false, false, true, 8, true, 600, true, 8059, true, -500);
    r = est.update(true, false, false, false, true, 8, true, 600, true, 8059, true, 250);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk && r.atWarnLevel);
    assert(!est.hasAvg && est.avgMa == 0);

    // 7. INT32_MIN current safety (zero UB in raw-uA conversion and EMA saturation)
    assert(batteryRawUaToSignedMa(INT32_MIN) == 2147483);
    assert(batteryRawUaToSignedMa(INT32_MAX) == -2147483);
    assert(batteryRawUaToSignedMa(109000) == -109);
    assert(batteryRawUaToSignedMa(-1486000) == 1486);
    est.reset();
    r = est.update(true, false, false, false, true, 50, true, 4000, true, 8059, true, INT32_MIN);
    assert(est.hasAvg && est.avgMa == INT32_MAX && r.timeRemaining == 1 && r.avgTimeToEmpty == 1 && r.avgTimeToFull == kUnk);
    r = est.update(true, false, false, false, true, 50, true, 4000, true, 8059, true, INT32_MIN);
    assert(est.avgMa == INT32_MAX && r.timeRemaining == 1 && r.avgTimeToEmpty == 1);

    // 8. Charging steady-state: real-device 8001/8059 mAh @ 563 mA -> 6 min, plus 55W SuperVOOC +11773 mA
    est.reset();
    r = est.update(true, true, true, false, true, 99, true, 8001, true, 8059, true, 563);
    assert(r.timeRemaining == 6 && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == 6 && !r.atWarnLevel);
    assert(est.mode == 2u && est.hasAvg && est.avgMa == 563);

    est.reset();
    r = est.update(true, true, true, false, true, 50, true, 4000, true, 8059, true, 11773);
    assert(r.timeRemaining == 21 && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == 21 && !r.atWarnLevel);
    // Charging EMA smoothing + missing-current hold
    r = est.update(true, true, true, false, true, 50, true, 4000, true, 8059, true, 3773);
    assert(est.avgMa == 9773 && r.timeRemaining == 25 && r.avgTimeToFull == 25);
    r = est.update(true, true, true, false, true, 50, true, 4000, true, 8059, false, 0);
    assert(est.avgMa == 9773 && r.timeRemaining == 25 && r.avgTimeToFull == 25);
    // Charging lower clamp 1 & upper clamp 1200
    est.reset();
    r = est.update(true, true, true, false, true, 99, true, 8058, true, 8059, true, 11773);
    assert(r.timeRemaining == 1 && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == 1);
    est.reset();
    r = est.update(true, true, true, false, true, 0, true, 0, true, 8059, true, 50);
    assert(r.timeRemaining == kBatteryTimeMaxMin && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kBatteryTimeMaxMin);

    // 9. Charging CV tail (remMah == 0 && !full), pct == 100 && !full, low current (< 50 mA), and ma <= 0 reset
    est.reset();
    r = est.update(true, true, true, false, true, 99, true, 8059, true, 8059, true, 563);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk);
    r = est.update(true, true, true, false, true, 99, true, 8100, true, 8059, true, 563);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk);
    // pct == 100 && !full: positive remaining capacity still estimates, remMah == 0 returns 65535
    est.reset();
    r = est.update(true, true, true, false, true, 100, true, 8001, true, 8059, true, 563);
    assert(r.timeRemaining == 6 && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == 6 && !r.atWarnLevel);
    r = est.update(true, true, true, false, true, 100, true, 8059, true, 8059, true, 563);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk && !r.atWarnLevel);
    est.reset();
    r = est.update(true, true, true, false, true, 50, true, 4000, true, 8059, true, 49);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk);
    est.reset();
    r = est.update(true, true, true, false, true, 99, true, 8000, true, 8059, true, 50);
    assert(r.timeRemaining == 71 && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == 71);
    // charging && ma <= 0 resets EMA and returns 65535
    r = est.update(true, true, true, false, true, 50, true, 4000, true, 8059, true, 0);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk);
    assert(!est.hasAvg && est.avgMa == 0);
    (void)est.update(true, true, true, false, true, 50, true, 4000, true, 8059, true, 1000);
    assert(est.hasAvg);
    r = est.update(true, true, true, false, true, 50, true, 4000, true, 8059, true, -200);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk);
    assert(!est.hasAvg && est.avgMa == 0);

    // 10. ext && full -> (0, 65535, 0); ext && !charging && !full (80% limit pause) -> all 65535
    (void)est.update(true, true, true, false, true, 99, true, 8001, true, 8059, true, 563);
    r = est.update(true, true, false, true, true, 100, true, 8059, true, 8059, true, 0);
    assert(r.timeRemaining == 0 && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == 0 && !r.atWarnLevel);
    assert(est.mode == 3u && !est.hasAvg && est.avgMa == 0);

    (void)est.update(true, true, true, false, true, 79, true, 6366, true, 8059, true, 2000);
    r = est.update(true, true, false, false, true, 80, true, 6447, true, 8059, true, 0);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk && !r.atWarnLevel);
    assert(est.mode == 3u && !est.hasAvg && est.avgMa == 0);

    // 11. !present, !hasPct, missing curMah fallback, vals[9] -> DesignCapacity fallback, all capacity missing
    (void)est.update(true, false, false, false, true, 50, true, 4000, true, 8059, true, -1000);
    r = est.update(false, false, false, false, true, 5, true, 400, true, 8059, true, -1000);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk && !r.atWarnLevel);
    assert(est.mode == 0u && !est.hasAvg && est.avgMa == 0);

    // !hasPct: never false-warns, still estimates from curMah
    r = est.update(true, false, false, false, false, 5, true, 4000, true, 8059, true, -1000);
    assert(r.timeRemaining == 240 && r.avgTimeToEmpty == 240 && r.avgTimeToFull == kUnk && !r.atWarnLevel);

    // Missing curMah falls back to maxMah * pct / 100
    est.reset();
    r = est.update(true, false, false, false, true, 50, false, 0, true, 8000, true, -1000);
    assert(r.timeRemaining == 240 && r.avgTimeToEmpty == 240 && r.avgTimeToFull == kUnk);

    // Missing vals[9] (kPropFull) falls back to DesignCapacity (vals[8])
    assert(batteryResolveMaxMah(true, 8059000, true, 8152000) == 8059);
    assert(batteryResolveMaxMah(false, 0, true, 8152000) == 8152);
    assert(batteryResolveMaxMah(true, 0, true, 8152000) == 8152);
    assert(batteryResolveMaxMah(true, -5000, true, 8152000) == 8152);
    assert(batteryResolveMaxMah(true, 500, true, 8152000) == 8152);
    assert(batteryResolveMaxMah(false, 0, false, 0) == 0);
    const int32_t fallbackMax = batteryResolveMaxMah(false, 0, true, 8152000);
    est.reset();
    r = est.update(true, false, false, false, true, 50, false, 0, fallbackMax > 0, fallbackMax, true, -1000);
    assert(r.timeRemaining == 245 && r.avgTimeToEmpty == 245 && r.avgTimeToFull == kUnk);
    est.reset();
    r = est.update(true, true, true, false, true, 86, true, 7000, fallbackMax > 0, fallbackMax, true, 1000);
    assert(r.timeRemaining == 69 && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == 69);

    // All capacity missing returns 65535 in both discharging and charging
    est.reset();
    r = est.update(true, false, false, false, true, 50, false, 0, false, 0, true, -1000);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk);
    est.reset();
    r = est.update(true, true, true, false, true, 50, false, 0, false, 0, true, 1000);
    assert(r.timeRemaining == kUnk && r.avgTimeToEmpty == kUnk && r.avgTimeToFull == kUnk);

    // 12. AtWarnLevel boundaries
    est.reset();
    assert(!est.update(true, false, false, false, true, 11, true, 900, true, 8059, true, -500).atWarnLevel);
    assert(est.update(true, false, false, false, true, 10, true, 800, true, 8059, true, -500).atWarnLevel);
    assert(est.update(true, false, false, false, true, 5, true, 400, true, 8059, true, -500).atWarnLevel);
    assert(est.update(true, false, false, false, true, 0, true, 0, true, 8059, true, -500).atWarnLevel);
    assert(!est.update(true, false, false, false, true, -1, true, 400, true, 8059, true, -500).atWarnLevel);
    assert(!est.update(true, true, true, false, true, 10, true, 800, true, 8059, true, 1000).atWarnLevel);
    assert(!est.update(true, true, false, false, true, 10, true, 800, true, 8059, true, 0).atWarnLevel);
    assert(!est.update(true, false, false, false, false, 5, true, 400, true, 8059, true, -500).atWarnLevel);
    assert(!est.update(false, false, false, false, true, 5, true, 400, true, 8059, true, -500).atWarnLevel);

    // 13. Mode switching (discharging <-> charging <-> full/paused) immediately resets EMA
    est.reset();
    (void)est.update(true, false, false, false, true, 50, true, 4000, true, 8059, true, -2000);
    assert(est.mode == 1u && est.hasAvg && est.avgMa == 2000);
    // Switch to charging without current sample: must NOT reuse discharging avgMa!
    r = est.update(true, true, true, false, true, 50, true, 4000, true, 8059, false, 0);
    assert(est.mode == 2u && !est.hasAvg && est.avgMa == 0 && r.timeRemaining == kUnk);
    // Charging sample starts fresh at 500 mA (no carryover from -2000 mA)
    r = est.update(true, true, true, false, true, 50, true, 4000, true, 8059, true, 500);
    assert(est.avgMa == 500 && r.timeRemaining == 487 && r.avgTimeToFull == 487);
    // Switch back to discharging at -400 mA: starts fresh at 400 mA
    r = est.update(true, false, false, false, true, 50, true, 4000, true, 8059, true, -400);
    assert(est.mode == 1u && est.avgMa == 400 && r.timeRemaining == 600 && r.avgTimeToEmpty == 600);
    // Switch to AC paused (mode 3) -> clears EMA -> resume charging starts fresh at 600 mA
    (void)est.update(true, true, false, false, true, 80, true, 6447, true, 8059, true, 0);
    assert(est.mode == 3u && !est.hasAvg && est.avgMa == 0);
    r = est.update(true, true, true, false, true, 80, true, 6447, true, 8059, true, 600);
    assert(est.mode == 2u && est.avgMa == 600 && r.timeRemaining == 161 && r.avgTimeToFull == 161);
}

#include "../board/opd2515/package/Opd2515Rproc.h"
#include "../board/opd2515/package/Opd2515FastChg.h"

// Exercise the driver's workloop methods with only transport, timer and
// publication side effects replaced. No duplicate model of the transitions.
namespace battery_test {
struct BatteryPollFixture {
    struct Inbox {
        unsigned signals = 0;
        void interruptOccurred(void *, void *, int) { ++signals; }
    } source;
    Inbox *inbox = &source;
    struct Timer {
        uint32_t ms = 0;
        void cancelTimeout() { ms = 0; }
        void setTimeoutMS(uint32_t n) { ms = n; }
    } req, refresh;
    Timer *reqTimer = &req, *refreshTimer = &refresh;
    OpdGlinkHandle *chan = nullptr;
    uint64_t clockMs = 10;
    int rc = -1;
    unsigned sent = 0, finished = 0;
    bool warnLevel = false;
    int timeRemaining = -1;
    int64_t avgTimeToEmpty = -1;
    int64_t avgTimeToFull = -1;
    unsigned warnCalls = 0, timeRemCalls = 0, avgEmptyCalls = 0, avgFullCalls = 0, otherNumCalls = 0;
    uint64_t nowMs() const { return clockMs; }
    int opd2515_glink_send(OpdGlinkHandle *, const void *, uint32_t) { ++sent; return rc; }
    void finishCycle() { ++finished; }
    void notifyGlinkOwnersState(int) {}
    void sm8845_usbcon_printf(const char *, ...) {}
    // The USB socket. Two clocks: one of them stands still in sleep.
    static inline uint64_t awakeMs = 5000u, sleptMs = 0u;
    static uint64_t mach_absolute_time() { return awakeMs * 1000000ULL; }
    static uint64_t mach_continuous_time() { return (awakeMs + sleptMs) * 1000000ULL; }
    static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
    static void IOSleep(uint32_t ms) { awakeMs += ms; }
    static void IOLog(const char *, ...) {}
    static int opd2515_usb_is_own_bus() { return 0; }
    int32_t socketDeciC[4] = { 300, 300, 300, 300 };
    unsigned socketReads = 0;
    uint32_t opd2515_spmi_adc5_read_plug(int32_t out[4]) { ++socketReads; memcpy(out, socketDeciC, sizeof(socketDeciC)); return 15u; }
    void setAtWarnLevel(bool v) { warnLevel = v; ++warnCalls; }
    void setTimeRemaining(int v) { timeRemaining = v; ++timeRemCalls; }
    void setNum(const char *key, int64_t val) {
        if (std::strcmp(key, "AvgTimeToEmpty") == 0) {
            avgTimeToEmpty = val;
            ++avgEmptyCalls;
        } else if (std::strcmp(key, "AvgTimeToFull") == 0) {
            avgTimeToFull = val;
            ++avgFullCalls;
        } else {
            ++otherNumCalls;
        }
    }
};
#define OPD2515_BATTERY_POLL_HOST_TEST
#include "../board/opd2515/package/Opd2515Battery.cpp"
#undef OPD2515_BATTERY_POLL_HOST_TEST

static void testPoll() {
    // Without a charger a cycle leaves out the plug's contact.
    constexpr unsigned kRead = kPollCount - 1u;
    constexpr uint32_t kSample = kPollAll & ~(1u << kIdxContact);
    Opd2515Battery b{};
    b.validMask = kSample;
    b.vals[2] = 8100;
    b.setChannelUp(true);
    auto fire = [&] {
        assert(b.req.ms && b.inFlight != b.retryPending);
        b.clockMs += b.req.ms;
        b.req.cancelTimeout();
        b.handleTimeout();
    };
    for (unsigned delay : {50u, 100u, 200u, 400u, 400u, 400u, 400u}) {
        assert(b.retryPending && b.cursor == 0 && b.req.ms == delay);
        unsigned sent = b.sent;
        b.beginCycle();
        assert(b.sent == sent); // notifications cannot bypass backoff
        fire();
    }
    assert(b.sendErr == 8 && b.sendDrop == 1 && b.cursor == 1 && b.req.ms == 200);
    assert(b.lastSendRc == -1 && b.lastSendOp == 0x30 && b.lastSendProp == 0);
    while (b.retryPending && b.sendErr <= kRead * 8) fire();
    assert(b.cursor == kPollCount && !b.inFlight && !b.retryPending && !b.finished);
    assert(b.sendDrop == kRead && b.validMask == kSample && b.vals[2] == 8100);
    b.beginCycle();
    b.rc = 0;
    fire();
    assert(!b.retryPending && !b.retryCount && b.inFlight && b.req.ms == 1500);
    assert(b.cursor == 0 && b.reqArm == 1 && b.reqStartMs == b.clockMs);
    b.clockMs += 4499;
    b.beginCycle();
    assert(!b.recoverStall && !b.timeouts);
    ++b.clockMs;
    b.beginCycle();
    assert(b.recoverStall == 1 && b.timeouts == 1 && b.cursor == 1 && b.inFlight);
    assert(b.validMask == (kSample & ~1u));
    b.inFlight = false;
    b.req.cancelTimeout();
    b.beginCycle();
    assert(b.recoverStall == 2 && b.cursor == 1 && b.inFlight && b.req.ms == 1500);
    b.rc = -1;
    fire();
    assert(b.retryPending && b.cursor == 2);
    b.clockMs += 5000;
    b.beginCycle(); // lost retry timer must not invalidate the cached SOC
    assert(b.recoverStall == 3 && b.retryCount == 2 && b.req.ms == 100);
    assert(b.cursor == 2 && (b.validMask & 4u) && b.vals[2] == 8100);
    b.timeEst.update(true, false, false, false, true, 50, true, 4000, true, 8059, true, -1000);
    assert(b.timeEst.mode == 1u && b.timeEst.hasAvg && b.timeEst.avgMa == 1000);
    b.setChannelUp(false);
    assert(!b.wasUp && !b.req.ms && !b.inFlight && !b.retryPending && !b.retryCount && b.cursor == kPollCount);
    assert(b.timeEst.mode == 0u && !b.timeEst.hasAvg && b.timeEst.avgMa == 0);
    b.rc = 0;
    b.setChannelUp(true);
    assert(b.chanDownCnt == 1 && b.chanUpCnt == 2 && b.cursor == 0 && b.inFlight);
    b.rc = -1;
    b.startScan();
    assert(b.scanning && b.retryPending && !b.inFlight && b.cursor == kPollCount);
    b.clockMs += 5000;
    b.recoverOverdueRequest();
    assert(b.recoverStall == 4 && b.retryPending && b.req.ms == 100);
    for (unsigned i = 0; i < 7; ++i) fire();
    assert(b.scanProp == 1 && b.retryPending && b.req.ms == 50);
    b.rc = 0;
    for (unsigned i = 0; i < 37 && b.scanning; ++i) fire();
    assert(!b.scanning && b.cursor == 0 && b.inFlight && b.req.ms == 1500 && !b.finished);
    b.scanReq = 1;
    assert(!b.scanning && b.inFlight);
    b.processPollRequests();
    assert(b.scanning && !b.scanReq && b.inFlight);
    // DOWN and UP between two workloop callbacks must cancel the old scan.
    Opd2515Battery::onState(&b, 0);
    Opd2515Battery::onState(&b, 1);
    assert(b.scanning && b.source.signals == 2 && b.chanChanged == 3);
    b.processPollRequests();
    assert(!b.chanChanged && b.chanDownCnt == 2 && b.chanUpCnt == 3);
    assert(!b.scanning && b.wasUp && b.inFlight && b.cursor == 0);
    Opd2515Battery::onState(&b, 0);
    b.processPollRequests();
    assert(!b.scanning && !b.req.ms && b.cursor == kPollCount);
}

static void testPlug() {
    Opd2515Battery b{};
    b.rc = 0;
    b.setChannelUp(true);
    // Stands for the answers of the charger side.
    int32_t online = 0, vbus = 0, status = 2;
    auto run = [&](unsigned *reads) {
        unsigned n = 0;
        while (b.inFlight) {
            assert(++n < 100u && b.cursor < kPollCount);
            const unsigned i = b.cursor;
            b.vals[i] = i == kIdxOnline ? online : i == kIdxUsbIn ? vbus : i == kIdxStatus ? status : 1;
            b.validMask |= 1u << i;
            b.req.cancelTimeout();
            b.inFlight = false;
            b.cursor++;
            b.pumpNext();
        }
        if (reads) *reads = n;
    };
    unsigned n = 0;
    run(&n);
    assert(n == kPollCount - 1u && b.finished == 1u && !(b.validMask & (1u << kIdxContact)));
    assert(b.refreshPeriod() == kRefreshMs && b.refreshMask() == kPollAll);
    b.wasStatus = 2;   // finishCycle keeps these two; it is a stand-in here
    // A notification: only the plug is read, five times a second, and macOS hears of it once something changed.
    b.onPlugNews(0x55u);
    run(&n);
    assert(n == 4u && b.finished == 1u && b.refresh.ms == kKeptRefreshMs && b.refreshMask() == kPollPlug);
    // One that comes during a cycle has another cycle follow, and does not disturb the request on its way.
    b.beginCycle(kPollPlug);
    const unsigned sent = b.sent;
    b.onPlugNews(0x57u);
    assert(b.sent == sent && b.cycleAgain && b.inFlight);
    run(&n);
    assert(n == 4u + kPollCount - 1u && b.finished == 2u && !b.cycleAgain);
    vbus = 1;
    b.beginCycle(kPollPlug);
    while (b.finished == 2u) {
        b.vals[b.cursor] = b.cursor == kIdxUsbIn ? 1 : b.cursor == kIdxStatus ? 2 : 0;
        b.validMask |= 1u << b.cursor++;
        b.inFlight = false;
        b.pumpNext();
    }
    b.wasOnline = true;
    assert(b.vbusThere() && b.inFlight && b.cycleMask == (kPollAll & ~(1u << kIdxContact)));   // told at once, the rest follows
    run(nullptr);
    b.clockMs += kPlugWatchMs;
    assert(b.refreshPeriod() == kRefreshMs && b.refreshMask() == kPollAll);
    b.waitVbus = true;                   // the charger was told to go back to 5 V: VBUS is only in the whole round
    b.fcWatch = 1u;
    for (unsigned i = 0; i < 4u; ++i) assert(b.refreshPeriod() == kKeptRefreshMs && b.refreshMask() == kPollAll);
    b.waitVbus = false;
    b.fcWatch = 0u;
    b.fcActive = 1u;
    assert(b.refreshPeriod() == kFastRefreshMs);
    unsigned full = 0;
    for (unsigned i = 0; i < 2u * kFastFullEvery; ++i) full += b.refreshMask() == kPollAll;
    assert(full == 2u);
    // A full queue in the middle of a short cycle ends it without a word to macOS.
    b.fcActive = 0u;
    b.rc = -1;
    const unsigned told = b.finished;
    b.beginCycle(kPollFast);
    while (b.retryPending) { b.req.cancelTimeout(); b.handleTimeout(); }
    assert(b.cursor == kPollCount && b.finished == told && b.vbusThere());
}

// Somebody wants all values as they are now, whatever is under way at that moment.
static void testReadAnew() {
    const uint32_t kUnderWay[] = { 0u, kPollFast, kPollPlug, kPollAll };
    for (const uint32_t first : kUnderWay) {
        for (unsigned at = 0u; at < 4u; ++at) {                          // so many values of it have been read
            Opd2515Battery b{};
            b.rc = 0;
            b.setChannelUp(true);
            unsigned reads = 0u;
            const auto answer = [&] {
                assert(b.inFlight && b.cursor < kPollCount && ++reads < 100u);
                b.clockMs += 3u;
                b.req.cancelTimeout();
                b.inFlight = false;
                b.storeSample(b.cursor, 1);
                b.cursor++;
                b.pumpNext();
            };
            while (b.inFlight) answer();
            b.wasOnline = b.vbusThere();
            b.wasStatus = 1;
            b.fcActive = 1u;                                             // the quick rounds of a session
            if (first != 0u) {
                b.beginCycle(first);
                for (unsigned i = 0u; i < at; ++i) answer();
                assert(b.inFlight);
            }
            const uint64_t when = b.clockMs;
            const unsigned sent = b.sent;
            b.readAnew();
            assert(b.sent == sent + (first == 0u ? 1u : 0u));             // the request that is on its way is not disturbed
            reads = 0u;
            while (b.inFlight) answer();
            assert(!b.cycleAgain);
            for (unsigned i = 0u; i < kPollCount; ++i) assert((b.goodAt[i] & ~1ull) > when);
        }
    }
}

// VBUS or the charger's type goes away: counted with the answer that says so, not at the end of a cycle, and the agreed current is gone.
static void testSupply() {
    Opd2515Battery b{};
    b.rc = 0;
    b.setChannelUp(true);
    const uint32_t n = b.supply.count;
    b.storeSample(kIdxUsbIn, 1);
    b.storeSample(kIdxOnline, 1);
    b.storeSample(kIdxOnline, 1);
    assert(b.supply.count == n && opd2515_guard::supplyAgree(b.supply, 3000000, n));
    b.storeSample(kIdxVolt, 0);
    assert(b.supply.count == n);
    // Pulled and put back within half a second: there is VBUS at every look, but the type is not known any more.
    b.storeSample(kIdxOnline, 0);
    b.storeSample(kIdxUsbIn, 1);
    assert(b.supply.count == n + 1u && b.supply.iclUa == -1);
    b.storeSample(kIdxOnline, 1);
    assert(b.supply.count == n + 1u);
    b.storeSample(kIdxUsbIn, 0);
    assert(b.supply.count == n + 2u);
    // The charger's processor starts again.
    assert(opd2515_guard::supplyAgree(b.supply, 2000000, n + 2u));
    b.setChannelUp(false);
    assert(b.supply.count == n + 3u && b.supply.iclUa == -1);
}

// The USB socket before and after a sleep. The stock driver looks every 50 ms and counts a rise of 3 C within thirty looks of it (RISE_FAST,
// live.dts "oplus_spec,usbtemp_rise_fast_temp_low"); its four hours of rest are an alarm that goes on in sleep (oplus_mms_wired.c:2549-2605).
static void testSocketAndSleep() {
    const auto look = [](Opd2515Battery &b, int32_t deciC, unsigned times) {
        for (unsigned i = 0u; i < times; ++i) {
            b.socketDeciC[0] = b.socketDeciC[1] = deciC;
            b.awakeMs += 500u;
            b.lookAtPlug();
        }
        Opd2515PlugState s = {};
        b.plugState(&s);
        return s;
    };
    for (const uint32_t slept : { 0u, 3600000u }) {
        Opd2515Battery b{};
        b.wasOnline = b.watchTempOk = true;
        b.clockMs = 5000;
        b.watchCentiC = 3000;
        for (unsigned i = 0u; i < kPollCount; ++i) b.vals[i] = 0;
        b.goodAt[kIdxTemp] = b.goodAt[kIdxCurr] = b.clockMs;
        b.socketDeciC[2] = 310;              // the USB board's connector, the battery's
        b.socketDeciC[3] = 320;
        const Opd2515PlugState cool = look(b, 300, 6u);
        assert(cool.cap == opd2515_plug::kCapFull && cool.fine == 1u && cool.ok == 3u && cool.innerDeciC == 320 && b.socketReads == 6u);
        b.sleptMs += slept;                  // an hour of charging, the battery has stayed cool and the socket is warmer
        Opd2515PlugState s = {};
        b.plugState(&s);
        assert(s.cap == (slept != 0u ? opd2515_plug::kCapWarm : opd2515_plug::kCapFull));   // too old after a sleep
        assert(look(b, 440, 3u).off == (slept != 0u ? 0u : 1u));                            // awake, the same rise is a bad contact
        assert(look(b, 600, 1u).off == 1u);  // too hot, three times at once
        assert(look(b, 300, 7200u).off == 1u);   // cool for an hour
        b.sleptMs += slept * 4u;
        assert(look(b, 300, 4u).off == (slept != 0u ? 0u : 1u));
    }
}

// What fast charging decides by: read often enough, dated, and gone together with the channel.
static void testFreshness() {
    using namespace opd2515_watch;
    Opd2515Battery b{};
    b.rc = 0;
    b.clockMs = 1000;
    const auto pass = [&](uint64_t ms) { b.clockMs += ms; b.awakeMs += ms; };
    b.setChannelUp(true);
    b.pumpsOn = 0u;
    int32_t temp = 3800, oem = 3800;
    int lose = -1;                       // this property gets no answer
    unsigned asked[kPollCount] = {};
    auto run = [&] {
        while (b.inFlight) {
            const unsigned i = b.cursor;
            asked[i]++;
            b.req.cancelTimeout();
            if (static_cast<int>(i) == lose) { pass(kReqTimeoutMs); b.handleTimeout(); continue; }
            pass(3);
            b.inFlight = false;
            b.storeSample(i, i == kIdxSoc ? 5000 : i == kIdxVolt ? 4000000 : i == kIdxCurr ? -9000000 : i == kIdxTemp ? temp : i == kIdxOemTemp ? oem : 1);
            b.cursor++;
            b.pumpNext();
        }
    };
    auto tick = [&] { pass(b.refreshPeriod()); b.beginCycle(b.refreshMask()); run(); };
    auto fault = [&] { Opd2515BatteryTelemetry t = {}; b.getTelemetry(&t); return judge(t.watch); };
    run();
    assert(fault() == kFine);
    b.wasOnline = true;
    b.fcWatch = 1u;                      // a wall charger is there
    // Every value within a second and a half, in every round for ten minutes: a poll gap never ends a session.
    for (int i = 0; i < 1200; ++i) {
        pass(b.refreshPeriod());
        Opd2515BatteryTelemetry t = {};
        b.getTelemetry(&t);
        for (uint32_t a : t.watch.ageMs) assert(a <= 600u);
        assert(judge(t.watch) == kFine && t.watch.socPct == 50u && t.watch.vbatMv == 4000 && t.watch.ibatMa == 9000 && t.watch.centiC == 3800);
        b.beginCycle(b.refreshMask());
        run();
    }
    // One lost answer in every round: old, not wrong; the value stays the last good one.
    lose = static_cast<int>(kIdxSoc);
    tick(); tick();
    Opd2515BatteryTelemetry t = {};
    b.getTelemetry(&t);
    assert(t.socPct == 50u && judge(t.watch) == kFine);
    tick(); tick();
    assert(fault() == kOldSoc);
    lose = -1;
    tick();
    assert(fault() == kFine);
    // The thermistor comes loose while the pumps run, seen through the driver's own path.
    b.pumpsOn = 1u;
    temp = oem = 3000;
    tick();
    b.getTelemetry(&t);
    assert(judge(t.watch) == kFine && t.watch.centiC == 3800 && t.batCentiC == 3000);
    temp = oem = -3000;
    tick();
    assert(fault() == kOddTemp);
    temp = oem = 3800;
    b.pumpsOn = 0u;
    tick();
    assert(fault() == kFine);
    temp = 6700;                         // 85 and 67 C: no temperature to charge by, enough for the power-off
    oem = 8500;
    tick();
    b.getTelemetry(&t);
    assert(judge(t.watch) == kOddTemp && t.watch.hotOk && t.watch.hotCentiC == 8500);
    temp = oem = 3800;
    tick();
    // Ten minutes asleep are ten minutes, though the other clock stood still: nobody charges by what was read before.
    assert(fault() == kFine);
    b.sleptMs += 600000u;
    b.getTelemetry(&t);
    assert(judge(t.watch) == kOldSoc && t.watch.ageMs[kTemp] >= 600000u && !opd2515_guard::tempKnown(t.watch));
    tick();
    assert(fault() == kFine);
    // The charger's processor restarts: the values from before are nobody's battery.
    b.setChannelUp(false);
    b.getTelemetry(&t);
    assert(t.up == 0u && t.valid == 0u && t.tempValid == 0u && t.vbatMv == 0 && judge(t.watch) == kNoChannel && !t.watch.hotOk);
    b.setChannelUp(true);
    b.req.cancelTimeout();
    assert(fault() == kOldSoc);          // up again and nothing read yet
    run();
    assert(fault() == kFine);
}

static void testTimePublish() {
    auto resetRegs = [](Opd2515Battery &b) {
        b.timeEst.reset();
        b.validMask = 0u;
        for (int32_t &v : b.vals) v = 0;
    };

    Opd2515Battery b{};
    unsigned expectCalls = 0u;
    auto checkCounts = [&]() {
        ++expectCalls;
        assert(b.warnCalls == expectCalls && b.timeRemCalls == expectCalls);
        assert(b.avgEmptyCalls == expectCalls && b.avgFullCalls == expectCalls);
        assert(b.otherNumCalls == 0u);
    };

    // 1. Exact IORegistry key names, call counts, literal 65535 & 1200 via production publish path
    resetRegs(b);
    b.validMask = (1u << 2) | (1u << 4) | (1u << 6) | (1u << 9);
    b.vals[2] = 9900;     // 99%
    b.vals[6] = 8000000;  // 8000 mAh
    b.vals[9] = 8059000;  // 8059 mAh
    (void)b.updateAndPublishTimeTelemetry(true, false, false, false, -100);
    checkCounts();
    assert(!b.warnLevel && b.timeRemaining == 1200 && b.avgTimeToEmpty == 1200 && b.avgTimeToFull == 65535);

    // Unknown / AC-paused publishes literal 65535 across all three time keys
    (void)b.updateAndPublishTimeTelemetry(true, true, false, false, 0);
    checkCounts();
    assert(!b.warnLevel && b.timeRemaining == 65535 && b.avgTimeToEmpty == 65535 && b.avgTimeToFull == 65535);

    // 2. Raw vals[2] centi-percent SOC boundaries (< 1%, 10%/11%, out-of-range -1 / 10001)
    resetRegs(b);
    b.validMask = (1u << 2) | (1u << 4) | (1u << 6) | (1u << 9);
    b.vals[6] = 50000;    // 50 mAh
    b.vals[9] = 8059000;
    b.vals[2] = 50;       // 0.50% -> 1% -> AtWarnLevel = true
    (void)b.updateAndPublishTimeTelemetry(true, false, false, false, -500);
    checkCounts();
    assert(b.warnLevel && b.timeRemaining == 6 && b.avgTimeToEmpty == 6 && b.avgTimeToFull == 65535);

    b.vals[2] = 49;       // 0.49% -> 0%; with curMah = 0 reports empty (0, 0, 65535)
    b.vals[6] = 0;
    (void)b.updateAndPublishTimeTelemetry(true, false, false, false, -500);
    checkCounts();
    assert(b.warnLevel && b.timeRemaining == 0 && b.avgTimeToEmpty == 0 && b.avgTimeToFull == 65535);

    b.vals[6] = 800000;   // 800 mAh
    b.vals[2] = 1049;     // 10.49% -> 10% -> AtWarnLevel = true
    (void)b.updateAndPublishTimeTelemetry(true, false, false, false, -500);
    checkCounts();
    assert(b.warnLevel && b.timeRemaining == 96 && b.avgTimeToEmpty == 96 && b.avgTimeToFull == 65535);

    b.vals[2] = 1050;     // 10.50% -> 11% -> AtWarnLevel = false
    (void)b.updateAndPublishTimeTelemetry(true, false, false, false, -500);
    checkCounts();
    assert(!b.warnLevel && b.timeRemaining == 96 && b.avgTimeToEmpty == 96 && b.avgTimeToFull == 65535);

    b.vals[2] = -1;       // negative out-of-range -> rejected (never false-warns or treated as 0%)
    b.vals[6] = 0;
    (void)b.updateAndPublishTimeTelemetry(true, false, false, false, -500);
    checkCounts();
    assert(!b.warnLevel && b.timeRemaining == 65535 && b.avgTimeToEmpty == 65535 && b.avgTimeToFull == 65535);

    b.vals[2] = 10001;    // > 10000 out-of-range -> rejected (never treated as 100%)
    b.vals[6] = 0;
    (void)b.updateAndPublishTimeTelemetry(true, false, false, false, -500);
    checkCounts();
    assert(!b.warnLevel && b.timeRemaining == 65535 && b.avgTimeToEmpty == 65535 && b.avgTimeToFull == 65535);

    // 3. Raw vals[6] = 0 / 999 uAh + vals[2] = 5000 (50%) + vals[9] = 8059000 -> 484 / 483 min
    for (int32_t rawCurUah : { 0, 999 }) {
        resetRegs(b);
        b.validMask = (1u << 2) | (1u << 4) | (1u << 6) | (1u << 9);
        b.vals[2] = 5000;
        b.vals[6] = rawCurUah;
        b.vals[9] = 8059000;
        (void)b.updateAndPublishTimeTelemetry(true, false, false, false, -500);
        checkCounts();
        assert(!b.warnLevel && b.timeRemaining == 484 && b.avgTimeToEmpty == 484 && b.avgTimeToFull == 65535);

        (void)b.updateAndPublishTimeTelemetry(true, true, true, false, 500);
        checkCounts();
        assert(!b.warnLevel && b.timeRemaining == 483 && b.avgTimeToEmpty == 65535 && b.avgTimeToFull == 483);

        // Without vals[9]/vals[8] fallback -> 65535
        b.validMask &= ~((1u << 8) | (1u << 9));
        (void)b.updateAndPublishTimeTelemetry(true, false, false, false, -500);
        checkCounts();
        assert(!b.warnLevel && b.timeRemaining == 65535 && b.avgTimeToEmpty == 65535 && b.avgTimeToFull == 65535);
    }

    // 4. pct == 100 && !full: positive remMah estimates 6 min; remMah == 0 returns 65535
    resetRegs(b);
    b.validMask = (1u << 2) | (1u << 4) | (1u << 6) | (1u << 9);
    b.vals[2] = 10000;    // 100.00%
    b.vals[6] = 8001000;  // 8001 mAh -> remMah = 58 mAh
    b.vals[9] = 8059000;
    (void)b.updateAndPublishTimeTelemetry(true, true, true, false, 563);
    checkCounts();
    assert(!b.warnLevel && b.timeRemaining == 6 && b.avgTimeToEmpty == 65535 && b.avgTimeToFull == 6);

    b.vals[6] = 8059000;  // remMah == 0 while !full -> 65535 (no fake 0:00)
    (void)b.updateAndPublishTimeTelemetry(true, true, true, false, 563);
    checkCounts();
    assert(!b.warnLevel && b.timeRemaining == 65535 && b.avgTimeToEmpty == 65535 && b.avgTimeToFull == 65535);
}
} // namespace battery_test

static void testAndroidDvfsAlignment() {
    // 1. RC1: Balanced profile aligns with Stock Android .310 (86/90/94 C < Perf 88/92/95 C < Free 90/93/96 C)
    //    At steady 83 C (L1/L2 normal active range), Balanced MUST stay uncapped (no premature 78 C drop!).
    const auto &leg = thermalPolicyParams(kThermalProfileLegacy);
    const auto &bal = thermalPolicyParams(kThermalProfileBalanced);
    const auto &prf = thermalPolicyParams(kThermalProfilePerf);
    const auto &fre = thermalPolicyParams(kThermalProfileFree);
    assert(leg.dieSoftDeciC < bal.dieSoftDeciC && bal.dieSoftDeciC < prf.dieSoftDeciC && prf.dieSoftDeciC < fre.dieSoftDeciC);
    assert(leg.dieCoolDeciC < bal.dieCoolDeciC && bal.dieCoolDeciC < prf.dieCoolDeciC && prf.dieCoolDeciC < fre.dieCoolDeciC);
    assert(leg.dieHotDeciC  < bal.dieHotDeciC  && bal.dieHotDeciC  < prf.dieHotDeciC  && prf.dieHotDeciC  < fre.dieHotDeciC);
    assert(bal.dieSoftDeciC == 860 && bal.dieCoolDeciC == 900 && bal.dieHotDeciC == 940);
    assert(prf.dieSoftDeciC == 880 && prf.dieCoolDeciC == 920 && prf.dieHotDeciC == 950);
    assert(thermalCeilFloorKhz(kThermalProfileBalanced, 0u) == 2361600u &&
           thermalCeilFloorKhz(kThermalProfileBalanced, 1u) == 2227200u &&
           thermalCeilFloorKhz(kThermalProfilePerf, 0u) == 2361600u &&
           thermalCeilFloorKhz(kThermalProfileFree, 1u) == 2227200u &&
           thermalCeilFloorKhz(kThermalProfileLegacy, 0u) == kThermalCeilFloorKhz &&
           thermalCeilFloorKhz(kThermalProfileLegacy, 1u) == kThermalCeilFloorKhz &&
           thermalCeilFloorKhz(kThermalProfileBalanced, kScmiMaxDomains) == kThermalCeilFloorKhz);

    ThermalDomainCap tcBal = {};
    tcBal.init(23u, 16u);
    for (uint32_t i = 0u; i < 64u; ++i) {
        tcBal.step20ms(830, (i % 8u) == 0u, i * 12ULL, bal.dieSoftDeciC, bal.dieCoolDeciC, bal.dieHotDeciC, true);
    }
    assert(tcBal.pceilIdx == 23u && tcBal.capIdx == 23u);

    // 2. RC2: Unfiltered 12 ms TSENS jitter (90 C mean + single-tick +/-6 C spikes to 96 C > dieHot 94 C)
    //    MUST NOT ratchet capIdx down to 384-1267 MHz when averaged=true, while genuine sustained overheat
    //    (mean 96 C > 94 C) MUST still step capIdx down cleanly, and instantaneous 105/112/114 C trips remain immediate.
    ThermalDomainCap tcJit = {};
    tcJit.init(23u, 16u);
    for (uint32_t i = 0u; i < 500u; ++i) {
        const int32_t t = ((i % 4u) == 0u) ? 960 : ((i % 4u) == 2u) ? 840 : 900; // 48 ms mean == 90.0 C
        tcJit.step20ms(t, (i % 8u) == 0u, i * 12ULL, bal.dieSoftDeciC, bal.dieCoolDeciC, bal.dieHotDeciC, true);
    }
    assert(tcJit.capIdx >= 22u); // Zero spike ratchet avalanche!

    // Genuine sustained overheat (mean = 96.0 C > 94.0 C for 2 seconds): MUST step capIdx down
    uint64_t nowMs = 6000ULL;
    for (uint32_t i = 0u; i < 168u; ++i) {
        tcJit.step20ms(960, (i % 8u) == 0u, nowMs, bal.dieSoftDeciC, bal.dieCoolDeciC, bal.dieHotDeciC, true);
        nowMs += 12ULL;
    }
    const uint32_t hotCap = tcJit.capIdx;
    assert(hotCap <= 12u); // Full software overheat step-down authority retained!

    // Recovery below coolDeciC (88.0 C < 90.0 C for 1.5s): MUST recover >= 4 levels (faster than +1/1000ms)
    for (uint32_t i = 0u; i < 128u; ++i) {
        tcJit.step20ms(880, (i % 8u) == 0u, nowMs, bal.dieSoftDeciC, bal.dieCoolDeciC, bal.dieHotDeciC, true);
        nowMs += 12ULL;
    }
    assert(tcJit.capIdx >= hotCap + 4u);

    // Instantaneous emergency trips (>= 105 / 112 / 114 C): MUST fire on tick 1 even when averaged=true!
    ThermalDomainCap tcEmerg = {};
    tcEmerg.init(23u, 16u);
    for (uint32_t i = 0u; i < 8u; ++i) tcEmerg.step20ms(600, (i % 8u) == 0u, i * 12ULL, bal.dieSoftDeciC, bal.dieCoolDeciC, bal.dieHotDeciC, true);
    tcEmerg.step20ms(1050, false, 100ULL, bal.dieSoftDeciC, bal.dieCoolDeciC, bal.dieHotDeciC, true);
    assert(tcEmerg.capIdx == 21u);
    tcEmerg.step20ms(1120, false, 112ULL, bal.dieSoftDeciC, bal.dieCoolDeciC, bal.dieHotDeciC, true);
    assert(tcEmerg.capIdx <= 9u);
    tcEmerg.step20ms(1140, false, 124ULL, bal.dieSoftDeciC, bal.dieCoolDeciC, bal.dieHotDeciC, true);
    assert(tcEmerg.capIdx == 0u);

    // 3. RC3: Clock-invariant GPU workMhz active-render tier (no starvation on glass_blur_compose,
    //    no extra heat on CPU-bound 140 MHz-eq workloads, zero OPP oscillation, clean idle drop to 195 MHz).
    static constexpr uint32_t kOppMhz[18] = {
        0, 195, 301, 403, 500, 589, 646, 714, 732, 795, 826, 891, 925, 975, 1025, 1075, 1150, 1225
    };
    // 3a. Heavy active rendering (~490 MHz-eq work, e.g. glass_blur_compose) at non-touch targetUtilPct=85:
    //     MUST ramp to >= 925 MHz (<= 55% busy) and hold steady with ZERO oscillation across 100 ticks!
    GpuDcvsState gHeavy = {};
    gHeavy.init(8u, 17u, 5u); // start at 732 MHz
    uint32_t opp = 8u;
    uint32_t oscChanges = 0u;
    for (uint32_t i = 0u; i < 100u; ++i) {
        const uint64_t curMhz = kOppMhz[opp];
        const uint64_t busyNs = (490ULL * 16000000ULL) / curMhz; // constant 490 MHz-eq GPU work
        const uint32_t next = gpuDcvsStep(kOppMhz, gHeavy, busyNs, 16000000ULL, true, false, 600, false, 0u, i * 16ULL, 85u);
        if (i >= 20u && next != opp) oscChanges++;
        opp = next;
    }
    assert(kOppMhz[opp] >= 925u && oscChanges == 0u);

    // 3b. CPU-bound light GPU (~140 MHz-eq work, e.g. A1/A5 scroll_list) at targetUtilPct=85:
    //     MUST NOT enter activeRender or over-clock GPU above 301 MHz!
    GpuDcvsState gLight = {};
    gLight.init(2u, 17u, 5u); // 301 MHz
    opp = 2u;
    for (uint32_t i = 0u; i < 60u; ++i) {
        const uint64_t curMhz = kOppMhz[opp];
        const uint64_t busyNs = (140ULL * 16000000ULL) / curMhz; // constant 140 MHz-eq (< 280 MHz)
        opp = gpuDcvsStep(kOppMhz, gLight, busyNs, 16000000ULL, true, false, 600, false, 0u, i * 16ULL, 85u);
    }
    assert(kOppMhz[opp] <= 301u);

    // 3c. Hysteresis drop-off: dropping below 180 MHz-eq holds activeRender for 7 ticks and exits on tick 8 (128 ms).
    assert(gHeavy.activeRender);
    opp = gHeavy.curOpp;
    for (uint32_t i = 0u; i < 7u; ++i) {
        const uint64_t curMhz = kOppMhz[opp];
        const uint64_t busyNs = (100ULL * 16000000ULL) / curMhz;
        opp = gpuDcvsStep(kOppMhz, gHeavy, busyNs, 16000000ULL, true, false, 500, false, 0u, 1700ULL + i * 16ULL, 85u);
        assert(gHeavy.activeRender);
    }
    {
        const uint64_t curMhz = kOppMhz[opp];
        const uint64_t busyNs = (100ULL * 16000000ULL) / curMhz;
        opp = gpuDcvsStep(kOppMhz, gHeavy, busyNs, 16000000ULL, true, false, 500, false, 0u, 1812ULL, 85u);
        assert(!gHeavy.activeRender);
    }

    // 3d. Idle >= 80 ms clear directly from activeRender == true (64 ms holds, 80 ms clears + drops to OPP 1).
    GpuDcvsState gIdleClear = {};
    gIdleClear.init(8u, 17u, 5u);
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint64_t curMhz = kOppMhz[gIdleClear.curOpp];
        const uint64_t busyNs = (490ULL * 16000000ULL) / curMhz;
        (void)gpuDcvsStep(kOppMhz, gIdleClear, busyNs, 16000000ULL, true, false, 500, false, 0u, i * 16ULL, 85u);
    }
    assert(gIdleClear.activeRender);
    for (uint32_t i = 0u; i < 4u; ++i) { // 16..64 ms idle -> still activeRender
        (void)gpuDcvsStep(kOppMhz, gIdleClear, 0ULL, 16000000ULL, false, false, 500, false, 0u, 100ULL + i * 16ULL, 85u);
        assert(gIdleClear.activeRender);
    }
    opp = gpuDcvsStep(kOppMhz, gIdleClear, 0ULL, 16000000ULL, false, false, 500, false, 0u, 164ULL, 85u); // 80 ms idle
    assert(opp == 1u && !gIdleClear.activeRender && gIdleClear.activeRenderStreak == 0u && gIdleClear.quietRenderStreak == 0u);

    // 3e. Single-tick spike debounce & time-advance invariance: isolated >= 280 MHz-eq spikes separated by
    //     quiet ticks MUST NOT accumulate across gaps or latch activeRender.
    GpuDcvsState gSpike = {};
    gSpike.init(8u, 17u, 5u);
    (void)gpuDcvsStep(kOppMhz, gSpike, (490ULL * 16000000ULL) / kOppMhz[gSpike.curOpp], 16000000ULL, true, false, 500, false, 0u, 0ULL, 85u);
    assert(!gSpike.activeRender && gSpike.activeRenderStreak == 1u);
    (void)gpuDcvsStep(kOppMhz, gSpike, (100ULL * 16000000ULL) / kOppMhz[gSpike.curOpp], 16000000ULL, true, false, 500, false, 0u, 16ULL, 85u);
    assert(!gSpike.activeRender && gSpike.activeRenderStreak == 0u);
    (void)gpuDcvsStep(kOppMhz, gSpike, (490ULL * 16000000ULL) / kOppMhz[gSpike.curOpp], 16000000ULL, true, false, 500, false, 0u, 32ULL, 85u);
    assert(!gSpike.activeRender && gSpike.activeRenderStreak == 1u);

    // 3f. Deadband [180, 280) MHz-eq (230 MHz-eq): neither enters from false nor exits from true across 16 ticks.
    GpuDcvsState gDead = {};
    gDead.init(8u, 17u, 5u);
    for (uint32_t i = 0u; i < 16u; ++i) {
        (void)gpuDcvsStep(kOppMhz, gDead, (230ULL * 16000000ULL) / kOppMhz[gDead.curOpp], 16000000ULL, true, false, 500, false, 0u, i * 16ULL, 85u);
        assert(!gDead.activeRender);
    }
    for (uint32_t i = 0u; i < 3u; ++i) {
        (void)gpuDcvsStep(kOppMhz, gDead, (490ULL * 16000000ULL) / kOppMhz[gDead.curOpp], 16000000ULL, true, false, 500, false, 0u, 300ULL + i * 16ULL, 85u);
    }
    assert(gDead.activeRender);
    for (uint32_t i = 0u; i < 16u; ++i) {
        (void)gpuDcvsStep(kOppMhz, gDead, (230ULL * 16000000ULL) / kOppMhz[gDead.curOpp], 16000000ULL, true, false, 500, false, 0u, 400ULL + i * 16ULL, 85u);
        assert(gDead.activeRender);
    }

    // 3g. Cold-start ramp from lit-idle OPP 1 (195 MHz) under 490 MHz-eq load: MUST climb cleanly to >= 925 MHz with 0 post-settle oscillation.
    GpuDcvsState gCold = {};
    gCold.init(1u, 17u, 5u);
    opp = 1u;
    uint32_t coldOsc = 0u;
    for (uint32_t i = 0u; i < 80u; ++i) {
        const uint64_t curMhz = kOppMhz[opp];
        uint64_t busyNs = (490ULL * 16000000ULL) / curMhz;
        if (busyNs > 16000000ULL) busyNs = 16000000ULL;
        const uint32_t next = gpuDcvsStep(kOppMhz, gCold, busyNs, 16000000ULL, true, false, 600, false, 0u, i * 16ULL, 85u);
        if (i >= 25u && next != opp) coldOsc++;
        opp = next;
    }
    assert(gCold.activeRender && kOppMhz[opp] >= 925u && coldOsc == 0u);

    // 3h. Monotonicity: activeRender NEVER loosens targetUtilPct <= 55 (50% stays 50%) and NEVER relaxes
    //     on touch (uiActive == true with targetUtilPct == 85 still enforces 55%, never relaxing to 85%).
    GpuDcvsState gTight = {};
    gTight.init(10u, 17u, 5u); // 826 MHz
    for (uint32_t i = 0u; i < 3u; ++i) {
        (void)gpuDcvsStep(kOppMhz, gTight, (430ULL * 16000000ULL) / kOppMhz[gTight.curOpp], 16000000ULL, true, false, 500, false, 0u, i * 16ULL, 50u);
    }
    assert(gTight.activeRender && gTight.activeRenderStreak == 0u);
    // At 925 MHz (OPP 12) & 450 MHz-eq (48.6% busy): @50% need=900*1.1=990 -> OPP 14 (1025), @55% need=818*1.1=899 (holds 925).
    gTight.curOpp = 12u; // 925 MHz
    assert(gpuDcvsStep(kOppMhz, gTight, (450ULL * 16000000ULL) / 925ULL, 16000000ULL, true, false, 500, false, 0u, 100ULL, 50u) > 12u);
    gTight.curOpp = 12u;
    assert(gpuDcvsStep(kOppMhz, gTight, (450ULL * 16000000ULL) / 925ULL, 16000000ULL, true, true, 500, false, 0u, 116ULL, 50u) > 12u);
    // At 732 MHz (OPP 8) & 490 MHz-eq (66.9% busy) with uiActive == true and targetUtilPct == 85:
    // @55% need=890*1.1=979 -> ramps to OPP 10 (826 MHz, +2 cap bypassed on uiActive -> OPP 14 = 1025 MHz);
    // @85% need=576*1.1=633 -> would NOT ramp!
    gTight.curOpp = 8u;
    assert(gpuDcvsStep(kOppMhz, gTight, (490ULL * 16000000ULL) / 732ULL, 16000000ULL, true, true, 500, false, 0u, 132ULL, 85u) > 8u);
}

static void testPhase2M2WakeBurstAndMultiTierDdr() {
    // 1. M2-P0: pm-sleep wake hardware reconciliation prevents stale curIdx from leaving Prime at 384 MHz
    CpuGovDomainState dom = {};
    dom.curIdx = 13u;
    dom.quietTicks = 5u;
    // Pre-fix bug: prev==next (13==13) skipped scmiFastSet even though hwCurLevel was 384 MHz (level 0)!
    assert(cpuGovShouldWriteScmi(13u, 13u, 2227200u, 384000u, false));
    assert(!cpuGovShouldWriteScmi(13u, 13u, 2227200u, 2227200u, false));
    assert(cpuGovShouldWriteScmi(13u, 13u, 2227200u, 2227200u, true)); // forceSync always writes
    cpuGovSyncDomainIdx(dom, 8u);
    assert(dom.curIdx == 8u && dom.quietTicks == 0u);

    // 2. M2-A: Bounded dual-loop elastic burst (die < 95C && shell < 41C, 2.0s max, 600ms rearm)
    InteractiveBurstConfig bcfg = {};
    InteractiveBurstState bst = {};
    bst.init(bcfg.maxBurstMs);
    // 2a. Lit idle: NEVER activates (0% IFPC/idle regression)
    for (int i = 0; i < 100; ++i) {
        assert(!interactiveBurstStep(bcfg, bst, 12u, true, false, false, 450, 320, false, false, false));
    }
    assert(bst.activations == 0u && bst.burstTicks == 0u && bst.budgetMs == bcfg.maxBurstMs);
    // 2b. Thermally gated off when die >= 95.0 C or shell >= 41.0 C or hardCapTripped
    assert(!interactiveBurstStep(bcfg, bst, 12u, true, false, false, 950, 350, false, true, true));
    assert(!interactiveBurstStep(bcfg, bst, 12u, true, false, false, 820, 410, false, true, true));
    assert(!interactiveBurstStep(bcfg, bst, 12u, true, false, false, 820, 350, true, true, true));
    assert(!interactiveBurstStep(bcfg, bst, 12u, true, true, false, 820, 350, false, true, true)); // screenOff
    // 2c. Valid interactive burst at die=88C (<95C), shell=37C (<41C): stays active for ~2000ms, then cools down!
    uint32_t activeMs = 0u;
    uint32_t trueTicks = 0u;
    bool hitZero = false;
    for (int i = 0; i < 200; ++i) {
        if (interactiveBurstStep(bcfg, bst, 12u, true, false, false, 880, 370, false, true, true)) {
            activeMs += 12u;
            ++trueTicks;
            if (bst.coolingDown && bst.budgetMs == 0u) hitZero = true;
        }
    }
    assert(hitZero && activeMs >= 1980u && activeMs <= 2016u);
    assert(bst.burstTicks == trueTicks);
    assert(bst.coolingDown && !bst.active && bst.budgetMs < bcfg.rearmMs);
    // Must stay off during cooldown until budget recovers >= 600 ms (~900 ms total at 2/3 refill)
    for (int i = 0; i < 35; ++i) {
        assert(!interactiveBurstStep(bcfg, bst, 12u, true, false, false, 880, 370, false, true, true));
    }
    assert(bst.coolingDown);
    for (int i = 0; i < 25; ++i) {
        (void)interactiveBurstStep(bcfg, bst, 12u, true, false, false, 880, 370, false, false, false);
    }
    assert(!bst.coolingDown && bst.budgetMs >= bcfg.rearmMs);
    assert(interactiveBurstStep(bcfg, bst, 12u, true, false, false, 880, 370, false, true, true));

    // 2d. cpuGovStep elastic burst allows Prime 3.80 GHz at die=88C (<95C) even from 2227 MHz in <=3 ticks
    ScmiPerfLevel primeLvls[25] = {};
    const uint32_t kPrimeKhz[25] = {
        384000, 556800, 691200, 825600, 960000, 1094400, 1228800, 1363200, 1497600, 1651200,
        1862400, 1996800, 2112000, 2227200, 2361600, 2476800, 2688000, 2841600, 2995200,
        3091200, 3436800, 3532800, 3628800, 3724800, 3801600
    };
    for (uint32_t i = 0u; i < 25u; ++i) { primeLvls[i].khz = kPrimeKhz[i]; primeLvls[i].level = i; }
    CpuGovConfig pcfg = {};
    pcfg.headroomPct = 145u; pcfg.uiFloorIdx = 9u; pcfg.yieldFloorIdx = 6u;
    pcfg.topSustainedIdx = 20u; pcfg.maxBoostIdx = 24u; pcfg.allowBoost = true; pcfg.boostMaxTempDeciC = 900;
    CpuGovDomainState pst = {};
    pst.curIdx = 13u; // 2227 MHz
    for (int t = 0; t < 3; ++t) {
        (void)cpuGovStep(primeLvls, 25u, pcfg, pst, 780u, 880, 20u, 20u, 0u, true, false, true);
    }
    assert(primeLvls[pst.curIdx].khz == 3801600u); // reached 3.80 GHz in 3 ticks (+4/tick slew during burst)

    // 2e. G0 continuous-render floor: 1-3 tick cursor blinks NEVER fire; >=4 ticks (48ms) holds 1996.8 MHz for 150ms
    ActiveRenderFloorState rst = {};
    rst.init();
    assert(activeRenderFloorKhz(rst, 12u, true, false, 0u, false, true) == 0u);
    assert(activeRenderFloorKhz(rst, 12u, true, false, 0u, false, true) == 0u);
    assert(activeRenderFloorKhz(rst, 12u, true, false, 0u, false, true) == 0u);
    assert(activeRenderFloorKhz(rst, 12u, true, false, 0u, false, false) == 0u); // blink gap resets streak!
    for (int i = 0; i < 4; ++i) {
        uint32_t khz = activeRenderFloorKhz(rst, 12u, true, false, 0u, false, true);
        if (i < 3) assert(khz == 0u);
        else assert(khz == 1996800u);
    }
    // Holds 150ms after flips stop, then exits cleanly
    assert(activeRenderFloorKhz(rst, 12u, true, false, 0u, false, false) == 1996800u);
    for (int i = 0; i < 14; ++i) (void)activeRenderFloorKhz(rst, 12u, true, false, 0u, false, false);
    assert(activeRenderFloorKhz(rst, 12u, true, false, 0u, false, false) == 0u);
    // Yields immediately on pressure >= 2 or screenOff
    for (int i = 0; i < 4; ++i) (void)activeRenderFloorKhz(rst, 12u, true, false, 0u, false, true);
    assert(activeRenderFloorKhz(rst, 12u, true, false, 2u, false, true) == 0u);

    // 3. M2-B: 4-tier DDR/LLCC scaling (4.8 / 9.6 / 12.8 / 16.5 GB/s) + UFS >= 9.6 GB/s P0 invariant
    DdrMultiTierConfig dcfg = {};
    DdrAutoState dst = { 0, 0u, 0u };
    // 3a. Lit idle stays at 4.8 GB/s, ACV=0
    for (int i = 0; i < 20; ++i) {
        assert(ddrAutoStepMultiTier(dcfg, dst, 150u, 100u, 300u, 5u, false, false, false) == 0u);
    }
    assert(ddrMultiTierAcvMask(dst.state, dcfg.acvPerfMask) == 0u);
    // 3b. Medium load (~2 cores busy = 1800) rises to Tier 1 (9.6 GB/s, ACV=0 — NOT 16.5G!)
    uint32_t vote = 0u;
    for (int i = 0; i < 5; ++i) vote = ddrAutoStepMultiTier(dcfg, dst, 700u, 500u, 1800u, 10u, false, false, false);
    assert(vote == 9600000u);
    ddrMultiTierSyncState(dcfg, dst, vote);
    assert(dst.state == 1 && ddrMultiTierAcvMask(dst.state, dcfg.acvPerfMask) == 0u);
    // 3c. Heavy load (3.6 cores busy) rises to Tier 2 (12.8 GB/s, ACV=0)
    vote = 0u;
    for (int i = 0; i < 5; ++i) vote = ddrAutoStepMultiTier(dcfg, dst, 900u, 850u, 3600u, 15u, false, false, false);
    assert(vote == 12800000u);
    ddrMultiTierSyncState(dcfg, dst, vote);
    assert(dst.state == 2 && ddrMultiTierAcvMask(dst.state, dcfg.acvPerfMask) == 0u);
    // 3d. Extreme saturation (6.0 cores busy) rises to Tier 3 (16.5 GB/s, ACV=0x4)
    vote = 0u;
    for (int i = 0; i < 5; ++i) vote = ddrAutoStepMultiTier(dcfg, dst, 980u, 980u, 6000u, 10u, false, false, false);
    assert(vote == 16500000u);
    ddrMultiTierSyncState(dcfg, dst, vote);
    assert(dst.state == 3 && ddrMultiTierAcvMask(dst.state, dcfg.acvPerfMask) == 4u);
    // 3e. Idle steps down 1 tier at a time (16.5 -> 12.8 -> 9.6 -> 4.8 GB/s) and drops ACV as soon as leaving Tier 3
    for (int expectedTier = 2; expectedTier >= 0; --expectedTier) {
        vote = 0u;
        for (int i = 0; i < 40; ++i) vote = ddrAutoStepMultiTier(dcfg, dst, 50u, 50u, 100u, 0u, false, false, false);
        assert(vote == dcfg.tierKbps[expectedTier]);
        ddrMultiTierSyncState(dcfg, dst, vote);
        assert(dst.state == expectedTier && ddrMultiTierAcvMask(dst.state, dcfg.acvPerfMask) == 0u);
    }
    // 3f. UFS 4.0 Gear 5 P0 Guard: from Tier 0 (4.8 GB/s), ufsActive IMMEDIATELY jumps to >= 9.6 GB/s in 1 tick
    //     and NEVER downshifts below 9.6 GB/s while ufsActive remains true!
    vote = ddrAutoStepMultiTier(dcfg, dst, 50u, 50u, 100u, 0u, false, true, false);
    assert(vote == 9600000u);
    ddrMultiTierSyncState(dcfg, dst, vote);
    for (int i = 0; i < 100; ++i) {
        assert(ddrAutoStepMultiTier(dcfg, dst, 0u, 0u, 0u, 0u, false, true, false) == 0u);
    }
    assert(dst.state == 1);

    // 3g. Cold-Diff regression fix (S1/S3 glass_blur & S5 4K60 VPU):
    //     gpuBusyPct=40% (gpuActive=true) + CPU sumBusyPm=2200 or 1100 MUST reach Tier 1 (9.6 GB/s, ACV=0),
    //     NEVER starve at Tier 0 (4.8 GB/s) or cliff-jump 4.8 -> 12.8 GB/s!
    DdrAutoState gst = { 0, 0u, 0u };
    vote = 0u;
    for (int i = 0; i < 5; ++i) {
        vote = ddrAutoStepMultiTier(dcfg, gst, 700u, 600u, 2200u, 40u, true, false, false);
    }
    assert(vote == 9600000u);
    ddrMultiTierSyncState(dcfg, gst, vote);
    assert(gst.state == 1 && ddrMultiTierAcvMask(gst.state, dcfg.acvPerfMask) == 0u);
    // And stays at Tier 1 (never drops to 4.8 GB/s) under gpuBusyPct=40% + sumBusyPm=1100
    for (int i = 0; i < 60; ++i) {
        assert(ddrAutoStepMultiTier(dcfg, gst, 500u, 400u, 1100u, 40u, true, false, false) == 0u);
    }
    assert(gst.state == 1);
    // Still drops cleanly back to Tier 0 (4.8 GB/s) at lit-idle (gpu=5%, sumBusy=300)
    vote = 0u;
    for (int i = 0; i < 40; ++i) {
        vote = ddrAutoStepMultiTier(dcfg, gst, 100u, 100u, 300u, 5u, false, false, false);
    }
    assert(vote == 4800000u);

    // 3h. Live-hardware bug regression: periodic UFS I/O while sitting at Tier 3 (16.5 GB/s) MUST NOT
    //     trap DDR at 16.5 GB/s forever — it MUST step down cleanly 16.5 -> 12.8 -> 9.6 GB/s and stop at Tier 1!
    DdrAutoState ust = { 3, 0u, 0u };
    vote = 0u;
    for (int i = 0; i < 40; ++i) {
        const bool ufsPulse = ((i % 10) == 0);
        vote = ddrAutoStepMultiTier(dcfg, ust, 200u, 200u, 400u, 5u, false, ufsPulse, false);
    }
    assert(vote == 12800000u);
    ddrMultiTierSyncState(dcfg, ust, vote);
    assert(ust.state == 2 && ddrMultiTierAcvMask(ust.state, dcfg.acvPerfMask) == 0u);
    vote = 0u;
    for (int i = 0; i < 40; ++i) {
        const bool ufsPulse = ((i % 10) == 0);
        vote = ddrAutoStepMultiTier(dcfg, ust, 200u, 200u, 400u, 5u, false, ufsPulse, false);
    }
    assert(vote == 9600000u);
    ddrMultiTierSyncState(dcfg, ust, vote);
    assert(ust.state == 1);
    // And NEVER steps below 9.6 GB/s while UFS remains continuously active!
    for (int i = 0; i < 100; ++i) {
        assert(ddrAutoStepMultiTier(dcfg, ust, 50u, 50u, 100u, 0u, false, true, false) == 0u);
    }
    assert(ust.state == 1);

    // 4. Live-hardware bug regression (M2-P0 post-wake GPU 195 MHz 40 Hz starvation trap):
    //    Starting cold at opp=1 (195 MHz) with non-touch 50% busy continuous rendering MUST escape
    //    to opp=2 (301 MHz) after 3 ticks (48 ms), while lit-idle (5% busy) stays at opp=1 (195 MHz)!
    static constexpr uint32_t kGpuOpp[18] = {
        0, 195, 301, 403, 500, 589, 646, 714, 732, 795, 826, 891, 925, 975, 1025, 1075, 1150, 1225
    };
    GpuDcvsState gWake = {};
    gWake.init(1u, 17u, 5u);
    for (int i = 0; i < 20; ++i) {
        assert(gpuDcvsStep(kGpuOpp, gWake, 800000ULL, 16000000ULL, false, false, 500, false, 0u, i * 16ULL, 85u) == 1u);
    }
    uint32_t wOpp = 1u;
    for (int i = 0; i < 3; ++i) {
        wOpp = gpuDcvsStep(kGpuOpp, gWake, 8000000ULL, 16000000ULL, true, false, 600, false, 0u, 400ULL + i * 16ULL, 85u);
    }
    assert(wOpp == 2u && kGpuOpp[wOpp] == 301u);
    // 4b. Anti-ping-pong regression (caught in M3 15-min soak post-wake s5_post_wake_native_120hz):
    //     Once at opp=2 (301 MHz), sustained ~110 MHz-eq work (~36.5% busy at 301 MHz, 56% busy at 195 MHz)
    //     MUST stay rock-solid at opp=2 for 30 consecutive ticks (never drop back to 195 MHz in 32 ms!),
    //     and still drop cleanly to opp=1 after >= 80 ms true idle.
    for (int i = 0; i < 30; ++i) {
        wOpp = gpuDcvsStep(kGpuOpp, gWake, 5850000ULL, 16000000ULL, true, false, 650, false, 0u, 500ULL + i * 16ULL, 85u);
        assert(wOpp == 2u);
    }
    for (int i = 0; i < 8; ++i) {
        wOpp = gpuDcvsStep(kGpuOpp, gWake, 0ULL, 16000000ULL, false, false, 500, false, 0u, 1100ULL + i * 16ULL, 85u);
    }
    assert(wOpp == 1u);

    // 5. M3-1 rev2: Hardware-UI-Gated Prime UI hint (0 during headless compute & screen-off; 1 on active UI)
    assert(computePrimeUiHint(false, false, false, false) == 0u); // headless 8c compute / lit-idle -> 0
    assert(computePrimeUiHint(true,  true,  true,  true)  == 0u); // screen-off -> always 0
    assert(computePrimeUiHint(false, true,  false, false) == 1u); // continuous 120Hz flips -> 1
    assert(computePrimeUiHint(false, false, true,  false) == 1u); // interactive burst -> 1
    assert(computePrimeUiHint(false, false, false, true)  == 1u); // touch/HID input -> 1

    // 6. Cold-Diff Red->Green regression tests (OPEN-1..OPEN-7):
    // 6a. OPEN-1: Burst MUST NEVER bypass user cap (2000 MHz), thermal hard cap (capIdx=16), or custom cpu.temp!
    {
        CpuGovDomainState capSt = {};
        capSt.curIdx = 11u; // 1996.8 MHz
        const uint32_t userCapIdx = scmiLevelAtMostKhz(primeLvls, 25u, 2000000u); // idx 11 (1996.8 MHz)
        for (int t = 0; t < 10; ++t) {
            (void)cpuGovStep(primeLvls, 25u, pcfg, capSt, 900u, 800, 20u, userCapIdx, 0u, true, false, true, 950);
            assert(primeLvls[capSt.curIdx].khz <= 2000000u);
        }
        // Thermal hard cap capIdx=16 (2688 MHz) at die 94.5 C: MUST stay <= 2688 MHz even during burst!
        CpuGovDomainState thSt = {};
        thSt.curIdx = 16u;
        for (int t = 0; t < 10; ++t) {
            (void)cpuGovStep(primeLvls, 25u, pcfg, thSt, 900u, 945, 16u, 20u, 0u, true, false, true, 950);
            assert(primeLvls[thSt.curIdx].khz <= 2688000u);
        }
        // Custom cpu.temp=75 C lowers burst die ceiling to 76.0 C (pol.boostMaxTempDeciC)
        const ThermalPolicyParams tunedPol = thermalPolicyTuned(thermalPolicyParams(kThermalProfileBalanced), 75u, 0u, 0u);
        const int32_t burstDieLim = interactiveBurstMaxDieDeciC(tunedPol, 75u);
        assert(burstDieLim == 760);
        InteractiveBurstConfig customCfg = {};
        customCfg.maxDieDeciC = burstDieLim;
        InteractiveBurstState cbst = {};
        cbst.init(customCfg.maxBurstMs);
        assert(!interactiveBurstStep(customCfg, cbst, 12u, true, false, false, 760, 350, false, true, true));
        assert(interactiveBurstStep(customCfg, cbst, 12u, true, false, false, 755, 350, false, true, true));
        // Even if burstActive is manually passed at die=76.5 C with tuned policy (boostMaxTemp=760), Prime stays <= topSustained
        CpuGovConfig ctCfg = pcfg;
        ctCfg.boostMaxTempDeciC = tunedPol.boostMaxTempDeciC;
        CpuGovDomainState ctSt = {};
        ctSt.curIdx = 20u;
        (void)cpuGovStep(primeLvls, 25u, ctCfg, ctSt, 900u, 765, 20u, 20u, 0u, true, false, true, burstDieLim);
        assert(ctSt.curIdx == 20u);
    }

    // 6b. OPEN-2: Charging shell thermal guard MUST remain conservative max(board, oled), NOT 60/40 blend!
    {
        for (int32_t boardD : { 420, 450, 469, 475 }) {
            const int32_t oledD = 360;
            const int32_t chgShell = selectChargeShellTempDeciC(true, true, boardD, true, oledD, true, 3400);
            assert(chgShell == boardD);
            ChargeHeat chNew{}, chOld{};
            chNew.init(); chOld.init();
            chNew.stepCase(chgShell);
            chOld.stepCase(boardD);
            assert(chNew.pressure() == chOld.pressure());
            if (boardD == 420) assert(chNew.pressure() == 1u);
            if (boardD >= 450) assert(chNew.pressure() == 2u);
        }
    }

    // 6c. OPEN-3: mem.high (forceHigh=true) under Multi-Tier DDR MUST immediately reach & hold 16.5 GB/s even at light load!
    {
        DdrAutoState mh = { 0, 0u, 0u };
        assert(ddrAutoStepMultiTier(dcfg, mh, 50u, 50u, 100u, 0u, false, false, false, true) == 16500000u);
        ddrMultiTierSyncState(dcfg, mh, 16500000u);
        assert(mh.state == 3 && ddrMultiTierAcvMask(mh.state, dcfg.acvPerfMask) == 4u);
        for (int i = 0; i < 100; ++i) {
            assert(ddrAutoStepMultiTier(dcfg, mh, 20u, 20u, 40u, 0u, false, false, false, true) == 0u);
        }
        assert(mh.state == 3);
    }

    // 6d. OPEN-4: GPU opp=1<->2 steady-state sweep 60..190 MHz-eq MUST exhibit ZERO post-settle oscillation!
    {
        for (uint64_t work = 60ULL; work <= 190ULL; work += 5ULL) {
            GpuDcvsState gSw = {};
            gSw.init(1u, 17u, 5u);
            uint32_t cur = 1u;
            uint32_t osc = 0u;
            for (uint32_t i = 0u; i < 200u; ++i) {
                uint64_t busyNs = (work * 16000000ULL) / kGpuOpp[cur];
                if (busyNs > 16000000ULL) busyNs = 16000000ULL;
                const uint32_t nxt = gpuDcvsStep(kGpuOpp, gSw, busyNs, 16000000ULL, true, false, 600, false, 0u, i * 16ULL, 85u);
                if (i >= 40u && nxt != cur) osc++;
                cur = nxt;
            }
            assert(osc == 0u);
        }
    }

    // 6e. OPEN-5: Burst budget MUST recharge during screenOff so first touch on wake gets burst!
    {
        InteractiveBurstState sbst = {};
        sbst.init(bcfg.maxBurstMs);
        sbst.budgetMs = 0u;
        sbst.coolingDown = true;
        for (int i = 0; i < 100; ++i) {
            assert(!interactiveBurstStep(bcfg, sbst, 12u, true, true, false, 500, 320, false, false, false));
        }
        assert(!sbst.coolingDown && sbst.budgetMs >= bcfg.rearmMs);
        assert(interactiveBurstStep(bcfg, sbst, 12u, true, false, false, 500, 320, false, true, true));
    }

    // 6f. OPEN-7: Toggling multiTier off while at 9.6 GB/s MUST upshift to 16.5 GB/s under heavy load AND cool to 4.8 GB/s on idle!
    {
        DdrCpuAutoConfig bincfg = {};
        DdrAutoState binSt = { 1, 0u, 0u };
        ddrAutoSyncState(bincfg, binSt, 9600000u);
        assert(binSt.state == 2);
        uint32_t v = 0u;
        for (int i = 0; i < 10; ++i) {
            v = ddrAutoStepCpuOnly(bincfg, binSt, 950u, 950u, 4500u, 5u, false, false, false);
            if (v != 0u) break;
        }
        assert(v == 16500000u);
        // And under idle from 9.6 GB/s, cools cleanly to 4.8 GB/s after downStreakTicks
        ddrAutoSyncState(bincfg, binSt, 9600000u);
        assert(binSt.state == 2);
        v = 0u;
        for (int i = 0; i < 45; ++i) {
            v = ddrAutoStepCpuOnly(bincfg, binSt, 50u, 50u, 100u, 0u, false, false, false);
            if (v != 0u) break;
        }
        assert(v == 4800000u);
    }

    // 6g. Rev2 Cold-Diff Red->Green: OPEN-A (gear 8 hysteresis 41.2 -> 40.5 C), OPEN-B (mcapUserOverride & ownHold),
    //     D7 (ddrOffShouldRelease for 9.6/12.8/16.5G & OPEN-6 fb perf split line lengths < 384B).
    {
        // OPEN-A: shell rises to 41.2 C (enters gear 8, pressure=1) then cools to 40.5 C (still gear 8, pressure=1):
        // burst MUST remain OFF until gear 8 hysteresis exits (< 40.0 C)!
        int32_t sg = shellGearStep(-1, 412);
        assert(sg == 8 && shellGearPressure(sg) == 1u);
        sg = shellGearStep(sg, 405);
        assert(sg == 8 && shellGearPressure(sg) == 1u);
        InteractiveBurstState g8st = {};
        g8st.init(bcfg.maxBurstMs);
        assert(!interactiveBurstStep(bcfg, g8st, 12u, true, false, false, 700, 405, false, true, true,
                                     (shellGearPressure(sg) > 0u) || (sg >= 8)));
        sg = shellGearStep(sg, 398);
        assert(sg < 8 && shellGearPressure(sg) == 0u);
        assert(interactiveBurstStep(bcfg, g8st, 12u, true, false, false, 700, 398, false, true, true,
                                    (shellGearPressure(sg) > 0u) || (sg >= 8)));

        // OPEN-B: explicit user `freq mcap 1500 1500` (mcHotCapUserOverride=true) MUST stay enforced during burst,
        // and explicit `ownHold` (`cpu.hold`/`cpu.holdms`) MUST NOT be lifted by non-touch burst!
        const uint32_t m1500 = scmiLevelAtMostKhz(primeLvls, 25u, 1500000u);
        const CpuDomainBurstCaps mcUserCaps = computeCpuDomainBurstCaps(
            primeLvls, 25u, 1u, 20u, 20u, 0u, 0u, 24u, 1500000u, true,
            true, false, true, true, false, 450);
        assert(mcUserCaps.effShellCap == m1500 && mcUserCaps.maxBoostIdx == m1500 && !mcUserCaps.allowBoost);
        const CpuDomainBurstCaps uCap3500 = computeCpuDomainBurstCaps(
            primeLvls, 25u, 1u, 20u, 20u, 3500000u, 0u, 24u, 0u, false,
            false, false, true, true, false, 450);
        assert(primeLvls[uCap3500.maxBoostIdx].khz <= 3500000u);
        assert(!burstLiftsCpuBounce(false, true, true));  // non-touch burst does NOT lift ownHold
        assert(burstLiftsCpuBounce(true, true, true));    // real touch/HID input still lifts
        assert(burstLiftsCpuBounce(false, true, false));  // without ownHold, burst lifts normally

        // D7: gov-off ddr auto off releases 9.6/12.8/16.5G, ignores 4.8G
        assert(ddrOffShouldRelease(9600000u));
        assert(ddrOffShouldRelease(12800000u));
        assert(ddrOffShouldRelease(16500000u));
        assert(!ddrOffShouldRelease(4800000u));

        // OPEN-6: verify both halves of fbPerfDump stay comfortably below sm8845_usbcon_printf 384B buffer even on 120s+ extreme counts
        char p1[384], p2[384];
        const int n1 = std::snprintf(
            p1, sizeof(p1),
            "\r\n[fb] perf: active=%u win=%llums flips=%u distinct=%u distinct_fps=%u.%u intf=%u fps=%u.%u "
            "active_fps=%u.%u active_ms=%llu frame_p50_ms=%u.%02u frame_p95_ms=%u.%02u fps_p99_ms=%u.%02u "
            "dt_max_ms=%u.%02u idle_gaps=%u ",
            2u, 999999ULL, 999999u, 999999u, 120u, 9u, 999999u, 120u, 9u,
            120u, 9u, 999999ULL, 999u, 99u, 999u, 99u, 999u, 99u, 999u, 99u, 9999u);
        const int n2 = std::snprintf(
            p2, sizeof(p2),
            "jank12ms=%u jank16ms=%u jank33ms=%u "
            "lag_late=%u fence_max_us=%u latch_max_us=%u in2photon_p50_ms=%u.%02u in2photon_p95_ms=%u.%02u "
            "scan_ovl=%u drop=%u cb3_fsr=0x%x\r\n",
            99999u, 99999u, 99999u, 99999u, 9999999u, 9999999u, 999u, 99u, 999u, 99u, 9999u, 9999u, 0xffffffffu);
        assert(n1 > 0 && n1 < 350 && n2 > 0 && n2 < 350);
    }
}

int main() {
    battery_test::testPoll();
    battery_test::testPlug();
    battery_test::testSupply();
    battery_test::testReadAnew();
    battery_test::testSocketAndSleep();
    battery_test::testFreshness();
    battery_test::testTimePublish();
    ScmiPerfLevel opp[4] = {};
    opp[0].khz = 384000; opp[1].khz = 900000; opp[2].khz = 1200000; opp[3].khz = 3200000;
    assert(screenOffCeiling(opp,4,3,true)==2 && screenOffCeiling(opp,4,1,true)==1);
    assert(screenOffCeiling(opp,4,3,false)==3 && screenOffCeiling(opp,4,0,true)==0);
    ScmiPerfLevel dk[7] = {};   // cpu.dark 1: 1.2 GHz at first, Android's screen-off clocks for work that goes on, never above the thermal ceiling
    const uint32_t kDark[7] = { 384000, 1152000, 2016000, 2035200, 2476800, 2496000, 3800000 };   // and a level right above each limit
    for (uint32_t i = 0; i < 7u; ++i) dk[i].khz = kDark[i];
    assert(screenOffCeiling(dk,7,6,true,0u,299u)==1 && screenOffCeiling(dk,7,6,true,0u,300u)==2 && screenOffCeiling(dk,7,6,true,1u,300u)==4);
    assert(screenOffCeiling(dk,7,1,true,1u,9000u)==1 && screenOffCeiling(dk,7,6,false,1u,0u)==6);
    testTsensV2();
    testScmiPerf();
    testDiskFloor();
    testPowerModes();
    testConsoleWords();
    testTunes();
    testGpuLeastClock();
    testHeatLimits();
    testBatteryAndFbPerf();
    testBatteryTimeEstimate();
    testThermalProtectionAndShellGears();
    testCpuGovernorAndBoost();
    testNoHigherClocksWithoutTemp();
    testGov12msTickTimingContracts();
    testGpuDcvs();
    testDdrBcmVoting();
    testChgSuspendGuardrails();
    testAdrenoPhase4HfiAndAbq();
    testWave1ThermalProfiles();
    testWave1CpuOnlyDdrAuto();
    testWave3AThermalNtcRoDecoders();
    testWave3BAdc5Gen3Ntc();
    testWave3BAlorLlccEncoding();
    testWave3BGen8BwDcvs();
    testWave4BBgCapPolicy();
    testAndroidDvfsAlignment();
    testPhase2M2WakeBurstAndMultiTierDdr();
    std::printf("  PASS: power_host_test (TSENS-v2 + SCMI 0x13 + Thermal 7A.3 + Wave1 T1.1/T1.2 + Wave3A/3B NTC/LLCC/BW-DCVS + Wave4B AMP/BgCap + CPU Gov 7B.2 + Smooth T-4.3 + GPU DCVS/ACD/ABQ + DDR BCM 7B.4 + P3 ChgSusp + Android DVFS Align + M2 Wake/Burst/MultiTierDDR ASan+UBSan 100%% OK)\n");
    return 0;
}
