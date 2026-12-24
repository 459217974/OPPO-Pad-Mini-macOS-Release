// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host C++ unit test suite for OPD2515 AWDL L2 protocol engine.
// Compiles directly against board/opd2515/package/Opd2515AwdlProto.h under ASan+UBSan.
#include "Opd2515AwdlProto.h"
#include "Opd2515WifiAwdlCore.h"

#include <cassert>
#include <cstdio>
#include <string>
#include <cstring>

using namespace opd2515_awdl;

namespace {

void test_vdev_guard_and_mac_country() {
    assert(isAllowedAwdlVdevType(kWmiVdevTypeAp));
    assert(!isAllowedAwdlVdevType(kWmiVdevTypeIbss));
    assert(!isAllowedAwdlVdevType(kWmiVdevTypeOcb));
    assert(!isAllowedAwdlVdevType(2u));

    const uint8_t en0[6] = { 0xd2, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    uint8_t awdl[6] = {};
    deriveAwdlMac(en0, awdl);
    assert(awdl[0] == 0xd6u && (awdl[0] & 0x03u) == 0x02u); // local unicast, distinct from en0
    assert(memcmp(awdl + 1, en0 + 1, 5u) == 0);

    uint8_t seq[16] = {};
    uint8_t pri = 0u, sec = 0u;
    fillCountryChanSeq("CN", seq, &pri, &sec);
    assert(pri == 149u && sec == 6u && seq[0] == 149u && seq[8] == 6u);
    {
        uint32_t priSlots = 0u, zeroSlots = 0u;
        for (uint32_t s = 0u; s < 16u; ++s) {
            if (seq[s] == 149u) priSlots++;
            else if (seq[s] == 0u) zeroSlots++;
        }
        assert(priSlots == 11u && zeroSlots == 4u); // Apple MCC-balanced 11/16 pri + 4/16 en0 MCC + slot 8 sec
    }
    assert(chanToFreqMhz(149u) == 5745u && freqMhzToChan(5745u) == 149u);
    assert(chanToFreqMhz(6u) == 2437u && freqMhzToChan(2437u) == 6u);
    assert(chanToFreqMhz(44u) == 5220u && freqMhzToChan(5220u) == 44u);

    fillCountryChanSeq("US", seq, &pri, &sec);
    assert(pri == 44u && sec == 149u);
    fillCountryChanSeq("DE", seq, &pri, &sec);
    assert(pri == 44u && sec == 6u);
}

void test_action_frame_roundtrip_and_apple_sample() {
    const uint8_t selfMac[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    const uint8_t peerMac[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };

    AwdlBuildActionParams p{};
    p.subtype         = kAwdlSubtypePsf;
    p.srcMac          = peerMac;
    p.seq80211        = 42u;
    p.phyTxTimeUs     = 0x12345678u;
    p.targetTxTimeUs  = 0x12345600u;
    p.masterChan      = 149u;
    p.nextAwChan      = 149u;
    p.nextAwSeq       = 77u;
    fillCountryChanSeq("CN", p.chanSeq, nullptr, nullptr);
    memcpy(p.topMaster, peerMac, 6u);
    p.topMasterMetric = 440u; // typical real Mac election metric
    p.selfMetric      = 440u;
    p.distToMaster    = 0u;
    p.masterCounter   = 5u;

    uint8_t frame[512] = {};
    uint32_t flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    assert(flen > 150u && flen < sizeof(frame));
    assert(isAwdlActionFrame80211(frame, flen));
    assert(memcmp(frame + 16u, kAwdlBssid, 6u) == 0);

    ParsedAwdlAction parsed{};
    AwdlDropCounters drops{};
    assert(parseAwdlActionBody(frame + kAwdl80211MgmtHdr, flen - kAwdl80211MgmtHdr,
                               frame + 10u, frame + 16u, &parsed, &drops));
    assert(parsed.valid && parsed.subtype == kAwdlSubtypePsf && parsed.version == 0x10u);
    assert(parsed.phyTxTime == 0x12345678u && parsed.targetTxTime == 0x12345600u);
    assert(parsed.hasSyncParams && parsed.masterChan == 149u && parsed.nextAwSeq == 77u);
    assert(parsed.hasChanSeq && parsed.chanSeqEncoding == kChanEncOpClass);
    assert(parsed.chanSeq[0] == 149u && parsed.chanSeq[8] == 6u);
    assert(parsed.hasElection && parsed.topMasterMetric == 440u && parsed.selfMetric == 440u);
    assert(memcmp(parsed.topMaster, peerMac, 6u) == 0);
    assert(parsed.hasVersion && parsed.peerVer == 0x42u && parsed.devClass == 0x01u);
    assert(drops.afTruncTlv == 0u && drops.afBadOui == 0u);

    // Verify exact Apple/OWL TLV wire IDs and lengths inside emitted frame body:
    //   TLV 0x04 SyncParams = 73 B, TLV 0x05 ElectionV1 = 21 B, TLV 0x12 ChanSeq = 41 B, TLV 0x18 ElectionV2 = 40 B, TLV 0x0c DataPath = 15 B
    {
        const uint8_t *b = frame + kAwdl80211MgmtHdr;
        uint32_t blen = flen - kAwdl80211MgmtHdr;
        uint32_t pos = kAwdlAfHdrLen;
        bool sawSync = false, sawEl1 = false, sawCs = false, sawEl2 = false, sawDp = false;
        while (pos + 3u <= blen) {
            uint8_t t = b[pos];
            uint16_t l = rdLe16(b + pos + 1u);
            if (t == kTlvSyncParams)    { assert(l == 73u); sawSync = true; }
            if (t == kTlvElectionV1)    { assert(l == 21u); sawEl1  = true; }
            if (t == kTlvChanSeq)       { assert(l == 41u && b[pos + 4u] == kChanEncOpClass); sawCs = true; }
            if (t == kTlvElectionV2)    { assert(l == 40u); sawEl2  = true; }
            if (t == kTlvDataPathState) { assert(l == 15u); sawDp   = true; }
            pos += 3u + l;
        }
        assert(sawSync && sawEl1 && sawCs && sawEl2 && sawDp);
    }

    // Regression: parse exact real macOS 27 Host Mac MIF SyncParams (73B, legacy enc=1 with 40MHz ch54->56, ch151->149)
    {
        uint8_t realMif[16 + 3 + 73] = {
            0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x03, 0x00,
            0x15, 0x3d, 0xda, 0xaf, 0x81, 0x3c, 0xda, 0xaf,
            0x04, 0x49, 0x00,
            0x95, 0x1a, 0x00, 0x00, 0x00, 0x10, 0x00, 0x6e, 0x00, 0x00, 0x18,
            0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x03, 0x03, 0x03, 0x03,
            0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd, 0x04, 0x00, 0x8a, 0x08, 0x00, 0x00,
            0x0f, 0x01, 0x00, 0x03, 0xff, 0xff,
            0x1e, 0x36, 0x00, 0x00, 0x1d, 0x97, 0x00, 0x00, 0x00, 0x00, 0x1d, 0x97,
            0x00, 0x00, 0x00, 0x00, 0x11, 0x06, 0x00, 0x00, 0x1d, 0x97
        };
        ParsedAwdlAction rp{};
        assert(parseAwdlActionBody(realMif, sizeof(realMif), peerMac, kAwdlBssid, &rp, &drops));
        assert(rp.hasSyncParams && rp.masterChan == 149u && rp.nextAwSeq == 0x088au && rp.txDownCounter == 0x001au);
        assert(rp.hasChanSeq && rp.chanSeq[0] == 56u && rp.chanSeq[2] == 149u && rp.chanSeq[8] == 6u && rp.chanSeq[10] == 149u);
    }

    // Truncated TLV must increment counter and never OOB
    uint8_t bad[24] = { 0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x00, 0x00,
                        0,0,0,0, 0,0,0,0,
                        0x04, 0xff, 0x00, 0x01, 0x02 }; // claims len=255 with only 2B left
    ParsedAwdlAction paBad{};
    assert(parseAwdlActionBody(bad, sizeof(bad), peerMac, kAwdlBssid, &paBad, &drops));
    assert(drops.afTruncTlv == 1u);

    // Self-loop action frame dropped cleanly
    AwdlEngineState st{};
    st.init(selfMac, "CN", 60u);
    assert(st.onRxActionBody(frame + 24u, flen - 24u, selfMac, kAwdlBssid, -35, 5745u, 1000000ULL, 1000u) == nullptr);
    assert(st.drops.afSelfLoop == 1u);
}

void test_raw80211_ethernet_roundtrip() {
    // Build synthetic IPv6 ICMPv6 echo request Ethernet frame
    uint8_t eth[14 + 48] = {};
    const uint8_t da[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    const uint8_t sa[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    memcpy(eth + 0u, da, 6u);
    memcpy(eth + 6u, sa, 6u);
    eth[12] = 0x86u; eth[13] = 0xddu; // IPv6
    eth[14] = 0x60u; // IPv6 version 6
    for (uint32_t i = 15u; i < sizeof(eth); ++i) eth[i] = static_cast<uint8_t>(i ^ 0x5au);

    uint8_t raw[256] = {};
    AwdlDropCounters drops{};
    uint32_t rawLen = encapEthToAwdlRaw80211(eth, sizeof(eth), kAwdlBssid, 123u, 9u, raw, sizeof(raw), &drops);
    assert(rawLen == kAwdlRawDataHdrLen + 48u);
    assert(raw[0] == 0x88u && raw[1] == 0x00u); // QoS Data, ToDS=0 FromDS=0
    assert(memcmp(raw + 16u, kAwdlBssid, 6u) == 0);
    assert(memcmp(raw + 26u, kAwdlLlcSnap, 8u) == 0);
    assert(raw[34] == 0x03u && raw[35] == 0x04u);

    uint8_t outEth[256] = {};
    uint32_t outLen = decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops);
    assert(outLen == sizeof(eth));
    assert(memcmp(outEth, eth, sizeof(eth)) == 0);

    // Non-AWDL LLC rejected with drop counter
    raw[30] = 0x99u;
    assert(decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops) == 0u);
    assert(drops.dataRxBadLlc == 1u);

    // ToDS=1 infrastructure frame rejected
    raw[30] = kAwdlLlcSnap[4];
    raw[1] = 0x01u;
    assert(decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops) == 0u);
    assert(drops.dataRxBadDs == 1u);
}

void test_tsf_clock_and_wrap() {
    AwdlTsfClock clk{};
    // Calibrate at TSF = 0x00000001_ffffff00 us (256 us before 32-bit wrap!)
    clk.calibrate(0x00000001ffffff00ULL, 1000000ULL, 19200000ULL);
    // +19200 ticks = +1000 us -> crosses 32-bit boundary to 0x00000002_000002e8
    uint64_t nowTsf = clk.nowTsfUs(1019200ULL);
    assert(nowTsf == 0x00000002000002e8ULL);

    // Reconstruct RX TSF from l32 just before and after wrap
    uint64_t rxBefore = AwdlTsfClock::reconstructRxTsf64(0xffffff80u, nowTsf);
    assert(rxBefore == 0x00000001ffffff80ULL);
    uint64_t rxAfter = AwdlTsfClock::reconstructRxTsf64(0x00000300u, nowTsf);
    assert(rxAfter == 0x0000000200000300ULL);

    uint8_t seq[16] = {};
    fillCountryChanSeq("CN", seq, nullptr, nullptr);
    assert(AwdlTsfClock::slotIndex(0ULL) == 0u);
    assert(AwdlTsfClock::activeChanForTsf(0ULL, seq, 149u) == 149u);
    assert(AwdlTsfClock::slotIndex(8ULL * kAwdlSlotUs) == 8u);
    assert(AwdlTsfClock::activeChanForTsf(8ULL * kAwdlSlotUs, seq, 149u) == 6u);
}

void test_tsf_sample_time() {
    const uint64_t frq = 19200000ULL;
    const uint64_t sampleTicks = 100u * frq; // the firmware samples the TSF at 100 s
    const uint64_t qtimerUs = 100000000ULL;
    const uint64_t tsf = 0x0000000123456789ULL;

    // Handled 20.9 ms after the sample: the clock is still exact at the sample and later.
    const uint64_t handled = sampleTicks + 20900u * 192u / 10u;
    AwdlTsfClock clk{};
    clk.calibrate(tsf, awdlTsfSampleTicks(handled, frq, qtimerUs), frq);
    assert(clk.nowTsfUs(sampleTicks) == tsf);
    assert(clk.nowTsfUs(handled) == tsf + 20900u);

    // A QTimer value slightly ahead of the counter read moves the sample forward.
    assert(awdlTsfSampleTicks(sampleTicks, frq, qtimerUs + 100u) == sampleTicks + 1920u);
    // No QTimer value, one that is 500 ms or more away in either direction, or no counter frequency: the handling time.
    assert(awdlTsfSampleTicks(handled, frq, 0u) == handled);
    assert(awdlTsfSampleTicks(sampleTicks, frq, qtimerUs - 500000u) == sampleTicks);
    assert(awdlTsfSampleTicks(sampleTicks, frq, qtimerUs + 500000u) == sampleTicks);
    assert(awdlTsfSampleTicks(sampleTicks, frq, qtimerUs - 499999u) != sampleTicks);
    assert(awdlTsfSampleTicks(sampleTicks, frq, ~0ULL) == sampleTicks);
    assert(awdlTsfSampleTicks(sampleTicks, 0u, qtimerUs) == sampleTicks);
}

void test_election_and_lru_peer_table() {
    const uint8_t selfMac[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    AwdlEngineState st{};
    st.init(selfMac, "CN", 60u);
    assert(st.isMaster && st.topMasterMetric == 60u);

    // Peer 1 (metric 440) outranks self -> becomes topMaster, dist=1
    uint8_t mac1[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0x01 };
    AwdlBuildActionParams p{};
    p.srcMac = mac1;
    memcpy(p.topMaster, mac1, 6u);
    p.topMasterMetric = 440u;
    p.selfMetric = 440u;
    fillCountryChanSeq("CN", p.chanSeq, nullptr, nullptr);

    uint8_t frame[512] = {};
    uint32_t flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    bool wasNew = false;
    auto *e1 = st.onRxActionBody(frame + 24u, flen - 24u, mac1, kAwdlBssid, -32, 5745u, 5000000ULL, 1000u, nullptr, &wasNew);
    assert(e1 && wasNew && !st.isMaster && st.topMasterMetric == 440u && st.distToMaster == 1u);
    assert(memcmp(st.topMaster, mac1, 6u) == 0);

    // Fill 16 more peers to exercise bounded 16-slot LRU eviction (zero leak!)
    for (uint32_t i = 2u; i <= 18u; ++i) {
        uint8_t pm[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, static_cast<uint8_t>(i) };
        p.srcMac = pm;
        memcpy(p.topMaster, pm, 6u);
        p.topMasterMetric = 100u + i;
        flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
        uint8_t evMac[6] = {};
        bool evicted = false;
        assert(st.onRxActionBody(frame + 24u, flen - 24u, pm, kAwdlBssid, -50, 5745u, 5000000ULL + i * 1000u,
                                 1000u + i * 100u, nullptr, nullptr, evMac, &evicted) != nullptr);
        if (i == 17u) {
            assert(evicted && memcmp(evMac, mac1, 6u) == 0); // oldest peer (mac1) evicted!
        }
    }
    assert(st.activePeerCount() == kAwdlMaxPeers);
    assert(st.drops.peerTableEvict == 2u);
    // Now highest remaining peer is #18 (metric 118)
    assert(!st.isMaster && st.topMasterMetric == 118u);

    // Expire all peers after timeout -> election falls back cleanly to self
    uint8_t expired[kAwdlMaxPeers][6] = {};
    uint32_t nExp = st.expirePeers(100000u, kAwdlPeerTimeoutMs, expired, kAwdlMaxPeers);
    assert(nExp == kAwdlMaxPeers && st.activePeerCount() == 0u);
    assert(st.isMaster && memcmp(st.topMaster, selfMac, 6u) == 0);
}

void test_iouc_ring_and_core_ioctls() {
    // 1. Verify 64 KiB IOUC event pipe ring writer (48B meta, wrap padding, bad read_offset guard)
    static uint8_t ring[OPD_AWDL_IOUC_RING_BYTES];
    memset(ring, 0, sizeof(ring));
    volatile opd_awdl_iouc_ring_state rstate = { 0u, 0u };
    uint16_t seq = 0u;
    uint32_t avail = 1u;
    assert(opd_awdl_iouc_ring_write(ring, sizeof(ring), &rstate, &seq,
                                    SHENG_A80211_EV_DRIVER_AVAILABLE, "awdl0",
                                    &avail, sizeof(avail), 123u, 456u) == 1);
    assert(seq == 1u && rstate.write_offset == 52u);
    opd_awdl_iouc_event_meta meta{};
    memcpy(&meta, ring, sizeof(meta));
    assert(meta.state == OPD_AWDL_IOUC_STATE_VALID && meta.event_code == SHENG_A80211_EV_DRIVER_AVAILABLE &&
           meta.payload_length == 4u && strcmp(meta.ifname, "awdl0") == 0);
    // Corrupted unaligned userspace read_offset must be safely rejected
    rstate.read_offset = 3u;
    assert(opd_awdl_iouc_ring_write(ring, sizeof(ring), &rstate, &seq, 46u, "awdl0", &avail, 4u, 1u, 2u) == 0);

    // 2. Verify Opd2515WifiAwdlCore.h IOCTL dispatch + EV_AWDL_AF_RX + ND6ALT + sleep quiesce
    auto *core = new sheng_awdl_ioctl_state();
    const uint8_t primaryMac[6] = { 0xd2, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    sheng_awdl_state_init(core, primaryMac);
    assert(core->mac[0] == 0xd6u);

    struct MockOps {
        int cfgCalls = 0, sleepCalls = 0, linkUp = 0;
        opd_awdl_status st{};
    } mock;
    sheng_awdl_ops ops{};
    ops.ctx = &mock;
    ops.configure = [](void *c, int en, uint32_t mode, const uint8_t *) -> int {
        auto *m = static_cast<MockOps *>(c);
        m->cfgCalls++;
        m->st.enabled = en ? 1u : 0u;
        m->st.oper_mode = mode;
        return 0;
    };
    ops.status_get = [](void *c, opd_awdl_status *out) { *out = static_cast<MockOps *>(c)->st; };
    ops.sleep_quiesce = [](void *c) {
        auto *m = static_cast<MockOps *>(c);
        m->sleepCalls++;
        m->st.enabled = 0u;
    };
    ops.set_link = [](void *c, int up) { static_cast<MockOps *>(c)->linkUp = up; };
    const sheng_awdl_errnos errnos = { 22, 45 };

    // NAN IOCTLs must be rejected with EOPNOTSUPP (45)
    int32_t reqVal = 0;
    uint32_t outLen = 0u;
    assert(sheng_awdl_handle_ioctl(core, &ops, &errnos, 0, 270, &reqVal, &outLen, nullptr, 0u) == 45);

    // SYNC_ENABLED (117) SET=1 -> enables AWDL & link UP
    uint32_t syncBuf[3] = { 1u, 0u, 1u };
    outLen = sizeof(syncBuf);
    assert(sheng_awdl_handle_ioctl(core, &ops, &errnos, 1, SHENG_A80211_AWDL_SYNC_ENABLED,
                                   &reqVal, &outLen, reinterpret_cast<uint8_t *>(syncBuf), sizeof(syncBuf)) == 0);
    assert(mock.cfgCalls == 1 && mock.st.enabled == 1u && mock.linkUp == 1);

    // Synchronous sleep quiesce brings AWDL down immediately
    sheng_awdl_handle_sleep(core, &ops);
    assert(mock.sleepCalls == 1 && mock.st.enabled == 0u && mock.linkUp == 0);

    // EV_AWDL_AF_RX (0x48B header + body)
    opd_awdl_action_meta am{};
    const uint8_t peer[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    memcpy(am.src_mac, peer, 6u);
    memcpy(am.bssid, kAwdlBssid, 6u);
    am.rssi_dbm = -32;
    am.subtype = 0x03u;
    am.freq_mhz = 5745u;
    am.rx_ts_us = 17467593ULL;
    const uint8_t afBody[20] = { 0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x03, 0x00, 1,2,3,4,5,6,7,8, 0x15, 0x01, 0x00, 0x42 };
    uint8_t evOut[128] = {};
    size_t evOutLen = 0u;
    assert(sheng_awdl_build_af_rx_event(&am, afBody, sizeof(afBody), evOut, sizeof(evOut), &evOutLen) == 1);
    assert(evOutLen == 0x48u + sizeof(afBody));

    delete core;
}

void test_sui_preservation_and_sync_phase_and_rssi_guard() {
    // 1. SUI preservation on BOTH PSF and MIF with zero duplicate TLV 0x06
    const uint8_t selfMac[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    const uint8_t svcTlvs[] = {
        // TLV 0x06 (ServiceParams): len=11, flags=0, 0, 0, SUI=47 (0x002f), map=0x08080230, 2 vals
        0x06, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x2f, 0x00, 0x30, 0x02, 0x08, 0x08, 0xaa, 0xbb,
        // TLV 0x02 (ServiceResponse): dummy 4B
        0x02, 0x04, 0x00, 0xde, 0xad, 0xbe, 0xef
    };
    const uint8_t *spVal = nullptr;
    uint16_t spLen = 0u;
    assert(findAwdlTlv(svcTlvs, sizeof(svcTlvs), kTlvServiceParams, &spVal, &spLen));
    assert(spLen == 11u && spVal[3] == 0x2fu && spVal[4] == 0x00u);

    auto countTlv06 = [](const uint8_t *frm, uint32_t flen, uint16_t *outSui) -> uint32_t {
        uint32_t pos = kAwdl80211MgmtHdr + kAwdlAfHdrLen;
        uint32_t cnt = 0u;
        while (pos + 3u <= flen) {
            uint8_t tt = frm[pos];
            uint16_t tl = rdLe16(frm + pos + 1u);
            pos += 3u;
            if (pos + tl > flen) break;
            if (tt == kTlvServiceParams) {
                cnt++;
                if (outSui && tl >= 5u) *outSui = rdLe16(frm + pos + 3u);
            }
            pos += tl;
        }
        return cnt;
    };

    AwdlBuildActionParams p{};
    p.srcMac = selfMac;
    memcpy(p.topMaster, selfMac, 6u);
    memset(p.chanSeq, 149u, 16u);
    p.serviceParamsVal = spVal;
    p.serviceParamsLen = spLen;

    uint8_t buf[1024] = {};
    // PSF carries real SUI=47 exactly once!
    p.subtype = kAwdlSubtypePsf;
    uint32_t psfLen = buildAwdlActionFrame80211(buf, sizeof(buf), p);
    assert(psfLen > 100u);
    uint16_t sui = 0u;
    assert(countTlv06(buf, psfLen, &sui) == 1u && sui == 47u);

    // MIF with extraTlvs ALSO emits TLV 0x06 exactly once (never zeroed + duplicated!) AND keeps TLV 0x02!
    p.subtype = kAwdlSubtypeMif;
    p.extraTlvs = svcTlvs;
    p.extraTlvsLen = sizeof(svcTlvs);
    uint32_t mifLen = buildAwdlActionFrame80211(buf, sizeof(buf), p);
    assert(mifLen > psfLen);
    sui = 0u;
    assert(countTlv06(buf, mifLen, &sui) == 1u && sui == 47u);
    ParsedAwdlAction pm{};
    assert(parseAwdlActionBody(buf + kAwdl80211MgmtHdr, mifLen - kAwdl80211MgmtHdr, selfMac, kAwdlBssid, &pm));
    assert(pm.hasServiceParams && pm.hasServiceResp);

    // 2. Exact AW sequence tracking verified against real Boot #135 Host Mac MIF -> PSF pair:
    //    MIF at rxTsf=1010838237 (txDown=39, nextAwSeq=0xb8e9=47337) -> PSF at rxTsf=1012890573 (expected 0xb967=47463!)
    AwdlEngineState st{};
    st.init(selfMac, "CN", 60u);
    const uint8_t hostMac[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    AwdlBuildActionParams hm{};
    hm.subtype = kAwdlSubtypeMif;
    hm.srcMac = hostMac;
    hm.phyTxTimeUs = 0xa2749d0au;
    hm.txDownCounter = 39u;
    hm.nextAwSeq = 47337u;
    hm.topMasterMetric = 510u;
    hm.selfMetric = 510u;
    memcpy(hm.topMaster, hostMac, 6u);
    memset(hm.chanSeq, 149u, 16u);
    uint8_t hfrm[512] = {};
    uint32_t hlen = buildAwdlActionFrame80211(hfrm, sizeof(hfrm), hm);
    assert(hlen > 100u);
    assert(st.onRxActionBody(hfrm + kAwdl80211MgmtHdr, hlen - kAwdl80211MgmtHdr,
                             hostMac, kAwdlBssid, -33, 5745u, 1010838237ULL, 1000ULL) != nullptr);
    assert(!st.isMaster && st.hasMasterSyncPhase && memcmp(st.topMaster, hostMac, 6u) == 0);

    uint16_t awSeq = 0u, txDown = 0u, remAw = 0u;
    uint32_t phyTx = 0u;
    st.computeSyncFields(1012890573ULL, &awSeq, &txDown, &remAw, &phyTx);
    assert(awSeq >= 47462u && awSeq <= 47464u); // real Host Mac PSF was 47463!
    assert(txDown >= 14u && txDown <= 22u);     // real Host Mac PSF was 16 TU!

    // 3. Distant weak neighbor (-89 dBm, metric 523) MUST NOT hijack topMaster or wipe hasMasterSyncPhase!
    const uint8_t farMac[6] = { 0x02, 0xa6, 0xe3, 0x32, 0xf6, 0x11 };
    AwdlBuildActionParams fm = hm;
    fm.srcMac = farMac;
    fm.topMasterMetric = 523u;
    fm.selfMetric = 523u;
    memcpy(fm.topMaster, farMac, 6u);
    uint32_t flen = buildAwdlActionFrame80211(hfrm, sizeof(hfrm), fm);
    assert(st.onRxActionBody(hfrm + kAwdl80211MgmtHdr, flen - kAwdl80211MgmtHdr,
                             farMac, kAwdlBssid, -89, 5745u, 1012900000ULL, 1200ULL) != nullptr);
    assert(!st.isMaster && memcmp(st.topMaster, hostMac, 6u) == 0);
    assert(st.hasMasterSyncPhase && st.masterTsfOffsetUs != 0);

    // 4. AW-slot-paced unicast TX check (verified against real Host Mac Infra Priority chanSeq):
    //    Host Mac seq = [56,0,149,0,0,0,0,0, 6,0,149,0,0,0,0,0]; at rxTsf=1010838237 nextAwSeq=47337 -> slot 10 (Ch 149!)
    AwdlPeerEntry *hp = st.findPeer(hostMac);
    assert(hp != nullptr);
    const uint8_t infraSeq[16] = { 56, 0, 149, 0, 0, 0, 0, 0, 6, 0, 149, 0, 0, 0, 0, 0 };
    memcpy(hp->chanSeq, infraSeq, 16u);
    hp->hasChanSeq = true;
    assert(st.currentChanSeqSlot(1010838237ULL, nullptr) == 10u);
    assert(st.isPeerOnChanNow(hostMac, 1010838237ULL, 149u) == true);  // slot 10 = Ch 149 -> send NOW
    assert(st.isPeerOnChanNow(hostMac, 1010838237ULL + 65536ULL, 149u) == false); // slot 11 = 0 -> DEFER!
    assert(st.isPeerOnChanNow(hostMac, 1010838237ULL + 8ULL * 65536ULL, 149u) == true); // slot 2 = Ch 149 -> send NOW!
    assert(st.isPeerOnChanNow(kAwdlBcast, 1010838237ULL + 65536ULL, 149u) == true); // multicast always immediate

    // 5. EUI-64 IPv6 -> MAC extraction for lock-step awdl0 MAC rotation (real fe80::1042:7eff:fe02:bdb0 -> 12:42:7e:02:bd:b0)
    uint8_t eth6[60] = {};
    eth6[12] = 0x86u; eth6[13] = 0xddu; eth6[14] = 0x60u;
    const uint8_t srcIp6[16] = { 0xfe,0x80, 0,0, 0,0, 0,0, 0x10,0x42,0x7e,0xff,0xfe,0x02,0xbd,0xb0 };
    memcpy(eth6 + 22u, srcIp6, 16u);
    uint8_t rotMac[6] = {};
    assert(extractEui64MacFromIpv6Eth(eth6, sizeof(eth6), rotMac));
    const uint8_t expRot[6] = { 0x12, 0x42, 0x7e, 0x02, 0xbd, 0xb0 };
    assert(memcmp(rotMac, expRot, 6u) == 0);

    // 6. QoS-padded RAW 802.11 frame (2-byte HW pad after 26B QoS header) + 2-subframe QoS A-MSDU decap
    uint8_t paddedRaw[26 + 2 + 16 + 1500] = {};
    paddedRaw[0] = 0x88u; paddedRaw[1] = 0x08u; // QoS-Data + Retry
    memcpy(paddedRaw + 4u, hostMac, 6u);
    memcpy(paddedRaw + 10u, farMac, 6u);
    memcpy(paddedRaw + 16u, kAwdlBssid, 6u);
    memcpy(paddedRaw + 28u, kAwdlLlcSnap, 8u);
    paddedRaw[36] = 0x03u; paddedRaw[37] = 0x04u;
    paddedRaw[42] = 0x86u; paddedRaw[43] = 0xddu;
    paddedRaw[44] = 0x60u; paddedRaw[44 + 1499] = 0x5au;
    uint8_t outEth[1600] = {};
    AwdlDropCounters dpad = {};
    uint32_t decLen = decapAwdlRaw80211ToEth(paddedRaw, sizeof(paddedRaw), outEth, sizeof(outEth), &dpad);
    assert(decLen == 1514u);
    assert(dpad.dataRxQosPad == 1u && dpad.dataRxBadLlc == 0u);
    assert(outEth[12] == 0x86u && outEth[13] == 0xddu && outEth[14] == 0x60u && outEth[1513] == 0x5au);

    // 2-subframe A-MSDU (QoS bit 7 = 0x80): subframe 0 (len=16+10=26 -> 40B total) + subframe 1 (len=16+6=22)
    uint8_t amsdu[26 + 40 + 36] = {};
    amsdu[0] = 0x88u; amsdu[1] = 0x00u; amsdu[24] = 0x80u;
    // Subframe 0 at offset 26
    memcpy(amsdu + 26u + 0u, hostMac, 6u);
    memcpy(amsdu + 26u + 6u, farMac, 6u);
    amsdu[26u + 12u] = 0x00u; amsdu[26u + 13u] = 26u;
    memcpy(amsdu + 26u + 14u, kAwdlLlcSnap, 8u);
    amsdu[26u + 22u] = 0x03u; amsdu[26u + 23u] = 0x04u;
    amsdu[26u + 28u] = 0x86u; amsdu[26u + 29u] = 0xddu;
    amsdu[26u + 30u] = 0xaau;
    // Subframe 1 at offset 26 + 40 = 66
    memcpy(amsdu + 66u + 0u, farMac, 6u);
    memcpy(amsdu + 66u + 6u, hostMac, 6u);
    amsdu[66u + 12u] = 0x00u; amsdu[66u + 13u] = 22u;
    memcpy(amsdu + 66u + 14u, kAwdlLlcSnap, 8u);
    amsdu[66u + 22u] = 0x03u; amsdu[66u + 23u] = 0x04u;
    amsdu[66u + 28u] = 0x08u; amsdu[66u + 29u] = 0x06u;
    amsdu[66u + 30u] = 0xbbu;
    AwdlDropCounters damsdu = {};
    uint32_t lens[2] = {};
    uint8_t  firstBytes[2] = {};
    uint32_t cnt = 0u;
    uint32_t em = decapAwdlRaw80211Multi(amsdu, sizeof(amsdu), outEth, sizeof(outEth), &damsdu,
        [&](const uint8_t *e, uint32_t l) {
            assert(cnt < 2u);
            lens[cnt] = l;
            firstBytes[cnt] = e[14];
            cnt++;
        });
    assert(em == 2u && cnt == 2u && damsdu.dataRxAmsdu == 2u && damsdu.dataRxBadLlc == 0u);
    assert(lens[0] == 24u && firstBytes[0] == 0xaau);
    assert(lens[1] == 20u && firstBytes[1] == 0xbbu);

    // 7. Real Boot #139 Apple MacBook Pro QoS-Data frames with 8B outer RFC-1042 SNAP+Length + 4B FCS:
    //    RAW BAD #1: len=1554 fc=8808 qos=0000 h24..47: 00 00 aa aa 03 00 00 00 05 ec aa aa 03 00 17 f2 08 00 03 04 04 00 00 00
    //    RAW BAD #2: len=194  fc=8808 qos=0000 h24..47: 00 00 aa aa 03 00 00 00 00 9c aa aa 03 00 17 f2 08 00 03 04 05 00 00 00
    uint8_t outer1554[1554] = {};
    outer1554[0] = 0x88u; outer1554[1] = 0x08u; // QoS-Data + Retry
    memcpy(outer1554 + 4u, hostMac, 6u);
    memcpy(outer1554 + 10u, farMac, 6u);
    memcpy(outer1554 + 16u, kAwdlBssid, 6u);
    outer1554[24] = 0x00u; outer1554[25] = 0x00u; // QoS ctrl
    const uint8_t rfc1516[8] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x05, 0xec };
    memcpy(outer1554 + 26u, rfc1516, 8u);
    memcpy(outer1554 + 34u, kAwdlLlcSnap, 8u);
    outer1554[42] = 0x03u; outer1554[43] = 0x04u; outer1554[44] = 0x04u;
    outer1554[48] = 0x86u; outer1554[49] = 0xddu;
    outer1554[50] = 0x60u; outer1554[50 + 1499] = 0x7eu;
    outer1554[1550] = 0xde; outer1554[1551] = 0xad; outer1554[1552] = 0xbe; outer1554[1553] = 0xef; // 4B FCS

    uint8_t outer194[194] = {};
    outer194[0] = 0x88u; outer194[1] = 0x08u;
    memcpy(outer194 + 4u, hostMac, 6u);
    memcpy(outer194 + 10u, farMac, 6u);
    memcpy(outer194 + 16u, kAwdlBssid, 6u);
    const uint8_t rfc156[8] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x00, 0x9c };
    memcpy(outer194 + 26u, rfc156, 8u);
    memcpy(outer194 + 34u, kAwdlLlcSnap, 8u);
    outer194[42] = 0x03u; outer194[43] = 0x04u; outer194[44] = 0x05u;
    outer194[48] = 0x86u; outer194[49] = 0xddu;
    outer194[50] = 0x60u; outer194[50 + 139] = 0x42u;

    AwdlDropCounters douter = {};
    uint32_t oLen1 = decapAwdlRaw80211ToEth(outer1554, sizeof(outer1554), outEth, sizeof(outEth), &douter);
    assert(oLen1 == 1514u && douter.dataRxOuterSnap == 1u && douter.dataRxBadLlc == 0u);
    assert(outEth[12] == 0x86u && outEth[13] == 0xddu && outEth[14] == 0x60u && outEth[1513] == 0x7eu);
    uint32_t oLen2 = decapAwdlRaw80211ToEth(outer194, sizeof(outer194), outEth, sizeof(outEth), &douter);
    assert(oLen2 == 154u && douter.dataRxOuterSnap == 2u && douter.dataRxBadLlc == 0u);
    assert(outEth[14] == 0x60u && outEth[153] == 0x42u);

    // 8. Direct RAW IPv6 frame with trailing 4-byte 802.11 FCS must trim cleanly to 1514B Ethernet
    uint8_t rawIp6Fcs[24 + 16 + 1500 + 4] = {};
    rawIp6Fcs[0] = 0x08u; rawIp6Fcs[1] = 0x00u;
    memcpy(rawIp6Fcs + 4u, hostMac, 6u);
    memcpy(rawIp6Fcs + 10u, farMac, 6u);
    memcpy(rawIp6Fcs + 16u, kAwdlBssid, 6u);
    memcpy(rawIp6Fcs + 24u, kAwdlLlcSnap, 8u);
    rawIp6Fcs[32] = 0x03u; rawIp6Fcs[33] = 0x04u;
    rawIp6Fcs[38] = 0x86u; rawIp6Fcs[39] = 0xddu;
    rawIp6Fcs[40] = 0x60u;
    rawIp6Fcs[44] = static_cast<uint8_t>((1460u >> 8) & 0xffu);
    rawIp6Fcs[45] = static_cast<uint8_t>(1460u & 0xffu);
    rawIp6Fcs[40 + 1499] = 0x99u;
    AwdlDropCounters dfcs = {};
    uint32_t fLen = decapAwdlRaw80211ToEth(rawIp6Fcs, sizeof(rawIp6Fcs), outEth, sizeof(outEth), &dfcs);
    assert(fLen == 1514u && dfcs.dataRxFcsTrim == 1u && outEth[1513] == 0x99u);
}

void test_continuity_service_allowlist_and_priority() {
    auto prio = [](const char *s) -> int {
        return sheng_awdl_svc_priority(reinterpret_cast<const uint8_t *>(s), std::strlen(s) + 1u);
    };
    auto allowed = [](const char *s) -> int {
        return sheng_awdl_svc_allowed(reinterpret_cast<const uint8_t *>(s), std::strlen(s) + 1u);
    };
    // Tier 1 core AirDrop / AirPlay / Rapport pairing services
    assert(prio("_airdrop._tcp.local") == 1 && allowed("_airdrop._tcp.local") == 1);
    assert(prio("_airplay._tcp.local") == 1 && allowed("_airplay._tcp.local") == 1);
    assert(prio("_raop._tcp.local") == 1 && allowed("_raop._tcp.local") == 1);
    assert(prio("_appsvcprepair._tcp.local") == 1);
    assert(prio("_applicationservicepairing._tcp.local") == 1);
    // Tier 2 Continuity services over AWDL
    assert(prio("_companion-link._tcp.local") == 2 && allowed("_companion-link._tcp.local") == 1);
    assert(prio("_rdlink._tcp.local") == 2 && allowed("_rdlink._tcp.local") == 1);
    assert(prio("_remotepairing._tcp.local") == 2 && allowed("_remotepairing._tcp.local") == 1);
    assert(prio("_sidecar._tcp.local") == 2 && allowed("_sidecar._tcp.local") == 1);
    assert(prio("_continuity._tcp.local") == 2 && allowed("_continuity._tcp.local") == 1);
    // Non-Continuity LAN noise stays blocked on AWDL MIF frames
    assert(prio("_http._tcp.local") == 0 && allowed("_http._tcp.local") == 0);
    assert(prio("_smb._tcp.local") == 0 && allowed("_smb._tcp.local") == 0);
    assert(prio("_printer._tcp.local") == 0 && allowed("_printer._tcp.local") == 0);

    // Verify Tier 1 (_airdrop) is emitted ahead of Tier 2 (_companion-link) even when Tier 2 is queued first
    struct sheng_awdl_ioctl_state st = {};
    auto push_raw_ptr = [&](const char *name_wire, size_t nlen, const char *val_wire, size_t vlen) {
        // Exact IOCTL 120 0x02 TLV wire format parsed by sheng_awdl_svc_parse:
        // [type=0x02][tlv_len u16le][kl=nlen+2 u16le][name[nlen]][rr=PTR][0x01][vl u16le][frag=0 u16le][val[vl]]
        uint8_t rec[160] = {};
        const size_t kl = nlen + 2u;
        const size_t body = 2u + kl + 4u + vlen;
        assert(3u + body <= sizeof(rec));
        rec[0] = 0x02u;
        rec[1] = static_cast<uint8_t>(body & 0xffu);
        rec[2] = static_cast<uint8_t>(body >> 8);
        rec[3] = static_cast<uint8_t>(kl & 0xffu);
        rec[4] = static_cast<uint8_t>(kl >> 8);
        std::memcpy(rec + 5u, name_wire, nlen);
        rec[5u + nlen] = SHENG_AWDL_RR_PTR;
        rec[6u + nlen] = 0x01u;
        rec[7u + nlen] = static_cast<uint8_t>(vlen & 0xffu);
        rec[8u + nlen] = static_cast<uint8_t>(vlen >> 8);
        rec[9u + nlen] = 0u;
        rec[10u + nlen] = 0u;
        std::memcpy(rec + 11u + nlen, val_wire, vlen);
        sheng_awdl_service_tlvs_apply(&st, rec, 3u + body, 0);
    };
    const char kCompName[] = "\x0f_companion-link\x04_tcp\x05local\x00";
    const char kCompVal[]  = "\x03opd\x0f_companion-link\x04_tcp\x05local\x00";
    const char kDropName[] = "\x08_airdrop\x04_tcp\x05local\x00";
    const char kDropVal[]  = "\x03opd\x08_airdrop\x04_tcp\x05local\x00";
    const char kHttpName[] = "\x05_http\x04_tcp\x05local\x00";
    const char kHttpVal[]  = "\x03opd\x05_http\x04_tcp\x05local\x00";
    push_raw_ptr(kCompName, sizeof(kCompName) - 1u, kCompVal, sizeof(kCompVal) - 1u);
    push_raw_ptr(kHttpName, sizeof(kHttpName) - 1u, kHttpVal, sizeof(kHttpVal) - 1u);
    push_raw_ptr(kDropName, sizeof(kDropName) - 1u, kDropVal, sizeof(kDropVal) - 1u);

    struct Capture {
        uint8_t buf[sizeof(st.service_tlvs_scratch)];
        size_t len;
    } cap = {};
    struct sheng_awdl_ops ops = {};
    ops.ctx = &cap;
    ops.set_service_tlvs = [](void *c, const uint8_t *d, size_t n) -> int {
        auto *out = static_cast<Capture *>(c);
        if (d && n <= sizeof(out->buf)) {
            std::memcpy(out->buf, d, n);
            out->len = n;
        }
        return 0;
    };
    sheng_awdl_push_service_tlvs(&st, &ops);
    assert(cap.len > 0u);
    auto find_bytes = [&](const uint8_t *needle, size_t nlen) -> size_t {
        for (size_t i = 0u; i + nlen <= cap.len; ++i) {
            if (std::memcmp(cap.buf + i, needle, nlen) == 0) return i;
        }
        return static_cast<size_t>(-1);
    };
    // _airdrop._tcp.local compresses via kShengAwdlAirLabels to 0xc0 0x07
    const uint8_t kAirdropCompressed[2] = { 0xc0u, 0x07u };
    const size_t pos_drop = find_bytes(kAirdropCompressed, 2u);
    const size_t pos_comp = find_bytes(reinterpret_cast<const uint8_t *>("companion-link"), 14u);
    const size_t pos_http = find_bytes(reinterpret_cast<const uint8_t *>("_http"), 5u);
    assert(pos_drop != static_cast<size_t>(-1));
    assert(pos_comp != static_cast<size_t>(-1));
    assert(pos_http == static_cast<size_t>(-1));
    assert(pos_drop < pos_comp); // Tier 1 AirDrop strictly precedes Tier 2 companion-link
}

void test_hw_peer_slots() {
    constexpr uint32_t kS = 8u, kP = 16u;
    AwdlHwSlot slots[kS] = {};
    AwdlPeerEntry peers[kP] = {};
    const uint64_t now = 100000u;
    auto mac = [](uint8_t id, uint8_t out[6]) { std::memset(out, 0, 6u); out[0] = 0x02u; out[5] = id; };
    auto hear = [&](uint32_t i, uint8_t id, int32_t rssi) {
        peers[i] = AwdlPeerEntry{};
        peers[i].inUse = true;
        mac(id, peers[i].mac);
        peers[i].lastRssi = rssi;
    };
    auto live = [&](uint32_t i, uint8_t id) {
        slots[i] = AwdlHwSlot{};
        slots[i].state = kAwdlHwLive;
        mac(id, slots[i].mac);
    };
    auto pick = [&](uint8_t id) {
        uint8_t m[6];
        mac(id, m);
        return pickAwdlHwSlot(slots, kS, peers, kP, m, now);
    };

    // Weak devices take slots until kAwdlHwNearReserve are left; a near one takes any free slot.
    for (uint8_t i = 0u; i < 10u; ++i) hear(i, static_cast<uint8_t>(i + 1u), -85 + i);
    uint32_t used = 0u;
    for (uint8_t id = 1u; id <= 10u; ++id) {
        const AwdlHwPick p = pick(id);
        if (p.kind != kAwdlHwUse) continue;
        live(p.slot, id);
        used++;
    }
    assert(used == kS - kAwdlHwNearReserve);
    assert(pick(1u).kind == kAwdlHwHave);
    assert(nextAwdlHwPeer(slots, kS, peers, kP, now) == kP); // no near device waits
    hear(10u, 50u, -30);
    assert(pick(50u).kind == kAwdlHwUse);
    assert(nextAwdlHwPeer(slots, kS, peers, kP, now) == 10u);
    peers[10].hwRetryMs = now + 1u;
    assert(nextAwdlHwPeer(slots, kS, peers, kP, now) == kP);
    peers[10].hwRetryMs = 0u;

    // All slots taken: the weakest idle one goes, and only to a clearly stronger device.
    for (uint8_t i = 0u; i < kS; ++i) {
        hear(i, static_cast<uint8_t>(i + 1u), -60 - i);
        live(i, static_cast<uint8_t>(i + 1u));
    }
    AwdlHwPick p = pick(50u);
    assert(p.kind == kAwdlHwEvict && p.slot == 7u);
    hear(10u, 50u, -67 + kAwdlHwEvictMarginDb - 1);
    assert(pick(50u).kind == kAwdlHwReject);
    hear(10u, 50u, -67 + kAwdlHwEvictMarginDb);
    assert(pick(50u).kind == kAwdlHwEvict);
    hear(10u, 50u, -80);
    assert(pick(50u).kind == kAwdlHwReject);
    hear(10u, 50u, -30);

    // Recent data, or a block-ack session that is not long dead, keeps the slot.
    slots[7].lastDataMs = now - kAwdlHwDataHoldMs + 1u;
    p = pick(50u);
    assert(p.kind == kAwdlHwEvict && p.slot == 6u);
    slots[7].lastDataMs = now - kAwdlHwDataHoldMs;
    assert(pick(50u).slot == 7u);
    slots[7].baTids = 1u;
    assert(pick(50u).slot == 6u);
    slots[7].lastDataMs = now - kAwdlHwBaHoldMs;
    assert(pick(50u).slot == 7u);
    slots[7].lastDataMs = now + 5u; // stamped after `now` was read
    assert(pick(50u).slot == 6u);

    // A device that is no longer heard from goes first, unless a transfer is running.
    peers[2].inUse = false;
    p = pick(50u);
    assert(p.kind == kAwdlHwEvict && p.slot == 2u);
    assert(awdlHwSlotOrphan(slots[2], peers, kP, now) && !awdlHwSlotOrphan(slots[3], peers, kP, now));
    slots[2].lastDataMs = now;
    assert(!awdlHwSlotOrphan(slots[2], peers, kP, now));

    slots[2].lastDataMs = 0u;

    // The firmware does not confirm deletions: the peers that are left stay.
    for (uint32_t i = 4u; i < 4u + kAwdlHwMaxStuck - 1u; ++i) slots[i].state = kAwdlHwStuck;
    assert(awdlHwMayDelete(slots, kS) && pick(50u).kind == kAwdlHwEvict);
    slots[7].state = kAwdlHwStuck;
    assert(!awdlHwMayDelete(slots, kS) && pick(50u).kind == kAwdlHwReject);

    // A slot whose deletion is not confirmed is never handed out, not even to the device it belonged to.
    for (auto &s : slots) s.state = kAwdlHwStuck;
    assert(pick(50u).kind == kAwdlHwReject && pick(8u).kind == kAwdlHwReject);
    assert(!awdlHwFindLive(slots, kS, slots[0].mac) && !awdlHwSlotOrphan(slots[2], peers, kP, now));
    assert(nextAwdlHwPeer(slots, kS, peers, kP, now) == kP);
    slots[5] = AwdlHwSlot{};
    p = pick(50u);
    assert(p.kind == kAwdlHwUse && p.slot == 5u);

    // Every slot busy: nobody is thrown out.
    for (uint8_t i = 0u; i < kS; ++i) {
        live(i, static_cast<uint8_t>(i + 1u));
        slots[i].lastDataMs = now;
    }
    assert(pick(50u).kind == kAwdlHwReject);
}

void test_shared_80mhz_block() {
    assert(awdlSharesBlock(5745u, 5775u, 5785u, 5775u));  // awdl0 on 149, en0 on 157
    assert(!awdlSharesBlock(5745u, 5775u, 5745u, 5775u)); // same channel
    assert(!awdlSharesBlock(5745u, 5775u, 5220u, 5210u)); // other block
    assert(!awdlSharesBlock(5745u, 5775u, 2437u, 0u));    // 2.4 GHz
    assert(!awdlSharesBlock(2437u, 0u, 2462u, 0u));
    assert(!awdlSharesBlock(5745u, 5775u, 0u, 0u));       // not joined
    assert(awdlSharesBlock(5745u, 5775u, 5765u, 5775u) && awdlSharesBlock(5745u, 5775u, 5805u, 5775u));
    assert(awdlSharesBlock(5220u, 5210u, 5180u, 5210u));  // awdl0 on 44, en0 on 36
}

// Feeds one PSF of `mac` into `st`: received at `rxTsf`, `txDown` TU before the end of an extended window.
AwdlPeerEntry *rxSync(AwdlEngineState &st, const uint8_t mac[6], const uint8_t seq[16], uint32_t metric, uint16_t awSeq,
                      uint16_t txDown, uint64_t rxTsf) {
    AwdlBuildActionParams p{};
    p.srcMac          = mac;
    p.phyTxTimeUs     = 1u;
    p.txDownCounter   = txDown;
    p.nextAwSeq       = awSeq;
    p.topMasterMetric = metric;
    p.selfMetric      = metric;
    memcpy(p.topMaster, mac, 6u);
    memcpy(p.chanSeq, seq, 16u);
    uint8_t frm[512] = {};
    const uint32_t len = buildAwdlActionFrame80211(frm, sizeof(frm), p);
    assert(len > 0u);
    return st.onRxActionBody(frm + kAwdl80211MgmtHdr, len - kAwdl80211MgmtHdr, mac, kAwdlBssid, -40, 5745u, rxTsf, 1000u);
}

const uint8_t kPhaseSelf[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
const uint8_t kPhaseA[6]    = { 0x12, 0x00, 0x00, 0x00, 0x00, 0x0a };
const uint8_t kPhaseB[6]    = { 0x12, 0x00, 0x00, 0x00, 0x00, 0x0b };
const uint8_t kHalfSeq[16]  = { 40, 40, 40, 40, 40, 40, 40, 40, 149, 149, 149, 149, 149, 149, 149, 149 };

void test_peer_phase() {
    constexpr uint64_t kT0 = 1000000000ULL; // an extended window starts here
    constexpr uint64_t kTu = kAwdlTuUs;

    // The master (higher metric) is at slot 0 at kT0; device B, with the same sequence, is at slot 8.
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kHalfSeq, 500u, 64u * 5u, 64u, kT0) != nullptr);
    assert(rxSync(st, kPhaseB, kHalfSeq, 100u, 64u * 9u + 32u, 64u, kT0) != nullptr);
    assert(st.hasMasterSyncPhase && memcmp(st.topMaster, kPhaseA, 6u) == 0);
    assert(!st.isPeerOnChanNow(kPhaseA, kT0 + 5000u, 149u));
    assert(st.isPeerOnChanNow(kPhaseB, kT0 + 5000u, 149u));
    assert(st.isPeerOnChanNow(kPhaseA, kT0 + 8u * kAwdlSlotUs + 5000u, 149u));
    assert(!st.isPeerOnChanNow(kPhaseB, kT0 + 8u * kAwdlSlotUs + 5000u, 149u));

    // The slot edges are exact at any AW of the window in which the frame came, before and after the frame, across the
    // 16-bit wrap of the AW counter, and for a sender that counts one AW less or more.
    for (int skew = -1; skew <= 1; ++skew) {
        for (uint32_t into = 0u; into < 64u; into += 7u) {
            AwdlEngineState e{};
            e.init(kPhaseSelf, "CN", 60u);
            const uint16_t aw = static_cast<uint16_t>(65536u - 64u + 28u + into / 16u + static_cast<uint32_t>(skew)); // slot 7
            assert(rxSync(e, kPhaseB, kHalfSeq, 100u, aw, static_cast<uint16_t>(64u - into), kT0 + into * kTu) != nullptr);
            const uint64_t on = kT0 + kAwdlSlotUs, off = on + 8u * kAwdlSlotUs;
            assert(!e.isPeerOnChanNow(kPhaseB, on - 1u, 149u, 0u));
            assert(e.isPeerOnChanNow(kPhaseB, on, 149u, 0u));
            assert(e.isPeerOnChanNow(kPhaseB, off - 1u, 149u, 0u));
            assert(!e.isPeerOnChanNow(kPhaseB, off, 149u, 0u));
            assert(!e.isPeerOnChanNow(kPhaseB, kT0 - 8u * kAwdlSlotUs + kAwdlSlotUs - 1u + 8u * kAwdlSlotUs, 149u, 0u));
            assert(e.isPeerOnChanNow(kPhaseB, on - 8u * kAwdlSlotUs - 1u, 149u, 0u));
            // Guards at both ends, and none between two slots on the same channel.
            assert(!e.isPeerOnChanNow(kPhaseB, on + 1u * kTu, 149u, 3u, 2u));
            assert(e.isPeerOnChanNow(kPhaseB, on + 2u * kTu, 149u, 3u, 2u));
            assert(e.isPeerOnChanNow(kPhaseB, off - 11u * kTu, 149u, 10u, 2u));
            assert(!e.isPeerOnChanNow(kPhaseB, off - 10u * kTu, 149u, 10u, 2u));
            assert(e.isPeerOnChanNow(kPhaseB, on + kAwdlSlotUs, 149u, 10u, 2u));
        }
    }

    // Values of a captured macOS MIF, received on channel 149: 26 TU left, nextAwSeq 0x088a, slot 2.
    const uint8_t macSeq[16] = { 56, 0, 149, 0, 0, 0, 0, 0, 6, 0, 149, 0, 0, 0, 0, 0 };
    AwdlEngineState m{};
    m.init(kPhaseSelf, "CN", 60u);
    const AwdlPeerEntry *mp = rxSync(m, kPhaseA, macSeq, 500u, 0x088au, 26u, kT0);
    assert(mp && mp->hasPhase && mp->awAnchorSeq == 0x0888u && mp->awAnchorLocalUs == kT0 - 38u * kTu);
    assert(m.isPeerOnChanNow(kPhaseA, kT0, 149u));
    assert(!m.isPeerOnChanNow(kPhaseA, kT0 + 26u * kTu, 149u));

    // Without its own phase a device is judged by the master's; without any phase nothing is held back.
    AwdlPeerEntry *b = st.findPeer(kPhaseB);
    b->hasPhase = false;
    assert(!st.isPeerOnChanNow(kPhaseB, kT0 + 5000u, 149u));
    st.hasMasterSyncPhase = false;
    assert(st.isPeerOnChanNow(kPhaseB, kT0 + 5000u, 149u));

    // 6 Mbit/s needs a longer margin than 24 Mbit/s, and the margin grows with the frames that go out first.
    assert(awdlUniTailTu(0u, 0u) == 6u && awdlUniTailTu(5u, 0u) == 17u && awdlUniTailTu(5u, 24u) == 8u);
}

void test_unicast_queue() {
    static uint8_t buf[kAwdlUniCap + 1u];
    static AwdlUniQueue q;
    const auto all  = [](const uint8_t *) { return true; };
    const auto none = [](const uint8_t *) { return false; };
    const auto onlyB = [](const uint8_t *d) { return d[5] == 0x0bu; };
    auto send = [&](uint64_t now, uint32_t desc) -> int {
        const int i = q.pick(now, all);
        if (i >= 0) q.sent(i, desc, now);
        return i;
    };
    auto drain = [&]() { uint32_t n = 0u; while (q.takeAny()) ++n; assert(q.count == 0u && q.inFlight == 0u); return n; };

    // A device that is away does not block another, and each device keeps its order.
    q = AwdlUniQueue{};
    for (uint32_t i = 0u; i < 4u; ++i) assert(q.add(i < 2u ? kPhaseA : kPhaseB, &buf[i], 100u, 10u));
    assert(q.pick(10u, none) == -1 && q.inFlight == 0u);
    int i = q.pick(10u, onlyB);
    assert(i >= 0 && q.entries[i].frame == &buf[2]); q.sent(i, 1u, 10u);
    i = q.pick(10u, onlyB);
    assert(i >= 0 && q.entries[i].frame == &buf[3]); q.sent(i, 2u, 10u);
    assert(q.pick(10u, onlyB) == -1);
    i = q.pick(10u, all);
    assert(i >= 0 && q.entries[i].frame == &buf[0]);
    q.unpick(i); // not handed over: same place, no try used
    assert(send(10u, 3u) == i && q.entries[i].sends == 1u);
    // A frame that arrived is released once and never sent again.
    assert(q.complete(1u, true, 12u) == &buf[2] && q.complete(1u, true, 12u) == nullptr && q.complete(1u, false, 12u) == nullptr);
    assert(q.stats.delivered == 1u && q.stats.retries == 0u && drain() == 3u);

    // A failed frame goes out again before the later ones, after a pause, and alone until one arrives.
    q = AwdlUniQueue{};
    for (uint32_t k = 0u; k < 4u; ++k) assert(q.add(kPhaseA, &buf[k], 100u, 0u));
    assert(send(0u, 10u) >= 0 && send(0u, 11u) >= 0);
    assert(q.complete(10u, false, 5u) == nullptr && q.complete(11u, false, 6u) == nullptr && q.stats.retries == 2u);
    assert(q.pick(5u + kAwdlUniHoldMs - 1u, all) == -1);
    i = send(5u + kAwdlUniHoldMs, 12u); // the second failure of the same burst does not lengthen the pause
    assert(i >= 0 && q.entries[i].frame == &buf[0] && q.pick(30u, all) == -1);
    assert(q.complete(12u, true, 30u) == &buf[0]);
    for (uint32_t k = 1u; k < 4u; ++k) {
        i = send(30u, 20u + k);
        assert(i >= 0 && q.entries[i].frame == &buf[k]);
    }
    assert(drain() == 3u);

    // While every try fails only the first frame uses up its tries: one send and three retries.
    q = AwdlUniQueue{};
    assert(q.add(kPhaseA, &buf[0], 100u, 0u) && q.add(kPhaseA, &buf[1], 100u, 0u));
    uint32_t sends = 0u;
    uint8_t *freed = nullptr;
    uint64_t t = 0u;
    for (; !freed && t < kAwdlUniDeadlineMs; ++t) {
        const int k = q.pick(t, all);
        if (k < 0) continue;
        if (sends == 0u) assert(q.entries[k].frame == &buf[0]);
        q.sent(k, 100u + sends++, t);
        freed = q.complete(99u + sends, false, t);
    }
    assert(freed == &buf[0] && sends == kAwdlUniRetries + 1u && q.stats.dropRetries == 1u && q.stats.retries == kAwdlUniRetries);
    assert(t > 100u && q.count == 1u && q.entries[1].sends == 0u);
    drain();

    // Deadline for a frame that waits, for one that fails late, and for one without a report.
    q = AwdlUniQueue{};
    assert(q.add(kPhaseA, &buf[0], 100u, 0u) && q.add(kPhaseB, &buf[1], 100u, 0u) && q.add(kPhaseB, &buf[2], 100u, 0u));
    i = q.pick(900u, onlyB); q.sent(i, 1u, 900u);
    i = q.pick(900u, onlyB); q.sent(i, 2u, 900u);
    assert(q.expire(kAwdlUniDeadlineMs - 1u) == nullptr);
    assert(q.expire(kAwdlUniDeadlineMs) == &buf[0] && q.expire(kAwdlUniDeadlineMs) == nullptr);
    assert(q.complete(1u, false, 1100u) == &buf[1] && q.stats.dropTimeout == 2u && q.stats.retries == 0u);
    assert(q.expire(900u + kAwdlUniReportMs) == &buf[2] && q.stats.noReport == 1u);
    assert(q.count == 0u && q.inFlight == 0u && q.complete(2u, true, 3000u) == nullptr);

    // Limits: 6 frames in the air for one device, 8 in all; 64 in the queue for one device, 256 in all.
    q = AwdlUniQueue{};
    uint8_t dst[6] = { 0x12, 0x00, 0x00, 0x00, 0x00, 0x00 };
    for (uint32_t k = 0u; k < kAwdlUniCap; ++k) {
        dst[5] = static_cast<uint8_t>(0x0au + k / kAwdlUniFlowCap);
        assert(q.add(dst, &buf[k], 100u, 0u));
        if (k == kAwdlUniFlowCap - 1u) assert(!q.add(dst, &buf[kAwdlUniCap], 100u, 0u) && q.stats.dropFull == 1u);
    }
    dst[5] = 0x20u;
    assert(!q.add(dst, &buf[kAwdlUniCap], 100u, 0u) && q.stats.dropFull == 2u);
    uint32_t nA = 0u, nB = 0u;
    for (uint32_t d = 0u; (i = send(1u, d)) >= 0; ++d) (q.entries[i].flow == 0u ? nA : nB)++;
    assert(nA == kAwdlUniFlowFlight && nA + nB == kAwdlUniInFlight && q.inFlight == kAwdlUniInFlight);
    uint32_t gone = 0u;
    while (q.abandonSent()) ++gone;
    assert(gone == kAwdlUniInFlight && q.inFlight == 0u && q.count == kAwdlUniCap - gone);
    // Cleared between pick() and sent(): the late calls change nothing.
    i = q.pick(1u, all);
    assert(i >= 0 && drain() == kAwdlUniCap - gone);
    q.sent(i, 5u, 1u); q.unpick(i);
    assert(q.finish(i) == nullptr && q.count == 0u && q.inFlight == 0u);
}

// A frame whose report does not come gives up its place in the air, but stays known until the DMA slot is reused.
void test_unicast_queue_lost_report() {
    static uint8_t buf[200];
    static AwdlUniQueue q;
    const auto all = [](const uint8_t *) { return true; };
    q = AwdlUniQueue{};
    uint32_t next = 0u, desc = 0u, ok = 0u;
    for (uint64_t t = 0u; t < 6000u; ++t) {
        while (q.expire(t)) {}
        if (t % 20u == 0u && next < 200u) assert(q.add(kPhaseA, &buf[next++], 100u, t));
        const int i = q.pick(t, all);
        if (i < 0) continue;
        q.sent(i, ++desc, t);
        if (desc == 1u) assert(q.complete(desc, false, t) == nullptr); // one failure, so the next frame goes alone,
        else if (desc != 2u && q.complete(desc, true, t)) ++ok;        // and its report is lost
    }
    assert(ok == 199u && q.stats.noReport == 1u && q.stats.dropTimeout == 0u && q.count == 0u && q.inFlight == 0u && q.silent == 0u);

    // A late report still counts, once: success frees the frame, failure sends it again.
    q = AwdlUniQueue{};
    assert(q.add(kPhaseA, &buf[0], 100u, 0u) && q.add(kPhaseA, &buf[1], 100u, 0u));
    int i = q.pick(0u, all); q.sent(i, 1u, 0u);
    i = q.pick(0u, all); q.sent(i, 2u, 0u);
    assert(q.pick(kAwdlUniSilentMs - 1u, all) == -1 && q.inFlight == 2u && q.silent == 0u);
    assert(q.pick(kAwdlUniSilentMs, all) == -1 && q.inFlight == 0u && q.silent == 2u);
    assert(q.complete(1u, true, 400u) == &buf[0] && q.silent == 1u && q.inFlight == 0u);
    assert(q.complete(2u, false, 400u) == nullptr && q.silent == 0u && q.stats.retries == 1u);
    i = q.pick(500u, all);
    assert(i >= 0 && q.entries[i].frame == &buf[1]);
    q.sent(i, 3u, 500u);
    assert(q.pick(900u, all) == -1 && q.silent == 1u && q.abandonSent() == &buf[1] && q.silent == 0u && q.count == 0u);

    // Without any report the queue leaves DMA slots for group frames.
    q = AwdlUniQueue{};
    uint32_t out = 0u;
    for (uint64_t t = 0u; t < 1900u; ++t) {
        (void)q.add((t & 1u) ? kPhaseA : kPhaseB, &buf[0], 100u, t);
        i = q.pick(t, all);
        if (i >= 0) { q.sent(i, 1000u + out, t); ++out; }
    }
    assert(out == kAwdlUniMaxUnreported);
    while (q.takeAny()) {}
    assert(q.count == 0u && q.inFlight == 0u && q.silent == 0u);
}

// Frames with the source address the interface had before go away; the others keep their order.
void test_unicast_queue_address_change() {
    static AwdlUniQueue q;
    static uint8_t raw[4][128];
    q = AwdlUniQueue{};
    const uint8_t oldMac[6] = { 2, 0, 0, 0, 0, 1 }, newMac[6] = { 2, 0, 0, 0, 0, 2 };
    for (uint32_t k = 0u; k < 4u; ++k) {
        uint8_t eth[60] = {};
        memcpy(eth, kPhaseA, 6u);
        memcpy(eth + 6u, k < 2u ? oldMac : newMac, 6u);
        eth[12] = 0x86u; eth[13] = 0xddu;
        const uint32_t n = encapEthToAwdlRaw80211(eth, sizeof(eth), kAwdlBssid, 0u, 0u, raw[k], sizeof(raw[k]));
        assert(n > 0u && q.add(kPhaseA, raw[k], static_cast<uint16_t>(n), 0u));
    }
    uint32_t gone = 0u;
    while (uint8_t *p = q.takeOtherSource(newMac)) { assert(p == raw[gone]); ++gone; }
    assert(gone == 2u && q.count == 2u);
    const int i = q.pick(1u, [](const uint8_t *) { return true; });
    assert(i >= 0 && q.entries[i].frame == raw[2]);
    while (q.takeAny()) {}
}

// A jump of the TSF makes every phase void; the drift between two reports does not.
void test_phase_after_tsf_jump() {
    constexpr uint64_t kT0 = 1000000000ULL, kFrq = 19200000ULL;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    st.calibrateClock(kT0, kFrq, kFrq);
    assert(rxSync(st, kPhaseA, kHalfSeq, 500u, 64u * 5u, 64u, kT0) != nullptr);
    AwdlPeerEntry *a = st.findPeer(kPhaseA);
    st.calibrateClock(kT0 + 2000000u + 300u, 3u * kFrq, kFrq);
    assert(a->hasPhase && st.hasMasterSyncPhase && st.clock.nowTsfUs(3u * kFrq) == kT0 + 2000300u);
    assert(!st.isPeerOnChanNow(kPhaseA, kT0 + 5000u, 149u));
    st.calibrateClock(50000u, 5u * kFrq, kFrq);
    assert(!a->hasPhase && !st.hasMasterSyncPhase && st.isPeerOnChanNow(kPhaseA, 55000u, 149u));
    assert(rxSync(st, kPhaseA, kHalfSeq, 500u, 64u * 5u, 64u, 60000u) != nullptr);
    assert(a->hasPhase && !st.isPeerOnChanNow(kPhaseA, 65000u, 149u));
}

// The driver's side of awdlUniPump(): a firmware that sends one frame at a time, in order. `awayMs` of every 200 ms the
// tablet is on the station's channel.
struct FakeRadio {
    const AwdlEngineState *st = nullptr;
    const uint8_t *dst = nullptr;
    uint32_t frameUs = 2283u; // full frame at 6 Mbit/s
    uint32_t awayMs = 0u;
    uint64_t us = 0u;
    uint64_t freeAtUs = 0u;
    bool     locked = false;
    bool     roomy = true;
    bool     sendOk = true;
    uint32_t lossOf4 = 0u; // of 4 frames at a chosen rate, how many are not heard
    uint32_t desc = 0u, sends = 0u, ring = 0u, freed = 0u, lastRate = 99u;
    uint8_t  lastByte = 0u;
    struct Air { uint32_t desc; uint64_t endUs; bool ok; };
    Air      air[kAwdlUniMaxUnreported] = {};
    uint32_t airN = 0u;

    void lock() { assert(!locked); locked = true; }
    void unlock() { assert(locked); locked = false; }
    uint64_t nowMs() { return us / 1000u; }
    uint64_t nowUs() { return us + 1u; } // 0 means "not waiting" to AwdlUniMeter
    uint64_t tsfUs() { assert(!locked); return 1000000000ULL + us; }
    bool room() { assert(!locked); return roomy; }
    void free(uint8_t *) { assert(!locked); ++freed; }
    bool sendRing(const uint8_t *f, uint32_t) { assert(!locked); ++ring; lastByte = f[0]; return sendOk; }
    bool hears(uint64_t t) const {
        return st->isPeerOnChanNow(dst, 1000000000ULL + t, 149u, 0u) && (t / 1000u) % 200u >= awayMs;
    }
    bool sendOffchan(const uint8_t *f, uint32_t, uint32_t mbps, uint32_t *descId) {
        assert(!locked);
        if (!sendOk) return false;
        const uint64_t start = freeAtUs > us ? freeAtUs : us;
        freeAtUs = start + frameUs;
        const bool ok = hears(start) && hears(freeAtUs - 1u) && !(mbps != 0u && lossOf4 != 0u && desc % 4u < lossOf4);
        if (!ok) freeAtUs += 10u * frameUs; // the firmware's own tries before it reports a failure
        assert(airN < kAwdlUniMaxUnreported);
        *descId = ++desc;
        air[airN++] = Air{ desc, freeAtUs, ok };
        lastRate = mbps; lastByte = f[0]; ++sends;
        return true;
    }
    void report(AwdlUniQueue &q) {
        while (airN && air[0].endUs <= us) {
            if (q.report(air[0].desc, air[0].ok, *st, nowMs(), nowUs(), tsfUs())) ++freed;
            for (uint32_t k = 1u; k < airN; ++k) air[k - 1u] = air[k];
            --airN;
        }
    }
};

void test_unicast_pump() {
    static uint8_t buf[8][4];
    static uint8_t scratch[1600];
    static AwdlUniQueue q;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kHalfSeq, 500u, 64u * 5u, 64u, 1000000000ULL) != nullptr); // on 149 from 524 to 1048 ms
    const auto fresh = [&]() {
        q = AwdlUniQueue{};
        for (uint8_t k = 0u; k < 8u; ++k) { buf[k][0] = k; assert(q.add(kPhaseA, buf[k], 4u, 0u)); }
        FakeRadio r{};
        r.st = &st; r.dst = kPhaseA;
        return r;
    };

    // Nothing goes out while the device is away or the firmware is full; then 6 frames, in order, at the chosen rate.
    FakeRadio r = fresh();
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.sends == 0u);
    r.us = 600000u; r.roomy = false;
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.sends == 0u);
    r.roomy = true;
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.sends == kAwdlUniFlowFlight && r.lastByte == 5u && r.lastRate == 24u && q.inFlight == kAwdlUniFlowFlight);

    // A second try uses the firmware's rate.
    assert(q.complete(1u, false, 600u) == nullptr);
    for (uint32_t d = 2u; d <= 6u; ++d) assert(q.complete(d, true, 601u) != nullptr);
    r.us = 650000u; r.airN = 0u;
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.sends == kAwdlUniFlowFlight + 3u && r.lastByte == 7u && r.lastRate == 24u);
    r = fresh();
    q.entries[0].sends = 1u; q.flows[0].failStreak = 1u;
    r.us = 600000u;
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.sends == 1u && r.lastByte == 0u && r.lastRate == 0u);

    // Fewer frames go out just before the device leaves, and none that would still be waiting when it does.
    r = fresh();
    r.us = 1048576u - 9u * 1024u;
    awdlUniPump(q, st, 149u, 0u, true, false, scratch, r);
    assert(r.sends == 2u);

    // A failed hand-over keeps the frame, its place and its tries.
    r = fresh();
    r.us = 600000u; r.sendOk = false;
    awdlUniPump(q, st, 149u, 0u, true, false, scratch, r);
    assert(r.sends == 0u && q.count == 8u && q.inFlight == 0u && q.entries[0].sends == 0u);

    // On the same channel the frames take the ring, are freed at once, and wait for the device too.
    r = fresh();
    assert(q.waiting(kPhaseA) && !q.waiting(kPhaseB));
    awdlUniPump(q, st, 149u, 0u, false, false, scratch, r);
    assert(r.ring == 0u && q.waiting(kPhaseA));
    r.us = 600000u;
    awdlUniPump(q, st, 149u, 0u, false, false, scratch, r);
    assert(r.ring == 8u && r.freed == 8u && r.sends == 0u && q.count == 0u && !q.waiting(kPhaseA));

    // `blind` does not look at the channel.
    r = fresh();
    awdlUniPump(q, st, 149u, 0u, true, true, scratch, r);
    assert(r.sends == kAwdlUniFlowFlight);
    while (q.takeAny()) {}
}

// Values the serial console can change, and what each does.
void test_unicast_tune() {
    AwdlUniTune t{};
    const AwdlUniTune d{};
    assert(d.flow == 6u && d.total == 8u && d.holdMs == 20u && d.holdMaxMs == 160u && d.tailTu == 3u && d.headTu == 2u);
    assert(!t.set("flow", 0u) && !t.set("flow", kAwdlUniMaxUnreported + 1u) && !t.set("total", 0u) && !t.set("total", 25u));
    assert(!t.set("hold", 501u) && !t.set("holdmax", 501u) && !t.set("tail", 33u) && !t.set("head", 33u));
    assert(!t.set("period", 9u) && !t.set("period", 2001u) && !t.set("", 1u) && !t.set("flo", 1u) && !t.set("flows", 1u));
    assert(memcmp(&t, &d, sizeof(t)) == 0);
    assert(t.set("flow", 24u) && t.set("total", 23u) && t.set("hold", 0u) && t.set("holdmax", 500u) && t.set("tail", 32u) &&
           t.set("head", 1u) && t.set("period", 200u));
    assert(t.flow == 24u && t.total == 23u && t.holdMs == 0u && t.holdMaxMs == 500u && t.tailTu == 32u && t.headTu == 1u &&
           t.periodTu == 200u);

    static uint8_t buf[40][4];
    static uint8_t scratch[1600];
    static AwdlUniQueue q;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kHalfSeq, 500u, 64u * 5u, 64u, 1000000000ULL) != nullptr); // on 149 from 524 to 1048 ms
    const auto sends = [&](const AwdlUniTune &tune, uint64_t us) {
        q = AwdlUniQueue{};
        q.tune = tune;
        for (auto &b : buf) assert(q.add(kPhaseA, b, 4u, us / 1000u));
        FakeRadio r{};
        r.st = &st; r.dst = kPhaseA; r.us = us;
        awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
        return r.sends;
    };
    AwdlUniTune a{};
    a.flow = 16u; a.total = 18u;
    assert(sends(a, 600000u) == 16u);
    a.flow = 24u;
    assert(sends(a, 600000u) == 18u);
    a.total = 24u;
    assert(sends(a, 600000u) == 24u); // the DMA slots of group frames stay free
    AwdlUniTune b{};
    const uint64_t edge = 1048576u - 6u * 1024u;
    b.tailTu = 0u;
    assert(sends(d, edge) < sends(b, edge));
    b = d; b.tailTu = 32u;
    assert(sends(b, edge) == 0u && sends(b, 600000u) == 6u);
    assert(sends(d, 524288u + 1500u) == 0u);
    b = d; b.headTu = 0u;
    assert(sends(b, 524288u + 1500u) == 6u);

    // The pause after the n-th failure in a row: 5, 10, 20, then 30 ms.
    const auto all = [](const uint8_t *) { return true; };
    q = AwdlUniQueue{};
    assert(q.tune.set("hold", 5u) && q.tune.set("holdmax", 30u) && q.add(kPhaseA, buf[0], 4u, 0u));
    uint64_t now = 1u;
    const uint32_t kPause[4] = { 5u, 10u, 20u, 30u };
    for (uint32_t n = 0u; n < 4u; ++n) {
        const int i = q.pick(now, all);
        assert(i >= 0);
        q.entries[i].sends = 0u; // tries do not matter here
        q.sent(i, n + 1u, now);
        assert(q.complete(n + 1u, false, now) == nullptr);
        assert(q.pick(now + kPause[n] - 1u, all) == -1 && q.blocked == kAwdlUniHeld);
        now += kPause[n];
    }
    assert(q.pick(now, all) >= 0);
}

// A device that often misses the chosen rate gets the firmware's 6 Mbit/s for a while.
void test_unicast_rate_fallback() {
    AwdlUniRate a{};
    const auto feed = [&](uint32_t fails, uint32_t oks, uint64_t ms, uint32_t limit = kAwdlUniRateFails) {
        bool hit = false;
        for (uint32_t i = 0u; i < oks; ++i) hit = a.report(true, ms, limit) || hit;
        for (uint32_t i = 0u; i < fails; ++i) hit = a.report(false, ms, limit) || hit;
        return hit;
    };
    // One failure below the limit changes nothing, and the next window starts from zero.
    for (uint32_t n = 0u; n < 5u; ++n) assert(!feed(kAwdlUniRateFails - 1u, kAwdlUniRateWindow + 1u - kAwdlUniRateFails, 10u));
    assert(!a.slow(10u) && a.tries == 0u);
    // At the limit: 2 s, then 4, 8, 16 and 16 s while the rate keeps failing.
    uint64_t t = 10u;
    const uint32_t kSlow[5] = { 2000u, 4000u, 8000u, 16000u, 16000u };
    for (uint32_t s : kSlow) {
        assert(feed(kAwdlUniRateFails, 0u, t) && a.slow(t + s - 1u) && !a.slow(t + s));
        assert(!feed(64u, 0u, t + 1u) && a.tries == 0u);   // frames from before the change do not count
        t += s;
    }
    assert(!feed(0u, kAwdlUniRateWindow, t) && feed(kAwdlUniRateFails, 0u, t) && a.slow(t + 1999u) && !a.slow(t + 2000u));
    a = AwdlUniRate{};
    assert(!feed(200u, 0u, 1u, 0u) && !a.slow(1u));        // 0 turns it off
    assert(feed(1u, 0u, 1u, 1u));

    AwdlUniTune tune{};
    assert(tune.rateFails == 24u && tune.set("slow", 0u) && tune.rateFails == 0u && tune.set("slow", 64u) && !tune.set("slow", 65u));

    // In the queue: per device, for first tries only, and not for frames that went out at 6 Mbit/s anyway.
    static uint8_t frame[4];
    static uint8_t scratch[1600];
    static AwdlUniQueue q;
    const auto all = [](const uint8_t *) { return true; };
    const auto failures = [&](bool rated) {
        q = AwdlUniQueue{};
        for (uint32_t n = 1u; n <= kAwdlUniRateFails; ++n) {
            assert(q.add(kPhaseA, frame, 4u, 0u));
            const int i = q.pick(1u, all);
            assert(i >= 0);
            q.sent(i, n, 1u, 1u, rated);
            (void)q.complete(n, false, 1u);
            while (q.takeAny()) {}
            q.flows[0].holdUntilMs = 0u;
        }
        return q.stats.slowed;
    };
    assert(failures(false) == 0u && q.firstRate(kPhaseA, 24u, 2u) == 24u);
    assert(failures(true) == 1u && q.firstRate(kPhaseA, 24u, 2u) == 0u && q.firstRate(kPhaseB, 24u, 2u) == 24u);
    assert(q.firstRate(kPhaseA, 24u, 1u + kAwdlUniSlowMs) == 24u);

    // The pump sends at that rate, and stops earlier before the device leaves, since each frame takes longer.
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kHalfSeq, 500u, 64u * 5u, 64u, 1000000000ULL) != nullptr); // on 149 from 524 to 1048 ms
    const auto pump = [&](bool slow, uint64_t us, uint32_t *rate) {
        q = AwdlUniQueue{};
        for (uint32_t k = 0u; k < 8u; ++k) assert(q.add(kPhaseA, frame, 4u, us / 1000u));
        if (slow) q.flows[0].rate.slowUntilMs = 5000u;
        FakeRadio r{};
        r.st = &st; r.dst = kPhaseA; r.us = us;
        awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
        *rate = r.lastRate;
        for (const auto &e : q.entries) assert(e.state != AwdlUniQueue::kSent || e.rated == !slow);
        return r.sends;
    };
    uint32_t rate = 99u;
    assert(pump(false, 600000u, &rate) == kAwdlUniFlowFlight && rate == 24u);
    assert(pump(true, 600000u, &rate) == kAwdlUniFlowFlight && rate == 0u);
    assert(pump(false, 1048576u - 9u * 1024u, &rate) == kAwdlUniFlowFlight && pump(true, 1048576u - 9u * 1024u, &rate) == 2u);

    // Three of four frames at 24 Mbit/s are lost: with the fallback more arrive than without it, and close to a fixed 6 Mbit/s.
    const auto delivered = [&](uint32_t mbps, uint32_t loss, uint32_t limit) {
        q = AwdlUniQueue{};
        q.tune.rateFails = limit;
        FakeRadio r{};
        r.st = &st; r.dst = kPhaseA; r.lossOf4 = loss;
        for (uint32_t ms = 0u; ms < 30000u; ++ms) {
            r.us = ms * 1000ULL;
            while (q.expire(ms)) {}
            r.report(q);
            while (q.add(kPhaseA, frame, 4u, ms)) {}
            awdlUniPump(q, st, 149u, mbps, true, false, scratch, r);
        }
        return q.stats.delivered;
    };
    const uint32_t fixed6 = delivered(0u, 3u, 0u), stuck = delivered(24u, 3u, 0u), adapted = delivered(24u, 3u, kAwdlUniRateFails);
    assert(adapted > stuck * 3u / 2u && adapted > fixed6 * 85u / 100u);
    assert(delivered(24u, 0u, kAwdlUniRateFails) == delivered(24u, 0u, 0u) && q.stats.slowed == 0u);
}

void test_unicast_meter() {
    typedef AwdlUniMeter M;
    assert(M::bucket(0u, 2000u) == 0u && M::bucket(1999u, 2000u) == 0u && M::bucket(2000u, 2000u) == 1u);
    assert(M::bucket(127999u, 2000u) == 6u && M::bucket(128000u, 2000u) == 7u && M::bucket(~0ull, 1000u) == 7u);

    static uint8_t buf[12][4];
    static uint8_t scratch[1600];
    static AwdlUniQueue q;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kHalfSeq, 500u, 64u * 5u, 64u, 1000000000ULL) != nullptr); // on 149 from 524 to 1048 ms
    assert(st.slotOf(kPhaseA, 1000000000ULL + 600000u) >= 8 && st.slotOf(kPhaseB, 1000000000ULL) == -1);
    q = AwdlUniQueue{};
    for (auto &b : buf) assert(q.add(kPhaseA, b, 4u, 0u));
    FakeRadio r{};
    r.st = &st; r.dst = kPhaseA;
    const auto pumpAt = [&](uint64_t us) { r.us = us; awdlUniPump(q, st, 149u, 24u, true, false, scratch, r); };
    const auto held = [&](AwdlUniWait k) { return q.meter.waitUs[k]; };

    // Each reason gets the time until the next round.
    pumpAt(500000u);                                       // away
    pumpAt(525000u);                                       // just arrived
    assert(held(kAwdlUniAway) == 25000u && q.meter.waitKind == kAwdlUniMargin);
    r.roomy = false;
    pumpAt(527000u);
    assert(held(kAwdlUniMargin) == 2000u && r.sends == 0u);
    r.roomy = true;
    pumpAt(530000u);                                       // 6 frames go out
    assert(held(kAwdlUniNoRoom) == 3000u && r.sends == 6u && q.meter.waitKind == kAwdlUniFlowFull);
    pumpAt(531000u);
    assert(held(kAwdlUniFlowFull) == 1000u);

    // No room does not hold anything back while the device takes no more, is away, or nothing waits.
    r.roomy = false;
    pumpAt(531000u);
    assert(q.meter.waitKind == kAwdlUniFlowFull);
    {
        static AwdlUniQueue o;
        o = AwdlUniQueue{};
        FakeRadio n{};
        n.st = &st; n.dst = kPhaseA; n.roomy = false; n.us = 500000u;
        awdlUniPump(o, st, 149u, 24u, true, false, scratch, n);
        assert(o.meter.waitKind == kAwdlUniIdle);
        assert(o.add(kPhaseA, buf[0], 4u, 500u));
        awdlUniPump(o, st, 149u, 24u, true, false, scratch, n);
        assert(o.meter.waitKind == kAwdlUniAway);
        n.us = 600000u;
        awdlUniPump(o, st, 149u, 24u, true, false, scratch, n);
        assert(o.meter.waitKind == kAwdlUniNoRoom && o.inFlight == 0u && o.waiting(kPhaseA) && n.sends == 0u);
    }
    r.roomy = true;

    // Reports: 1 ms, then 3 ms later one more, then a failure 40 ms after the hand-over.
    const auto report = [&](uint32_t desc, bool ok, uint64_t us) {
        r.us = us;
        (void)q.report(desc, ok, st, r.nowMs(), r.nowUs(), r.tsfUs());
    };
    report(1u, true, 531000u);
    assert(q.meter.okDelay[0] == 1u && q.meter.gap[0] + q.meter.gap[1] + q.meter.gap[2] == 0u);
    report(2u, true, 534000u);
    assert(q.meter.okDelay[2] == 1u && q.meter.gap[2] == 1u);
    report(3u, false, 570000u);
    assert(q.meter.failDelay[5] == 1u && q.meter.gap[6] == 1u && q.meter.okDelay[5] == 0u);
    report(99u, false, 570000u);                           // not known
    assert(q.meter.failDelay[5] == 1u);
    const int slot = st.slotOf(kPhaseA, 1000000000ULL + 570000u);
    const uint32_t phase = static_cast<uint32_t>((1000570000ULL % 102400u) * 16u / 102400u);
    assert(slot >= 0 && q.meter.failSlot[slot] == 1u && q.meter.failPhase[phase] == 1u);
    uint32_t okN = 0u;
    for (uint32_t i = 0u; i < 16u; ++i) okN += q.meter.okSlot[i] + q.meter.okPhase[i];
    assert(okN == 4u);

    pumpAt(571000u);
    assert(q.meter.waitKind == kAwdlUniHeld);
    for (uint32_t d = 4u; d <= 6u; ++d) report(d, false, 572000u);
    pumpAt(600000u);                                       // one frame on trial
    assert(held(kAwdlUniHeld) == 29000u && r.sends == 7u && q.meter.waitKind == kAwdlUniProbe);
    report(7u, true, 605000u);
    assert(q.meter.lastReportUs == 0u);                    // nothing left in the air: the next gap would not mean anything
    pumpAt(605000u);
    assert(held(kAwdlUniProbe) == 5000u && r.sends == 13u && q.meter.waitKind == kAwdlUniFlowFull);
    while (q.takeAny()) {}
    pumpAt(606000u);
    pumpAt(706000u);
    assert(q.meter.waitKind == kAwdlUniIdle && held(kAwdlUniIdle) == 100000u);

    // With several devices the reason is that of the oldest waiting frame, whatever place its device has in the table.
    const auto none = [](const uint8_t *) { return false; };
    for (uint32_t oldFirst = 0u; oldFirst < 2u; ++oldFirst) {
        q = AwdlUniQueue{};
        const uint8_t *held1 = oldFirst ? kPhaseA : kPhaseB;
        assert(q.add(kPhaseA, buf[0], 4u, 0u) && q.add(kPhaseB, buf[1], 4u, 0u));
        if (!oldFirst) q.entries[0].order = 2u;            // the second device's frame is the older one
        for (auto &f : q.flows) if (memcmp(f.dst, held1, 6u) == 0) f.holdUntilMs = 100u;
        assert(q.pick(10u, none) == -1 && q.blocked == kAwdlUniHeld);
        assert(q.pick(100u, none) == -1 && q.blocked == kAwdlUniAway);
    }
    // Everything in the air at the common limit, although neither device is at its own.
    q = AwdlUniQueue{};
    q.tune.flow = 6u; q.tune.total = 4u;
    for (uint32_t k = 0u; k < 6u; ++k) assert(q.add(k & 1u ? kPhaseB : kPhaseA, buf[k], 4u, 0u));
    for (uint32_t k = 0u; k < 4u; ++k) q.sent(q.pick(1u, [](const uint8_t *) { return true; }), k + 1u, 1u);
    assert(q.inFlight == 4u && q.pick(1u, [](const uint8_t *) { return true; }) == -1 && q.blocked == kAwdlUniTotalFull);

    // The tablet's own absence shows in `phase`: with 25 of every 100 TU away, no report of a delivered frame falls there.
    q = AwdlUniQueue{};
    static uint8_t frame[4];
    uint32_t desc = 0u;
    for (uint64_t tsf = 0u; tsf < 60ull * 102400u; tsf += 1600u) {
        const uint64_t ms = tsf / 1000u;
        const bool here = tsf % 102400u >= 25600u;
        assert(q.add(kPhaseB, frame, 4u, ms));
        const int i = q.pick(ms, [](const uint8_t *) { return true; });
        if (i < 0) { while (q.takeAny()) {} continue; }
        q.sent(i, ++desc, ms, tsf + 1u);
        q.measure(desc, here, st, tsf + 2u, tsf);
        while (q.takeAny()) {}
        q.flows[0].failStreak = 0u;
    }
    for (uint32_t i = 0u; i < 16u; ++i) {
        assert((q.meter.okPhase[i] == 0u) == (i < 4u) && (q.meter.failPhase[i] == 0u) == (i >= 4u));
    }
}

// Records the commands: 'a' and 'A' turn adaptive scheduling off and on, 's' sets shares.
struct FakeQuotaIo {
    char     log[8] = {};
    uint32_t n = 0u, mhzA = 0u, percentA = 0u, mhzB = 0u;
    char     fail = 0; // this command cannot be sent
    bool put(char c) { assert(n < sizeof(log) - 1u); log[n++] = c; return c != fail; }
    bool adaptive(bool on) { return put(on ? 'A' : 'a'); }
    bool shares(uint32_t a, uint32_t p, uint32_t b) { mhzA = a; percentA = p; mhzB = b; return put('s'); }
};

void test_channel_quota() {
    AwdlQuota q{};
    FakeQuotaIo io{};
    // One round of the worker; the commands it sent.
    const auto round = [&](bool cross, uint32_t sta, uint32_t awdl, bool sending, uint64_t ms, char fail = 0) {
        io = FakeQuotaIo{};
        io.fail = fail;
        const auto step = q.next(cross, sta, awdl, sending, ms);
        const bool ok = q.apply(step, ms, io);
        assert(ok == (step == AwdlQuota::kKeep || fail == 0));
        return std::string(io.log);
    };
    assert(AwdlQuota::valid(0u) && AwdlQuota::valid(20u) && AwdlQuota::valid(80u));
    assert(!AwdlQuota::valid(19u) && !AwdlQuota::valid(81u) && !AwdlQuota::valid(100u));
    assert(round(true, 5200u, 5745u, true, 1000u) == "" && !q.active); // off by default
    q.percent = 65u;
    assert(round(true, 5200u, 5745u, false, 9000u) == "");  // nothing to send
    assert(round(false, 5745u, 5745u, true, 9000u) == "");  // one channel
    assert(round(true, 5200u, 5745u, true, 10000u) == "as"); // adaptive scheduling off first
    assert(io.mhzA == 5745u && io.percentA == 65u && io.mhzB == 5200u);
    assert(round(true, 5200u, 5745u, true, 10001u) == "");  // once
    q.percent = 80u;
    assert(round(true, 5200u, 5745u, true, 10002u) == "as" && io.percentA == 80u);
    assert(round(true, 5180u, 5745u, true, 10003u) == "as" && io.mhzB == 5180u);
    assert(round(true, 5180u, 5765u, true, 10003u) == "as" && io.mhzA == 5765u);
    assert(round(true, 5180u, 5745u, true, 10003u) == "as" && io.mhzA == 5745u);
    q.stale = true;
    assert(round(true, 5180u, 5745u, true, 10004u) == "as" && !q.stale);
    assert(round(true, 5180u, 5745u, false, 10004u + AwdlQuota::kIdleMs - 1u) == "");
    assert(round(true, 5180u, 5745u, false, 10004u + AwdlQuota::kIdleMs) == "sA" && !q.active);
    assert(io.mhzA == 5745u && io.percentA == 50u && io.mhzB == 5180u); // en0 keeps half if the firmware does not reset them
    assert(round(true, 5180u, 5745u, false, 20000u) == ""); // and back only once
    assert(round(true, 5180u, 5745u, true, 20001u) == "as");
    q.percent = 0u;
    assert(round(true, 5180u, 5745u, true, 20002u) == "sA");
    q.percent = 50u;
    assert(round(true, 5180u, 5745u, true, 20003u) == "as");
    assert(round(false, 0u, 0u, false, 20004u) == "sA");    // interface down

    // A command that could not be sent is sent again a little later, until it goes out.
    constexpr uint32_t kR = AwdlQuota::kRetryMs;
    assert(round(true, 5180u, 5745u, true, 30000u, 's') == "as" && q.active && q.stale);
    assert(round(true, 5180u, 5745u, true, 30000u + kR - 1u) == "");
    assert(round(true, 5180u, 5745u, true, 30000u + kR, 'a') == "a" && q.stale);
    assert(round(true, 5180u, 5745u, true, 30000u + 2u * kR) == "as" && !q.stale);
    assert(round(true, 5180u, 5745u, true, 30001u + 2u * kR) == "");
    assert(round(false, 0u, 0u, false, 31000u, 'A') == "sA" && q.active);
    assert(round(false, 0u, 0u, false, 31000u + kR - 1u) == "");
    assert(round(false, 0u, 0u, false, 31000u + kR, 's') == "sA" && q.active); // the more important one goes out anyway
    assert(round(false, 0u, 0u, false, 31000u + 2u * kR) == "sA" && !q.active);
    assert(round(false, 0u, 0u, false, 32000u) == "");
    // Shares that never got out are taken back too, since adaptive scheduling is already off then.
    assert(round(true, 5180u, 5745u, true, 40000u, 's') == "as");
    assert(round(false, 0u, 0u, false, 40000u + kR) == "sA" && !q.active && !q.stale);
}

// Channel sequences of a Mac on a router on channel 40, for 20 s each, at 6 Mbit/s and with the tablet away 0 or 15 % of
// the time. A ping every 50 ms loses nothing. A sender that keeps the queue full gets no frame dropped for its age, except
// with the third sequence, the one of an idle Mac: it leaves room for fewer than 64 frames per second.
void test_unicast_mac_schedules() {
    static const uint8_t kSeq[3][16] = {
        { 149, 149, 149, 149, 149, 149, 40, 40, 6, 149, 149, 149, 149, 149, 40, 40 },
        { 149, 149, 149, 0, 0, 0, 0, 0, 6, 149, 149, 0, 0, 0, 0, 0 },
        { 40, 0, 149, 0, 0, 0, 0, 0, 6, 0, 149, 0, 0, 0, 0, 0 },
    };
    static const uint32_t kMinFull[3] = { 4000u, 1800u, 700u }; // frames delivered in 20 s
    static uint8_t frame[4];
    static uint8_t scratch[1600];
    static AwdlUniQueue q;
    for (uint32_t s = 0u; s < 3u; ++s) {
        for (uint32_t awayMs = 0u; awayMs <= 30u; awayMs += 30u) {
            for (uint32_t full = 0u; full < 2u; ++full) {
                AwdlEngineState st{};
                st.init(kPhaseSelf, "CN", 60u);
                assert(rxSync(st, kPhaseA, kSeq[s], 500u, 64u * 5u, 64u, 1000000000ULL) != nullptr);
                q = AwdlUniQueue{};
                FakeRadio r{};
                r.st = &st; r.dst = kPhaseA; r.awayMs = awayMs;
                for (uint32_t ms = 0u; ms < 22000u; ++ms) {
                    r.us = ms * 1000ULL;
                    while (q.expire(ms)) ++r.freed;
                    r.report(q);
                    if (ms < 20000u) {
                        if (full) { while (q.add(kPhaseA, frame, 4u, ms)) {} }
                        else if (ms % 50u == 0u) assert(q.add(kPhaseA, frame, 4u, ms)); // the ping of the device test
                    }
                    awdlUniPump(q, st, 149u, 0u, true, false, scratch, r);
                }
                assert(q.count == 0u && q.inFlight == 0u && r.freed == q.stats.queued);
                assert(q.stats.dropRetries == 0u && q.stats.noReport == 0u && (awayMs == 0u) == (q.stats.retries == 0u));
                if (full) assert(q.stats.delivered >= kMinFull[s] && (s == 2u || q.stats.dropTimeout == 0u));
                else assert(q.stats.delivered == 400u);
            }
        }
    }
}

} // namespace

int main() {
    test_vdev_guard_and_mac_country();
    test_action_frame_roundtrip_and_apple_sample();
    test_raw80211_ethernet_roundtrip();
    test_tsf_clock_and_wrap();
    test_tsf_sample_time();
    test_election_and_lru_peer_table();
    test_iouc_ring_and_core_ioctls();
    test_sui_preservation_and_sync_phase_and_rssi_guard();
    test_continuity_service_allowlist_and_priority();
    test_hw_peer_slots();
    test_shared_80mhz_block();
    test_peer_phase();
    test_unicast_queue();
    test_unicast_queue_lost_report();
    test_unicast_queue_address_change();
    test_phase_after_tsf_jump();
    test_unicast_pump();
    test_unicast_tune();
    test_unicast_rate_fallback();
    test_unicast_meter();
    test_channel_quota();
    test_unicast_mac_schedules();
    std::printf("PASS: awdl_host_test (AP/RAW guard + PSF/MIF + SUI + 16TU Sync + RSSI guard + RAW802.11<->Eth + TSF + LRU + IOUC ring + Core IOCTL + Continuity priority ASan+UBSan) 100%% OK!\n");
    return 0;
}
