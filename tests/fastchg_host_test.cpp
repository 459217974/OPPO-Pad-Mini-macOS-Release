// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mac host Gate C test for OPD2515 67W Fast Charging protocol & safety core.
// Directly #includes production header Opd2515FastChgProto.h (zero copy!).

#include <assert.h>
#include <initializer_list>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../board/opd2515/package/Opd2515FastChgProto.h"

using namespace opd2515_fastchg;

static void testSoccpFramingAndPdo(void) {
    uint8_t getPkt[24] = {};
    buildSoccpPropGetPkt(getPkt, kPropChgType);
    assert(getLe32(getPkt + 0) == 0x800au);
    assert(getLe32(getPkt + 4) == 1u);
    assert(getLe32(getPkt + 8) == 0x301u);
    assert(getLe32(getPkt + 12) == 0u);
    assert(getLe32(getPkt + 16) == 7u);
    assert(getLe32(getPkt + 20) == 0u);

    uint8_t setPkt[24] = {};
    buildSoccpPropSetPkt(setPkt, kPropFixedPdMv, 9000);
    assert(getLe32(setPkt + 8) == 0x300u);
    assert(getLe32(setPkt + 16) == 0x47u);
    assert(getLe32(setPkt + 20) == 9000u);
    assert(isValidFixedPdMv(5000u));
    assert(isValidFixedPdMv(9000u));
    assert(isValidFixedPdMv(12000u));
    assert(!isValidFixedPdMv(15000u));
    assert(!isValidFixedPdMv(0u));

    uint8_t req[16] = {};
    buildPpsReadBufReqPkt(req);
    assert(getLe32(req + 8) == 0x10004u);
    assert(getLe32(req + 12) == 0x200u);

    // Synthesize a 528B 0x10004 RX packet with 1 Fixed PDO (9V/2A) + 1 PPS APDO (3.3-11V/5A)
    uint8_t rx[528] = {};
    putLe32(rx + 0, kBattmgrOwner);
    putLe32(rx + 4, kMsgTypeReqResp);
    putLe32(rx + 8, kOpPpsReadBuf);
    putLe32(rx + 12, 5000u);  // imax
    putLe32(rx + 16, 11000u); // vmax
    // Fixed 9V/2A: type=0, v=180 (0xb4)<<10, i=200 (0xc8)
    const uint32_t fixed9v2a = (180u << 10) | 200u;
    // PPS 3.3V..11.0V @ 5.0A: type=3<<30, max=110<<17, min=33<<8, cur=100 (5000/50)
    const uint32_t pps11v5a = (3u << 30) | (110u << 17) | (33u << 8) | 100u;
    putLe32(rx + 20, fixed9v2a);
    putLe32(rx + 24, pps11v5a);
    putLe32(rx + 12 + 512, 36u); // declared size

    uint32_t pdos[kPpsMaxPdos] = {};
    uint32_t cnt = 0u, vmax = 0u, imax = 0u;
    assert(parsePpsReadBufResp(rx, sizeof(rx), pdos, &cnt, &vmax, &imax));
    assert(cnt == 2u && vmax == 11000u && imax == 5000u);

    const PdoInfo p0 = decodePdo(pdos[0]);
    assert(p0.type == 0u && p0.minMv == 9000u && p0.maxMv == 9000u && p0.maxMa == 2000u);
    const PdoInfo p1 = decodePdo(pdos[1]);
    assert(p1.type == 3u && p1.minMv == 3300u && p1.maxMv == 11000u && p1.maxMa == 5000u);

    // Charger type mapping
    bool need8 = false;
    assert(mapChargerType(6u, 1u, &need8) == 6u && !need8); // PD skips prop8
    assert(mapChargerType(2u, 1u, &need8) == 13u && need8); // subtype override
    assert(mapChargerType(9u, 0u, &need8) == 2u && need8);
    assert(mapChargerType(17u, 0u, &need8) == 9u && need8);
    assert(isUsbDataHostType(0u));
    assert(isUsbDataHostType(1u));
    assert(isUsbDataHostType(3u));
    assert(!isUsbDataHostType(2u));
    assert(!isUsbDataHostType(6u));
    assert(!isConfirmedWallCharger(false, 2u)); // fail-closed when prop7 missing!
    assert(!isConfirmedWallCharger(true, 0u));
    assert(!isConfirmedWallCharger(true, 1u));
    assert(!isConfirmedWallCharger(true, 3u));
    assert(isConfirmedWallCharger(true, 2u));
    assert(isConfirmedWallCharger(true, 6u));
    // A computer with USB-PD (prop7 = 17): no handshake, no switch of the USB data lines.
    const uint32_t mac = mapChargerType(17u, 0u);
    assert(mac == kChgTypePdSdp && isUsbDataHostType(mac) && !isConfirmedWallCharger(true, mac));
    assert(checkFastChgSafety(true, mac, 2500, 3900u, 50u, 0u, false, true) == kSafeRejectUsbHost);
    // Every charger stays one: DCP both ways, PD 6..8, and VOOC / SuperVOOC named by prop8 whatever prop7 says.
    for (uint32_t p7 : { 2u, 9u, 6u, 7u, 8u }) assert(isConfirmedWallCharger(true, mapChargerType(p7, 0u)));
    for (uint32_t p7 : { 2u, 9u, 17u }) {
        for (uint32_t p8 : { 1u, 2u, 4u }) assert(isConfirmedWallCharger(true, mapChargerType(p7, p8)));
    }
    for (uint32_t t = 0u; t <= 15u; ++t) {
        assert(isConfirmedWallCharger(true, t) == (t <= 14u && t != 0u && t != 1u && t != 3u && t != 9u));
    }
}

static void testWas4783AndSc8547(void) {
    assert(decodeWas4783Route(0x05u) == kWasRouteUsb);
    assert(decodeWas4783Route(0x0fu) == kWasRouteFastChg);
    assert(decodeWas4783Route(0x0au) == kWasRouteAudio);
    assert(decodeWas4783Route(0x00u) == kWasRouteOpen);

    // Watchdog encoding
    assert(encodeSc8547Wdt(0u) == 0);
    assert(encodeSc8547Wdt(200u) == 1);
    assert(encodeSc8547Wdt(500u) == 2);
    assert(encodeSc8547Wdt(1000u) == 3);
    assert(encodeSc8547Wdt(3000u) == 4);
    assert(encodeSc8547Wdt(30000u) == 5);
    assert(encodeSc8547Wdt(30001u) == -1);

    // ChgCtrl master/slave D vs G
    assert(sc8547ChgCtrlVal(kScId8547D, false, true)  == 0x80u);
    assert(sc8547ChgCtrlVal(kScId8547D, false, false) == 0x00u);
    assert(sc8547ChgCtrlVal(kScId8547D, true,  true)  == 0x81u);
    assert(sc8547ChgCtrlVal(kScId8547D, true,  false) == 0x01u);
    assert(sc8547ChgCtrlVal(kScId8547G, true,  true)  == 0x84u);

    // 10-byte BE 12-bit ADC decode:
    //   IBUS=1600 -> 3000 mA, VBUS=2933 -> 10998 mV, VAC=2200 -> 11000 mV,
    //   VSYS=3200 -> 4000 mV, VBAT=3400 -> 4250 mV
    const uint8_t adc[10] = {
        0xf6, 0x40, // top 4 bits masked -> 0x640 = 1600 -> 3000 mA
        0x0b, 0x75, // 2933 -> 10998 mV
        0x08, 0x98, // 2200 -> 11000 mV
        0x0c, 0x80, // 3200 -> 4000 mV
        0x0d, 0x48, // 3400 -> 4250 mV
    };
    const Sc8547Adc a = decodeSc8547Adc10(adc);
    assert(a.ibusMa == 3000u);
    assert(a.vbusMv == 10998u);
    assert(a.vacMv  == 11000u);
    assert(a.vsysMv == 4000u);
    assert(a.vbatMv == 4250u);

    // Fault decoding
    assert(decodeSc8547Faults(0x04u, 0x00u, 0x00u, 0x00u) == 0u); // bit2 is running stat, NOT fault!
    const uint32_t f = decodeSc8547Faults(0x80u, 0x08u, 0x04u, 0x50u);
    assert((f & kScFaultTsd) && (f & kScFaultWdt) && (f & kScFaultPmidOvp) &&
           (f & kScFaultVbatOvp) && (f & kScFaultVbusOvp));
}

static void testSuperVoocCodecAndIdent(void) {
    // RX head decoding: SVOOC ask_fastchg (head=4, mesg=4 -> (4<<5)|(4<<1) = 0x88)
    const VoocRxFrame f1 = decodeVoocRx(0x88u);
    assert(f1.valid && f1.type == kVoocSvooc && f1.replyHead == 0x1u && f1.mesg == 0x04u && !f1.moveHead);
    // Moved SVOOC frame (mhead=4, mesg=0x0c -> (4<<4)|0x0c = 0x4c)
    const VoocRxFrame f2 = decodeVoocRx(0x4cu);
    assert(f2.valid && f2.type == kVoocSvooc && f2.replyHead == 0x1u && f2.mesg == 0x0cu && f2.moveHead);
    // VOOC20/VOOC30 ambiguity 0xb0..0xbf resolves to VOOC20
    const VoocRxFrame f3 = decodeVoocRx(0xb4u);
    assert(f3.valid && f3.type == kVooc20 && f3.replyHead == 0x5u && !f3.moveHead);

    // TX 10-bit rbit10 encoding round-trip
    uint8_t r2c = 0u, r2d = 0u;
    encodeVoocTx(0x1u, 0x2au, false, &r2c, &r2d);
    const uint16_t raw10 = static_cast<uint16_t>((static_cast<uint16_t>(r2c) << 8) | r2d);
    const uint16_t unrev = rbit10(raw10);
    assert((unrev & 0x7u) == 0x1u);
    assert(((unrev >> 3) & 0x7fu) == 0x2au);

    // SuperVOOC cmd 0x0c 14-bit permutation: verify bijective coverage across all 14 single-bit vectors!
    uint16_t seenMask = 0u;
    for (unsigned b = 0u; b < 14u; ++b) {
        const uint8_t rl = (b < 7u) ? static_cast<uint8_t>(1u << b) : 0u;
        const uint8_t rh = (b >= 7u) ? static_cast<uint8_t>(1u << (b - 7u)) : 0u;
        uint8_t p1 = 0u, p2 = 0u;
        uint16_t local = 0u;
        svoocEncodeIdent(rl, rh, &p1, &p2, &local);
        const uint16_t combined = static_cast<uint16_t>(p1 | (static_cast<uint16_t>(p2) << 7));
        // Exactly 1 bit set in output and never collides with previous bits
        assert(combined != 0u && (combined & (combined - 1u)) == 0u);
        assert((seenMask & combined) == 0u);
        seenMask |= combined;
        assert(svoocVerifyIdent(local, local));
        assert(svoocVerifyIdent(static_cast<uint16_t>(local | 0x0101u), local)); // masked by 0xfefe
        assert(!svoocVerifyIdent(static_cast<uint16_t>(local ^ 0x0002u), local));
    }
    assert(seenMask == 0x3fffu);

    // VBAT & current payload encoding
    assert(svoocEncodeVbatPayload(3404) == rbitN(0u, 7u));
    assert(svoocEncodeVbatPayload(4004) == rbitN(60u, 7u));
    assert(svoocEncodeVbatPayload(5000) == rbitN(125u, 7u)); // clamped
    assert(svoocEncodeCurrPayload(61u) == rbitN(61u, 7u));
    assert(svoocEncodeCurrPayload(99u) == rbitN(61u, 7u));   // clamped at 6.1A (67W)

    // Full virtual OPPO 67W SuperVOOC adapter loopback simulation
    SvoocFsm fsm;
    svoocFsmInit(fsm, 61u);
    auto mkSvooc = [](uint8_t m) -> uint8_t { return static_cast<uint8_t>((4u << 5) | ((m & 0xfu) << 1)); };

    // Invalid noise ignored until 0xa8/0x54/0x88/0x44 first frame
    assert(!svoocFsmOnRx(fsm, 0x12u, 0, 5000, 4000, 4000, 0, true).sendTx);
    assert(!fsm.firstFrameOk);
    // Initial 0xa8 (head=5, mesg=4) MUST be answered with SVOOC replyHead=0x1, payload=0x06 -> 0x02, 0x30
    // so the adapter upgrades to SuperVOOC!
    auto o = svoocFsmOnRx(fsm, 0xa8u, 0, 5000, 4000, 4000, 0, true);
    assert(fsm.firstFrameOk && o.sendTx && !o.apAllowFastchg);
    assert(fsm.protoType == kVoocSvooc && fsm.replyHead == 0x1u && fsm.headRetry == 2u);
    assert(o.reg2c == 0x02u && o.reg2d == 0x30u);

    // Verify 3-frame SVOOC -> 3-frame VOOC30 -> VOOC20 fallback when adapter never upgrades
    {
        SvoocFsm fb;
        svoocFsmInit(fb, 20u);
        for (int i = 0; i < 3; ++i) {
            auto r = svoocFsmOnRx(fb, 0xa8u, 0, 5000, 4000, 4000, 0, true);
            assert(fb.protoType == kVoocSvooc && fb.replyHead == 0x1u && r.reg2c == 0x02u && r.reg2d == 0x30u);
        }
        // Frame 4 switches to VOOC30 (replyHead=0x6, payload=0x0c -> txL=0x66, rbit8=0x66, <<2=0x0198)
        for (int i = 0; i < 4; ++i) {
            auto r = svoocFsmOnRx(fb, 0xa8u, 0, 5000, 4000, 4000, 0, true);
            assert(fb.protoType == kVooc30 && fb.replyHead == 0x6u && r.reg2c == 0x01u && r.reg2d == 0x98u);
        }
        // Frame 8 switches to VOOC20 (replyHead=0x5, payload=0x04 -> txL=0x25, rbit8=0xa4, <<2=0x0290)
        auto r = svoocFsmOnRx(fb, 0xa8u, 0, 5000, 4000, 4000, 0, true);
        assert(fb.protoType == kVooc20 && fb.replyHead == 0x5u && r.reg2c == 0x02u && r.reg2d == 0x90u);
        // Shifted 0x54 (RX moveHead=true) is decoded as 0xa8, TX stays unshifted (SC8547D wire truth)
        auto rs = svoocFsmOnRx(fb, 0x54u, 0, 5000, 4000, 4000, 0, true);
        assert(rs.sendTx && rs.reg2c == 0x02u && rs.reg2d == 0x90u);
    }

    // cmd 0x0c identification (6 frames)
    const uint16_t rng = 0x532au;
    o = svoocFsmOnRx(fsm, mkSvooc(0x0cu), rng, 5000, 4000, 4000, 0, true);
    assert(o.sendTx && fsm.identStep == 5u);
    o = svoocFsmOnRx(fsm, mkSvooc(0x00u), 0, 5000, 4000, 4000, 0, true);
    assert(o.sendTx && fsm.identStep == 4u);
    const uint16_t loc = fsm.codeIdLocal;
    for (int sh = 12; sh >= 0; sh -= 4) {
        o = svoocFsmOnRx(fsm, mkSvooc(static_cast<uint8_t>((loc >> sh) & 0xfu)), 0, 5000, 4000, 4000, 0, true);
        assert(o.sendTx && o.reg2c == 0x02u && o.reg2d == 0x10u);
    }
    assert(fsm.idOk && !o.abortSession && fsm.askCmd == 0xffu);

    // cmd 0x05 model ID = 0x37
    o = svoocFsmOnRx(fsm, mkSvooc(0x05u), 0, 5000, 4000, 4000, 0, true);
    assert(o.sendTx && o.reg2c == 0x02u && o.reg2d == 0x28u);
    o = svoocFsmOnRx(fsm, mkSvooc(0x03u), 0, 5000, 4000, 4000, 0, true);
    o = svoocFsmOnRx(fsm, mkSvooc(0x07u), 0, 5000, 4000, 4000, 0, true);
    assert(fsm.adapterModel == 0x37u && fsm.askCmd == 0xffu);

    // cmd 0x0d battery curve (6 frames, exact OPD2515 reg[0x2d] bytes)
    const uint8_t exp2d[6] = { 0x7eu, 0x05u, 0x7eu, 0x1au, 0x01u, 0x3du };
    o = svoocFsmOnRx(fsm, mkSvooc(0x0du), 0, 5000, 4000, 4000, 0, true);
    assert(o.sendTx && o.reg2c == 0x02u && o.reg2d == 0x18u);
    for (int i = 0; i < 6; ++i) {
        o = svoocFsmOnRx(fsm, mkSvooc(static_cast<uint8_t>((i / 2) + 1)), 0, 5000, 4000, 4000, 0, true);
        assert(o.sendTx && o.reg2c == 0x02u && o.reg2d == exp2d[i]);
    }
    assert(fsm.fastchgAllow && fsm.askCmd == 0xffu);

    // cmd 0x04 allow fastchg -> [0x2c]=0x02, [0x2d]=0x70
    o = svoocFsmOnRx(fsm, mkSvooc(0x04u), 0, 5000, 4000, 4000, 0, true);
    assert(o.sendTx && o.reg2c == 0x02u && o.reg2d == 0x70u && o.apAllowFastchg);

    // cmd 0x02 IS_VBUS_OK (LOW / HIGH / OK)
    o = svoocFsmOnRx(fsm, mkSvooc(0x02u), 0, 8050, 4000, 4000, 0, true); // delta=50 < 100 -> LOW (0x10)
    assert(o.reg2d == 0x10u && !o.enableMasterCp);
    o = svoocFsmOnRx(fsm, mkSvooc(0x02u), 0, 8250, 4000, 4000, 0, true); // delta=250 > 200 -> HIGH (0x20)
    assert(o.reg2d == 0x20u && !o.enableMasterCp);
    o = svoocFsmOnRx(fsm, mkSvooc(0x02u), 0, 8150, 4000, 4000, 0, true); // delta=150 -> OK (0x30)
    assert(o.reg2d == 0x30u && o.enableMasterCp);

    // cmd 0x03 ASK_CURRENT_LEVEL -> 61 (0x3d)
    o = svoocFsmOnRx(fsm, mkSvooc(0x03u), 0, 8150, 4000, 4000, 0, true);
    assert(o.reg2c == 0x02u && o.reg2d == 0x3du);

    // Dynamic current change triggers 0x7f on cmd 0x01 (5 retries, stock @ 0x201e18)
    svoocFsmSetTargetCurr(fsm, 35u);
    assert(fsm.currChangeReq == 5u);
    o = svoocFsmOnRx(fsm, mkSvooc(0x01u), 0, 8150, 4000, 4000, 0, true);
    assert(o.reg2c == 0x02u && o.reg2d == 0x7fu && o.writePredataSame && fsm.adjustState == 1u);
    o = svoocFsmOnRx(fsm, mkSvooc(0x03u), 0, 8150, 4000, 4000, 0, true);
    assert(o.reg2c == 0x02u && o.reg2d == 35u && fsm.adjustState == 2u);
    // TX_FAIL on cmd 0x03 re-arms 0x7f with 5 retries and increments adjustFailCnt
    assert(svoocFsmOnTxFail(fsm));
    assert(fsm.currChangeReq == 5u && fsm.adjustFailCnt == 1u && fsm.adjustState == 0u);
    o = svoocFsmOnRx(fsm, mkSvooc(0x01u), 0, 8150, 4000, 4000, 0, true);
    assert(o.reg2d == 0x7fu);
    o = svoocFsmOnRx(fsm, mkSvooc(0x03u), 0, 8150, 4000, 4000, 0, true);
    assert(o.reg2d == 35u && fsm.adjustState == 2u);

    // Normal cmd 0x01 heartbeat with compensated vbat clears adjustState & adjustFailCnt
    o = svoocFsmOnRx(fsm, mkSvooc(0x01u), 0, 8150, 4020, 4000, 2000, true);
    assert(o.reg2c == 0x02u && o.writePredataSame && o.reg2d < 126u);
    assert(fsm.adjustState == 0u && fsm.adjustFailCnt == 0u);

    // Watchdog re-arms when adapter ignores all 5 0x7f replies, and flags stuck when exhausted
    svoocFsmSetTargetCurr(fsm, 20u);
    for (int i = 0; i < 5; ++i) {
        o = svoocFsmOnRx(fsm, mkSvooc(0x01u), 0, 8150, 4020, 4000, 3500, true);
        assert(o.reg2d == 0x7fu);
    }
    assert(fsm.currChangeReq == 0u && fsm.sentCurrLevel == 35u);
    bool stuck = false;
    assert(!svoocFsmPollCurrWatchdog(fsm, 3500u, &stuck) && !stuck); // 1/3
    assert(!svoocFsmPollCurrWatchdog(fsm, 3500u, &stuck) && !stuck); // 2/3
    assert(svoocFsmPollCurrWatchdog(fsm, 3500u, &stuck) && !stuck);  // 3/3 -> re-arm
    assert(fsm.currChangeReq == 5u && fsm.adjustFailCnt == 1u);
    // Exhaust remaining retry cycles while adapter ignores 0x7f -> stuck=true
    for (int cyc = 0; cyc < 3; ++cyc) {
        fsm.currChangeReq = 0u;
        fsm.adjustState = 1u;
        for (int t = 0; t < 3; ++t) (void)svoocFsmPollCurrWatchdog(fsm, 3500u, &stuck);
    }
    assert(stuck);
}

static void testDualCpAndSafety(void) {
    DualCpState cp = { false, 0u };
    assert(!evalSlaveCpHyst(cp, 1300u, 1400u, 1100u, 3u));
    assert(evalSlaveCpHyst(cp, 1400u, 1400u, 1100u, 3u));  // turn on slave immediately
    assert(evalSlaveCpHyst(cp, 1000u, 1400u, 1100u, 3u));  // debounce 1/3
    assert(evalSlaveCpHyst(cp, 1000u, 1400u, 1100u, 3u));  // debounce 2/3
    assert(!evalSlaveCpHyst(cp, 1000u, 1400u, 1100u, 3u)); // debounce 3/3 -> turn off slave

    // Safety guardrails
    assert(checkFastChgSafety(true, 2u, 3000, 3950u, 50u, 0u, false, true) == kSafeOk);
    assert(checkFastChgSafety(false, 2u, 3000, 3950u, 50u, 0u, false, true) == kSafeRejectUnplugged);
    assert(checkFastChgSafety(true, 1u, 3000, 3950u, 50u, 0u, false, true) == kSafeRejectUsbHost);
    assert(checkFastChgSafety(true, 1u, 3000, 3950u, 50u, 0u, false, false) == kSafeOk);
    assert(checkFastChgSafety(true, 2u, 4600, 3950u, 50u, 0u, false, true) == kSafeRejectTemp);
    assert(checkFastChgSafety(true, 2u, 400,  3950u, 50u, 0u, false, true) == kSafeRejectTemp);
    assert(checkFastChgSafety(true, 2u, 3000, 4600u, 50u, 0u, false, true) == kSafeRejectVbat);
    assert(checkFastChgSafety(true, 2u, 3000, 3950u, 90u, 0u, false, true) == kSafeRejectSoc);
    assert(checkFastChgSafety(true, 2u, 3000, 3950u, 80u, 0u, true, true) == kSafeRejectLimitPaused);

    // Stock svooc_charge_strategy curve (live.dts:24445-24506)
    assert(svoocCurveMaxLevel(20u, 2800, 3900u) == 61u); // 0-55%, 21-35C, <=4150mV -> 6.1A (67W)
    assert(svoocCurveMaxLevel(40u, 3600, 4200u) == 56u); // 4151..4230mV taper -> 5.6A
    assert(svoocCurveMaxLevel(40u, 3600, 4350u) == 45u); // 4231..4510mV taper -> 4.5A
    assert(svoocCurveMaxLevel(40u, 3600, 4520u) == 29u); // 4511..4540mV taper -> 2.9A
    assert(svoocCurveMaxLevel(40u, 3600, 4545u) == 15u); // 4541..4550mV normal_high -> 1.5A
    assert(svoocCurveMaxLevel(40u, 3000, 4545u) == 10u); // 4541..4550mV normal_low -> 1.0A
    assert(svoocCurveMaxLevel(40u, 3000, 4555u) == 0u);  // >4550mV cutoff
    assert(svoocCurveMaxLevel(70u, 3000, 4050u) == 30u); // 55-75%, normal_low -> 3.0A
    assert(svoocCurveMaxLevel(70u, 3600, 4050u) == 35u); // 55-75%, normal_high -> 3.5A
    assert(svoocCurveMaxLevel(80u, 3000, 4100u) == 30u); // 75-85% -> 3.0A
    assert(svoocCurveMaxLevel(88u, 3000, 4100u) == 20u); // 85-90%, normal_low -> 2.0A
    assert(svoocCurveMaxLevel(88u, 3600, 4100u) == 25u); // 85-90%, normal_high -> 2.5A
    assert(svoocCurveMaxLevel(30u, 4200, 4000u) == 61u); // normal_high (35-44C; cgcl caps above 38C shell)
    assert(svoocCurveMaxLevel(30u, 4450, 4000u) == 20u); // warm (44-45C) -> 2.0A
    assert(svoocCurveMaxLevel(60u, 4450, 4000u) == 10u); // warm 55-90% -> 1.0A
    assert(svoocCurveMaxLevel(30u, 4450, 4135u) == 0u);  // warm >4130mV cutoff
    assert(svoocCurveMaxLevel(30u, 800,  3900u) == 29u); // cool (5-12C) -> 2.9A
    assert(svoocCurveMaxLevel(30u, 1400, 3900u) == 37u); // little_cool (12-16C) -> 3.7A
    assert(svoocCurveMaxLevel(30u, 1800, 3900u) == 61u); // little_cool_high (16-21C, <35%) -> 6.1A
    assert(svoocCurveMaxLevel(45u, 1800, 3900u) == 40u); // little_cool_high (16-21C, 35-55%) -> 4.0A
    assert(svoocCurveMaxLevel(90u, 3000, 4000u) == 0u);  // >=90% SOC cutoff
    assert(checkFastChgSafety(true, 2u, 3000, 3950u, 50u, kScFaultWdt, false, true) == kSafeRejectCpFault);
    assert(checkFastChgSafety(true, 2u, 3000, 3950u, 50u, 0u, true, true) == kSafeRejectLimitPaused);
}

static void testThermalCgclTimeCurveAndBuck(void) {
    // Stock cgcl shell-temp table (live.dts:38368) with 1 C hysteresis
    CgclState cg = {};
    assert(evalSvoocCgcl(cg, 380) == 61u && cg.idx == 0u); // <=38.0 C stays 61
    assert(evalSvoocCgcl(cg, 381) == 35u && cg.idx == 1u); // >38.0 C -> 35
    assert(evalSvoocCgcl(cg, 375) == 35u && cg.idx == 1u); // 37.5 C holds inside 37..40 hyst
    assert(evalSvoocCgcl(cg, 401) == 25u && cg.idx == 2u); // >40.0 C -> 25
    assert(evalSvoocCgcl(cg, 421) == 20u && cg.idx == 3u); // >42.0 C -> 20
    assert(evalSvoocCgcl(cg, 431) == 15u && cg.idx == 4u); // >43.0 C -> 15
    assert(evalSvoocCgcl(cg, 420) == 15u && cg.idx == 4u); // holds at 42.0 C
    assert(evalSvoocCgcl(cg, 419) == 20u && cg.idx == 3u); // <42.0 C -> 20
    assert(evalSvoocCgcl(cg, 369) == 61u && cg.idx == 0u); // <37.0 C -> 61
    // Direct jump on hot start
    cg.idx = 0u;
    assert(evalSvoocCgcl(cg, estimateShellDeciC(4200)) == 15u && cg.idx == 4u); // 42C bat -> 44C shell

    assert(thermalPressureMaxLevel(0u) == 61u);
    assert(thermalPressureMaxLevel(1u) == 30u);
    assert(thermalPressureMaxLevel(2u) == 20u);
    assert(thermalPressureMaxLevel(3u) == 15u);

    // Time-limited peak burst tiers (60s @ 61 -> 60s @ 60 -> 56) & duplicate-voltage 4-tick step-down
    SvoocCurveState cs;
    svoocCurveInit(cs, 61u);
    assert(cs.idx == 0u);
    for (int i = 0; i < 60; ++i) assert(svoocCurveStep(cs, 3900u, 1000u, false) == 61u); // 60s elapsed -> 1/4 streak
    assert(svoocCurveStep(cs, 3900u, 1000u, false) == 61u); // 2/4
    assert(svoocCurveStep(cs, 3900u, 1000u, false) == 61u); // 3/4
    assert(svoocCurveStep(cs, 3900u, 1000u, false) == 60u && cs.idx == 1u); // 4/4 -> stepped to 60
    // Duplicate voltage 4510 mV steps 45 -> 40 -> 35 -> 30 (4 ticks each)
    svoocCurveInit(cs, 45u);
    assert(cs.idx == 5u);
    for (int t = 0; t < 4; ++t) (void)svoocCurveStep(cs, 4515u, 400u, false);
    assert(kSvoocNormalCurve[cs.idx].ibusLevel == 40u);
    for (int t = 0; t < 4; ++t) (void)svoocCurveStep(cs, 4515u, 400u, false);
    assert(kSvoocNormalCurve[cs.idx].ibusLevel == 35u);

    // Re-entry hysteresis gate
    SvoocThermalGate g = {};
    assert(!thermalGateAllows(g, false, 3000)); // invalid temp fail-closed
    assert(thermalGateAllows(g, true, 3000));
    thermalGateOnTrip(g, 4550);
    assert(g.overTempLocked);
    assert(!thermalGateAllows(g, true, 4100)); // still locked above 40.0 C
    assert(thermalGateAllows(g, true, 4000) && !g.overTempLocked); // unlocked at 40.0 C

    // Main buck thermal cap
    auto b0 = computeBuckThermalLimit(3500, true, false);
    assert(!b0.apply && !b0.capped); // cool untouched
    auto b1 = computeBuckThermalLimit(4600, true, false);
    assert(b1.apply && b1.capped && b1.fvMv == 4130 && b1.fccUa == 1000000);
    auto b2 = computeBuckThermalLimit(4600, false, true);
    assert(b2.apply && b2.capped && b2.fvMv == 4130 && b2.fccUa == 2000000);
    auto b3 = computeBuckThermalLimit(4000, true, true);
    assert(!b3.apply && b3.capped); // 39..41 C hold hysteresis
    auto b4 = computeBuckThermalLimit(3900, true, true);
    assert(b4.apply && !b4.capped && b4.fvMv == 4470 && b4.fccUa == 3300000);
    auto b4b = computeBuckThermalLimit(3500, true, true);
    assert(b4b.apply && !b4b.capped && b4b.fvMv == 4470 && b4b.fccUa == 3300000); // 35..45 C
    auto b4c = computeBuckThermalLimit(3499, true, true);
    assert(b4c.fvMv == 4490 && b4c.fccUa == 3300000);
    auto b4d = computeBuckThermalLimit(499, true, true);
    assert(b4d.apply && !b4d.capped && b4d.fvMv == 4490 && b4d.fccUa == 700000); // 0..5 C
    assert(computeBuckThermalLimit(500, true, true).fccUa == 3300000);
    auto b5 = computeBuckThermalLimit(5300, true, true);
    assert(b5.apply && b5.capped && b5.fccUa == 0 && b5.fvMv == 4130);
}

// "oplus_spec,voocphy_cp_max_ibus" = 5300 mA in the device tree of this tablet, three looks over it in a row (oplus_ap_voocphy.c:6412-6437):
// 3 A for the rest of the session, also when the current falls again.
static void testPumpOverloaded(void) {
    uint8_t looks = 0u;
    assert(!pumpOverloaded(looks, 5300u, 5300u) && looks == 0u);            // at the limit is not over it
    assert(!pumpOverloaded(looks, 5301u, 0u) && !pumpOverloaded(looks, 0u, 5301u));
    assert(!pumpOverloaded(looks, 4000u, 4000u) && looks == 0u);            // a look below starts the count again
    assert(!pumpOverloaded(looks, 5400u, 3000u) && !pumpOverloaded(looks, 3000u, 5400u) && pumpOverloaded(looks, 5400u, 5400u));
    assert(pumpOverloaded(looks, 0u, 0u));                                  // and stays
    assert(kPumpOverLevel == 30u);
}

// A console command and a session never use the pumps' wires at once, and each gives back only what it took.
static void testBusUser(void) {
    volatile uint32_t who = kBusFree;
    assert(busTake(who, kBusConsole) && !busTake(who, kBusSession) && !busTake(who, kBusConsole));
    busGive(who, kBusSession);                                              // a session that ends without having started
    assert(who == kBusConsole);
    busGive(who, kBusConsole);
    assert(busTake(who, kBusSession) && !busTake(who, kBusConsole));
    busGive(who, kBusSession);
    assert(who == kBusFree);
}

// Register 0x06 bit 2 = the converter switches (oplus_sc8547.h:126, oplus_hal_sc8547d.c:3342). A read that fails leaves the buffer as it was.
static void testPumpStopped(void) {
    const uint8_t runs = 0x04u, stands = 0x00u;
    PumpLook p = {};
    assert(!pumpStopped(p, true, true, stands) && !pumpStopped(p, true, true, stands) && pumpStopped(p, true, true, stands));
    // One look at a pump that has just paused, then the bus fails: the old answer must not count again.
    p = {};
    assert(!pumpStopped(p, true, true, stands));
    for (int i = 0; i < 4; ++i) assert(!pumpStopped(p, true, false, stands));
    assert(!pumpStopped(p, true, true, runs) && p.still == 0u && p.unread == 0u);
    // Failed looks do not hide one that has stopped.
    assert(!pumpStopped(p, true, true, stands) && !pumpStopped(p, true, false, stands) && !pumpStopped(p, true, true, stands) &&
           !pumpStopped(p, true, false, stands) && pumpStopped(p, true, true, stands));
    // It ran when it answered last and does not answer any more.
    p = {};
    assert(!pumpStopped(p, true, true, runs));
    for (int i = 0; i < 4; ++i) assert(!pumpStopped(p, true, false, runs));
    assert(pumpStopped(p, true, false, runs));
    // Before it runs nothing is counted.
    p = {};
    for (int i = 0; i < 20; ++i) assert(!pumpStopped(p, false, (i & 1) != 0, stands));
    assert(p.still == 0u && p.unread == 0u);
}

static void testUnderCurrent(void) {
    assert(ucpReg05(kScDtIbusOcpMaster, false) == 0xafu && ucpReg05(0xafu, true) == kScDtIbusOcpMaster);
    assert(ucpReg08(0xe5u, false) == 0x05u && ucpReg08(0x05u, true) == 0xe5u);
    assert(!ucpDue(false, 600u) && ucpDue(false, 601u) && !ucpDue(true, 3000u));
}

static void testDirectOver(void) {
    assert(kPpsMaxIbatMa == 0x2c88);                   // "oplus,pps_ibat_over_third" of the live device tree
    // An adapter that keeps 4 A although told 2.
    DirectOver o = {};
    unsigned n = 0u;
    while (directOverStep(o, 4000u, 2000u, 7000, kPpsMaxIbatMa, 250u) == kOverNone) assert(++n < 100u);
    assert(n == 31u);                                  // the 32nd quarter of a second
    // The current comes down after a lower target: no reason to end.
    o = {};
    for (unsigned i = 0u; i < 400u; ++i) assert(directOverStep(o, i < 20u ? 4800u - i * 200u : 1100u, 1000u, 2000, kPpsMaxIbatMa, 250u) == kOverNone);
    // Battery current: eight seconds in a row, one good look in between starts anew.
    o = {};
    for (n = 0u; n < 7u; ++n) assert(directOverStep(o, 4000u, 4000u, kPpsMaxIbatMa + 1, kPpsMaxIbatMa, 1000u) == kOverNone);
    assert(directOverStep(o, 4000u, 4000u, kPpsMaxIbatMa + 1, kPpsMaxIbatMa, 1000u) == kOverBattery);
    o = {};
    for (n = 0u; n < 100u; ++n) assert(directOverStep(o, 4000u, 4000u, n % 8u == 7u ? 11400 : 11500, kPpsMaxIbatMa, 1000u) == kOverNone);
    // It empties while it should charge; without a target the input current does not matter.
    o = {};
    for (n = 0u; n < 7u; ++n) assert(directOverStep(o, 9000u, 0u, -3100, kSvoocMaxIbatMa, 5000u) == kOverNone);
    assert(directOverStep(o, 9000u, 0u, -3100, kSvoocMaxIbatMa, 5000u) == kOverBattery && o.busMs == 0u);
}

// Four settings under way at once, answered in another order: each answer reaches only who has asked.
static void testSetAnswers(void) {
    const uint32_t order[] = { kPropFvMv, kPropIclOrSusp, kPropCpWorkStart, kPropFixedPdMv };
    for (const uint32_t waiting : order) {
        unsigned hits = 0u;
        for (const uint32_t prop : order) if (setAnswerFor(waiting, prop, true)) { hits++; assert(prop == waiting); }
        assert(hits == 1u);
    }
    assert(!setAnswerFor(kNoSetProp, kPropFixedPdMv, false) && !setAnswerFor(kNoSetProp, 0u, false));
    assert(setAnswerFor(kPropFixedPdMv, 0u, false) && !setAnswerFor(kPropFixedPdMv, 0u, true));
    assert(isComputerPort(true, kChgTypePdSdp) && isComputerPort(true, 1u) && isComputerPort(true, 3u));
    assert(!isComputerPort(false, kChgTypePdSdp) && !isComputerPort(true, 0u) && !isComputerPort(true, 2u) && !isComputerPort(true, 6u));
}

static void testQuiet(void) {
    Quiet q = {};
    uint64_t now = 100000u;
    uint32_t beat = 7u;
    assert(!quietTooLong(q, true, beat, now));
    for (int i = 0; i < 18; ++i) assert(!quietTooLong(q, true, beat, now += 500u));   // 9 s
    assert(!quietTooLong(q, true, ++beat, now += 500u) && q.most == 9000u);
    for (int i = 0; i < 19; ++i) assert(!quietTooLong(q, true, beat, now += 500u));
    assert(quietTooLong(q, true, beat, now += 500u));
    // Without anything held nobody is watched, and a clock that jumps is no silence.
    q = {};
    for (int i = 0; i < 100; ++i) assert(!quietTooLong(q, false, beat, now += 1000u));
    assert(!quietTooLong(q, true, beat, now += 1000u) && !quietTooLong(q, true, beat, now += 3600000u) && q.ms == kQuietLookMs);
}

static void testHandBack(void) {
    HandBack h = {};
    assert(handBackStep(h, 9000, 1u, 5000u) == kHandBackNone);
    // Nothing raised: the input comes back in the next look, whatever the voltage says.
    h.due = true;
    assert(handBackStep(h, 9000, 4000u, 5000u) == kHandBackTell && handBackStep(h, 9000, 4000u, 5500u) == kHandBackInput);
    assert(handBackStep(h, 0, 0u, 6000u) == kHandBackInput && h.due && handBackStep(h, 0, 0u, 6500u) == kHandBackInput && !h.due);
    // Raised: only a reading from after the request counts.
    h.due = h.raised = true;
    assert(handBackStep(h, 5000, 4900u, 5000u) == kHandBackTell && handBackStep(h, 5000, 4900u, 5500u) == kHandBackWait);
    assert(handBackStep(h, 9000, 5900u, 6000u) == kHandBackWait && handBackStep(h, 5010, 6400u, 6500u) == kHandBackInput);
    h = {};
    // It never comes down: the input returns all the same.
    h.due = h.raised = true;
    assert(handBackStep(h, 9000, 0u, 5000u) == kHandBackTell && handBackStep(h, 9000, 6900u, 6999u) == kHandBackWait &&
           handBackStep(h, 9000, 6900u, 7000u) == kHandBackInput);
}

static void testUsbPdAndPpsPolicy(void) {
    assert(isPdChargerType(6u) && isPdChargerType(7u) && isPdChargerType(8u));
    assert(!isPdChargerType(0u) && !isPdChargerType(1u) && !isPdChargerType(2u) &&
           !isPdChargerType(3u) && !isPdChargerType(9u) && !isPdChargerType(13u));

    // 1. Live-captured 100W USB-PD charger (7 PDOs: Fixed 5/9/12/15/20V + PPS 5-11V/5A + PPS 5-20V/5A)
    const uint32_t live100w[kPpsMaxPdos] = {
        0x0a01912cu, // 5V 3A
        0x0002d12cu, // 9V 3A
        0x0003c12cu, // 12V 3A
        0x0004b12cu, // 15V 3A
        0x000641f4u, // 20V 5A
        0xc8dc3264u, // PPS 5..11V 5A
        0xc9903264u, // PPS 5..20V 5A
    };
    const PdSelection s1 = selectBestPdProfile(live100w, 7u);
    assert(s1.hasPps && s1.ppsIdx == 5u); // prefers 11V-class APDO over 20V-class APDO!
    assert(s1.ppsMinMv == 5000u && s1.ppsMaxMv == 11000u && s1.ppsMaxMa == 5000u);
    assert(s1.hasFixedHv && s1.fixedMv == 9000u && s1.fixedMaxMa == 3000u); // prefers 9V over 12V

    // 2. Fixed-only PD charger (no PPS; 5V/3A, 9V/3A, 15V/3A, 20V/3.25A)
    const uint32_t fixedOnly[kPpsMaxPdos] = {
        (100u << 10) | 300u,
        (180u << 10) | 300u,
        (300u << 10) | 300u,
        (400u << 10) | 325u,
        0u, 0u, 0u
    };
    const PdSelection s2 = selectBestPdProfile(fixedOnly, 4u);
    assert(!s2.hasPps && s2.hasFixedHv && s2.fixedMv == 9000u && s2.fixedMaxMa == 3000u);

    // 3. 12V-only Fixed PD + underspec PPS (max 9V < 10V) -> Fixed 12V, PPS rejected
    const uint32_t fixed12v[kPpsMaxPdos] = {
        (100u << 10) | 300u,
        (240u << 10) | 200u,                                     // 12V 2A
        (3u << 30) | (90u << 17) | (33u << 8) | 60u,             // PPS 3.3..9V 3A (too low for 2:1 CP!)
        0u, 0u, 0u, 0u
    };
    const PdSelection s3 = selectBestPdProfile(fixed12v, 3u);
    assert(!s3.hasPps && s3.hasFixedHv && s3.fixedMv == 12000u && s3.fixedMaxMa == 2000u);

    // 4. Empty PDOs -> safe 5V fallback
    const PdSelection s0 = selectBestPdProfile(nullptr, 0u);
    assert(!s0.hasPps && !s0.hasFixedHv && s0.fixedMv == 5000u);

    // 5. Buck plan policy (cool / user-capped / warm / hot / 80% limit paused / disarmed)
    const PdBuckPlan pCool = computePdBuckPlan(s1, 2300, true, 61u, false);
    assert(pCool.enableCharging && pCool.fixedPdMv == 9000u &&
           pCool.iclUa == 3000000 && pCool.fccUa == 3300000 && pCool.fvMv == 4490);
    // The input on a fixed voltage: "oplus_spec,input-power-mw" 13500 and "oplus_spec,pd-iclmax-ma" 2000 (oplus_chg_wired.c:655-664).
    assert(kPdInputMw == 13500u && kPdMaxMa == 2000u);
    assert(pdFixedIclUa(pCool.iclUa, 9000u) == 1500000 && pdFixedIclUa(1000000, 9000u) == 1000000);
    assert(pdFixedIclUa(computePdBuckPlan(s2, 3000, true, 61u, false).iclUa, 9000u) == 1500000);  // a 9 V/3 A charger without PPS
    assert(pdFixedIclUa(3000000, 0u) == 2000000 && pdFixedIclUa(3000000, 5000u) == 2000000);   // 5 V: 2 A, not 2.7 A
    assert(pdFixedIclUa(1500000, 5000u) == 1500000);
    assert(pdFixedIclUa(2000000, 12000u) == 1125000);
    // 5 V from 4.5 V of the battery on ("oplus_spec,vbatt_pdqc_to_5v_thr" = 0x1194), raised again below 4.3 V, not back and forth.
    bool full = false;
    assert(!pdNearFullStep(full, 4499u) && pdNearFullStep(full, 4500u) && pdNearFullStep(full, 4300u));
    assert(pdNearFullStep(full, 0u));                                     // no reading: as before
    assert(!pdNearFullStep(full, 4299u) && !pdNearFullStep(full, 0u));
    assert(computePdBuckPlan(s1, 499, true, 61u, false).fccUa == 700000 && computePdBuckPlan(s1, 500, true, 61u, false).fccUa == 3300000);
    assert(computePdBuckPlan(s1, 3500, true, 61u, false).fvMv == 4470 && computePdBuckPlan(s1, 3400, true, 61u, false).fvMv == 4490);
    assert(computePdBuckPlan(s1, 3400, true, 61u, false, 4470).fvMv == 4470 && computePdBuckPlan(s1, 3299, true, 61u, false, 4470).fvMv == 4490);
    const PdBuckPlan pArmCap = computePdBuckPlan(s1, 2300, true, 15u, false);
    assert(pArmCap.enableCharging && pArmCap.fixedPdMv == 9000u && pArmCap.iclUa == 1500000);
    const PdBuckPlan pWarm = computePdBuckPlan(s1, 4200, true, 61u, false);
    assert(pWarm.enableCharging && pWarm.fixedPdMv == 9000u && pWarm.fccUa == 2000000 && pWarm.fvMv == 4470);
    const PdBuckPlan pHot = computePdBuckPlan(s1, 4600, true, 61u, false);
    assert(pHot.enableCharging && pHot.fixedPdMv == 5000u && pHot.fccUa == 1000000 && pHot.fvMv == 4130);
    const PdBuckPlan pLim = computePdBuckPlan(s1, 2300, true, 61u, true);
    assert(!pLim.enableCharging && pLim.fixedPdMv == 5000u && pLim.fccUa == 0);
    const PdBuckPlan pOff = computePdBuckPlan(s1, 2300, true, 0u, false);
    assert(pOff.enableCharging && pOff.fixedPdMv == 5000u);

    // 6. PPS pre-positioning & closed-loop voltage-step regulation
    assert(ppsComputePrePosMv(4000u, 5000u, 11000u) == 8200u);
    assert(ppsComputePrePosMv(4450u, 5000u, 20000u) == 9100u);
    assert(ppsComputePrePosMv(5500u, 5000u, 20000u) == kPpsHardMaxMv - (kPpsHardMaxMv % kPpsStepMv)); // hard <= 10.5V
    assert(!ppsIsPrePosReady(8050u, 4000u)); // too close to 2*VBAT (reverse current risk)
    assert(ppsIsPrePosReady(8200u, 4000u));  // clean window [8080..8450]
    assert(!ppsIsPrePosReady(8500u, 4000u)); // too high (inrush risk)
    assert(ppsAdjustPrePosMv(8200u, 7900u, 4000u, 5000u, 11000u) == 8400u);
    assert(ppsAdjustPrePosMv(8800u, 8600u, 4000u, 5000u, 11000u) == 8600u);

    uint32_t outMv = 0u, outMa = 0u;
    // Far below target -> +60mV smooth ramp
    ppsRegStep(8200u, 1500u, 3000u, 4050u, kPpsExitVbatMv, 5000u, 11000u, 5000u, &outMv, &outMa);
    assert(outMv == 8260u && outMa == 3300u);
    // Inside +/-120mA deadband -> hold steady
    ppsRegStep(8800u, 2950u, 3000u, 4100u, kPpsExitVbatMv, 5000u, 11000u, 5000u, &outMv, &outMa);
    assert(outMv == 8800u && outMa == 3300u);
    // Over-current (> +350mA) -> fast -80mV pullback
    ppsRegStep(9000u, 3450u, 3000u, 4100u, kPpsExitVbatMv, 5000u, 11000u, 5000u, &outMv, &outMa);
    assert(outMv == 8920u && outMa == 3300u);
    // Approaching CV cutoff (vbat >= 4520mV) -> step down -40mV
    ppsRegStep(9300u, 1800u, 3000u, 4525u, kPpsExitVbatMv, 5000u, 11000u, 5000u, &outMv, &outMa);
    assert(outMv == 9260u);
    // Hard ceiling clamp <= 10500mV and <= 5000mA even with 20V/5A APDO
    ppsRegStep(10480u, 2000u, 5000u, 4200u, kPpsExitVbatMv, 5000u, 20000u, 5000u, &outMv, &outMa);
    assert(outMv <= kPpsHardMaxMv && (outMv % kPpsStepMv) == 0u && outMa == 5000u);

    // 7. CV-handoff hysteresis latch prevents PPS <-> Fixed-PD bounce after OCV relaxation
    PpsHandoffGate hg = {};
    assert(ppsHandoffAllows(hg, 4450u, 85u));
    ppsHandoffOnExit(hg);
    assert(hg.latched);
    assert(!ppsHandoffAllows(hg, 4420u, 85u)); // OCV relaxed after CP off -> stays in Fixed PD buck
    assert(!ppsHandoffAllows(hg, 4280u, 82u)); // SOC still >= 80% -> stays latched
    assert(!ppsHandoffAllows(hg, 4350u, 75u)); // VBAT still > 4300mV -> stays latched
    assert(ppsHandoffAllows(hg, 4300u, 79u) && !hg.latched); // real discharge -> re-allows PPS
}

static void testPdHostIcl() {
    const uint32_t mac[1] = { 0x2f01912cu };              // 5 V, 3 A
    const uint32_t half[2] = { 0x2f019096u, 0x0002d12cu }; // 5 V 1.5 A, 9 V 3 A
    const uint32_t hvOnly[1] = { 0x0002d12cu };
    assert(pdHostOfferMa(mac, 1u) == 3000u && pdHostOfferMa(half, 2u) == 1500u);
    assert(pdHostOfferMa(hvOnly, 1u) == 0u && pdHostOfferMa(mac, 0u) == 0u && pdHostOfferMa(nullptr, 1u) == 0u);

    assert(pdHostIclPlan(500000, 3000u, 0) == 2000000);
    assert(pdHostIclPlan(500000, 1500u, 0) == 1500000);
    assert(pdHostIclPlan(500000, 500u, 0) == 0);
    assert(pdHostIclPlan(500000, 100u, 0) == 0);           // every computer port gives 500 mA
    assert(pdHostIclPlan(2000000, 3000u, 2000000) == 0);
    assert(pdHostIclPlan(3000000, 3000u, 0) == 0);         // the firmware's own limit, which the port covers
    assert(pdHostIclPlan(1800000, 3000u, 2000000) == 0);   // read back as the adapter-limited value
    assert(pdHostIclPlan(500000, 3000u, 2000000) == 2000000); // the firmware reset it
    assert(pdHostIclPlan(1500000, 3000u, 1500000) == 2000000);
    assert(pdHostIclPlan(0, 3000u, 0) == 0);               // the input was turned off
    assert(pdHostIclPlan(-1, 3000u, 0) == 0);
    // Less than before, whoever wrote the limit.
    assert(pdHostIclPlan(2000000, 1500u, 2000000) == 1500000 && pdHostIclPlan(2000000, 1500u, 0) == 1500000);
    assert(pdHostIclPlan(2000000, 500u, 2000000) == 500000 && pdHostIclPlan(2000000, 100u, 0) == 500000);
    assert(pdHostIclPlan(2000000, 0u, 2000000) == 0);      // no 5 V entry read

    assert(pdHostFccUa(-1) == 0 && pdHostFccUa(0) == 700000 && pdHostFccUa(499) == 700000);
    assert(pdHostFccUa(500) == 2200000 && pdHostFccUa(3900) == 2200000 && pdHostFccUa(3901) == 0);
}

// The worker's rounds against the firmware's battery limits. Every value the firmware accepted is recorded.
struct BuckSim {
    BuckLimits b;
    int32_t fcc = 340000, fv = 4510;      // what the firmware has
    int32_t maxFcc = -1;                  // highest battery current written
    unsigned writes = 0u, tries = 0u;
    bool refuseFcc = false, refuseFv = false;

    void round(uint32_t port, int32_t t, unsigned n = 1u, bool screenOn = true) {
        while (n--) {
            buckLimitsPort(b, port);
            buckLimitsPlan(b, t, screenOn);
            const uint32_t due = buckLimitsDue(b);
            if (due & kBuckWriteFv) write(kBuckWriteFv, b.wantFvMv, fv, refuseFv);
            if (due & kBuckWriteFcc) write(kBuckWriteFcc, b.wantFccUa, fcc, refuseFcc);
        }
    }
    void write(uint32_t which, int32_t val, int32_t &reg, bool refuse) {
        ++tries;
        if (!refuse) {
            reg = val;
            ++writes;
            if (which == kBuckWriteFcc && val > maxFcc) maxFcc = val;
        }
        buckLimitsDone(b, which, !refuse);
    }
    void firmwareReset() {
        fcc = 340000;
        fv = 4510;
    }
};

static void testBuckLimits() {
    constexpr uint32_t kDcp = 2u, kSdp = 1u, kMac = kChgTypePdSdp;
    { // The voltage is written on every known port, the lower one from 35 C to 33 C. The current of a cool charger is left alone.
        BuckSim s;
        s.round(0u, 2500, 100u);
        assert(s.tries == 0u);
        s.round(kDcp, 3499, 100u);
        assert(s.writes == 1u && s.fv == 4490 && s.fcc == 340000);
        s.round(kDcp, 3500, 100u);
        s.round(kDcp, 3300, 100u);
        assert(s.writes == 2u && s.fv == 4470 && s.fcc == 340000);
        s.round(kDcp, 3299, 100u);
        assert(s.writes == 3u && s.fv == 4490 && s.fcc == 340000);
    }
    { // Written once, and again by both paths when the firmware went back to its own limits.
        BuckSim s;
        s.round(kMac, 2500, 50u);
        assert(s.writes == 2u && s.fcc == 2200000 && s.fv == 4490);
        s.firmwareReset();
        assert(pdHostWasReset(500000, 2000000) && pdHostWasReset(100000, 2000000));
        assert(!pdHostWasReset(500000, 0) && !pdHostWasReset(500000, 500000));
        assert(!pdHostWasReset(1800000, 2000000) && !pdHostWasReset(0, 2000000) && !pdHostWasReset(-1, 2000000));
        buckLimitsUnknown(s.b);
        s.round(kMac, 2500, 50u);
        assert(s.writes == 4u && s.fcc == 2200000 && s.fv == 4490);
        s.round(kMac, 4600, 50u);
        assert(s.writes == 6u && s.fcc == 1000000 && s.fv == 4130);
        s.firmwareReset();
        buckLimitsUnknown(s.b);
        s.round(kMac, 4600);
        assert(s.fcc == 1000000 && s.fv == 4130);
        s.round(kMac, 4200);
        assert(s.fcc == 2000000 && s.fv == 4470);
        s.round(kMac, 4000);
        s.firmwareReset();
        buckLimitsUnknown(s.b);
        s.round(kMac, 4000); // between 39 and 41 C the limit stays, and is written again too
        assert(s.fcc == 2000000 && s.fv == 4470);
        s.round(kMac, 3900);
        assert(s.fcc == 2200000 && s.fv == 4470);
        s.round(kMac, 3000);
        assert(s.fcc == 2200000 && s.fv == 4490);
    }
    for (const uint32_t port : { kMac, kDcp, kSdp }) { // From below 0 C to above: never more than 0.7 A before 5 C.
        BuckSim s;
        s.round(port, -10);
        assert(s.fcc == 0 && s.fv == 4130);
        for (int32_t t = 0; t < 500; t += 10) s.round(port, t);
        assert(s.maxFcc == 700000 && s.fcc == 700000 && s.fv == 4490);
        s.round(port, 500);
        assert(s.fcc == (port == kMac ? 2200000 : 3300000));
    }
    for (unsigned how = 0; how < 3u; ++how) { // From a computer to a charger, with and without the unplug being seen.
        for (const int32_t t : { 300, 2000 }) {
            BuckSim s;
            s.round(kMac, t, 5u);
            assert(s.fcc == (t < 500 ? 700000 : 2200000));
            if (how == 1u) buckLimitsUnplug(s.b);
            if (how == 2u) s.refuseFcc = true;
            s.round(kDcp, 2000);
            s.refuseFcc = false;
            s.round(kDcp, 2000, kBuckRetryRounds + 1u);
            assert(s.fcc == 3300000);
            s.round(kMac, 2000);
            assert(s.fcc == 2200000);
        }
    }
    { // Unplugged while hot, plugged in again cool: the voltage limit for the heat does not stay.
        BuckSim s;
        s.round(kMac, 4600);
        buckLimitsUnplug(s.b);
        s.round(kMac, 2500);
        assert(s.fv == 4490 && s.fcc == 2200000);
    }
    for (const uint32_t port : { kMac, kDcp }) { // 0 A does not outlast its temperature, with or without an unplug in between.
        for (const int32_t from : { 5300, -10 }) {
            for (const bool unplug : { false, true }) {
                BuckSim s;
                s.round(port, from);
                assert(s.fcc == 0 && s.fv == 4130);
                if (unplug) buckLimitsUnplug(s.b);
                s.round(port, 4000);
                assert(s.fcc == (!unplug ? 2000000 : port == kMac ? 2200000 : 3300000) && s.fv == 4470);
            }
        }
    }
    { // The worker leaves: only 0 A is replaced.
        BuckSim s;
        assert(!buckLimitsRelease(s.b));
        s.round(kMac, 4600);
        assert(!buckLimitsRelease(s.b) && s.b.wantFccUa == 1000000);
        s.round(kMac, 5300);
        assert(buckLimitsRelease(s.b) && s.b.wantFccUa == 700000 && s.b.wantFvMv == 4130);
    }
    { // Another port with the same limits, after which the firmware has its own.
        BuckSim s;
        s.round(kDcp, 4600);
        s.firmwareReset();
        s.round(kSdp, 4600);
        assert(s.fcc == 1000000 && s.fv == 4130);
    }
    { // Refused writes: three in 30 s at most, each value on its own, and a new limit does not wait.
        BuckSim s;
        s.refuseFv = true;
        s.round(kMac, 4600);
        assert(s.tries == 2u && s.fcc == 1000000 && s.fv == 4510 && s.b.fvMv == -1);
        s.round(kMac, 4600, 59u);
        assert(s.tries == 4u);
        s.round(kMac, 5300);
        assert(s.fcc == 0);
        s.refuseFv = false;
        s.round(kMac, 5300, kBuckRetryRounds + 1u);
        assert(s.fv == 4130);
        const unsigned n = s.tries;
        s.round(kMac, 5300, 200u);
        assert(s.tries == n);
        s.refuseFcc = true; // the way back is kept until it is accepted
        s.round(kMac, 2500, 30u);
        assert(s.fcc == 0);
        s.refuseFcc = false;
        s.round(kMac, 2500, kBuckRetryRounds + 1u);
        assert(s.fcc == 2200000 && s.fv == 4490);
    }
}

static void testHostIclDrop() {
    assert(hostIclDrop(false, false, 0) == kHostIclForget && hostIclDrop(false, true, 2000000) == kHostIclForget);
    assert(hostIclDrop(true, true, 500000) == kHostIclForget && hostIclDrop(true, true, 500001) == kHostIclLower);
    // The first read is not answered: the record stays, and the next round lowers the limit.
    int32_t last = 2000000, icl = 2000000;
    for (unsigned round = 0; round < 3u && last != 0; ++round) {
        const bool ok = round != 0u;
        const HostIclDrop d = hostIclDrop(true, ok, ok ? icl : 0);
        assert(d == (ok ? kHostIclLower : kHostIclKeep));
        if (d == kHostIclKeep) continue;
        icl = 500000;
        last = 0;
    }
    assert(icl == 500000 && last == 0);
}

static void testWorkerHandover() {
    uint32_t running = 0u, armed = 20u;
    assert(workerTake(&running) && !workerTake(&running)); // one worker
    armed = 0u;
    assert(workerLeave(&running, &armed) && running == 0u);
    // Turned on again after the worker left its loop: no second worker starts, so this one goes on.
    assert(workerTake(&running));
    armed = 61u;
    assert(!workerTake(&running));
    assert(!workerLeave(&running, &armed) && running == 1u);
    armed = 0u;
    assert(workerLeave(&running, &armed) && running == 0u);
    // Turned on after it was given back: a new worker starts.
    armed = 20u;
    assert(workerTake(&running));
}

int main(void) {
    testPdHostIcl();
    testBuckLimits();
    testPumpStopped();
    testPumpOverloaded();
    testBusUser();
    testUnderCurrent();
    testDirectOver();
    testSetAnswers();
    testQuiet();
    testHandBack();
    testHostIclDrop();
    testWorkerHandover();
    testSoccpFramingAndPdo();
    testWas4783AndSc8547();
    testSuperVoocCodecAndIdent();
    testDualCpAndSafety();
    testThermalCgclTimeCurveAndBuck();
    testUsbPdAndPpsPolicy();
    printf("fastchg_host_test: ALL PASSED\n");
    return 0;
}
