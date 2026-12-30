// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host C++ unit test suite for OPD2515 AWDL L2 protocol engine.
// Compiles directly against board/opd2515/package/Opd2515AwdlProto.h under ASan+UBSan.
#include "Opd2515AwdlProto.h"
#include "Opd2515WifiDpProto.h"
#include "Opd2515WifiAwdlCore.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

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
    // Tier 1 core AirDrop (incl. AirDropNW _asquic._udp) / AirPlay / Rapport pairing services
    assert(prio("_airdrop._tcp.local") == 1 && allowed("_airdrop._tcp.local") == 1);
    assert(prio("_asquic._udp.local") == 1 && allowed("_asquic._udp.local") == 1);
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
    // Non-Continuity LAN noise (and generic _quic) stays blocked on AWDL MIF frames
    assert(prio("_quic._udp.local") == 0 && allowed("_quic._udp.local") == 0);
    assert(prio("_http._tcp.local") == 0 && allowed("_http._tcp.local") == 0);
    assert(prio("_smb._tcp.local") == 0 && allowed("_smb._tcp.local") == 0);
    assert(prio("_printer._tcp.local") == 0 && allowed("_printer._tcp.local") == 0);

    // Verify Tier 1 (_airdrop & D2D-coded _asquic._udp PTR/SRV/TXT) is emitted ahead of Tier 2
    // (_companion-link) even when Tier 2 is queued first, with valid AWDL air compression & <= 1536B budget.
    struct sheng_awdl_ioctl_state st = {};
    auto push_raw_rr = [&](uint8_t rr, const char *name_wire, size_t nlen, const uint8_t *val_wire, size_t vlen) {
        // Exact IOCTL 120 0x02 TLV wire format parsed by sheng_awdl_svc_parse:
        // [type=0x02][tlv_len u16le][kl=nlen+2 u16le][name[nlen]][rr][0x01][vl u16le][frag=0 u16le][val[vl]]
        uint8_t rec[192] = {};
        const size_t kl = nlen + 2u;
        const size_t body = 2u + kl + 4u + vlen;
        assert(3u + body <= sizeof(rec));
        rec[0] = 0x02u;
        rec[1] = static_cast<uint8_t>(body & 0xffu);
        rec[2] = static_cast<uint8_t>(body >> 8);
        rec[3] = static_cast<uint8_t>(kl & 0xffu);
        rec[4] = static_cast<uint8_t>(kl >> 8);
        std::memcpy(rec + 5u, name_wire, nlen);
        rec[5u + nlen] = rr;
        rec[6u + nlen] = 0x01u;
        rec[7u + nlen] = static_cast<uint8_t>(vlen & 0xffu);
        rec[8u + nlen] = static_cast<uint8_t>(vlen >> 8);
        rec[9u + nlen] = 0u;
        rec[10u + nlen] = 0u;
        std::memcpy(rec + 11u + nlen, val_wire, vlen);
        sheng_awdl_service_tlvs_apply(&st, rec, 3u + body, 0);
    };
    auto push_raw_ptr = [&](const char *name_wire, size_t nlen, const char *val_wire, size_t vlen) {
        push_raw_rr(SHENG_AWDL_RR_PTR, name_wire, nlen, reinterpret_cast<const uint8_t *>(val_wire), vlen);
    };
    const char kCompName[] = "\x0f_companion-link\x04_tcp\x05local\x00";
    const char kCompVal[]  = "\x03opd\x0f_companion-link\x04_tcp\x05local\x00";
    const char kDropName[] = "\x08_airdrop\x04_tcp\x05local\x00";
    const char kDropVal[]  = "\x03opd\x08_airdrop\x04_tcp\x05local\x00";
    const char kHttpName[] = "\x05_http\x04_tcp\x05local\x00";
    const char kHttpVal[]  = "\x03opd\x05_http\x04_tcp\x05local\x00";
    // Real D2D-compressed _asquic._udp.local (0xc0 0x1c = _udp.local, 0xc0 0x11 = local)
    const char kAsquicPtrName[] = "\x07_asquic\xc0\x1c\x00";
    const char kAsquicPtrVal[]  = "\x04" "100d\x07_asquic\xc0\x1c\x00";
    const char kAsquicInstName[] = "\x04" "100d\x07_asquic\xc0\x1c\x00";
    // SRV rdata: priority=0, weight=0, port=59767 (0xe977 BE), target=\x03opd\xc0\x11\x00
    const uint8_t kAsquicSrvVal[] = { 0x00u, 0x00u, 0x00u, 0x00u, 0xe9u, 0x77u, 0x03u, 'o', 'p', 'd', 0xc0u, 0x11u, 0x00u };
    const uint8_t kAsquicTxtVal[] = { 0x00u };
    push_raw_ptr(kCompName, sizeof(kCompName) - 1u, kCompVal, sizeof(kCompVal) - 1u);
    push_raw_ptr(kHttpName, sizeof(kHttpName) - 1u, kHttpVal, sizeof(kHttpVal) - 1u);
    push_raw_ptr(kDropName, sizeof(kDropName) - 1u, kDropVal, sizeof(kDropVal) - 1u);
    push_raw_ptr(kAsquicPtrName, sizeof(kAsquicPtrName) - 1u, kAsquicPtrVal, sizeof(kAsquicPtrVal) - 1u);
    push_raw_rr(SHENG_AWDL_RR_SRV, kAsquicInstName, sizeof(kAsquicInstName) - 1u, kAsquicSrvVal, sizeof(kAsquicSrvVal));
    push_raw_rr(SHENG_AWDL_RR_TXT, kAsquicInstName, sizeof(kAsquicInstName) - 1u, kAsquicTxtVal, sizeof(kAsquicTxtVal));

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
    assert(cap.len > 0u && cap.len <= 1536u);
    // Verify emitted buffer ends on an exact whole-TLV boundary
    size_t walk = 0u;
    while (walk + 3u <= cap.len) {
        uint16_t tl = static_cast<uint16_t>(cap.buf[walk + 1u] | (static_cast<uint16_t>(cap.buf[walk + 2u]) << 8));
        assert(walk + 3u + tl <= cap.len);
        walk += 3u + tl;
    }
    assert(walk == cap.len);
    auto find_bytes = [&](const uint8_t *needle, size_t nlen) -> size_t {
        for (size_t i = 0u; i + nlen <= cap.len; ++i) {
            if (std::memcmp(cap.buf + i, needle, nlen) == 0) return i;
        }
        return static_cast<size_t>(-1);
    };
    // _airdrop._tcp.local -> 0xc0 0x07; _asquic._udp.local -> \x07_asquic\xc0\x0b; SRV target -> \x03opd\xc0\x0c
    const uint8_t kAirdropCompressed[2] = { 0xc0u, 0x07u };
    const uint8_t kAsquicCompressed[]   = { 0x07u, '_', 'a', 's', 'q', 'u', 'i', 'c', 0xc0u, 0x0bu };
    const uint8_t kAsquicSrvTarget[]    = { 0xe9u, 0x77u, 0x03u, 'o', 'p', 'd', 0xc0u, 0x0cu };
    const size_t pos_drop   = find_bytes(kAirdropCompressed, 2u);
    const size_t pos_asquic = find_bytes(kAsquicCompressed, sizeof(kAsquicCompressed));
    const size_t pos_srv    = find_bytes(kAsquicSrvTarget, sizeof(kAsquicSrvTarget));
    const size_t pos_comp   = find_bytes(reinterpret_cast<const uint8_t *>("companion-link"), 14u);
    const size_t pos_http   = find_bytes(reinterpret_cast<const uint8_t *>("_http"), 5u);
    assert(pos_drop != static_cast<size_t>(-1));
    assert(pos_asquic != static_cast<size_t>(-1));
    assert(pos_srv != static_cast<size_t>(-1));
    assert(pos_comp != static_cast<size_t>(-1));
    assert(pos_http == static_cast<size_t>(-1));
    assert(pos_drop < pos_comp);   // Tier 1 AirDrop strictly precedes Tier 2 companion-link
    assert(pos_asquic < pos_comp); // Tier 1 AirDropNW _asquic strictly precedes Tier 2 companion-link
}

// More service records than a MIF has room for: the list ends with a whole record inside the driver's buffer, and the frame
// goes out with those that fit.
void test_service_tlvs_too_long() {
    static struct sheng_awdl_ioctl_state st;
    st = {};
    for (uint8_t k = 0u; k < 24u; ++k) {
        uint8_t rec[128] = {};
        uint8_t *p = rec + 5u;
        const char *const labels[4] = { "_airdrop", "_tcp", "local", nullptr };
        for (uint32_t i = 0u; labels[i]; ++i) {
            const uint8_t n = static_cast<uint8_t>(std::strlen(labels[i]));
            *p++ = n;
            std::memcpy(p, labels[i], n);
            p += n;
        }
        *p++ = 0u;
        const size_t kl = static_cast<size_t>(p - (rec + 5u)) + 2u;
        *p++ = SHENG_AWDL_RR_PTR;
        *p++ = 1u;
        constexpr uint8_t kVal = 62u; // one label and its end
        *p++ = kVal; *p++ = 0u; *p++ = 0u; *p++ = 0u;
        *p++ = kVal - 2u;
        std::memset(p, 'a' + k, kVal - 2u);
        p += kVal - 1u;
        const size_t len = static_cast<size_t>(p - rec);
        rec[0] = 0x02u;
        rec[1] = static_cast<uint8_t>(len - 3u);
        rec[3] = static_cast<uint8_t>(kl);
        sheng_awdl_service_tlvs_apply(&st, rec, len, 0);
    }
    struct Capture { uint8_t buf[sizeof(st.service_tlvs_scratch)]; size_t len; } cap = {};
    struct sheng_awdl_ops ops = {};
    ops.ctx = &cap;
    ops.set_service_tlvs = [](void *c, const uint8_t *d, size_t n) -> int {
        auto *out = static_cast<Capture *>(c);
        std::memcpy(out->buf, d, n);
        out->len = n;
        return 0;
    };
    sheng_awdl_push_service_tlvs(&st, &ops);
    assert(cap.len > 1400u && cap.len <= 1536u);

    AwdlBuildActionParams p{};
    const uint8_t mac[6] = { 0x12, 0, 0, 0, 0, 1 };
    p.srcMac = mac;
    p.extraTlvs = cap.buf;
    p.extraTlvsLen = static_cast<uint32_t>(cap.len);
    static uint8_t frm[2048];
    const uint32_t all = buildAwdlActionFrame80211(frm, sizeof(frm), p);
    const uint32_t some = buildAwdlActionFrame80211(frm, 1200u, p);
    assert(all > 1536u && some > 1000u && some <= 1200u);
    for (const uint32_t len : { all, some }) {
        const uint32_t built = buildAwdlActionFrame80211(frm, len == all ? sizeof(frm) : 1200u, p);
        uint32_t pos = kAwdl80211MgmtHdr + kAwdlAfHdrLen;
        while (pos + 3u <= built) pos += 3u + rdLe16(frm + pos + 1u);
        assert(built == len && pos == built);
    }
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
    const auto tail = [](uint32_t ahead, uint32_t mbps) { return awdlUniTailTu((ahead + 1u) * awdlUniFrameUs(mbps, 1u), kAwdlUniTailTu); };
    assert(tail(0u, 0u) == 6u && tail(5u, 0u) == 17u && tail(5u, 24u) == 8u);
}

// On a shared channel a frame waits for the device by the device's own times, also when the tablet itself is the master and so
// has no phase of a master, and none goes out so late that those before it are still in the air when the device leaves.
void test_shared_channel_wait() {
    constexpr uint64_t kT0 = 1000000000ULL;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    const auto ticks = [](uint64_t us) { return (us - kT0) * 1000u; };
    assert(rxSync(st, kPhaseA, kHalfSeq, 10u, 64u * 5u, 64u, kT0) != nullptr); // slot 0 starts at kT0, on 149 from slot 8
    assert(st.isMaster && !st.hasMasterSyncPhase);
    const uint64_t on = kT0 + 8u * kAwdlSlotUs, off = kT0 + 16u * kAwdlSlotUs;
    const uint32_t tail = AwdlUniTune{}.sameTailTu;
    assert(st.mayRingNow(kPhaseA, 0u, 149u, tail)); // no clock yet: nothing is known
    st.calibrateClock(kT0, 0u, 1000000000ULL);
    st.findPeer(kPhaseA)->hasPhase = true;
    assert(!st.mayRingNow(kPhaseA, ticks(kT0 + 5000u), 149u, tail));
    assert(st.mayRingNow(kPhaseA, ticks(on + 5000u), 149u, tail));
    assert(st.mayRingNow(kPhaseA, ticks(on + kAwdlSlotUs - 1000u), 149u, tail)); // the next slot is on 149 too
    assert(st.mayRingNow(kPhaseA, ticks(off - 9u * kAwdlTuUs), 149u, tail));
    assert(!st.mayRingNow(kPhaseA, ticks(off - 8u * kAwdlTuUs), 149u, tail) && st.mayRingNow(kPhaseA, ticks(off - 8u * kAwdlTuUs), 149u, 3u));
    // A device without times of its own is not held back while there is no master either, nor is an unknown one.
    st.findPeer(kPhaseA)->hasPhase = false;
    assert(st.mayRingNow(kPhaseA, ticks(kT0 + 5000u), 149u, tail) && st.mayRingNow(kPhaseB, ticks(kT0 + 5000u), 149u, tail));
}

// On a shared channel a device that is away does not hold back the frames for another one, and each gets its own in order.
void test_shared_channel_devices() {
    constexpr uint64_t kT0 = 1000000000ULL;
    const uint8_t idleSeq[16] = { 40, 0, 149, 0, 0, 0, 0, 0, 6, 0, 149, 0, 0, 0, 0, 0 };
    uint8_t allSeq[16];
    memset(allSeq, 149, sizeof(allSeq));
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, allSeq, 10u, 64u * 5u, 64u, kT0) && rxSync(st, kPhaseB, idleSeq, 20u, 64u * 5u, 64u, kT0));
    st.calibrateClock(kT0, 0u, 1000000000ULL);
    static AwdlDeferList l;
    const uint32_t tail = AwdlUniTune{}.sameTailTu;
    uint64_t us = 5000u; // since kT0; both devices are in slot 0, where only A is on 149
    const auto ready = [&](const uint8_t *dst) { return st.mayRingNow(dst, us * 1000u, 149u, tail); };
    bool late = true;
    assert(!ready(kPhaseB) && ready(kPhaseA));

    // Two frames for B wait, and those for A pass them. Without a backlog of its own A does not enter the list at all.
    const int b0 = l.add(kPhaseB, us / 1000u);
    const int a0 = l.add(kPhaseA, us / 1000u), b1 = l.add(kPhaseB, us / 1000u), a1 = l.add(kPhaseA, us / 1000u);
    assert(b0 >= 0 && a0 >= 0 && b1 >= 0 && a1 >= 0 && l.waiting(kPhaseA) && l.waiting(kPhaseB));
    assert(l.take(us / 1000u, ready, &late) == a0 && !late && l.take(us / 1000u, ready, &late) == a1 && !late);
    assert(l.take(us / 1000u, ready, &late) == -1 && !l.waiting(kPhaseA) && l.waiting(kPhaseB) && l.count == 2u);
    // B gets its frames in its next slot on 149, in order.
    us = 2u * kAwdlSlotUs + 5000u;
    assert(ready(kPhaseB) && l.take(us / 1000u, ready, &late) == b0 && !late && l.take(us / 1000u, ready, &late) == b1 && !late);
    assert(l.count == 0u && !l.waiting(kPhaseB));

    // While the interface restarts nobody is ready and all wait; a frame newer than the caller's time is not late.
    const auto never = [](const uint8_t *) { return false; };
    l.clear();
    const int first = l.add(kPhaseA, 1000u), second = l.add(kPhaseA, 1100u);
    assert(l.take(999u, never, &late) == -1 && l.take(1000u + AwdlDeferList::kWaitMs - 1u, never, &late) == -1);
    assert(l.take(1000u + AwdlDeferList::kWaitMs, never, &late) == first && late);
    assert(l.take(1000u + AwdlDeferList::kWaitMs, never, &late) == -1 && l.take(1650u, ready, &late) == second && !late);
    // `txmode 4` waits for a whole channel sequence.
    assert(l.add(kPhaseA, 1000u) >= 0 && l.take(1000u + AwdlDeferList::kSequenceMs - 1u, never, &late, AwdlDeferList::kSequenceMs) == -1);
    assert(l.take(1000u + AwdlDeferList::kSequenceMs, never, &late, AwdlDeferList::kSequenceMs) >= 0 && late && l.count == 0u);
    static_assert(AwdlDeferList::kSequenceMs * 1000u > 16u * kAwdlSlotUs, "longer than the sequence");
    // The time wraps at 32 bits.
    assert(l.add(kPhaseA, 0xfffffff0ULL) >= 0 && l.take(0x100000100ULL, never, &late) == -1);
    assert(l.take(0xfffffff0ULL + AwdlDeferList::kWaitMs, never, &late) >= 0 && late && l.count == 0u);

    // A full list refuses, each buffer is in use once, and a mix of devices comes out in the order of each.
    static uint32_t tag[AwdlDeferList::kCap];
    static bool seen[AwdlDeferList::kCap];
    l.clear();
    for (uint32_t i = 0u; i < AwdlDeferList::kCap; ++i) {
        const int buf = l.add(i % 3u ? kPhaseA : kPhaseB, 1u);
        assert(buf >= 0 && !seen[buf]);
        seen[buf] = true;
        tag[buf] = i;
    }
    assert(l.add(kPhaseA, 1u) == -1 && l.count == AwdlDeferList::kCap);
    uint32_t n = 0u, lastA = 0u, lastB = 0u;
    const auto onlyA = [](const uint8_t *dst) { return memcmp(dst, kPhaseA, 6u) == 0; };
    for (int buf; (buf = l.take(1u, onlyA, &late)) >= 0; ++n) {
        assert(tag[buf] % 3u != 0u && tag[buf] > lastA);
        lastA = tag[buf];
    }
    assert(n == 170u && l.count == 86u && !l.waiting(kPhaseA));
    const int again = l.add(kPhaseA, 2u); // a buffer that became free
    assert(again >= 0 && tag[again] % 3u != 0u && l.take(2u, onlyA, &late) == again);
    n = 0u;
    for (int buf; (buf = l.take(1u, [](const uint8_t *) { return true; }, &late)) >= 0; ++n) {
        assert(tag[buf] % 3u == 0u && (n == 0u || tag[buf] > lastB));
        lastB = tag[buf];
    }
    assert(n == 86u && l.count == 0u);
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
void knowAway(AwdlUniQueue &q, uint32_t from, uint32_t len);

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
    uint32_t listenTu = 64u; // the device hears only the first TUs of a slot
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
    bool ringPeer(const uint8_t *) { return false; }
    bool sendRing(const uint8_t *f, uint32_t, uint32_t *) { assert(!locked); ++ring; lastByte = f[0]; return sendOk; }
    bool hears(uint64_t t) const {
        uint8_t slot = 0u;
        uint32_t left = 0u;
        if (listenTu < 64u && st->peerSlotNow(*st->findPeer(dst), 1000000000ULL + t, &slot, &left) && 64u - left >= listenTu) return false;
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
            uint8_t *out[kAwdlAmsduFrames] = {};
            freed += q.report(air[0].desc, air[0].ok, *st, nowMs(), nowUs(), tsfUs(), out);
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
        uint8_t *out[kAwdlAmsduFrames] = {};
        (void)q.report(desc, ok, st, r.nowMs(), r.nowUs(), r.tsfUs(), out);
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

// A device without a transfer is on the channel in 2 of 16 slots, and may listen only at the beginning of each. `tune cold` puts
// the frames there; without it they are lost although the device is known to be on the channel.
void test_cold_device() {
    static const uint8_t kSeq[16] = { 40, 0, 149, 0, 0, 0, 0, 0, 6, 0, 149, 0, 0, 0, 0, 0 };
    static uint8_t frame[4];
    static uint8_t scratch[1600];
    static AwdlUniQueue q;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kSeq, 500u, 64u * 5u, 64u, 1000000000ULL) != nullptr);
    assert(rxSync(st, kPhaseB, kHalfSeq, 400u, 64u * 5u, 64u, 1000000000ULL) != nullptr);
    assert(st.isSparse(kPhaseA, 149u) && !st.isSparse(kPhaseA, 44u) && !st.isSparse(kPhaseB, 149u) && !st.isSparse(kPhaseSelf, 149u));
    AwdlUniTune t{};
    assert(t.coldTu == 0u && t.set("cold", 24u) && t.coldTu == 24u && !t.set("cold", 65u));

    // `burst` frames each second for 40 s; the number that does not arrive and that of failed tries.
    struct Result { uint32_t lost, fails; };
    const auto run = [&](uint32_t coldTu, uint32_t listenTu, uint32_t awayMs, uint32_t burst) {
        q = AwdlUniQueue{};
        q.tune.coldTu = coldTu;
        q.autoOn = true;
        FakeRadio r{};
        r.st = &st; r.dst = kPhaseA; r.listenTu = listenTu; r.awayMs = awayMs;
        uint32_t fails = 0u;
        for (uint32_t ms = 0u; ms < 43000u; ++ms) {
            r.us = ms * 1000ULL;
            while (q.expire(ms)) ++r.freed;
            const uint32_t before = q.stats.retries + q.stats.dropRetries;
            r.report(q);
            fails += q.stats.retries + q.stats.dropRetries - before;
            for (uint32_t k = 0u; k < burst && ms < 40000u && ms % 1000u == 0u; ++k) (void)q.add(kPhaseA, frame, 4u, ms);
            awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
        }
        assert(q.count == 0u && r.freed == q.stats.queued && (coldTu == 0u || r.lastRate == 0u)); // 6 Mbit/s from the first try on
        return Result{ burst * 40u - q.stats.delivered, fails };
    };
    for (uint32_t awayMs : { 0u, 30u }) { // also with the tablet itself away for 30 of 200 ms
        const Result off = run(0u, 24u, awayMs, 12u), on = run(24u, 24u, awayMs, 12u);
        assert(off.lost > 0u && on.lost == 0u && on.fails < off.fails);
    }
    // A device that listens for the whole of each slot loses nothing without it, and the shorter window is too little for a burst.
    // So it is off by default.
    assert(run(0u, 64u, 0u, 24u).lost == 0u && run(24u, 64u, 0u, 24u).lost > 0u);

    // Slot 2 begins at 2 * 65536 us. The window ends early enough for the frame, and does not hold for a device that just sent.
    const uint64_t on = 1000000000ULL + 2u * kAwdlSlotUs;
    assert(st.isAwake(kPhaseA, on + 22u * 1024u, 500u, 24u, 2u) && !st.isAwake(kPhaseA, on + 23u * 1024u, 500u, 24u, 2u));
    st.noteUnicast(kPhaseA, 490u);
    assert(st.isAwake(kPhaseA, on + 40u * 1024u, 509u, 24u, 2u) && !st.isAwake(kPhaseA, on + 40u * 1024u, 510u, 24u, 2u));
    // Even then nothing goes out while it is on another channel.
    q = AwdlUniQueue{};
    q.tune.coldTu = 24u;
    FakeRadio r{};
    r.st = &st; r.dst = kPhaseA;
    assert(q.add(kPhaseA, frame, 4u, 490u) && q.add(kPhaseB, frame, 4u, 490u));
    r.us = 5u * kAwdlSlotUs;
    st.noteUnicast(kPhaseA, r.us / 1000u);
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.sends == 0u);
    r.us = 10u * kAwdlSlotUs + 40u * 1024u; // both on the channel; only B is not sparse
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.sends == 1u && r.lastRate == 24u && q.waiting(kPhaseA));

    // While the tablet itself is known to be away the frame waits, whatever its length.
    q = AwdlUniQueue{};
    q.tune.coldTu = 24u;
    r = FakeRadio{};
    r.st = &st; r.dst = kPhaseA;
    r.us = 10u * kAwdlSlotUs + 5u * 1024u;
    knowAway(q, AwdlSelfAway::phase(r.tsfUs()) - 3u, 34u);
    assert(q.add(kPhaseA, frame, 4u, r.us / 1000u));
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.sends == 0u);
    while (q.takeAny()) {}
}

// The time the tablet spends on the station's channel, learned from what it receives.
void test_self_away() {
    constexpr uint64_t kT0 = 1000000000ULL / (100u * kAwdlTuUs) * (100u * kAwdlTuUs);
    const auto at = [&](uint64_t period, uint32_t tu) { return kT0 + (period * 100u + tu) * kAwdlTuUs + 100u; };
    // One frame per `step` TU whenever the tablet is there; it is away from TU `from` for `len`.
    const auto learn = [&](AwdlSelfAway &w, uint32_t from, uint32_t len, uint32_t step, uint32_t periods) {
        for (uint64_t t = 0u; t < periods * 100u; t += step) {
            const uint32_t tu = static_cast<uint32_t>(t % 100u);
            if ((tu + 100u - from) % 100u >= len) w.here(at(0u, 0u) + t * kAwdlTuUs, t);
        }
    };
    static AwdlSelfAway w;
    w = AwdlSelfAway{};
    assert(!w.known && !w.inside(at(0u, 50u)) && !w.clear(at(0u, 50u), 0u, 0u)); // unknown: nothing may go out
    learn(w, 40u, 35u, 7u, 60u);
    assert(w.known && w.startTu == 40u && w.lenTu == 35u && w.learned == 1u);
    assert(!w.inside(at(3u, 39u)) && w.inside(at(3u, 40u)) && w.inside(at(3u, 74u)) && !w.inside(at(3u, 75u)));
    assert(w.clear(at(3u, 79u), 3u, 4u) && !w.clear(at(3u, 78u), 3u, 4u));
    assert(w.clear(at(3u, 36u), 3u, 4u) && !w.clear(at(3u, 37u), 3u, 4u));
    assert(!w.clear(at(3u, 36u), 9u, 4u) && w.clear(at(3u, 30u), 9u, 4u));

    // A window across the end of the beacon interval.
    w = AwdlSelfAway{};
    learn(w, 85u, 35u, 7u, 60u);
    assert(w.known && w.startTu == 85u && w.lenTu == 35u && w.inside(at(3u, 99u)) && w.inside(at(3u, 0u)) && !w.inside(at(3u, 20u)));

    // Too few samples, all from few intervals, too old, or without a gap of the right length: not known.
    w = AwdlSelfAway{};
    learn(w, 40u, 35u, 7u, 3u);
    assert(!w.known);
    w = AwdlSelfAway{};
    learn(w, 40u, 35u, 1u, AwdlSelfAway::kPeriods - 1u);
    assert(!w.known && w.samples > AwdlSelfAway::kSamples);
    w = AwdlSelfAway{};
    for (uint32_t k = 0u; k < 200u; ++k) w.here(at(k, (k * 7u) % 40u), k * 1000u);
    assert(!w.known && w.samples < AwdlSelfAway::kSamples);
    w = AwdlSelfAway{};
    learn(w, 40u, 0u, 7u, 60u);
    assert(!w.known);
    w = AwdlSelfAway{};
    learn(w, 40u, 60u, 7u, 60u);
    assert(!w.known);

    // The edges follow the evidence, each on its own; evidence far away moves nothing.
    w = AwdlSelfAway{};
    learn(w, 40u, 35u, 7u, 60u);
    w.away(at(70u, 90u));
    assert(w.startTu == 40u && w.lenTu == 35u && w.moved == 0u);
    // One frame behind an edge moves nothing, the second moves it by one TU; the other edge stays.
    w.here(at(70u, 41u), 7000u);
    assert(w.startTu == 40u && w.lenTu == 35u && w.moved == 0u);
    w.here(at(71u, 41u), 7000u);
    assert(w.startTu == 41u && w.lenTu == 34u);
    w.here(at(72u, 73u), 7000u);
    assert(w.startTu == 41u && w.lenTu == 34u);
    w.here(at(73u, 73u), 7000u);
    assert(w.startTu == 41u && w.lenTu == 33u);
    w.away(at(74u, 38u));
    assert(w.startTu == 38u && w.lenTu == 36u);
    w.away(at(75u, 74u));
    assert(w.startTu == 38u && w.lenTu == 37u && w.moved == 4u);
    // Proof that the tablet is away behind an edge takes back the first frame that counted against that edge.
    w.here(at(76u, 38u), 7000u);
    w.away(at(77u, 37u));
    w.here(at(78u, 37u), 7000u);
    assert(w.startTu == 37u && w.lenTu == 38u);
    w = AwdlSelfAway{};
    learn(w, 38u, 37u, 7u, 60u);
    // It moves through the whole interval.
    for (uint32_t k = 0u; k < 150u; ++k) {
        w.away(at(80u + k, (75u + k) % 100u));
        for (uint32_t n = 0u; n < AwdlSelfAway::kEdgeHits; ++n) w.here(at(80u + k, (38u + k) % 100u), 8000u);
    }
    assert(w.known && w.startTu == 88u && w.lenTu == 37u && w.forgot == 0u);

    // Single frames deep inside do not end the window, however many come over time.
    for (uint32_t k = 0u; k < 640u; ++k)
        w.here(at(300u + k, (w.startTu + (k % 8u == 0u ? 17u : w.lenTu + 3u)) % 100u), 9000u);
    assert(w.known && w.startTu == 88u && w.lenTu == 37u && w.forgot == 0u);
    // When they are a large part of all frames, the window is somewhere else: it starts over.
    for (uint32_t k = 0u; k < AwdlSelfAway::kJudge && w.known; ++k)
        w.here(at(1000u + k, (w.startTu + (k % 4u == 0u ? 17u : w.lenTu + 3u)) % 100u), 9000u);
    assert(!w.known && w.forgot == 1u && w.samples == 0u && w.judged == 0u && w.deep == 0u);
    // So does it when its edges move until no window of a possible length is left.
    w = AwdlSelfAway{};
    learn(w, 40u, 35u, 7u, 60u);
    for (uint32_t k = 0u; k < 60u && w.known; ++k) w.here(at(1100u + k, w.startTu), 9000u);
    assert(!w.known && w.forgot == 1u);

    // It holds for one pair of channels, one router and one start of the interfaces. In the last case a start sets the count of
    // TSF jumps back, so that the sum of the counters stays the same.
    for (uint32_t k = 0u; k < 7u; ++k) {
        w = AwdlSelfAway{};
        w.bind(5200u, 5745u, 1u, 1u, 0u, 1u);
        learn(w, 40u, 35u, 7u, 60u);
        w.bind(5200u, 5745u, 1u, 1u, 0u, 1u);
        assert(w.known);
        w.bind(k == 0u ? 5180u : 5200u, k == 1u ? 5220u : 5745u, k == 2u ? 2u : 1u, k == 3u || k == 6u ? 2u : 1u, k == 4u ? 1u : 0u,
               k == 5u ? 2u : k == 6u ? 0u : 1u);
        assert(!w.known);
    }
}

constexpr uint64_t kRingT0 = 1000000000ULL;
const uint8_t kOnSeq[16] = { 149, 149, 149, 149, 149, 149, 149, 149, 149, 149, 149, 149, 149, 149, 149, 149 };

// A firmware with the TCL ring: the tablet leaves the channel for `awayLen` TU of every 100. Frames on the ring wait then and
// fail together when it returns, and after 6 such failures in a row the firmware refuses the device until its peer is rebuilt.
struct RingRadio {
    const AwdlEngineState *st = nullptr;
    const uint8_t *dst = nullptr;
    uint32_t awayFrom = 40u, awayLen = 35u;
    uint32_t frameUs = 1000u, joinUs = 1500u; // on the ring: one frame, an A-MSDU of two
    uint32_t offUs = 2283u;
    uint32_t lossPercent = 0u;
    bool     dead = false; // the firmware refuses the device on both paths until its peer is rebuilt, and does not say so
    bool     peerOk = true, broken = false, mute = false, sendOk = true, locked = false, refused = false;
    uint64_t us = 0u, ringFreeAt = 0u, offFreeAt = 0u;
    uint32_t seed = 1u, aged = 0u, agedRun = 0u;
    uint32_t desc = 0u, ringSends = 0u, offSends = 0u, freed = 0u, most = 0u;
    uint8_t  order[64] = {};  // first bytes, in the order of the hand-over
    uint32_t orderN = 0u;
    uint32_t got[4096] = {};  // how often frame n arrived; its number is in bytes 42 and 43
    uint32_t arrived = 0u, orderErrs = 0u, lastNo = 0u;
    struct Air { uint32_t desc; uint64_t endUs; bool ring; uint8_t why; uint8_t n; uint16_t no[2]; };
    Air      air[kAwdlUniMaxUnreported] = {};
    uint32_t airN = 0u;

    void lock() { assert(!locked); locked = true; }
    void unlock() { assert(locked); locked = false; }
    uint64_t nowMs() { return us / 1000u; }
    uint64_t nowUs() { return us + 1u; }
    uint64_t tsfUs() { assert(!locked); return kRingT0 + us; }
    bool room() { return true; }
    void free(uint8_t *) { ++freed; }
    bool ringPeer(const uint8_t *) { assert(locked); return peerOk; }
    uint32_t phase(uint64_t t) const { return static_cast<uint32_t>((kRingT0 + t) / kAwdlTuUs % 100u); }
    bool away(uint64_t t) const { return (phase(t) + 100u - awayFrom) % 100u < awayLen; }
    bool hears(uint64_t t) const { return st->isPeerOnChanNow(dst, kRingT0 + t, 149u, 0u); }
    bool lost() { seed = seed * 1103515245u + 12345u; return (seed >> 16) % 100u < lossPercent; }
    void put(const uint8_t *f, uint32_t len, bool ring, uint8_t why, uint64_t end, uint32_t *descId) {
        assert(airN < kAwdlUniMaxUnreported);
        Air a{ ++desc | (ring ? 0x80000000u : 0x4000u), end, ring, why, 0u, {} };
        const auto take = [&](const uint8_t *body) { a.no[a.n++] = static_cast<uint16_t>(body[0] << 8 | body[1]); };
        if (len > 1600u) {
            static uint8_t eth[2048];
            AwdlDropCounters d{};
            assert(decapAwdlRaw80211Multi(f, len, eth, sizeof(eth), &d, [&](const uint8_t *e, uint32_t) { take(e + 14u); }) == 2u);
        } else if (len > 44u) {
            take(f + 42u);
        }
        if (orderN < sizeof(order)) order[orderN++] = f[0];
        *descId = a.desc;
        air[airN++] = a;
        uint32_t n = 0u;
        for (uint32_t k = 0u; k < airN; ++k) n += air[k].ring ? 1u : 0u;
        if (n > most) most = n;
    }
    bool sendRing(const uint8_t *f, uint32_t len, uint32_t *descId) {
        assert(!locked);
        if (!sendOk) return false;
        uint64_t start = ringFreeAt > us ? ringFreeAt : us, end = start + (len > 1600u ? joinUs : frameUs);
        uint8_t why = broken || refused || dead || lost() ? 1u : 0u;
        if (away(start) || away(end - 1u)) {
            while (away(start) || away(end - 1u)) start += 100u, end += 100u;
            why = 4u;
            ++aged;
            refused = refused || ++agedRun >= 6u;
        } else {
            agedRun = 0u;
            if (!hears(start) || !hears(end - 1u)) why = 1u;
        }
        ringFreeAt = end;
        put(f, len, true, why, end, descId);
        ++ringSends;
        return true;
    }
    bool sendOffchan(const uint8_t *f, uint32_t len, uint32_t, uint32_t *descId) {
        assert(!locked);
        if (!sendOk) return false;
        const uint64_t start = offFreeAt > us ? offFreeAt : us;
        offFreeAt = start + offUs;
        const bool ok = !dead && !away(start) && !away(offFreeAt - 1u) && hears(start) && hears(offFreeAt - 1u);
        if (!ok) offFreeAt += 10u * offUs;
        put(f, len, false, ok ? 0u : 1u, offFreeAt, descId);
        ++offSends;
        return true;
    }
    void report(AwdlUniQueue &q) {
        if (mute) return;
        for (uint32_t k = 0u; k < airN;) {
            if (air[k].endUs > us) { ++k; continue; }
            const Air a = air[k];
            for (uint32_t m = k + 1u; m < airN; ++m) air[m - 1u] = air[m];
            --airN;
            for (uint32_t m = 0u; a.why == 0u && m < a.n; ++m) {
                ++arrived;
                if (a.no[m] < 4096u) ++got[a.no[m]];
                if (a.no[m] < lastNo) ++orderErrs;
                lastNo = a.no[m];
            }
            if (a.ring) {
                uint8_t *done[2] = {};
                freed += q.ringReport(a.desc, a.why == 0u, a.why == 4u, *st, nowMs(), nowUs(), tsfUs(), done);
            } else {
                uint8_t *done[kAwdlAmsduFrames] = {};
                freed += q.report(a.desc, a.why == 0u, *st, nowMs(), nowUs(), tsfUs(), done);
            }
        }
    }
};

void knowAway(AwdlUniQueue &q, uint32_t from, uint32_t len) {
    q.away.known = true;
    q.away.startTu = from;
    q.away.lenTu = len;
}

// Which frames go on the ring, when, and how many.
void test_ring_pump() {
    static uint8_t buf[24][4];
    static uint8_t scratch[kAwdlUniScratch];
    static AwdlUniQueue q;
    static RingRadio r;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kOnSeq, 500u, 64u * 5u, 64u, kRingT0) != nullptr);
    // The time in us at which the beacon interval is at TU `tu`.
    const auto at = [](uint32_t tu) { return ((100u + tu - static_cast<uint32_t>(kRingT0 / kAwdlTuUs % 100u)) % 100u + 100u) * kAwdlTuUs; };
    const auto fresh = [&](uint64_t us) {
        q = AwdlUniQueue{};
        q.ringOn = true;
        knowAway(q, 40u, 35u);
        for (uint8_t k = 0u; k < 24u; ++k) { buf[k][0] = k; assert(q.add(kPhaseA, buf[k], 4u, us / 1000u)); }
        r = RingRadio{};
        r.st = &st; r.dst = kPhaseA; r.us = us;
    };
    const auto pump = [&]() { awdlUniPump(q, st, 149u, 24u, true, false, scratch, r); };

    // At most `ring` frames without a report, in order.
    fresh(at(80u));
    pump();
    assert(r.ringSends == kAwdlRingFlow && r.offSends == 0u && q.ringInFlight == kAwdlRingFlow && q.inFlight == kAwdlRingFlow);
    for (uint8_t k = 0u; k < 8u; ++k) assert(r.order[k] == k);
    pump();
    assert(r.ringSends == kAwdlRingFlow);
    r.us += 3100u;
    r.report(q);
    pump();
    assert(r.ringSends == kAwdlRingFlow + 3u && r.freed == 3u && q.stats.delivered == 3u);

    // Without the mode, the window or a usable peer, and in the time after a failure of the ring, all go the other way.
    for (uint32_t k = 0u; k < 5u; ++k) {
        fresh(at(80u));
        if (k == 0u) q.ringOn = false;
        if (k == 1u) q.away.forget();
        if (k == 2u) r.peerOk = false;
        if (k == 3u) q.ringStopFor(kPhaseA, kAwdlRingKickout, r.us / 1000u);
        if (k == 4u) q.setSick(true, r.us / 1000u);
        pump();
        assert(r.ringSends == 0u && r.offSends == kAwdlUniFlowFlight);
    }

    // Nothing while the tablet is away or just back; before it leaves only what is sent by then.
    for (uint32_t tu = 0u; tu < 100u; ++tu) {
        fresh(at(tu));
        pump();
        const uint32_t until = (140u - tu) % 100u; // TU until it leaves
        const bool back = tu < 40u || tu >= 75u + kAwdlRingBackTu;
        if (!back || until <= kAwdlRingLeadTu + 1u) assert(r.ringSends == 0u && r.offSends == 0u);
        else assert(r.ringSends == (until - kAwdlRingLeadTu - 1u < kAwdlRingFlow ? until - kAwdlRingLeadTu - 1u : kAwdlRingFlow));
        assert(r.aged == 0u);
        if (r.ringSends == 0u) assert(q.meter.waitKind == kAwdlUniSelfAway);
    }

    // The device's own channel sequence counts too.
    AwdlEngineState half{};
    half.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(half, kPhaseA, kHalfSeq, 500u, 64u * 5u, 64u, kRingT0) != nullptr); // on 149 from 524 to 1048 ms
    fresh(at(80u) + 100u * kAwdlTuUs);
    r.st = &half;
    awdlUniPump(q, half, 149u, 24u, true, false, scratch, r);
    assert(r.us < 524000u && r.ringSends == 0u && q.meter.waitKind == kAwdlUniAway);

    // A hand-over that fails keeps the frame and its place.
    fresh(at(80u));
    r.sendOk = false;
    pump();
    assert(q.count == 24u && q.inFlight == 0u && q.ringInFlight == 0u && q.entries[0].ringSends == 0u);

    // All devices together have a limit of their own.
    fresh(at(80u));
    for (uint8_t k = 0u; k < 24u; ++k) assert(q.add(kPhaseB, buf[k], 4u, r.us / 1000u));
    q.tune.ring = 24u;
    q.tune.leadTu = 0u;
    pump();
    assert(r.ringSends == kAwdlRingTotal && q.meter.waitKind == kAwdlUniTotalFull);

    // The time per frame follows the reports, and the lead grows with it.
    fresh(at(80u));
    const uint32_t lead = q.ringLeadTu();
    r.frameUs = 2500u;
    for (uint32_t k = 0u; k < 40u; ++k) { pump(); r.us += 1000u; r.report(q); }
    assert(q.ringFrameUs > 1500u && q.ringLeadTu() > lead + q.ringInFlight);
    while (q.takeAny()) {}
    assert(q.ringInFlight == 0u && q.inFlight == 0u);
}

// A frame the ring did not deliver goes out again before all others: once more on the ring, then the other way.
void test_ring_resend() {
    static uint8_t buf[16][4];
    static uint8_t scratch[kAwdlUniScratch];
    static AwdlUniQueue q;
    static RingRadio r;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kOnSeq, 500u, 64u * 5u, 64u, kRingT0) != nullptr);
    const auto fresh = [&]() {
        q = AwdlUniQueue{};
        q.ringOn = true;
        knowAway(q, 40u, 35u);
        r = RingRadio{};
        r.st = &st; r.dst = kPhaseA;
        while (r.phase(r.us) != 80u) r.us += kAwdlTuUs;
        for (uint8_t k = 0u; k < 16u; ++k) { buf[k][0] = k; assert(q.add(kPhaseA, buf[k], 4u, r.us / 1000u)); }
        r.mute = true; // the reports come from the test
        awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
        assert(r.ringSends == 8u);
    };
    const auto pump = [&]() { awdlUniPump(q, st, 149u, 24u, true, false, scratch, r); };
    uint8_t *out[2] = {};
    const auto rep = [&](uint32_t desc, bool ok, bool aged = false) {
        r.airN = 0u;
        return q.ringReport(0x80000000u | desc, ok, aged, st, r.nowMs(), r.nowUs(), r.tsfUs(), out);
    };

    fresh();
    r.us += 1000u;
    assert(rep(1u, false) == 0u && q.count == 16u && q.stats.retries == 1u && q.ringInFlight == 7u);
    for (uint32_t d = 2u; d <= 8u; ++d) assert(rep(d, true) == 1u && out[0] == buf[d - 1u]);
    pump();
    assert(r.order[8] == 0u && q.entries[0].ringSends == 2u); // a delivered frame ends the pause
    assert(rep(9u, false) == 0u);
    r.us += 1000u;
    pump();
    const uint32_t later = r.orderN;
    for (uint32_t d = 10u; d <= r.desc; ++d) (void)rep(d, true);
    r.us += 6000u;
    pump();
    assert(r.offSends == 1u && r.order[later] == 0u && q.entries[0].sends == 1u && !q.entries[0].ring);
    // Nothing overtakes it on the ring: the frames behind it wait for its report.
    assert(r.orderN == later + 1u && q.meter.waitKind == kAwdlUniSwitch);
    uint8_t *done[kAwdlAmsduFrames] = {};
    assert(q.report(0x4000u | r.desc, true, st, r.nowMs(), r.nowUs(), r.tsfUs(), done) == 1u && done[0] == buf[0]);
    r.airN = 0u;
    pump();
    assert(r.offSends == 1u && r.orderN > later + 1u);

    // After a failure the device gets a pause and then one frame.
    fresh();
    r.us += 9000u;
    for (uint32_t d = 1u; d <= 3u; ++d) assert(rep(d, true) == 1u);
    for (uint32_t d = 4u; d <= 8u; ++d) assert(rep(d, false) == 0u);
    pump();
    assert(r.orderN == 8u && q.meter.waitKind == kAwdlUniHeld);
    r.us += kAwdlRingHoldMs * 1000u;
    pump();
    assert(r.orderN == 9u && r.order[8] == 3u && q.meter.waitKind == kAwdlUniProbe);

    // A frame without a report stops the ring at once and goes out again later. Its late report finds nothing.
    fresh();
    for (uint32_t d = 2u; d <= 8u; ++d) assert(rep(d, true) == 1u);
    r.us += (kAwdlRingOverdueMs - 5u) * 1000u;
    pump();
    assert(q.ringStats.stops[kAwdlRingOverdue] == 0u);
    r.us += 6000u;
    pump();
    assert(q.ringStats.stops[kAwdlRingOverdue] == 1u && q.away.known && q.ringStats.lost == 0u);
    r.us += (kAwdlRingLostMs - kAwdlRingOverdueMs) * 1000u;
    const uint32_t before = r.orderN;
    pump();
    assert(q.ringStats.lost == 1u && q.ringInFlight == 0u && r.offSends > 0u && r.order[before] == 0u);
    assert(rep(1u, true) == 0u && q.entries[0].state == AwdlUniQueue::kSent && q.entries[0].frame == buf[0]);

    // A restart of the interface sends everything without a report again, in order, and allows for the time it took.
    fresh();
    assert(rep(1u, true) == 1u);
    q.flows[0].holdUntilMs = r.nowMs() + 10000u;
    q.flows[0].offFails = 3u;
    q.entries[9].ringSends = 2u;
    q.resendSent();
    assert(q.count == 15u && q.inFlight == 0u && q.ringInFlight == 0u);
    assert(q.flows[0].offFails == 0u && q.entries[1].ringSends == 0u && q.entries[9].ringSends == 0u);
    r.airN = 0u;
    r.us += 1800000u;
    while (r.phase(r.us) != 80u) r.us += kAwdlTuUs;
    assert(kAwdlUniDeadlineMs < 1800u && q.expire(r.us / 1000u) == nullptr);
    const uint32_t start = r.orderN;
    pump();
    for (uint32_t k = 0u; k < 8u; ++k) assert(r.order[start + k] == k + 1u);
    assert(rep(3u, true) == 0u); // from before the restart
    while (q.takeAny()) {}

    // While the firmware refuses the interface's own frames, a failure does not count against the frame.
    q = AwdlUniQueue{};
    q.ringOn = true;
    assert(q.add(kPhaseA, buf[0], 4u, 0u));
    q.setSick(true, 0u);
    uint32_t ms = 0u;
    const auto ready = [](const uint8_t *) { return true; };
    for (uint32_t k = 0u; k < kAwdlUniRetries + 3u; ++k) {
        ms += 200u;
        const int i = q.pick(ms, ready);
        assert(i == 0);
        q.sent(i, 7u, ms, 0u);
        assert(q.complete(7u, false, ms + 1u) == nullptr);
    }
    q.setSick(false, ms);
    q.ringOn = false; // without the mode every failure counts
    uint8_t *gone = nullptr;
    for (uint32_t k = 0u; k < kAwdlUniRetries; ++k) { // the first try has been used
        assert(!gone);
        ms += 200u;
        assert(q.pick(ms, ready) == 0);
        q.sent(0, 7u, ms, 0u);
        gone = q.complete(7u, false, ms + 1u);
    }
    assert(gone == buf[0] && q.count == 0u);
}

// When the ring is given up, for how long, and how it comes back.
void test_ring_health() {
    AwdlRingHealth h{};
    for (uint32_t k = 0u; k < 5u; ++k) assert(!h.report(false));
    assert(!h.report(true));
    assert(!h.report(false) && !h.report(false));
    assert(h.report(false)); // 8 of the last 32
    h = AwdlRingHealth{};
    for (uint32_t k = 0u; k < 200u; ++k) assert(!h.report(k % 5u != 0u)); // 7 of 32
    h = AwdlRingHealth{};
    for (uint32_t k = 0u; k < AwdlRingHealth::kStreak; ++k) assert(h.report(false) == (k == AwdlRingHealth::kStreak - 1u));

    // The pause doubles, up to a limit, and is short again after a good time.
    h = AwdlRingHealth{};
    uint64_t ms = 1000u;
    for (uint32_t want = kAwdlRingOffMs; want <= kAwdlRingOffMaxMs; want *= 2u) {
        h.stop(ms, kAwdlRingOffMs);
        assert(h.off(ms + want - 1u) && !h.off(ms + want));
        ms += want;
    }
    h.stop(ms, kAwdlRingOffMs);
    assert(!h.off(ms + kAwdlRingOffMaxMs));
    assert(!h.report(false) && h.report(false)); // two failures end a trial
    for (uint32_t k = 0u; k < AwdlRingHealth::kGood; ++k) assert(!h.report(true));
    h.stop(ms, kAwdlRingOffMs);
    assert(!h.off(ms + kAwdlRingOffMs));

    // In the queue: frames that keep failing send the device the other way, and one at a time after the pause.
    static uint8_t frame[200];
    static uint8_t scratch[kAwdlUniScratch];
    static AwdlUniQueue q;
    static RingRadio r;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kOnSeq, 500u, 64u * 5u, 64u, kRingT0) != nullptr);
    q = AwdlUniQueue{};
    q.ringOn = true;
    knowAway(q, 40u, 35u);
    r = RingRadio{};
    r.st = &st; r.dst = kPhaseA; r.broken = true;
    uint32_t t = 0u, ringAtFix = 0u;
    for (; t < 30000u; ++t) {
        r.us = t * 1000ULL;
        while (q.expire(t)) ++r.freed;
        r.report(q);
        if (t % 10u == 0u) (void)q.add(kPhaseA, frame, sizeof(frame), t);
        if (t == 10000u) { r.broken = false; ringAtFix = r.ringSends; }
        awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    }
    // The bad ring took few frames and nothing was lost for it; the good one carries the traffic again.
    assert(ringAtFix < 40u && q.ringStats.stops[kAwdlRingFails] >= 3u && q.stats.dropRetries == 0u && q.stats.dropTimeout == 0u);
    assert(r.ringSends > ringAtFix + 500u && q.flows[0].health.offMs == 0u);

    // After the pause one frame at a time goes on the ring, until enough have arrived.
    while (q.takeAny()) {}
    while (r.phase(r.us) != 80u) r.us += kAwdlTuUs;
    r.airN = 0u;
    q.flows[0].health = AwdlRingHealth{};
    q.flows[0].health.stop(0u, kAwdlRingOffMs);
    for (uint32_t k = 0u; k < 20u; ++k) assert(q.add(kPhaseA, frame, sizeof(frame), r.us / 1000u));
    for (uint32_t k = 0u; k <= AwdlRingHealth::kTrial; ++k) {
        awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
        assert(q.ringInFlight == (k < AwdlRingHealth::kTrial ? 1u : kAwdlRingFlow));
        r.us += 1000u;
        r.report(q);
    }

    // Frames the hardware gave up for their age stop it with the first one, and the window is learned again.
    knowAway(q, 40u, 35u);
    while (q.takeAny()) {}
    q.flows[0].health = AwdlRingHealth{};
    q.ringStats = AwdlRingStats{};
    assert(q.add(kPhaseA, frame, sizeof(frame), t));
    r.airN = 0u;
    while (r.phase(r.us) != 80u) r.us += kAwdlTuUs;
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    uint8_t *out[2] = {};
    assert(q.ringInFlight == 1u && q.ringReport(0x80000000u | r.desc, false, true, st, r.nowMs(), r.nowUs(), r.tsfUs(), out) == 0u);
    assert(q.ringStats.stops[kAwdlRingAged] == 1u && q.flows[0].health.off(r.nowMs()) && q.away.known);
    while (q.takeAny()) {}
}

void test_ring_amsdu() {
    static uint8_t raw[4][1600], joined[kAwdlUniScratch], eth[2048], in[4][1514];
    const uint32_t ethLen[4] = { 1514u, 1513u, 1100u, 200u };
    uint32_t len[4];
    for (uint32_t k = 0u; k < 4u; ++k) {
        for (uint32_t i = 0u; i < ethLen[k]; ++i) in[k][i] = static_cast<uint8_t>(i * 7u + k);
        memcpy(in[k], kPhaseA, 6u);
        memcpy(in[k] + 6u, kPhaseSelf, 6u);
        in[k][12] = 0x86u; in[k][13] = 0xddu;
        len[k] = encapEthToAwdlRaw80211(in[k], ethLen[k], kAwdlBssid, static_cast<uint16_t>(k), 0u, raw[k], sizeof(raw[k]));
        assert(len[k] == ethLen[k] - 14u + kAwdlRawDataHdrLen);
    }
    for (uint32_t a = 0u; a < 3u; ++a) {
        const uint32_t b = (a + 1u) % 3u;
        memset(joined, 0xee, sizeof(joined));
        const uint32_t n = awdlJoinAmsdu(joined, sizeof(joined), raw[a], len[a], raw[b], len[b]);
        assert(n > len[a] + len[b] - 26u && n <= 26u + kAwdlAmsduMaxLen && joined[n] == 0xeeu);
        assert(memcmp(joined, raw[a], 24u) == 0 && joined[24] == (raw[a][24] | 0x80u));
        AwdlDropCounters d{};
        uint32_t k = 0u;
        assert(decapAwdlRaw80211Multi(joined, n, eth, sizeof(eth), &d, [&](const uint8_t *e, uint32_t l) {
            const uint32_t i = k++ == 0u ? a : b;
            assert(l == ethLen[i] && memcmp(e, in[i], l) == 0);
        }) == 2u);
    }
    assert(awdlJoinAmsdu(joined, len[0] + len[1] - 1u, raw[0], len[0], raw[1], len[1]) == 0u);
    assert(awdlJoinAmsdu(joined, sizeof(joined), raw[0], 26u, raw[1], len[1]) == 0u);

    // Two long frames in a row share one report; a short one, and one that failed before, go alone.
    static uint8_t scratch[kAwdlUniScratch];
    static AwdlUniQueue q;
    static RingRadio r;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kOnSeq, 500u, 64u * 5u, 64u, kRingT0) != nullptr);
    q = AwdlUniQueue{};
    q.ringOn = true;
    q.tune.amsdu = 2u;
    knowAway(q, 40u, 35u);
    r = RingRadio{};
    r.st = &st; r.dst = kPhaseA; r.mute = true;
    while (r.phase(r.us) != 80u) r.us += kAwdlTuUs;
    const uint32_t order[5] = { 0u, 1u, 3u, 2u, 0u };
    for (uint32_t k : order) assert(q.add(kPhaseA, raw[k], static_cast<uint16_t>(len[k]), r.us / 1000u));
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.ringSends == 3u && q.ringInFlight == 5u && q.ringStats.joined == 2u && q.ringStats.sent == 3u);
    assert(r.air[0].n == 2u && r.air[1].n == 1u && r.air[2].n == 2u);
    uint8_t *out[2] = {};
    r.us += 3000u;
    assert(q.ringReport(r.air[1].desc, true, false, st, r.nowMs(), r.nowUs(), r.tsfUs(), out) == 1u && out[0] == raw[3]);
    assert(q.ringReport(r.air[2].desc, true, false, st, r.nowMs(), r.nowUs(), r.tsfUs(), out) == 2u && out[0] == raw[2] && out[1] == raw[0]);
    assert(q.ringReport(r.air[0].desc, false, false, st, r.nowMs(), r.nowUs(), r.tsfUs(), out) == 0u);
    assert(q.count == 2u && q.ringInFlight == 0u && q.stats.retries == 2u && q.ringStats.fail == 1u);
    r.airN = 0u;
    r.us += 6000u;
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.airN == 1u && r.air[0].n == 1u && q.ringInFlight == 1u);
    r.us += 1000u;
    assert(q.ringReport(r.air[0].desc, true, false, st, r.nowMs(), r.nowUs(), r.tsfUs(), out) == 1u);
    r.airN = 0u;
    assert(q.add(kPhaseA, raw[2], static_cast<uint16_t>(len[2]), r.us / 1000u));
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.airN == 2u && r.air[0].n == 1u && r.air[1].n == 1u);
    while (q.takeAny()) {}
}

// 3 MB to a Mac whose channel sequence leaves 11 of 16 slots on 149, with the tablet away for 35 of every 100 TU. The window
// is learned from the Mac's own frames and moves while the transfer runs.
struct RingRun { uint32_t ms, off, drops, retries, most, aged, dup, missing, orderErrs, leftover, stops; };

// `trouble`: after 1.5 s the window jumps by half an interval, and after 3 s the interface restarts.
RingRun ringTransfer(uint32_t amsdu, uint32_t lossPercent, uint32_t mode, uint32_t driftMs, bool trouble = false, bool broken = false,
                     uint32_t offUs = 2283u, uint32_t awayLen = 35u) {
    static const uint8_t kSeq[16] = { 149, 149, 149, 149, 149, 149, 40, 40, 6, 149, 149, 149, 149, 149, 40, 40 };
    constexpr uint32_t kFrames = 2170u, kLen = 1486u;
    static uint8_t frames[kFrames][kLen];
    static uint8_t scratch[kAwdlUniScratch];
    static AwdlUniQueue q;
    static RingRadio r;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kSeq, 500u, 64u * 5u, 64u, kRingT0) != nullptr);
    q = AwdlUniQueue{};
    q.ringOn = mode == 3u;
    q.tune.amsdu = amsdu;
    r = RingRadio{};
    r.st = &st; r.dst = kPhaseA; r.lossPercent = lossPercent; r.broken = broken; r.offUs = offUs; r.awayLen = awayLen;
    uint32_t next = 0u, t = 0u, begin = 0u, rebuiltAt = 0u;
    for (; t < 60000u && (next < kFrames || q.count != 0u); ++t) {
        r.us = t * 1000ULL;
        if (driftMs != 0u && t % driftMs == driftMs - 1u) r.awayFrom = (r.awayFrom + 1u) % 100u;
        if (trouble && begin != 0u && t == begin + 1500u) r.awayFrom = (r.awayFrom + 50u) % 100u;
        if (trouble && begin != 0u && t == begin + 3000u) {
            r.airN = 0u; // their reports never come
            r.ringFreeAt = r.offFreeAt = 0u;
            q.resendSent();
        }
        // What the driver does after PEER_STA_KICKOUT.
        if (r.refused && r.peerOk) {
            q.ringStopFor(kPhaseA, kAwdlRingKickout, t);
            r.peerOk = false;
            rebuiltAt = t + 300u;
        }
        if (!r.peerOk && t == rebuiltAt) { r.peerOk = true; r.refused = false; r.agedRun = 0u; }
        // Frames of the Mac and the router, each with the time at which it came.
        if (t % 23u == 0u && !r.away(r.us)) q.away.here(kRingT0 + r.us, t);
        if (t % 31u == 0u && r.away(r.us)) q.away.away(kRingT0 + r.us);
        while (q.expire(t)) ++r.freed;
        r.report(q);
        if (begin == 0u && (q.away.known || t == 5000u)) begin = t;
        while (begin != 0u && next < kFrames && q.count < q.flowCap(q.flows[0], kPhaseA, t)) {
            uint8_t eth[14] = {};
            uint8_t *f = frames[next];
            memcpy(eth, kPhaseA, 6u); memcpy(eth + 6u, kPhaseSelf, 6u); eth[12] = 0x86u; eth[13] = 0xddu;
            memset(f, 0, kLen);
            assert(encapEthToAwdlRaw80211(eth, sizeof(eth), kAwdlBssid, 0u, 0u, f, kLen) == kAwdlRawDataHdrLen);
            f[42] = static_cast<uint8_t>(next >> 8); f[43] = static_cast<uint8_t>(next);
            assert(q.add(kPhaseA, f, kLen, t));
            ++next;
        }
        awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    }
    RingRun out{ t - begin, r.offSends, q.stats.dropTimeout + q.stats.dropRetries + q.stats.dropFull, q.stats.retries, r.most,
                 r.aged, 0u, 0u, r.orderErrs, q.ringStats.leftover, 0u };
    for (uint32_t n : q.ringStats.stops) out.stops += n;
    for (uint32_t k = 0u; k < kFrames; ++k) {
        out.missing += r.got[k] == 0u ? 1u : 0u;
        out.dup += r.got[k] > 1u ? 1u : 0u;
    }
    assert(r.freed == kFrames && q.inFlight == 0u && q.ringInFlight == 0u);
    if (std::getenv("AWDL_TEST_PRINT")) {
        std::printf("amsdu=%u loss=%u mode=%u drift=%u: %u ms off=%u drops=%u retries=%u most=%u aged=%u dup=%u missing=%u order=%u leftover=%u stops=%u\n",
                    amsdu, lossPercent, mode, driftMs, out.ms, out.off, out.drops, out.retries, out.most, out.aged, out.dup,
                    out.missing, out.orderErrs, out.leftover, out.stops);
    }
    return out;
}

void test_ring_transfer() {
    // A ring that never delivers costs no frames, whatever the other path needs for one, and never more than that path loses alone.
    for (uint32_t offUs : { 1500u, 2283u, 3000u }) {
        for (uint32_t awayLen : { 35u, 50u }) { // 50: the window is not learned
            const RingRun only = ringTransfer(1u, 0u, 0u, 0u, false, false, offUs, awayLen);
            const RingRun with = ringTransfer(1u, 0u, 3u, 0u, false, true, offUs, awayLen);
            assert(with.drops <= only.drops);
        }
    }
    const uint32_t other = ringTransfer(1u, 0u, 0u, 0u).ms;
    for (uint32_t amsdu = 1u; amsdu <= 2u; ++amsdu) {
        for (uint32_t loss = 0u; loss <= 5u; loss += 5u) {
            for (uint32_t drift = 0u; drift <= 1000u; drift += 1000u) {
                const RingRun a = ringTransfer(amsdu, loss, 3u, drift);
                assert(a.missing == 0u && a.dup == 0u && a.drops == 0u && a.most <= kAwdlRingFlow);
                if (loss == 0u && drift == 0u) assert(a.retries == 0u && a.off == 0u && a.orderErrs == 0u && a.leftover == 0u && a.stops == 0u);
                if (loss == 0u && drift == 0u) assert(a.aged == 0u && a.ms * (amsdu == 1u ? 3u : 5u) < other * 2u);
                assert(a.ms < other);
            }
        }
        // The ring is left when it fails and used again later, and no frame is given up.
        const RingRun b = ringTransfer(amsdu, 0u, 3u, 0u, true);
        assert(b.missing == 0u && b.drops == 0u && b.stops >= 1u && b.off > 0u && b.off < 1500u && b.ms < other);
    }
}

void test_hw_peer_kicked() {
    AwdlHwSlot s[4] = {};
    const auto all = [](const uint8_t *) { return true; };
    assert(awdlHwKicked(s, 4u, all) == 4u);
    for (uint32_t i = 0u; i < 4u; ++i) {
        s[i].state = kAwdlHwLive;
        s[i].lastDataMs = 100u * i;
        s[i].mac[0] = 2u; s[i].mac[5] = static_cast<uint8_t>(i);
    }
    assert(awdlHwKicked(s, 4u, all) == 4u);
    s[0].kicked = s[2].kicked = true;
    assert(awdlHwKicked(s, 4u, all) == 2u);
    // Only a device with frames to get.
    AwdlRecentTx tx{};
    const auto recent = [&](uint64_t ms) { return awdlHwKicked(s, 4u, [&](const uint8_t *mac) { return tx.has(mac, ms); }); };
    assert(recent(1000u) == 4u);
    tx.note(s[0].mac, 1000u);
    tx.note(s[1].mac, 1000u); // not kicked
    assert(recent(1000u) == 0u && recent(1000u + AwdlRecentTx::kHoldMs - 1u) == 0u && recent(1000u + AwdlRecentTx::kHoldMs) == 4u);
    tx.note(s[2].mac, 1001u);
    assert(recent(1001u) == 2u);
    s[2].state = kAwdlHwStuck; // its delete was not confirmed: rebuilding would take the queues away from the firmware
    assert(awdlHwKicked(s, 4u, all) == 0u);

    // Eight devices are remembered; the one that got nothing for the longest time goes first. Group frames do not count.
    tx = AwdlRecentTx{};
    uint8_t mac[6] = { 2u, 0u, 0u, 0u, 0u, 0u };
    for (uint8_t i = 1u; i <= 8u; ++i) { mac[5] = i; tx.note(mac, 100u + i); }
    mac[5] = 1u;
    tx.note(mac, 120u);
    const uint8_t group[6] = { 0x33u, 0x33u, 0u, 0u, 0u, 1u };
    tx.note(group, 121u);
    assert(!tx.has(group, 121u));
    mac[5] = 9u;
    tx.note(mac, 122u);
    for (uint8_t i = 1u; i <= 9u; ++i) { mac[5] = i; assert(tx.has(mac, 122u) == (i != 2u)); }
}

// More frames for a device than the slower path sends in time are only taken while the ring carries them.
void test_ring_queue_limit() {
    static uint8_t frame[4];
    static AwdlUniQueue q;
    const auto ready = [](const uint8_t *, bool) { return true; };
    const auto fill = [&](uint64_t ms) { uint32_t n = 0u; while (q.add(kPhaseA, frame, 4u, ms)) ++n; return n; };
    const auto fresh = [&](bool peer) {
        q = AwdlUniQueue{};
        q.ringOn = true;
        knowAway(q, 40u, 35u);
        assert(q.add(kPhaseA, frame, 4u, 100u));
        const int i = q.pick(100u, ready, [&](const uint8_t *) { return peer; });
        assert(i == 0 && q.entries[0].ring == peer);
        q.unpick(i);
    };
    q = AwdlUniQueue{};
    q.ringOn = true;
    knowAway(q, 40u, 35u);
    assert(fill(100u) == kAwdlUniFlowCap); // the ring has not been used for it
    fresh(true);
    assert(fill(100u) == kAwdlRingQueue - 1u);
    fresh(false);
    assert(fill(100u) == kAwdlUniFlowCap - 1u);
    for (uint32_t k = 0u; k < 5u; ++k) {
        fresh(true);
        if (k == 0u) q.ringOn = false;
        if (k == 1u) q.away.forget();
        if (k == 2u) q.setSick(true, 100u);
        if (k == 3u) q.ringStopFor(kPhaseA, kAwdlRingFails, 100u);
        if (k == 4u) q.flows[0].health.trial = 1u; // one frame at a time
        assert(fill(100u) == kAwdlUniFlowCap - 1u);
    }
    fresh(true);
    q.tune.queue = 16u;
    assert(fill(100u) == 15u);

    // When the ring stops, the frames that are there get more time, and later ones the normal one.
    fresh(true);
    assert(fill(100u) == kAwdlRingQueue - 1u);
    assert(!q.entries[kAwdlUniFlowCap - 1u].grace && q.entries[kAwdlUniFlowCap].grace);
    q.ringStopFor(kPhaseA, kAwdlRingFails, 100u);
    assert(q.expire(100u + kAwdlUniDeadlineMs + kAwdlUniGraceMs - 1u) == nullptr);
    uint32_t n = 0u;
    while (q.expire(100u + kAwdlUniDeadlineMs + kAwdlUniGraceMs)) ++n;
    assert(n == kAwdlRingQueue && q.count == 0u);
    assert(q.add(kPhaseA, frame, 4u, 5000u));
    assert(q.expire(5000u + kAwdlUniDeadlineMs) == frame);
}

// The firmware refuses a device on both paths and reports no kickout.
void test_dead_device() {
    static uint8_t frame[200];
    static uint8_t scratch[kAwdlUniScratch];
    static AwdlUniQueue q;
    static RingRadio r;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    AwdlPeerEntry *peer = rxSync(st, kPhaseA, kOnSeq, 500u, 64u * 5u, 64u, kRingT0);
    assert(peer != nullptr);
    uint8_t mac[6] = {};
    // `helps`: rebuilding the peer ends it. Returns the time of the first rebuild.
    const auto run = [&](bool ringMode, bool heard, bool helps, uint32_t *times, uint32_t *lastGap) {
        q = AwdlUniQueue{};
        q.ringOn = ringMode;
        knowAway(q, 40u, 35u);
        r = RingRadio{};
        r.st = &st; r.dst = kPhaseA;
        uint32_t first = 0u, last = 0u, added = 0u;
        *times = *lastGap = 0u;
        for (uint32_t t = 0u; t < 20000u; ++t) {
            r.us = t * 1000ULL;
            r.dead = r.dead || t == 1000u;
            if (heard) peer->lastSeenMs = t;
            else peer->lastSeenMs = t < 1000u ? t : 1000u;
            while (q.expire(t)) ++r.freed;
            r.report(q);
            if (t % 25u == 0u && t < 19000u) added += q.add(kPhaseA, frame, sizeof(frame), t) ? 1u : 0u;
            if (q.takeDead(st, t, mac)) {
                assert(memcmp(mac, kPhaseA, 6u) == 0);
                if (first == 0u) first = t;
                else *lastGap = t - last;
                last = t;
                ++*times;
                if (helps) r.dead = false;
                q.rebuilt(mac);
            }
            awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
        }
        if (helps && first != 0u) assert(q.stats.dropTimeout + q.stats.dropRetries + q.stats.dropFull == 0u && r.arrived == added);
        while (q.takeAny()) {}
        return first;
    };
    uint32_t times = 0u, gap = 0u;
    const uint32_t at = run(true, true, true, &times, &gap);
    assert(times == 1u && at > 1000u && at < 1000u + kAwdlUniDeadlineMs + kAwdlUniGraceMs);
    // Where that does not help, it is tried less and less often.
    assert(run(true, true, false, &times, &gap) != 0u);
    assert(times >= 3u && times <= 5u && gap >= 4u * kAwdlDeadGapMs);
    assert(run(false, true, false, &times, &gap) == 0u);

    // Not for a device that has left, once it has not been heard for a while: only two fit in that time.
    assert(run(true, false, false, &times, &gap) != 0u && times == 2u);

    // The tablet's own absence does not look like it, not even with a ring that never works.
    q = AwdlUniQueue{};
    q.ringOn = true;
    r = RingRadio{};
    r.st = &st; r.dst = kPhaseA; r.broken = true;
    for (uint32_t t = 0u; t < 120000u; ++t) {
        r.us = t * 1000ULL;
        peer->lastSeenMs = t;
        while (q.expire(t)) ++r.freed;
        r.report(q);
        if (t % 23u == 0u && !r.away(r.us)) q.away.here(kRingT0 + r.us, t);
        if (t % 7u == 0u) (void)q.add(kPhaseA, frame, sizeof(frame), t);
        assert(!q.takeDead(st, t, mac));
        awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    }
    while (q.takeAny()) {}

    // The rebuild gives a frame all its tries back, except the one that is under way.
    q = AwdlUniQueue{};
    q.ringOn = true;
    for (uint32_t k = 0u; k < 2u; ++k) assert(q.add(kPhaseA, frame, 4u, 0u));
    assert(q.add(kPhaseB, frame, 4u, 0u));
    q.entries[0].state = AwdlUniQueue::kSending; q.flows[0].inFlight = 1u; q.inFlight = 1u;
    q.entries[0].sends = q.entries[1].sends = q.entries[2].sends = 2u;
    q.entries[1].ringSends = 2u;
    q.flows[0].holdUntilMs = 50u;
    q.rebuilt(kPhaseA);
    assert(q.entries[0].sends == 2u && q.entries[0].grace && q.entries[1].sends == 0u && q.entries[1].ringSends == 0u && q.entries[1].grace);
    assert(q.entries[2].sends == 2u && !q.entries[2].grace && q.flows[0].holdUntilMs == 0u);
    while (q.takeAny()) {}
}

// When the interface is restarted, and what follows a restart that failed.
void test_restarts() {
    AwdlRestarts r{};
    assert(!r.due(5u, 0u, true, 100000u) && r.due(6u, 0u, true, 100000u) && !r.retry(100000u));
    r.done(true, 7u, 100000u);
    // No frame got through since: the restart did not help, so the next one takes its time.
    assert(!r.due(6u, 7u, true, 104999u) && r.due(6u, 7u, true, 105000u));
    // One did, and frames wait: soon enough for their deadline, but not for ever.
    assert(!r.due(6u, 8u, false, 104999u));
    uint64_t ms = 100000u;
    for (uint32_t k = 0u; k < AwdlRestarts::kQuickMax; ++k) {
        assert(!r.due(6u, 8u + k, true, ms + 999u) && r.due(6u, 8u + k, true, ms + 1000u));
        ms += 1000u;
        r.done(true, 8u + k, ms);
    }
    assert(!r.due(6u, 100u, true, ms + 4999u) && r.due(6u, 100u, true, ms + 5000u));
    ms += 5000u;
    r.done(true, 100u, ms);
    assert(r.due(6u, 101u, true, ms + 1000u));
    static_assert(AwdlRestarts::kQuickGapMs < kAwdlUniDeadlineMs + kAwdlUniGraceMs);

    // While data arrives a few refused management frames are no reason to lose what is in the air, many are. With frames that
    // are sent again (`quickly`) nothing changes, and when data stops to arrive the short count holds again.
    const AwdlRestarts busy{};
    assert(!busy.due(6u, 0u, false, 100000u, 99900u) && !busy.due(23u, 0u, false, 100000u, 99900u));
    assert(busy.due(24u, 0u, false, 100000u, 99900u) && busy.due(6u, 0u, true, 100000u, 99900u));
    assert(!busy.due(6u, 0u, false, 100000u, 99301u) && busy.due(6u, 0u, false, 100000u, 99300u) && busy.due(6u, 0u, false, 100000u, 0u));
    assert(busy.due(6u, 0u, false, 100000u, 99999u, 0u) && !busy.due(6u, 0u, false, 100000u, 98501u, 1500u));
    AwdlUniTune tune{};
    assert(tune.busyMs == AwdlRestarts::kBusyMs && tune.set("busy", 0u) && tune.busyMs == 0u && !tune.set("busy", 5001u));
    // From 20 s on the firmware refuses everything, right after a frame arrived: a PSF every 250 ms, a MIF every 300 ms and the
    // data. Whatever the phases of the two, the restart is at most 0.1 s later than without the count for data, and the frames that
    // wait since then are all still there.
    for (uint32_t psf = 0u; psf < 250u; psf += 10u) {
        for (uint32_t mif = 0u; mif < 300u; mif += 10u) {
            static AwdlUniQueue w;
            static uint8_t held[16];
            w = AwdlUniQueue{};
            for (uint8_t &h : held) assert(w.add(kPhaseA, &h, 1u, 20000u));
            uint32_t errors = 0u;
            uint64_t plainAt = 0u, at = 0u;
            for (uint64_t t = 20001u; at == 0u; ++t) {
                assert(w.expire(t) == nullptr);
                errors += (t % 250u == psf ? 1u : 0u) + (t % 300u == mif ? 1u : 0u);
                if (plainAt == 0u && busy.due(errors, 0u, false, t)) plainAt = t;
                if (busy.due(errors, 0u, false, t, 20000u)) at = t;
            }
            assert(at == (plainAt < 20700u ? 20700u : plainAt) && at < 20000u + kAwdlUniDeadlineMs && at - plainAt <= 100u);
        }
    }
    // Only a report of success counts as arrived, not adding a frame, handing it over or a failure.
    static AwdlUniQueue q;
    q = AwdlUniQueue{};
    static uint8_t frame[4];
    const auto all = [](const uint8_t *) { return true; };
    assert(q.add(kPhaseA, frame, 4u, 10u));
    int i = q.pick(10u, all);
    q.sent(i, 1u, 10u);
    assert(q.complete(1u, false, 20u) == nullptr && q.arrivedMs == 0u);
    i = q.pick(100u, all);
    q.sent(i, 2u, 100u);
    assert(q.arrivedMs == 0u && q.complete(2u, true, 110u) == frame && q.arrivedMs == 110u);

    // A failed one is tried again, at longer and longer intervals, until one works.
    uint32_t gap = AwdlRestarts::kRetryMs;
    for (uint32_t k = 0u; k < 12u; ++k) {
        r.done(false, 100u, ms);
        assert(!r.retry(ms + gap - 1u) && r.retry(ms + gap));
        ms += gap;
        gap = gap * 2u < AwdlRestarts::kRetryMaxMs ? gap * 2u : AwdlRestarts::kRetryMaxMs;
    }
    r.done(true, 100u, ms);
    assert(!r.retry(ms + 1000000u) && r.failures == 12u);
    r.done(false, 100u, ms);
    assert(r.retry(ms + AwdlRestarts::kRetryMs));
}

// A parameter of the interface is sent when it is changed, once, and again for an interface that may have lost it.
void test_vdev_flag() {
    AwdlVdevFlag f{};
    f.created();
    f.restarted();
    assert(!f.due());
    f.want = 1u;
    assert(f.due());
    f.told = 1u;
    assert(!f.due());
    f.restarted();
    assert(f.due());
    f.want = 0u; // turned off before it was sent again
    assert(f.due());
    f.told = 0u;
    f.want = 1u;
    f.told = 1u;
    f.created();
    assert(f.due());
}

// `txmode 4` needs the value 1; what the console asked for counts again without it.
void test_vdev_flag_needed() {
    AwdlVdevFlag f{};
    f.need = true;
    assert(f.due() && f.value() == 1u);
    f.told = f.value();
    assert(!f.due());
    f.want = 1u;
    assert(!f.due());
    f.restarted();
    assert(f.due());
    f.told = f.value();
    f.want = 0u;
    f.need = false;
    assert(f.due() && f.value() == 0u);
}

// A device that acknowledges nothing for long enough while it is heard loses its firmware peer, and only then.
void test_rate_control_reset() {
    const uint8_t a[6] = { 2u, 0u, 0u, 0u, 0u, 1u }, group[6] = { 0x33u, 0x33u, 0u, 0u, 0u, 1u };
    AwdlTclPeerFailTracker t{};
    AwdlTclPeerFailCand c[8];
    // Eight failures in one burst are the loss of one A-MPDU.
    for (uint32_t i = 0u; i < 8u; ++i) t.recordResult(a, false, 1000u + i);
    assert(t.copyCandidates(1010u, c, 8u) == 0u);
    // The span counts from the third one, at 1002.
    t.recordResult(a, false, 1251u);
    assert(t.copyCandidates(1251u, c, 8u) == 0u);
    t.recordResult(a, false, 1252u);
    assert(t.copyCandidates(1252u, c, 8u) == 1u && c[0].consecR2 == 10u && c[0].firstR2Ms == 1002u);
    assert(t.copyCandidates(1252u, c, 0u) == 0u);
    assert(awdlShouldResetPeerRateCtrl(c[0], 1252u, 1200u, false, 0u));
    assert(!awdlShouldResetPeerRateCtrl(c[0], 1252u, 1200u, true, 0u));  // sparse
    assert(!awdlShouldResetPeerRateCtrl(c[0], 1252u, 0u, false, 0u));    // never heard
    assert(!awdlShouldResetPeerRateCtrl(c[0], 5000u, 1200u, false, 0u)); // not heard for more than 3 s
    assert(!awdlShouldResetPeerRateCtrl(c[0], 1252u, 1200u, false, 1000u) && awdlShouldResetPeerRateCtrl(c[0], 3000u, 2900u, false, 1000u));
    assert(t.copyCandidates(1252u + kAwdlRcResetMaxGapMs + 1u, c, 8u) == 0u);
    // One acknowledgement ends the row, and so does a long pause.
    t.recordResult(a, true, 1253u);
    assert(t.copyCandidates(1253u, c, 8u) == 0u);
    for (uint32_t i = 0u; i < 7u; ++i) t.recordResult(a, false, 2000u + 100u * i);
    assert(t.copyCandidates(2600u, c, 8u) == 0u);
    t.recordResult(a, false, 2600u + kAwdlRcResetMaxGapMs + 1u);
    assert(t.copyCandidates(2600u + kAwdlRcResetMaxGapMs + 1u, c, 8u) == 0u);
    // A segment that TCP sends again after 1, 2 and 4 s keeps its row.
    t.resetAll();
    uint64_t ms = 1000u;
    for (uint32_t i = 0u; i < 8u; ++i) { t.recordResult(a, false, ms); ms += i % 3u == 0u ? 1000u : i % 3u == 1u ? 2000u : 4000u; }
    assert(t.copyCandidates(ms - 2000u, c, 8u) == 1u);
    // Group frames do not count, and a ninth device takes the entry that failed longest ago.
    t.resetAll();
    for (uint32_t i = 0u; i < 20u; ++i) t.recordResult(group, false, 1000u + 100u * i);
    assert(t.copyCandidates(2900u, c, 8u) == 0u);
    uint8_t m[6] = { 2u, 0u, 0u, 0u, 0u, 0u };
    for (uint8_t k = 1u; k <= 9u; ++k) {
        m[5] = k;
        for (uint32_t i = 0u; i < 8u; ++i) t.recordResult(m, false, 1000u + k + 60u * i);
    }
    assert(t.copyCandidates(1500u, c, 8u) == 8u);
    for (const auto &e : c) assert(e.mac[5] != 1u);
    m[5] = 9u;
    t.clearPeer(m);
    assert(t.copyCandidates(1500u, c, 8u) == 7u);
}

void test_path_tally() {
    AwdlPathTally t{};
    uint8_t m[6] = { 2u, 0u, 0u, 0u, 0u, 0u };
    t.done(m, 0u);
    assert(!t.find(m));
    for (uint8_t k = 0u; k < 9u; ++k) { m[5] = k; t.sent(m, 100u + k); }
    m[5] = 0u;
    assert(!t.find(m)); // the ninth device took its place
    m[5] = 8u;
    t.sent(m, 200u);
    t.done(m, 0u);
    t.done(m, 2u);
    t.done(m, 9u);
    const auto *d = t.find(m);
    assert(d && d->frames == 2u && d->done[0] == 1u && d->done[2] == 1u && d->done[7] == 1u);
    const uint8_t group[6] = { 0x33u, 0x33u, 0u, 0u, 0u, 1u };
    t.sent(group, 300u);
    assert(!t.find(group));
    t.clear();
    assert(!t.find(m));
}

// Every frame for a device without a firmware peer asks for one, and a failed try is not repeated at once.
void test_hw_peer_wanted() {
    AwdlHwSlot slots[3] = {};
    AwdlPeerEntry p{};
    p.inUse = true;
    p.mac[5] = 1u;
    assert(!awdlHwWanted(slots, 3u, nullptr, 1000u) && awdlHwWanted(slots, 3u, &p, 1000u));
    p.hwRetryMs = 1000u + kAwdlHwRetryMs;
    assert(!awdlHwWanted(slots, 3u, &p, 1000u) && !awdlHwWanted(slots, 3u, &p, p.hwRetryMs - 1u) && awdlHwWanted(slots, 3u, &p, p.hwRetryMs));
    p.hwRetryMs = 0u;
    memcpy(slots[1].mac, p.mac, 6u);
    assert(awdlHwWanted(slots, 3u, &p, 1000u)); // a free slot
    for (auto state : { kAwdlHwLive, kAwdlHwStuck }) {
        slots[1].state = state;
        assert(!awdlHwWanted(slots, 3u, &p, 1000u));
    }
}

// en0 goes to 20 MHz and back. The driver calls step() in each round of its worker and reports what became of the command.
void test_en0_narrow() {
    struct Sim {
        AwdlNarrow n{};
        AwdlNarrow::In in{};
        bool sends = true;
        uint32_t apMhz = 160u, commands = 0u, fps = 0u;
        bool follows = true;
        Sim() { in.nowMs = 10000u; in.up = in.free = in.apart = true; in.joinMhz = 160u; in.link = 1u; }
        void run(uint32_t ms) {
            for (uint32_t t = 0u; t < ms; t += 10u) {
                in.nowMs += 10u;
                if (in.nowMs % 1000u < fps) in.frames += 10u;
                in.rxAll += 1u;
                in.rxWide += apMhz > 20u ? 1u : 0u;
                if (const uint32_t mhz = n.step(in)) {
                    ++commands;
                    n.sent(mhz, sends, in);
                    if (sends && (follows || mhz != 20u)) apMhz = mhz;
                }
            }
        }
    };
    { // off: nothing is sent
        Sim s;
        s.fps = 1000u;
        s.run(10000u);
        assert(s.commands == 0u && !s.n.narrow);
    }
    { // on: at once, without traffic and without awdl0; off: back to the width of the association
        Sim s;
        s.in.apart = false;
        s.run(100u);
        s.n.set(AwdlNarrow::kOn);
        s.run(20u);
        assert(s.commands == 1u && s.n.narrow && s.apMhz == 20u);
        s.run(3000u);
        assert(s.commands == 1u && s.n.answer == AwdlNarrow::kFollowed);
        s.n.set(AwdlNarrow::kOff);
        s.run(20u);
        assert(s.commands == 2u && !s.n.narrow && s.apMhz == 160u && s.n.narrowed == 1u && s.n.restored == 1u);
        // A new association has its full width, and the choice still holds.
        s.n.set(AwdlNarrow::kOn);
        s.run(20u);
        assert(s.n.narrow);
        s.in.up = false;
        s.run(20u);
        assert(!s.n.narrow && s.commands == 3u);
        s.in.up = true;
        s.in.link = 2u;
        s.in.joinMhz = 80u;
        s.run(20u);
        assert(s.n.narrow && s.commands == 4u);
        s.in.link = 3u; // without a round in between
        s.run(10u);
        assert(s.n.narrow && s.commands == 5u);
        s.n.set(AwdlNarrow::kOff);
        s.run(10u);
        assert(s.apMhz == 80u);
    }
    { // on, but nothing can be done: associated with 20 MHz, or a scan runs
        Sim s;
        s.n.set(AwdlNarrow::kOn);
        s.in.joinMhz = 20u;
        s.run(1000u);
        assert(s.commands == 0u);
        s.in.joinMhz = 160u;
        s.in.free = false;
        s.run(1000u);
        assert(s.commands == 0u);
        s.in.free = true;
        s.run(10u);
        assert(s.commands == 1u);
    }
    { // auto: with a transfer, until about three seconds after it
        Sim s;
        s.n.set(AwdlNarrow::kAuto);
        s.fps = 50u; // 50 frames a second: discovery
        s.run(5000u);
        assert(s.commands == 0u);
        s.fps = 1000u;
        s.run(2200u);
        assert(s.commands == 1u && s.n.narrow && s.n.transfer);
        s.run(20000u);
        assert(s.commands == 1u && s.n.answer == AwdlNarrow::kFollowed);
        s.fps = 0u;
        s.run(2000u); // a pause between two files
        assert(s.n.narrow);
        s.run(3000u);
        assert(s.commands == 2u && !s.n.narrow && !s.n.transfer && s.apMhz == 160u);
        // The channels become the same, or awdl0 stops, during a transfer.
        s.fps = 1000u;
        s.run(3000u);
        assert(s.n.narrow);
        s.in.apart = false;
        s.run(10u);
        assert(!s.n.narrow && s.commands == 4u);
    }
    { // The AP keeps its width: back again, and auto does not try a second time on this association.
        Sim s;
        s.follows = false;
        s.n.set(AwdlNarrow::kAuto);
        s.fps = 1000u;
        s.run(10000u);
        assert(s.commands == 2u && !s.n.narrow && s.n.ignored == 1u);
        s.in.link = 2u;
        s.run(10000u);
        assert(s.commands == 4u && s.n.ignored == 2u);
        s.n.set(AwdlNarrow::kOn); // the user's choice stays
        s.run(5000u);
        assert(s.commands == 5u && s.n.narrow && s.n.answer == AwdlNarrow::kIgnored);
    }
    { // Nothing comes back on en0 at 20 MHz: auto gives up, also when the AP seemed to follow before.
        for (const bool judged : { false, true }) {
            Sim s;
            s.n.set(AwdlNarrow::kAuto);
            s.in.quiet = 3u; // earlier ones do not count
            s.fps = 1000u;
            s.run(judged ? 5000u : 2200u);
            assert(s.n.narrow && s.commands == 1u && s.n.answer == (judged ? AwdlNarrow::kFollowed : AwdlNarrow::kUnknown));
            s.in.quiet = 4u;
            s.run(10u);
            assert(!s.n.narrow && s.commands == 2u && s.n.ignored == 1u);
            s.run(10000u);
            assert(s.commands == 2u);
        }
        Sim s;
        s.n.set(AwdlNarrow::kOn);
        s.run(10u);
        s.in.quiet = 1u;
        s.run(5000u);
        assert(s.n.narrow && s.commands == 1u && s.n.answer == AwdlNarrow::kSilent);
    }
    { // The connection ends at 20 MHz: the next one gets its full width once, as soon as a command can go out.
        Sim s;
        s.n.set(AwdlNarrow::kAuto);
        s.fps = 1000u;
        s.run(3000u);
        assert(s.n.narrow && s.commands == 1u);
        s.fps = 0u;
        s.in.up = false;
        s.run(500u);
        assert(!s.n.narrow && s.n.owed && s.commands == 1u);
        s.in.link = 2u;
        s.in.up = true;
        s.in.joinMhz = 20u; // nothing to give back on a 20 MHz connection
        s.run(500u);
        assert(s.commands == 1u && s.n.owed);
        s.in.link = 3u;
        s.in.joinMhz = 80u;
        s.in.free = false;
        s.run(500u);
        assert(s.commands == 1u);
        s.in.free = true;
        s.run(5000u);
        assert(s.commands == 2u && s.apMhz == 80u && !s.n.owed && !s.n.narrow && s.n.restored == 1u);
        s.in.link = 4u;
        s.run(5000u);
        assert(s.commands == 2u);
    }
    { // The command does not go out: three tries, one second apart. Going back is tried until it works.
        Sim s;
        s.sends = false;
        s.n.set(AwdlNarrow::kOn);
        s.run(990u);
        assert(s.commands == 1u && !s.n.narrow);
        s.run(9000u);
        assert(s.commands == 3u && s.n.failed == 3u);
        s.sends = true;
        s.n.set(AwdlNarrow::kOn);
        s.run(10u);
        assert(s.n.narrow);
        s.sends = false;
        s.n.set(AwdlNarrow::kOff);
        s.run(6000u);
        assert(s.n.narrow && s.commands >= 9u);
        s.sends = true;
        s.run(1000u);
        assert(!s.n.narrow);
    }
    { // `tune clear` starts the counters again
        Sim s;
        s.n.set(AwdlNarrow::kAuto);
        s.fps = 1000u;
        s.run(2500u);
        assert(s.n.narrow);
        s.in.frames = s.in.rxAll = s.in.rxWide = 0u;
        s.run(5000u);
        assert(s.n.narrow && s.commands == 1u && s.n.answer == AwdlNarrow::kFollowed);
    }
}

// The TX slots, the reports and the queue together, as the driver uses them.
struct SlotDriver {
    opd2515_dp::TxSlots<16u> slots = {};
    opd2515_dp::TxReports<16u> reports = {};
    AwdlUniQueue *q = nullptr;
    const AwdlEngineState *st = nullptr;
    uint32_t slot[32] = {}, n = 0u, freed = 0u, slept = 0u, lateAt = ~0u; // lateAt: sleeps after which the rest completes
    uint64_t ms = 0u;
    bool     locked = false, ok = true;

    void lock() { assert(!locked); locked = true; }
    void unlock() { assert(locked); locked = false; }
    void free(uint8_t *) { ++freed; }
    uint64_t nowMs() { return ms; }
    uint64_t nowUs() { return ms * 1000u + 1u; }
    uint64_t tsfUs() { return kRingT0 + ms * 1000u; }
    bool room() { return true; }
    bool ringPeer(const uint8_t *) { return true; }
    bool sendOffchan(const uint8_t *, uint32_t, uint32_t, uint32_t *) { assert(false); return false; }
    bool sendRing(const uint8_t *, uint32_t len, uint32_t *id) {
        const bool two = len > 1600u;
        const uint32_t s = slots.find(two);
        if (s >= 16u) return false;
        *id = slots.take(s, true, two, true);
        slot[n++] = s;
        return true;
    }
    void complete(uint32_t s, bool good) {
        const auto d = slots.release(s);
        if (d.reportId != 0u) reports.push({ d.reportId, 0u, static_cast<uint8_t>(good ? 0u : 1u), nowUs() });
    }
    void collect() {
        if (slept >= lateAt) {
            for (uint32_t k = 0u; k < n; ++k) complete(slot[k], ok);
        }
        opd2515_dp::TxReport r = {};
        while (reports.pending()) {
            assert(reports.pop(&r));
            uint8_t *done[2] = {};
            lock();
            freed += q->ringReport(r.id, r.reason == 0u, false, *st, ms, nowUs(), tsfUs(), done);
            unlock();
        }
    }
    void sleepMs(uint32_t t) { assert(!locked); ++slept; ms += t; }
};

void test_ring_driver() {
    static uint8_t raw[6][1600], scratch[kAwdlUniScratch];
    static AwdlUniQueue q;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kOnSeq, 500u, 64u * 5u, 64u, kRingT0) != nullptr);
    uint32_t len = 0u;
    for (uint32_t k = 0u; k < 6u; ++k) {
        uint8_t eth[1514] = {};
        memcpy(eth, kPhaseA, 6u); memcpy(eth + 6u, kPhaseSelf, 6u); eth[12] = 0x86u; eth[13] = 0xddu;
        len = encapEthToAwdlRaw80211(eth, sizeof(eth), kAwdlBssid, 0u, 0u, raw[k], sizeof(raw[k]));
        assert(memcmp(raw[k] + 4u, kPhaseA, 6u) == 0); // the driver notes the receiver from here
    }
    static SlotDriver d;
    const auto fresh = [&](uint32_t amsdu) {
        q = AwdlUniQueue{};
        q.ringOn = true;
        q.tune.amsdu = amsdu;
        knowAway(q, 40u, 35u);
        d = SlotDriver{};
        d.q = &q; d.st = &st;
        while ((kRingT0 / 1000u + d.ms) * 1000u / kAwdlTuUs % 100u != 80u) ++d.ms;
        for (uint8_t *f : raw) assert(q.add(kPhaseA, f, static_cast<uint16_t>(len), d.ms));
        awdlUniPump(q, st, 149u, 24u, true, false, scratch, d);
    };

    // An A-MSDU holds two slots and has one report, which frees both.
    fresh(2u);
    assert(d.n == 3u && d.slots.held == 3u && d.slots.awdlBusy() == 6u && q.ringInFlight == 6u);
    d.complete(d.slot[1], true);
    assert(d.slots.held == 2u && d.slots.awdlBusy() == 4u && !d.slots.busy[d.slot[1]] && !d.slots.busy[d.slot[1] + 1u]);
    d.complete(d.slot[1], true); // a second completion for it means nothing
    d.collect();
    assert(d.freed == 2u && q.ringInFlight == 4u && d.slots.held == 2u);
    d.complete(d.slot[0], false);
    d.complete(d.slot[2], true);
    d.collect();
    assert(d.freed == 4u && q.count == 2u && q.ringInFlight == 0u && d.slots.awdlBusy() == 0u);

    // Restart with reports that still come: delivered frames are not sent again.
    fresh(1u);
    assert(d.n == 6u && q.ringInFlight == 6u);
    d.lateAt = 3u;
    awdlUniRestarted(q, true, d);
    assert(d.slept == 3u && d.freed == 6u && q.count == 0u && d.slots.held == 0u);
    // With reports that do not come: it waits a limited time, and all go out again. Their slots stay taken.
    fresh(1u);
    awdlUniRestarted(q, true, d);
    assert(d.slept == kAwdlRestartWaitMs / 5u && q.count == 6u && q.inFlight == 0u && d.slots.held == 6u);
    for (uint32_t k = 0u; k < 6u; ++k) assert(q.entries[k].state == AwdlUniQueue::kQueued && q.entries[k].grace);
    // A report from before the restart finds nothing and frees the slot.
    d.complete(d.slot[0], true);
    d.collect();
    assert(d.freed == 0u && q.count == 6u && d.slots.held == 5u);
    // Without the mode they are dropped, at once.
    fresh(1u);
    awdlUniRestarted(q, false, d);
    assert(d.slept == 0u && d.freed == 6u && q.count == 0u);

    // Reset of the chip: a late completion does nothing, and the next frame in the slot has another id.
    fresh(1u);
    const uint32_t s = d.slot[0], old = d.slots.reportId[s];
    d.complete(d.slot[1], true);
    d.slots.reset();
    d.reports.reset();
    d.complete(s, true);
    assert(d.slots.held == 0u && d.slots.awdlBusy() == 0u && !d.reports.pending());
    assert(d.slots.take(s, true, false, true) != old && (d.slots.reportId[s] & 0x3ffu) == s && (d.slots.reportId[s] >> 31) == 1u);
    while (q.takeAny()) {}

    // Slots go round; a pair needs two free neighbours and does not wrap. Frames of the station have no report.
    opd2515_dp::TxSlots<16u> t = {};
    assert(t.find() == 0u && t.take(0u, false) == 0u && t.held == 0u && t.awdlBusy() == 0u);
    assert(t.find() == 1u);
    t.release(0u);
    t.next = 15u;
    assert(t.find(true) == 0u);
    t.take(0u, false);
    t.take(2u, false);
    t.next = 0u;
    assert(t.find(true) == 3u && t.next == 5u);
    for (uint32_t k = 0u; k < 16u; ++k) if (!t.busy[k]) t.take(k, false);
    assert(t.find() == 16u && t.find(true) == 16u);
    const auto station = t.release(5u);
    assert(!station.awdl && station.reportId == 0u && t.find() == 5u && t.find(true) == 16u);
    assert(t.release(16u).reportId == 0u);

    // A full list of reports counts what it cannot take; order is kept across the end of the array.
    opd2515_dp::TxReports<4u> list = {};
    opd2515_dp::TxReport out = {};
    assert(!list.pending() && !list.pop(&out));
    for (uint32_t k = 0u; k < 6u; ++k) list.push({ k, 0u, 0u, 0u });
    assert(list.lost == 2u);
    for (uint32_t k = 0u; k < 2u; ++k) assert(list.pop(&out) && out.id == k);
    list.push({ 9u, 0u, 0u, 0u });
    for (uint32_t want : { 2u, 3u, 9u }) assert(list.pop(&out) && out.id == want);
    assert(!list.pending());
}

// WMI_OFFCHAN_DATA_TX as AwdlFastTx uses it: reports in the order of the hand-over, and every frame it carried is kept.
struct FastRadio {
    const AwdlEngineState *st = nullptr;
    uint32_t awayMs = 0u;       // of every 100 ms
    uint32_t awayTu = 0u;       // the first of every 100 TU, which is how long the absence of a real tablet repeats
    bool     fastWorks = true, sendOk = true, mute = false, locked = false;
    uint32_t failEvery = 0u;    // every n-th fast frame is lost
    uint64_t us = 0u, freeAt = 0u;
    uint32_t desc = 0u, sends = 0u, fastSends = 0u, freed = 0u, maxLen = 0u, arrived = 0u, orderErrs = 0u, lastNo = 0u;
    uint32_t got[4096] = {};
    struct Air { uint32_t desc, rate, len; uint64_t endUs; bool ok; uint8_t n; uint16_t no[kAwdlAmsduFrames]; };
    Air      air[kAwdlUniMaxUnreported] = {};
    uint32_t airN = 0u;

    void lock() { assert(!locked); locked = true; }
    void unlock() { assert(locked); locked = false; }
    uint64_t nowMs() { return us / 1000u; }
    uint64_t nowUs() { return us + 1u; }
    uint64_t tsfUs() { return kRingT0 + us; }
    bool room() { return true; }
    void free(uint8_t *) { ++freed; }
    bool ringPeer(const uint8_t *) { return false; }
    bool sendRing(const uint8_t *, uint32_t, uint32_t *) { assert(false); return false; }
    bool sendOffchan(const uint8_t *f, uint32_t len, uint32_t rate, uint32_t *descId) {
        assert(!locked && airN < kAwdlUniMaxUnreported);
        if (!sendOk) return false;
        Air a{ ++desc, rate, len, 0u, true, 0u, {} };
        static uint8_t eth[2048];
        AwdlDropCounters d{};
        assert(decapAwdlRaw80211Multi(f, len, eth, sizeof(eth), &d, [&](const uint8_t *e, uint32_t) {
            a.no[a.n++] = static_cast<uint16_t>(e[14] << 8 | e[15]);
        }) != 0u);
        assert(((f[24] & 0x80u) != 0u) == (a.n > 1u));
        const bool fast = rate > 0xffu || a.n > 1u;
        ++sends;
        fastSends += fast ? 1u : 0u;
        const uint64_t start = freeAt > us ? freeAt : us;
        freeAt = start + 2200u;
        a.ok = (freeAt / 1000u) % 100u >= awayMs && (kRingT0 + freeAt) / kAwdlTuUs % 100u >= awayTu && (!fast || (fastWorks && !(failEvery != 0u && fastSends % failEvery == 0u)));
        if (!a.ok) freeAt += 8000u;
        a.endUs = freeAt;
        if (len > maxLen) maxLen = len;
        *descId = a.desc;
        air[airN++] = a;
        return true;
    }
    void report(AwdlUniQueue &q) {
        while (airN && air[0].endUs <= us) {
            const Air a = air[0];
            for (uint32_t k = 1u; k < airN; ++k) air[k - 1u] = air[k];
            --airN;
            for (uint32_t m = 0u; a.ok && m < a.n; ++m) {
                ++arrived;
                ++got[a.no[m]];
                if (a.no[m] < lastNo) ++orderErrs;
                lastNo = a.no[m];
            }
            if (mute && (a.rate > 0xffu || a.n > 1u)) continue;
            uint8_t *out[kAwdlAmsduFrames] = {};
            freed += q.report(a.desc, a.ok, *st, nowMs(), nowUs(), tsfUs(), out);
        }
    }
};

void peerCaps(AwdlEngineState &st, bool ht, uint16_t htCaps, bool vht, uint32_t vhtCaps) {
    AwdlPeerEntry *p = st.findPeer(kPhaseA);
    assert(p != nullptr);
    p->hasHt = ht; p->htCaps = htCaps; p->hasVht = vht; p->vhtCaps = vhtCaps;
    p->htStreams = p->vhtStreams = 2u;
}

void test_fast_amsdu() {
    const uint32_t vht = opd2515_wmi::offchanRateCode(opd2515_wmi::kOffchanVht, 4u, 1u, 80u);
    const uint32_t ht = opd2515_wmi::offchanRateCode(opd2515_wmi::kOffchanHt, 4u, 1u, 20u);
    // What a device takes: HT capabilities bit 11 for HT, bits 0 and 1 of the VHT capabilities for VHT, 4095 bytes with OFDM.
    AwdlPeerEntry p{};
    assert(awdlAmsduLimit(nullptr, vht, 7935u) == 0u && awdlAmsduLimit(&p, vht, 7935u) == 0u);
    p.hasHt = true; p.htCaps = 0x11ceu;
    assert(awdlAmsduLimit(&p, ht, 7935u) == 3839u && awdlAmsduLimit(&p, 24u, 7935u) == 3839u && awdlAmsduLimit(&p, vht, 7935u) == 0u);
    p.htCaps = 0x19ceu;
    assert(awdlAmsduLimit(&p, ht, 7935u) == 7935u && awdlAmsduLimit(&p, ht, 3839u) == 3839u && awdlAmsduLimit(&p, 24u, 7935u) == 4065u);
    p.hasVht = true;
    assert(awdlAmsduLimit(&p, vht, 7935u) == 3839u);
    p.vhtCaps = 1u;
    assert(awdlAmsduLimit(&p, vht, 7935u) == 7935u && awdlAmsduLimit(&p, vht, 3839u) == 3839u);
    p.hasHt = false;
    assert(awdlAmsduLimit(&p, ht, 7935u) == 0u);
    // An HT or VHT frame takes at most 5484 us: at 6.5 Mbit/s two full frames fit, at 13 Mbit/s five.
    p.hasHt = true;
    uint32_t ends[6] = {};
    for (uint32_t n = 1u; n <= 5u; ++n) ends[n] = awdlAmsduEnd(ends[n - 1u], 1500u + 8u + kAwdl80211QosHdr);
    for (const auto format : { opd2515_wmi::kOffchanHt, opd2515_wmi::kOffchanVht }) {
        const uint32_t slow = awdlAmsduLimit(&p, opd2515_wmi::offchanRateCode(format, 0u, 1u, 20u), 7935u) + kAwdl80211QosHdr;
        assert(ends[2] <= slow && ends[3] > slow && 44u + (slow + 4u) * 80u / 65u + 4u <= 5484u);
        assert(awdlAmsduLimit(&p, opd2515_wmi::offchanRateCode(format, 0u, 1u, 20u), 3839u) == 3839u);
        for (const uint32_t fast : { opd2515_wmi::offchanRateCode(format, 1u, 1u, 20u), opd2515_wmi::offchanRateCode(format, 0u, 2u, 20u),
                                     opd2515_wmi::offchanRateCode(format, 0u, 1u, 40u) }) {
            assert(awdlAmsduLimit(&p, fast, 7935u) == 7935u && ends[5] <= 7935u + kAwdl80211QosHdr);
        }
    }
    p.hasHt = false;

    // The capabilities come from the device's own frames: 0x07, and element 191 in 0x11, here behind another element.
    uint8_t body[16u + 3u + 8u + 3u + 5u + 14u] = { 0x7fu, 0x00u, 0x17u, 0xf2u, 0x08u, 0x10u, 0x03u, 0x00u };
    uint8_t *t = body + 16;
    const uint8_t kHt[11] = { 0x07u, 8u, 0u, 0u, 0u, 0xefu, 0x19u, 0x17u, 0xffu, 0xffu, 0u };
    const uint8_t kVht[22] = { 0x11u, 19u, 0u, 61u, 3u, 9u, 9u, 9u, 191u, 12u, 0xb2u, 0x59u, 0x82u, 0x0fu };
    memcpy(t, kHt, sizeof(kHt));
    memcpy(t + 11, kVht, sizeof(kVht));
    ParsedAwdlAction pa{};
    AwdlDropCounters drops{};
    assert(parseAwdlActionBody(body, sizeof(body), kPhaseA, kAwdlBssid, &pa, &drops));
    assert(pa.hasHt && pa.htCaps == 0x19efu && pa.hasVht && pa.vhtCaps == 0x0f8259b2u && drops.afTruncTlv == 0u);
    AwdlEngineState seen{};
    seen.init(kPhaseSelf, "CN", 60u);
    const AwdlPeerEntry *e = seen.onRxActionBody(body, sizeof(body), kPhaseA, kAwdlBssid, -40, 5745u, 0u, 1u);
    assert(e && e->hasHt && e->htCaps == 0x19efu && e->hasVht && e->vhtCaps == 0x0f8259b2u);
    body[16u + 11u + 3u + 6u] = 13u; // the element is longer than what is left
    assert(parseAwdlActionBody(body, sizeof(body), kPhaseA, kAwdlBssid, &pa, &drops) && pa.hasHt && !pa.hasVht);

    // Tune items: off by default, two lengths only.
    AwdlUniTune tune{};
    assert(tune.offAmsdu == 1u && tune.offLen == 3839u && tune.set("offamsdu", 5u) && tune.offAmsdu == 5u && !tune.set("offamsdu", 6u));
    assert(tune.set("offlen", 7935u) && tune.offLen == 7935u && !tune.set("offlen", 5000u) && tune.offLen == 7935u && tune.set("offlen", 3839u));
    assert(tune.offSelf == 0u && !tune.set("offself", 2u) && tune.set("offself", 1u) && tune.offSelf == 1u && tune.set("offself", 0u));

    static uint8_t raw[12][1600], scratch[kAwdlUniScratch + 8u];
    static AwdlUniQueue q;
    static FastRadio r;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kOnSeq, 500u, 64u * 5u, 64u, kRingT0) != nullptr);
    uint32_t len = 0u;
    for (uint32_t k = 0u; k < 12u; ++k) {
        uint8_t eth[1514] = {};
        memcpy(eth, kPhaseA, 6u); memcpy(eth + 6u, kPhaseSelf, 6u); eth[12] = 0x86u; eth[13] = 0xddu;
        eth[15] = static_cast<uint8_t>(k);
        len = encapEthToAwdlRaw80211(eth, sizeof(eth), kAwdlBssid, 0u, 0u, raw[k], sizeof(raw[k]));
    }
    const auto run = [&](uint32_t frames, uint32_t limit, uint32_t rate, uint32_t count) {
        q = AwdlUniQueue{};
        q.tune.offAmsdu = frames;
        q.tune.offLen = limit;
        q.tune.flow = q.tune.total = 2u;
        r = FastRadio{};
        r.st = &st;
        for (uint32_t k = 0u; k < count; ++k) assert(q.add(kPhaseA, raw[k], static_cast<uint16_t>(len), 0u));
        memset(scratch + kAwdlUniScratch, 0xee, 8u);
        awdlUniPump(q, st, 149u, rate, true, false, scratch, r);
        for (uint32_t k = 0u; k < 8u; ++k) assert(scratch[kAwdlUniScratch + k] == 0xeeu);
    };
    // Off, or without the device's consent, every frame goes alone.
    run(1u, 7935u, vht, 12u);
    assert(r.sends == 2u && r.air[0].n == 1u && q.inFlight == 2u && q.mates == 0u && q.fastTx.sent == 2u && q.fastTx.noCaps == 0u);
    run(5u, 7935u, vht, 12u);
    assert(r.air[0].n == 1u && r.air[1].n == 1u && q.fastTx.noCaps == 2u);
    peerCaps(st, true, 0x19efu, true, 0x0f8259b2u);
    run(1u, 3839u, 24u, 12u);
    assert(r.fastSends == 0u && q.fastTx.sent == 0u && r.air[0].len == len && r.air[0].rate == 24u);
    // The two lengths, and OFDM in the longer one.
    run(5u, 3839u, vht, 12u);
    assert(r.air[0].n == 2u && r.air[1].n == 2u && r.air[0].len == 26u + 1532u + 1530u && r.air[0].rate == vht);
    run(5u, 7935u, 24u, 12u);
    assert(r.air[0].n == 2u && r.air[0].len + 4u <= 4095u && r.air[0].rate == 24u);
    run(3u, 7935u, vht, 12u);
    assert(r.air[0].n == 3u && r.air[1].n == 3u);
    run(5u, 7935u, 0u, 12u); // with the firmware's own rate nothing is joined
    assert(r.air[0].n == 1u && r.air[0].rate == 0u);
    run(5u, 7935u, vht, 12u);
    assert(r.sends == 2u && r.air[0].n == 5u && r.air[1].n == 5u && r.maxLen == 26u + 4u * 1532u + 1530u && r.maxLen <= kAwdlUniScratch);
    // The limit is exact: 1400 + 1400 + 1039 bytes of subframes fit in 3839, one more does not.
    for (uint32_t over = 0u; over < 2u; ++over) {
        run(3u, 3839u, vht, 0u);
        const uint32_t lens[3] = { 1412u, 1412u, 1051u + over };
        for (uint32_t k = 0u; k < 3u; ++k) assert(q.add(kPhaseA, raw[k], static_cast<uint16_t>(lens[k]), 0u));
        awdlUniPump(q, st, 149u, vht, true, false, scratch, r);
        assert(r.air[0].n == 3u - over && (over != 0u || r.air[0].len == 26u + 3839u));
    }
    // After a failure the frame that finds out whether the device is back goes alone, even one that was not sent before.
    run(5u, 7935u, vht, 0u);
    for (uint32_t k = 0u; k < 5u; ++k) assert(q.add(kPhaseA, raw[k], static_cast<uint16_t>(len), 0u));
    q.flows[0].failStreak = 1u;
    awdlUniPump(q, st, 149u, vht, true, false, scratch, r);
    assert(r.airN == 1u && r.air[0].n == 1u);
    run(5u, 7935u, vht, 12u);
    // An A-MSDU counts once in the air, and one report frees all of its frames.
    assert(q.inFlight == 2u && q.mates == 8u && q.count == 12u && q.fastTx.joined[5] == 2u);
    uint8_t *out[kAwdlAmsduFrames] = {};
    assert(q.report(r.air[0].desc, true, st, 3u, 3000u, r.tsfUs(), out) == 5u && q.count == 7u && q.inFlight == 1u && q.mates == 4u);
    for (uint32_t k = 0u; k < 5u; ++k) assert(out[k] == raw[k]);
    assert(q.report(r.air[0].desc, true, st, 3u, 3000u, r.tsfUs(), out) == 0u);
    // A failed one goes back whole, in order, and its frames go out alone at the firmware's rate.
    assert(q.report(r.air[1].desc, false, st, 6u, 6000u, r.tsfUs(), out) == 0u);
    assert(q.count == 7u && q.inFlight == 0u && q.mates == 0u && q.stats.retries == 5u && q.flows[0].failStreak == 1u);
    r.airN = 0u;
    r.us = 40000u;
    awdlUniPump(q, st, 149u, vht, true, false, scratch, r);
    assert(r.airN == 1u && r.air[0].n == 1u && r.air[0].no[0] == 5u && r.air[0].rate == 0u);
    assert(q.report(r.air[0].desc, true, st, 41u, 41000u, r.tsfUs(), out) == 1u && out[0] == raw[5]);
    // No report: after 300 ms the A-MSDU leaves its place in the air, after 2 s all its frames go.
    run(5u, 7935u, vht, 5u);
    assert(q.pick(301u, [](const uint8_t *) { return true; }) == -1 && q.inFlight == 0u && q.silent == 1u && q.mates == 4u);
    uint32_t gone = 0u;
    while (q.expire(1999u)) ++gone;
    assert(gone == 0u);
    while (q.expire(2000u)) ++gone;
    assert(gone == 5u && q.count == 0u && q.silent == 0u && q.mates == 0u && q.stats.noReport == 5u && q.fastTx.noReport == 1u);
    // The same when the interface goes down, and when a frame cannot be handed over.
    run(5u, 7935u, vht, 5u);
    gone = 0u;
    while (q.abandonSent()) ++gone;
    assert(gone == 5u && q.count == 0u && q.inFlight == 0u && q.mates == 0u);
    run(5u, 7935u, vht, 0u);
    r.sendOk = false;
    for (uint32_t k = 0u; k < 5u; ++k) assert(q.add(kPhaseA, raw[k], static_cast<uint16_t>(len), 0u));
    awdlUniPump(q, st, 149u, vht, true, false, scratch, r);
    assert(q.count == 5u && q.inFlight == 0u && q.mates == 0u && q.fastTx.sent == 0u);
    for (uint32_t k = 0u; k < 5u; ++k) assert(q.entries[k].state == AwdlUniQueue::kQueued && q.entries[k].sends == 0u);
    q.resendSent();
    while (q.takeAny()) {}

    // A frame is not taken for quicker than a single one at 24 Mbit/s, and at a fast rate not for quicker than measured.
    assert(awdlUniFrameUs(vht, 1u) == awdlUniFrameUs(24u, 1u) && awdlUniFrameUs(ht, 5u) > awdlUniFrameUs(24u, 1u));
    q = AwdlUniQueue{};
    const AwdlUniQueue::Plan slowPlan = { 24u, 1u, 3839u, false, false }, fastPlan = { vht, 5u, 7935u, true, true };
    assert(q.airUs(slowPlan) == awdlUniFrameUs(24u, 1u) && q.airUs(fastPlan) == kAwdlFastFrameUs);
    q.inFlight = 3u; q.fastInFlight = 2u;
    assert(q.airUs(slowPlan) == 2u * kAwdlFastFrameUs + 2u * awdlUniFrameUs(24u, 1u));
    assert(q.airUs(fastPlan) == 3u * kAwdlFastFrameUs + awdlUniFrameUs(24u, 1u));
    q.fastFrameUs = 4000u;
    assert(q.airUs(fastPlan) == 3u * 4000u + awdlUniFrameUs(24u, 1u));
    q = AwdlUniQueue{};
}

// 1500 frames; returns the time until the last one arrived. Nothing is lost, repeated or, without failures, out of order.
struct FastResult { uint32_t fails, level, fastSends; };
uint32_t fastTransfer(uint32_t frames, uint32_t rate, uint32_t awayMs, uint32_t failEvery, bool works, bool mute = false,
                      uint32_t awayTu = 0u, bool waitsForSelf = false, uint32_t flow = kAwdlUniFlowFlight, bool automatic = false,
                      FastResult *result = nullptr) {
    constexpr uint32_t kFrames = 1500u, kLen = 1486u;
    static uint8_t buf[kFrames][kLen], scratch[kAwdlUniScratch];
    static AwdlUniQueue q;
    static FastRadio r;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kOnSeq, 500u, 64u * 5u, 64u, kRingT0) != nullptr);
    peerCaps(st, true, 0x19efu, true, 0x0f8259b2u);
    q = AwdlUniQueue{};
    q.tune.offAmsdu = frames;
    q.tune.offLen = kAwdlAmsduLongLen;
    r = FastRadio{};
    r.st = &st; r.awayMs = awayMs; r.failEvery = failEvery; r.fastWorks = works; r.mute = mute; r.awayTu = awayTu;
    q.tune.offSelf = waitsForSelf ? 1u : 0u;
    q.tune.flow = q.tune.total = flow;
    q.autoOn = automatic;
    q.wide = true;
    if (awayTu != 0u) knowAway(q, 0u, awayTu);
    uint32_t next = 0u, t = 0u;
    for (; t < 60000u && (next < kFrames || q.count != 0u); ++t) {
        r.us = t * 1000ULL;
        while (q.expire(t)) ++r.freed;
        r.report(q);
        while (next < kFrames && q.count < 40u) {
            uint8_t eth[14] = {}, *f = buf[next];
            memcpy(eth, kPhaseA, 6u); memcpy(eth + 6u, kPhaseSelf, 6u); eth[12] = 0x86u; eth[13] = 0xddu;
            memset(f, 0, kLen);
            assert(encapEthToAwdlRaw80211(eth, sizeof(eth), kAwdlBssid, 0u, 0u, f, kLen) == kAwdlRawDataHdrLen);
            f[42] = static_cast<uint8_t>(next >> 8); f[43] = static_cast<uint8_t>(next);
            assert(q.add(kPhaseA, f, kLen, t));
            ++next;
        }
        awdlUniPump(q, st, 149u, rate, true, false, scratch, r);
    }
    assert(r.freed == kFrames && q.inFlight == 0u && q.mates == 0u && q.silent == 0u && q.fastInFlight == 0u);
    if (result) *result = { q.fastTx.fail, q.flows[0].fit.level, r.fastSends };
    for (uint32_t k = 0u; k < kFrames; ++k) assert(r.got[k] == 1u);
    if (awayMs == 0u && awayTu == 0u && failEvery == 0u && works) assert(r.orderErrs == 0u);
    const bool stops = mute || (!works && !automatic); // by itself it only lowers the rate for that device
    assert((q.fastTx.stop == kAwdlFastOn) == !stops && q.fastTx.tell == stops);
    if (q.fastTx.stop != kAwdlFastOn) {
        // Single frames at the default rate from then on.
        assert(q.firstRate(kPhaseA, rate, 100000u) == (rate > 0xffu ? kAwdlUniOfdmMbps : rate) && q.offFrames() == 1u);
        assert(r.fastSends < 120u);
    }
    return t;
}

void test_fast_transfer() {
    const uint32_t vht = opd2515_wmi::offchanRateCode(opd2515_wmi::kOffchanVht, 4u, 1u, 80u);
    const uint32_t single = fastTransfer(1u, vht, 0u, 0u, true);
    const uint32_t two = fastTransfer(2u, 48u, 0u, 0u, true), five = fastTransfer(5u, vht, 0u, 0u, true);
    assert(two < single * 55u / 100u && five < single * 25u / 100u);
    // The tablet's own absence and single losses do not end it. When nothing arrives any more it ends, and the transfer goes on.
    const uint32_t away = fastTransfer(5u, vht, 35u, 0u, true);
    assert(away < single);
    (void)fastTransfer(5u, vht, 0u, 9u, true);
    const uint32_t broken = fastTransfer(5u, vht, 0u, 0u, false), brokenRate = fastTransfer(1u, vht, 35u, 0u, false);
    assert(broken < single * 3u / 2u && brokenRate < single * 4u);
    // With the times of the absence known frames wait for its end instead of being sent again as single ones.
    const uint32_t sends = fastTransfer(5u, vht, 0u, 0u, true, false, 31u), waits = fastTransfer(5u, vht, 0u, 0u, true, false, 31u, true);
    assert(waits < sends * 3u / 4u);
    // Reports that never come end it too; the frames did arrive and are not sent again.
    (void)fastTransfer(2u, vht, 0u, 0u, true, true);

    // Failures at one time count once, a success starts the row over, and a firmware stop soon after such a frame ends it.
    AwdlFastTx f{};
    for (uint32_t k = 0u; k < AwdlFastTx::kRow - 1u; ++k) {
        assert(f.report(false, 100u * k + 50u, 100u * k + 60u, 24u) == kAwdlFastOn);
        assert(f.report(false, 100u * k + 51u, 100u * k + 61u, 24u) == kAwdlFastOn);
    }
    assert(f.row == AwdlFastTx::kRow - 1u && f.report(true, 800u, 801u, 24u) == kAwdlFastOn && f.row == 0u);
    assert(f.report(false, 900u, 901u, 24u, AwdlFastTx::kSilent) == kAwdlFastOn);
    assert(f.report(false, 902u, 903u, 24u, AwdlFastTx::kSilent) == kAwdlFastRow);
    // Every second one lost: 24 of the first 48. Every third: never. Without a limit neither.
    const auto lossy = [](uint32_t every, uint32_t limit) {
        AwdlFastTx g{};
        for (uint32_t k = 1u; k <= 1000u; ++k) {
            if (g.report(k % every != 0u, k * 10u, k * 10u + 5u, limit) != kAwdlFastOn) return k;
        }
        return 0u;
    };
    assert(lossy(2u, 24u) == 48u && lossy(3u, 24u) == 0u && lossy(2u, 0u) == 0u);
    static AwdlUniQueue q;
    q = AwdlUniQueue{};
    q.firmwareStopped(10u);
    assert(q.fastTx.stop == kAwdlFastOn);
    q.fastTx.sentMs = 1000u;
    q.firmwareStopped(1000u + AwdlFastTx::kCrashMs);
    assert(q.fastTx.stop == kAwdlFastOn);
    q.firmwareStopped(1001u);
    assert(q.fastTx.stop == kAwdlFastFirmware && q.fastTx.tell);
    assert(q.firstRate(kPhaseA, 24u | opd2515_wmi::kOffchanTypeData, 0u) == 24u && q.firstRate(kPhaseA, vht, 0u) == 24u && q.firstRate(kPhaseA, 48u, 0u) == 48u);
    q.fastTx.again();
    assert(q.firstRate(kPhaseA, vht, 0u) == vht && !q.fastTx.tell);
}

void test_auto_rate() {
    using opd2515_wmi::offchanRateCode;
    const auto vht = [](uint32_t mcs, uint32_t nss, uint32_t bw) { return offchanRateCode(opd2515_wmi::kOffchanVht, mcs, nss, bw); };
    const auto ht = [](uint32_t mcs, uint32_t nss, uint32_t bw) { return offchanRateCode(opd2515_wmi::kOffchanHt, mcs, nss, bw); };
    // The format, bandwidth and streams follow the announcement; without one nothing changes.
    AwdlPeerEntry p{};
    AwdlAutoRate a{};
    assert(a.rate(nullptr, true, 1u) == 0u && a.rate(&p, true, 1u) == 0u);
    p.hasHt = true; p.htCaps = 0x012cu; p.htStreams = 1u;
    assert(a.rate(&p, true, 1u) == ht(4u, 1u, 20u));
    p.htCaps = 0x886fu;
    assert(a.rate(&p, true, 1u) == ht(4u, 1u, 40u) && a.rate(&p, false, 1u) == ht(4u, 1u, 20u));
    p.htStreams = 0u;
    assert(a.rate(&p, true, 1u) == 0u);
    p.hasVht = true; p.vhtCaps = 0x13b1f876u; p.vhtStreams = 2u;
    assert(a.rate(&p, true, 1u) == vht(4u, 1u, 80u) && a.rate(&p, false, 1u) == vht(4u, 1u, 20u));
    // Good windows raise it, to two streams only with a device that takes them.
    uint64_t ms = 10u;
    const auto feed = [&](uint32_t n, bool ok) { for (uint32_t k = 0u; k < n; ++k, ms += 5u) a.report(ok, ms, ms + 3u, &p); };
    feed(32u, true);
    assert(a.level == 3u && a.rate(&p, true, ms) == vht(7u, 1u, 80u));
    p.vhtStreams = 1u; feed(80u, true);
    assert(a.level == 3u);
    p.vhtStreams = 2u; feed(33u, true);
    assert(a.level == 4u && a.rate(&p, true, ms) == vht(7u, 2u, 80u) && a.ups == 2u);
    // Failures at one time are one; four at different times in a row lower it, and it does not come back at once.
    ms += 5u;
    for (uint32_t k = 0u; k < 8u; ++k) a.report(false, ms, ms + 1u + k, &p);
    assert(a.level == 4u && a.fails == 1u);
    ms += 20u; feed(3u, false);
    assert(a.level == 3u && a.downs == 1u && a.waitMs == AwdlAutoRate::kWaitMs);
    const uint64_t before = ms;
    while (a.level == 3u) feed(1u, true);
    assert(ms - before >= AwdlAutoRate::kWaitMs - 20u && ms - before < AwdlAutoRate::kWaitMs + 400u && a.level == 4u);
    // One failure in eight is what the absences alone can do: it holds. Nothing arriving ends at single frames, with longer and longer tries.
    for (uint32_t k = 0u; k < 640u; ++k) feed(1u, k % 8u != 0u);
    assert(a.level == 4u && a.downs == 1u);
    feed(200u, false);
    assert(a.level == 0u && a.rate(&p, true, ms) == 0u && a.waitMs > AwdlAutoRate::kWaitMs);
    const uint64_t retry = a.upAtMs;
    assert(a.rate(&p, true, retry - 1u) == 0u && a.rate(&p, true, retry) == vht(2u, 1u, 80u) && a.level == 1u);
    for (uint32_t k = 0u; k < 12u; ++k) { ms = a.upAtMs + 1u; (void)a.rate(&p, true, ms); feed(5u, false); }
    assert(a.level == 0u && a.waitMs == AwdlAutoRate::kWaitMaxMs);

    // A level that never works is tried less and less often, however well the one below it goes in between.
    a = AwdlAutoRate{};
    ms = 10u;
    uint64_t downAt[7] = {};
    for (uint32_t downs = 0u; downs < 7u; ms += 6u) {
        a.report(a.level != 4u, ms, ms + 3u, &p);
        if (a.downs != downs) downAt[downs++] = ms;
    }
    for (uint32_t k = 1u; k < 7u; ++k) {
        const uint64_t gap = downAt[k] - downAt[k - 1u], wait = k < 5u ? AwdlAutoRate::kWaitMs << (k - 1u) : AwdlAutoRate::kWaitMaxMs;
        assert(gap >= wait && gap < wait + 400u);
    }
    // Once it does work for a while the next wait is short again.
    while (a.level != 4u) feed(1u, true);
    feed(AwdlAutoRate::kWindow * (AwdlAutoRate::kSettled - 1u), true);
    assert(a.waitMs == AwdlAutoRate::kWaitMaxMs);
    feed(AwdlAutoRate::kWindow, true);
    assert(a.level == 4u && a.waitMs == 0u);
    feed(4u, false);
    assert(a.level == 3u && a.waitMs == AwdlAutoRate::kWaitMs);

    // Each device keeps its level while others get frames; only a 17th one takes the place of the one unused for longest.
    static AwdlUniQueue q;
    q = AwdlUniQueue{};
    uint8_t frame[64] = {};
    const auto visit = [&](uint8_t id, uint64_t at) {
        const uint8_t dst[6] = { 0x02u, 0u, 0u, 0u, 0u, id };
        assert(q.add(dst, frame, sizeof(frame), at) && q.takeAny() == frame && q.count == 0u);
        for (auto &f : q.flows) {
            if (memcmp(f.dst, dst, 6u) == 0) return &f;
        }
        assert(false);
        return &q.flows[0];
    };
    auto *first = visit(1u, 10u);
    first->fit.level = 0u; first->fit.waitMs = 64000u; first->fit.upAtMs = 70000u;
    auto *second = visit(2u, 20u);
    second->fit.level = 4u;
    for (uint32_t k = 0u; k < 4u; ++k) {
        assert(visit(1u, 30u + k) == first && visit(2u, 40u + k) == second);
        assert(first->fit.level == 0u && first->fit.waitMs == 64000u && first->fit.upAtMs == 70000u && second->fit.level == 4u);
    }
    for (uint8_t id = 3u; id <= kAwdlMaxPeers; ++id) (void)visit(id, 100u + id);
    assert(visit(1u, 200u) == first && first->fit.level == 0u && second->fit.level == 4u);
    assert(visit(200u, 201u) == second && second->fit.level == AwdlAutoRate::kStart && first->fit.level == 0u);

    // The streams in the frames of a device: an octet per HT stream and two more behind, two bits per VHT stream.
    uint8_t body[16u + 12u + 17u] = { 0x7fu, 0x00u, 0x17u, 0xf2u, 0x08u, 0x10u, 0x03u, 0x00u };
    const uint8_t kTlvs[29] = { 0x07u, 9u, 0u, 0u, 0u, 0x6fu, 0x88u, 0x17u, 0xffu, 0xffu, 0u, 0u,
                                0x11u, 14u, 0u, 191u, 12u, 0x76u, 0xf8u, 0xb1u, 0x13u, 0xfau, 0xffu, 0u, 0u, 0xfau, 0xffu, 0u, 0u };
    memcpy(body + 16, kTlvs, sizeof(kTlvs));
    ParsedAwdlAction pa{};
    assert(parseAwdlActionBody(body, sizeof(body), kPhaseA, kAwdlBssid, &pa) && pa.htStreams == 2u && pa.vhtStreams == 2u);
    body[16u + 9u] = 0u; body[16u + 21u] = 0xfeu;
    assert(parseAwdlActionBody(body, sizeof(body), kPhaseA, kAwdlBssid, &pa) && pa.htStreams == 1u && pa.vhtStreams == 1u);
    body[16u + 8u] = 0u; body[16u + 21u] = 0xffu;
    assert(parseAwdlActionBody(body, sizeof(body), kPhaseA, kAwdlBssid, &pa) && pa.htStreams == 0u && pa.vhtStreams == 0u);
}

void test_auto_transfer() {
    const uint32_t rate = opd2515_wmi::offchanRateCode(opd2515_wmi::kOffchanVht, 7u, 1u, 80u);
    // The tail covers what waits in the firmware, so more frames in the air do not fail when the tablet leaves.
    FastResult two{}, eight{}, own{};
    const uint32_t few = fastTransfer(5u, rate, 0u, 0u, true, false, 31u, true, 2u, false, &two);
    const uint32_t many = fastTransfer(5u, rate, 0u, 0u, true, false, 31u, true, 8u, false, &eight);
    assert(two.fails <= 2u && eight.fails <= 2u && many < few * 11u / 10u);
    // By itself it is as fast as the best setting by hand, and several times faster than the single frames.
    const uint32_t single = fastTransfer(1u, 24u, 0u, 0u, true, false, 31u);
    const uint32_t automatic = fastTransfer(1u, 24u, 0u, 0u, true, false, 31u, false, 6u, true, &own);
    assert(automatic * 3u < single && automatic < few * 11u / 10u && own.fails <= 2u && own.level >= 3u);
    // Single losses are borne. When nothing arrives, or reports do not come, the transfer goes on with single frames.
    (void)fastTransfer(1u, 24u, 0u, 9u, true, false, 0u, false, 6u, true);
    const uint32_t plain = fastTransfer(1u, 24u, 0u, 0u, true);
    const uint32_t broken = fastTransfer(1u, 24u, 0u, 0u, false, false, 0u, false, 6u, true, &own);
    assert(own.level <= 1u && own.fastSends < 60u && broken < plain * 3u / 2u);
    (void)fastTransfer(1u, 24u, 0u, 0u, true, true, 0u, false, 6u, true);

    static uint8_t raw[12][1600], scratch[kAwdlUniScratch];
    static AwdlUniQueue q;
    static FastRadio r;
    AwdlEngineState st{};
    st.init(kPhaseSelf, "CN", 60u);
    assert(rxSync(st, kPhaseA, kOnSeq, 500u, 64u * 5u, 64u, kRingT0) != nullptr);
    uint32_t len = 0u;
    const auto run = [&](uint32_t bytes) {
        q = AwdlUniQueue{};
        q.autoOn = q.wide = true;
        r = FastRadio{};
        r.st = &st; r.us = 1000u;
        for (uint32_t k = 0u; k < 12u; ++k) {
            uint8_t eth[1514] = {};
            memcpy(eth, kPhaseA, 6u); memcpy(eth + 6u, kPhaseSelf, 6u); eth[12] = 0x86u; eth[13] = 0xddu;
            eth[15] = static_cast<uint8_t>(k);
            len = encapEthToAwdlRaw80211(eth, bytes, kAwdlBssid, 0u, 0u, raw[k], sizeof(raw[k]));
            assert(q.add(kPhaseA, raw[k], static_cast<uint16_t>(len), 0u));
        }
        awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    };
    // Without an announcement, and for short frames to any device: single frames at 24 Mbit/s, six at a time.
    run(1514u);
    assert(r.sends == kAwdlUniFlowFlight && r.fastSends == 0u && r.air[0].rate == 24u && r.air[0].n == 1u);
    peerCaps(st, true, 0x886fu, true, 0x13b1f876u);
    run(86u);
    assert(r.sends == kAwdlUniFlowFlight && r.fastSends == 0u && r.air[0].rate == 24u && r.air[0].n == 1u);
    // Full frames: A-MSDUs of five, and not more than three of them, as `tune fast` has it.
    run(1514u);
    assert(r.sends == 3u && r.air[0].n == 5u && r.air[1].n == 5u && r.air[2].n == 2u && q.fastInFlight == 3u);
    for (uint32_t k = 0u; k < 12u; ++k) assert(q.entries[k].state >= AwdlUniQueue::kSent);
    // After a firmware stop everything goes as without it.
    q.firmwareStopped(1u);
    assert(q.fastTx.stop == kAwdlFastFirmware);
    while (q.takeAny()) {}
    assert(q.fastInFlight == 0u);
    for (uint32_t k = 0u; k < 12u; ++k) assert(q.add(kPhaseA, raw[k], static_cast<uint16_t>(len), 0u));
    r.airN = r.sends = r.fastSends = 0u;
    awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
    assert(r.sends == kAwdlUniFlowFlight && r.fastSends == 0u && r.air[0].rate == 24u);

    // Close to the tablet's absence a short frame still goes out where a full one waits, but neither goes out inside.
    const auto sendsAt = [&](uint32_t bytes, uint32_t tu) {
        run(bytes);
        while (q.takeAny()) {}
        q.inFlight = q.fastInFlight = 0u;
        knowAway(q, tu, 31u);
        r.airN = r.sends = 0u;
        assert(q.add(kPhaseA, raw[0], static_cast<uint16_t>(len), 0u));
        awdlUniPump(q, st, 149u, 24u, true, false, scratch, r);
        return r.sends;
    };
    const uint32_t at = static_cast<uint32_t>(kRingT0 / kAwdlTuUs % 100u);
    assert(sendsAt(86u, (at + 3u) % 100u) == 1u && sendsAt(1514u, (at + 3u) % 100u) == 0u);
    assert(sendsAt(86u, (at + 95u) % 100u) == 0u && sendsAt(1514u, (at + 95u) % 100u) == 0u && q.blocked == kAwdlUniAway);
}

void test_rx_meter() {
    static AwdlRxMeter m;
    m = AwdlRxMeter{};
    uint8_t f[30] = { 0x88u, 0u };
    const auto note = [&](uint16_t seq, uint8_t fc1, uint8_t tid, int slot, uint64_t us, AwdlRxMeter::Desc d = {}) {
        f[1] = fc1;
        f[22] = static_cast<uint8_t>(seq << 4); f[23] = static_cast<uint8_t>(seq >> 4);
        f[24] = tid;
        m.note(f, 1546u, d, slot, us);
    };
    f[15] = 1u;
    note(4094u, 0u, 0u, 2, 1000u, { true, false, true, 0u });
    note(4095u, 0x08u, 0u, 2, 1500u, { true, true, true, 0u });
    note(0u, 0x10u, 0u, 10, 4500u, { true, true, false, 6u }); // wraps without a gap; the descriptor disagrees
    note(0u, 0x08u, 0u, 10, 4600u);
    note(4u, 0u, 0u, -1, 104600u);      // 3 skipped
    note(2u, 0x08u, 0u, 10, 104700u);   // one of them late
    note(5u, 0u, 0u, 10, 104800u);      // the late one did not move the count
    note(900u, 0u, 5u, 10, 104900u);    // another TID counts on its own
    assert(m.frames == 8u && m.retry == 3u && m.pm == 1u && m.dup == 1u && m.old == 1u && m.gaps == 1u && m.missing == 3u);
    assert(m.headTid[0] == 7u && m.headTid[5] == 1u && m.headAmpdu[0] == 2u && m.tidDiffers == 1u);
    assert(m.described == 3u && m.ampdu == 2u && m.retryDiffers == 1u && m.tid[0] == 2u && m.tid[6] == 1u);
    assert(m.slotFrames[2] == 2u && m.slotFrames[10] == 5u && m.slotBytes[2] == 3092u && m.noSlot == 1u);
    assert(m.gap[0] == 5u && m.gap[2] == 1u && m.gap[7] == 1u);
    f[4] = 0x33u;
    note(77u, 0u, 0u, 2, 105000u);
    assert(m.group == 1u && m.frames == 8u && m.slotFrames[2] == 2u);
    f[4] = 0u;
    // More senders than places: the one heard longest ago gives way, and its next frame starts over without a gap.
    for (uint8_t k = 2u; k < 12u; ++k) { f[15] = k; note(k * 100u, 0u, 0u, 2, 105000u + k); }
    f[15] = 1u;
    note(3000u, 0u, 0u, 2, 106000u);
    assert(m.gaps == 1u && m.dup == 1u && m.old == 1u);
    f[15] = 11u;
    note(1101u, 0u, 0u, 2, 106001u);
    note(1103u, 0u, 0u, 2, 106002u);
    assert(m.gaps == 2u && m.missing == 4u);

    note(100u, 0u, 0u, 2, 106003u); // 1003 back
    assert(m.gaps == 2u && m.old == 2u);

    // The descriptor's own words.
    uint32_t d[8] = {};
    d[2] = 0x60000000u | 0x400u;
    auto ri = opd2515_dp::decodeReoDestDesc(d);
    assert(ri.ampdu && !ri.mpduRetry && ri.tid == 6u);
    d[2] = 0x200u;
    ri = opd2515_dp::decodeReoDestDesc(d);
    assert(!ri.ampdu && ri.mpduRetry && ri.tid == 0u);
}

void test_rx_format() {
    // Second word of the pair at 0x28 and first of the one behind it: 11ac, MCS 7, 80 MHz, two streams.
    uint8_t buf[128] = {};
    wrLe32(buf + 0x30u, 0x03000000u | 2u << 18 | 7u << 14 | 1u << 12 | 3u << 8 | 0x55u);
    const auto t = opd2515_dp::decodeRxPktTlvs(buf);
    assert(t.phy == 3u && t.mcs == 7u && t.bw == 2u && t.nss == 2u);
    uint32_t d[8] = {};
    d[2] = 0x20000000u | 0x400u;
    opd2515_dp::RxFormatMeter m{};
    m.note(t, opd2515_dp::decodeReoDestDesc(d));
    d[2] = 0u;
    m.note(opd2515_dp::RxPktTlvInfo{}, opd2515_dp::decodeReoDestDesc(d));
    assert(m.frames == 2u && m.ampdu == 1u && m.tid[2] == 1u && m.tid[0] == 1u && m.tidAmpdu[2] == 1u && m.tidAmpdu[0] == 0u);
    assert(m.phy[3] == 1u && m.phy[0] == 1u && m.mcs[7] == 1u && m.bw[2] == 1u && m.nss[2] == 1u && m.nss[0] == 1u);
}

void test_mif_store() {
    static AwdlMifStore s;
    static uint8_t body[1400];
    uint8_t *t = body + kAwdlAfHdrLen;
    t[0] = 0x07u; t[1] = 2u; t[3] = 0xaau; t[4] = 0xbbu; // two bytes
    t[5] = 0x15u;                                         // empty
    t[8] = 0x11u; t[9] = 40u; t[11] = 191u;               // in two lines
    struct { uint32_t type, len, at, n; uint8_t first; } got[64];
    uint32_t lines = 0u, bytes = 0u;
    const auto line = [&](uint32_t type, uint32_t len, uint32_t at, const uint8_t *b, uint32_t n) {
        assert(lines < 64u && n <= AwdlMifStore::kLine);
        got[lines++] = { type, len, at, n, n ? b[0] : uint8_t{0} };
        bytes += n;
    };
    s.keep(3u, kPhaseA, body, kAwdlAfHdrLen + 51u);
    assert(!s.take(2u, kPhaseA, 1u) && !s.take(3u, kPhaseB, 1u) && !s.take(kAwdlMaxPeers, kPhaseA, 1u));
    const auto *m = s.take(3u, kPhaseA, 1u);
    assert(m && !s.take(3u, kPhaseA, AwdlMifStore::kGapMs));
    AwdlMifStore::each(*m, line);
    assert(lines == 4u && got[0].type == 7u && got[0].n == 2u && got[0].first == 0xaau && got[1].type == 0x15u && got[1].n == 0u);
    assert(got[2].n == 32u && got[2].first == 191u && got[3].at == 32u && got[3].n == 8u && got[3].len == 40u);
    // A length beyond the end, and a frame longer than the store, are cut.
    t[9] = 0xffu; t[10] = 0xffu;
    lines = bytes = 0u;
    s.keep(3u, kPhaseA, body, sizeof(body));
    AwdlMifStore::each(s.mifs[3], line);
    assert(s.mifs[3].len == sizeof(body) && bytes == 2u + AwdlMifStore::kBytes - kAwdlAfHdrLen - 11u);
    uint32_t n = 1u;
    for (uint64_t ms = 1000u; s.take(3u, kPhaseA, ms); ms += 1000u) ++n;
    assert(n == AwdlMifStore::kMaxDumps);
}

// What our MIF announces: by default the HT TLV has 8 bytes, there is no VHT TLV, and the version is 0x42.
void test_our_caps() {
    AwdlBuildActionParams p{};
    p.subtype = kAwdlSubtypeMif;
    p.srcMac = kPhaseSelf;
    uint8_t plain[512], changed[512];
    const uint8_t *v = nullptr;
    uint16_t n = 0u;
    const uint32_t from = kAwdl80211MgmtHdr + kAwdlAfHdrLen, len = buildAwdlActionFrame80211(plain, sizeof(plain), p);
    const uint8_t kHt[9] = { 0u, 0u, 0xceu, 0x11u, 0x1bu, 0xffu, 0xffu, 0u, 0u };
    assert(findAwdlTlv(plain + from, len - from, kTlvHtCaps, &v, &n) && n == 8u && memcmp(v, kHt, 8u) == 0);
    assert(!findAwdlTlv(plain + from, len - from, kTlvVhtCaps, &v, &n));
    assert(findAwdlTlv(plain + from, len - from, kTlvVersion, &v, &n) && n == 2u && v[0] == 0x42u && v[1] == 1u);
    p.caps.htLong = p.caps.vht = true;
    p.caps.version = 0x50u;
    const uint32_t more = buildAwdlActionFrame80211(changed, sizeof(changed), p);
    assert(more == len + 1u + 17u && findAwdlTlv(changed + from, more - from, kTlvHtCaps, &v, &n) && n == 9u && memcmp(v, kHt, 9u) == 0);
    assert(findAwdlTlv(changed + from, more - from, kTlvVersion, &v, &n) && v[0] == 0x50u);
    ParsedAwdlAction pa{};
    assert(parseAwdlActionBody(changed + kAwdl80211MgmtHdr, more - kAwdl80211MgmtHdr, kPhaseSelf, kAwdlBssid, &pa));
    assert(pa.hasHt && pa.htStreams == 2u && pa.hasVht && pa.vhtStreams == 2u && pa.vhtCaps == 0x31c001b0u && pa.hasVersion);
    // A PSF has no capabilities.
    p.subtype = kAwdlSubtypePsf;
    const uint32_t psf = buildAwdlActionFrame80211(changed, sizeof(changed), p);
    assert(!findAwdlTlv(changed + from, psf - from, kTlvHtCaps, &v, &n) && !findAwdlTlv(changed + from, psf - from, kTlvVhtCaps, &v, &n));
}

void test_mgmt_refusals() {
    // WMI_MGMT_TX_COMP_STATUS_TYPE applies to both the single and bundled events.
    AwdlMgmtCompletions m{};
    for (uint32_t status : {1u, 1u, 1u, 1u, 1u, 3u}) m.note(status, false);
    assert(m.refused == 0u && m.ok == 0u && m.errors == 6u && m.discard == 5u && m.noAck == 1u);
    for (unsigned i = 0u; i < 24u; ++i) m.note(3u, false);
    assert(m.refused == 0u && !AwdlRestarts{}.due(m.refused, m.ok, false, 30000u));
    for (unsigned i = 0u; i < 6u; ++i) m.note(1u, false);
    assert(m.refused == 6u && AwdlRestarts{}.due(m.refused, m.ok, false, 30000u));
    m.note(1u, true);
    assert(m.refused == 6u && m.discard == 12u);
    m.note(3u, true);
    assert(m.refused == 0u && m.noAck == 26u && m.ok == 0u);
    m.note(2u, false);
    m.note(0x10003u, false);
    assert(m.refused == 2u && m.inspect == 1u && m.other == 1u);
    m.note(0u, true);
    assert(m.refused == 0u && m.ok == 1u && m.errors == 40u);
    assert(m.errors == m.discard + m.inspect + m.noAck + m.other);
}

void test_addba_resend() {
    AwdlAddbaResponses a{};
    const auto here = [](const uint8_t *) { return true; };
    const auto agreed = [](const uint8_t *, uint8_t) { return true; };
    a.sent(kPhaseA, 7u, 0u, 0u, 64u, 0x8001u, 100u);
    assert(!a.report(0x8002u, 3u, 100u)); // another frame
    assert(a.any() && a.next(101u, agreed, here) == nullptr);
    // Four failures of one response count once towards a restart, and the resends keep their distance.
    uint32_t desc = 0x8001u;
    AwdlMgmtCompletions m{};
    uint64_t ms = 110u;
    for (uint32_t k = 1u; k <= 3u; ++k) {
        const bool resend = a.report(desc, 1u, ms);
        assert(resend == (k > 1u));
        m.note(1u, resend);
        const uint64_t gap = 30u << (k - 1u);
        assert(a.next(ms + gap - 1u, agreed, here) == nullptr);
        ms += gap;
        assert(a.next(ms, agreed, [](const uint8_t *) { return false; }) == nullptr); // the device is on another channel
        auto *i = a.next(ms, agreed, here);
        assert(i && i->token == 7u && i->tid == 0u && i->window == 64u && i->status == 0u && memcmp(i->mac, kPhaseA, 6u) == 0);
        a.resentAs(*i, desc = 0x8010u + k);
        assert(i->resends == k && a.next(ms + 500u, agreed, here) == nullptr);
        assert(!a.report(0x8001u + (k == 1u ? 0u : 0x100u), 3u, ms)); // an old report means nothing
        assert(a.next(ms + 500u, agreed, here) == nullptr);
    }
    assert(a.report(desc, 1u, ms) && !a.report(desc, 1u, ms));
    m.note(1u, true);
    assert(m.refused == 1u && m.errors == 4u && m.discard == 4u);
    assert(!a.any() && a.given == 1u && a.resent == 3u && a.next(ms + 1u, agreed, here) == nullptr);
    // Acknowledged, replaced by a new request, withdrawn, too old.
    a.sent(kPhaseA, 8u, 0u, 0u, 64u, 0x8020u, 200u);
    (void)a.report(0x8020u, 0u, 200u);
    assert(!a.any() && a.acked == 1u);
    a.sent(kPhaseA, 9u, 0u, 0u, 64u, 0x8021u, 300u);
    a.sent(kPhaseA, 10u, 0u, 37u, 64u, 0x8022u, 310u);
    (void)a.report(0x8021u, 3u, 311u);
    assert(a.next(341u, agreed, here) == nullptr);
    (void)a.report(0x8022u, 1u, 311u);
    assert(a.next(341u, agreed, here) != nullptr && a.next(341u, agreed, here)->token == 10u && a.next(341u, agreed, here)->status == 37u);
    a.forget(kPhaseA, 0u);
    assert(!a.any());
    a.sent(kPhaseB, 11u, 5u, 0u, 64u, 0x8023u, 400u);
    (void)a.report(0x8023u, 3u, 400u);
    assert(a.next(1399u, agreed, here) != nullptr && a.next(1400u, agreed, here) == nullptr && !a.any() && a.given == 2u);
    // A fifth request takes the place of the oldest.
    for (uint32_t k = 0u; k < 5u; ++k) a.sent(kPhaseA, static_cast<uint8_t>(k), static_cast<uint8_t>(k), 0u, 64u, 0x8030u + k, 2000u + k);
    (void)a.report(0x8030u, 3u, 2010u);
    assert(a.next(2040u, agreed, here) == nullptr);
    (void)a.report(0x8034u, 3u, 2010u);
    assert(a.next(2040u, agreed, here) != nullptr);

    // The peer is deleted and built again, with queues for single frames: no acceptance from before goes out.
    AwdlAddbaResponses b{};
    b.sent(kPhaseA, 1u, 0u, 0u, 64u, 0x8040u, 100u);
    b.sent(kPhaseA, 2u, 5u, 0u, 64u, 0x8041u, 100u);
    b.sent(kPhaseB, 3u, 0u, 0u, 64u, 0x8042u, 100u);
    (void)b.report(0x8040u, 1u, 100u);
    (void)b.report(0x8042u, 1u, 100u);
    b.forgetAll(kPhaseA);
    (void)b.report(0x8041u, 1u, 110u); // the deletion ends the frame that still waited
    auto *left = b.next(200u, agreed, here);
    assert(left && left->token == 3u);
    // A resend whose item is gone is still not counted when its report comes.
    b.resentAs(*left, 0x8043u);
    b.forgetAll();
    assert(!b.any() && b.resent == 1u && b.report(0x8043u, 1u, 210u) && b.next(400u, agreed, here) == nullptr);
    // Without the agreement an acceptance is dropped at once, a refusal goes out.
    const auto none = [](const uint8_t *, uint8_t) { return false; };
    b.sent(kPhaseA, 4u, 0u, 0u, 64u, 0x8044u, 500u);
    b.sent(kPhaseA, 5u, 1u, 37u, 64u, 0x8045u, 500u);
    (void)b.report(0x8044u, 1u, 500u);
    (void)b.report(0x8045u, 1u, 500u);
    left = b.next(530u, none, here);
    assert(left && left->token == 5u);
    left->used = false;
    assert(!b.any());
    // Only the queue of that TID counts.
    b.sent(kPhaseA, 6u, 3u, 0u, 64u, 0x8046u, 600u);
    (void)b.report(0x8046u, 1u, 600u);
    left = b.next(630u, [](const uint8_t *mac, uint8_t tid) { return tid == 3u && memcmp(mac, kPhaseA, 6u) == 0; }, here);
    assert(left && left->token == 6u);
}

// Sequences from wifip2pd logs (macOS 27.3): the tablet driver's US default (fillCountryChanSeq()), which wifip2pd reads from the
// driver and which the tests also use as a sequence a client sets; a Mac's idle, discovery and transfer ones with its station on
// 40; and an idle iPhone's with its station on 44.
constexpr uint8_t kSeqUsDefault[16] = { 44, 44, 44, 44, 44, 44, 0, 0, 149, 44, 44, 44, 44, 44, 0, 0 };
constexpr uint8_t kSeqMacIdle[16] = { 40, 0, 149, 0, 0, 0, 0, 0, 6, 0, 149, 0, 0, 0, 0, 0 };
constexpr uint8_t kSeqMacFind[16] = { 40, 0, 149, 0, 0, 149, 40, 40, 6, 0, 149, 0, 0, 149, 40, 40 };
constexpr uint8_t kSeqMacSend[16] = { 149, 149, 149, 0, 0, 0, 0, 0, 6, 149, 149, 0, 0, 0, 0, 0 };
constexpr uint8_t kSeqPhoneIdle[16] = { 44, 0, 149, 0, 44, 0, 0, 0, 44, 0, 149, 0, 44, 0, 0, 0 };

AwdlPark::In park_in(const uint8_t want[16], uint8_t sta, uint64_t nowMs) {
    AwdlPark::In in;
    std::memcpy(in.want, want, 16u);
    in.haveWant = true;
    in.awdlCh = 149u;
    in.staCh = sta;
    in.nowMs = nowMs;
    return in;
}

void test_park_channels() {
    assert(awdlBlock80(36u) == awdlBlock80(40u) && awdlBlock80(44u) == awdlBlock80(48u) && awdlBlock80(40u) != awdlBlock80(52u));
    assert(awdlBlock80(149u) == awdlBlock80(161u) && awdlBlock80(149u) != awdlBlock80(165u) && awdlBlock80(6u) == 0u);
    assert(awdlOnStaChan(44u, 40u) && !awdlOnStaChan(149u, 40u) && !awdlOnStaChan(0u, 40u) && !awdlOnStaChan(6u, 1u));
    assert(awdlAwaySlots(kSeqUsDefault, 149u, 40u) == 1u);
    assert(awdlAwaySlots(kSeqMacIdle, 149u, 40u) == 2u); // channel 6 is not the AWDL channel
    assert(awdlAwaySlots(kSeqMacFind, 149u, 40u) == 4u);
    assert(awdlAwaySlots(kSeqMacSend, 149u, 40u) == 5u);

    assert(awdlStartChan(kSeqUsDefault, 40u) == 149u && awdlStartChan(kSeqMacIdle, 40u) == 149u);
    assert(awdlStartChan(kSeqUsDefault, 0u) == 44u);
    uint8_t cn[16] = {}, eu[16] = {};
    uint8_t pri = 0u, sec = 0u;
    fillCountryChanSeq("CN", cn, &pri, &sec);
    fillCountryChanSeq("DE", eu, &pri, &sec);
    assert(awdlStartChan(cn, 40u) == 149u && awdlStartChan(eu, 157u) == 44u);
    assert(awdlStartChan(eu, 40u) == eu[0]); // nothing outside the station's block: slot 0 as before
}

void test_park_decision() {
    AwdlPark pk;
    // Off until turned on from the console.
    assert(pk.policy == AwdlPark::kPolicyOff);
    assert(!pk.want(park_in(kSeqUsDefault, 40u, 500u)) && pk.why == AwdlPark::kWhyOff);
    pk.setPolicy(AwdlPark::kPolicyAuto);
    // Idle: parks only once nothing has stood in the way for kCalmMs.
    assert(!pk.want(park_in(kSeqUsDefault, 40u, 1000u)) && pk.why == AwdlPark::kWhyNone);
    assert(!pk.want(park_in(kSeqUsDefault, 40u, 3999u)));
    assert(pk.want(park_in(kSeqUsDefault, 40u, 4000u)));
    pk.moved(true, true, 4000u);
    assert(pk.parked && pk.parks == 1u);
    assert(pk.want(park_in(kSeqMacIdle, 40u, 5000u)));
    // Discovery asks for four AWDL slots: back at once.
    assert(!pk.want(park_in(kSeqMacFind, 40u, 5001u)) && pk.why == AwdlPark::kWhySlots);
    pk.moved(false, true, 5001u);
    assert(!pk.parked && pk.unparks == 1u && pk.ended[AwdlPark::kWhySlots] == 1u);
    assert(!pk.want(park_in(kSeqMacSend, 40u, 9000u)) && pk.why == AwdlPark::kWhySlots);
    // Calm again from the first idle look after the transfer.
    assert(!pk.want(park_in(kSeqUsDefault, 40u, 9001u)));
    assert(pk.want(park_in(kSeqUsDefault, 40u, 12001u)));

    AwdlPark::In in = park_in(kSeqUsDefault, 40u, 20000u);
    pk.reset();
    in.traffic = true;
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyTraffic);
    in.traffic = false;
    in.action = true;
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyAction);
    in.action = false;
    in.lastDataMs = 19000u;
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyData);
    in.lastDataMs = 18000u;
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyNone); // kDataMs ago: calm starts now
    in.peerBusy = true;
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyPeer);
    in.peerBusy = false;
    // Without a sequence set through the ioctl (wifip2pd on macOS 27 sets none) the other reasons decide alone.
    pk.reset();
    in = park_in(kSeqMacSend, 40u, 21000u);
    in.haveWant = false;
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyNone);
    in.nowMs = 24000u;
    assert(pk.want(in));
    in.traffic = true;
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyTraffic);
    in.traffic = false;
    pk.reset();

    // Without a station, on the AWDL channel itself, or in its block, there is nothing to share.
    assert(!pk.want(park_in(kSeqUsDefault, 0u, 30000u)) && pk.why == AwdlPark::kWhyStation);
    assert(!pk.want(park_in(kSeqUsDefault, 149u, 30000u)) && pk.why == AwdlPark::kWhyStation);
    assert(!pk.want(park_in(kSeqUsDefault, 157u, 30000u)) && pk.why == AwdlPark::kWhyStation);

    pk.policy = AwdlPark::kPolicyOff;
    assert(!pk.want(park_in(kSeqUsDefault, 40u, 40000u)) && pk.why == AwdlPark::kWhyOff);
    pk.policy = AwdlPark::kPolicyForce;
    assert(!pk.want(park_in(kSeqMacSend, 40u, 40000u)) && pk.why == AwdlPark::kWhyNone);
    assert(pk.want(park_in(kSeqMacSend, 40u, 43000u)));

    // A failed move waits kRetryMs and leaves vdev 1 to the restart on the AWDL channel.
    pk.policy = AwdlPark::kPolicyAuto;
    pk.moved(true, false, 50000u);
    assert(!pk.parked && pk.fails == 1u);
    assert(!pk.want(park_in(kSeqUsDefault, 40u, 50000u)));
    assert(!pk.want(park_in(kSeqUsDefault, 40u, 50999u)));
    assert(!pk.want(park_in(kSeqUsDefault, 40u, 52999u)));
    assert(pk.want(park_in(kSeqUsDefault, 40u, 53000u)));
}

// Failures on one station back off 1, 2 and 4 s; after kStrikes parking stops until the station or association changes.
void test_park_strikes() {
    AwdlPark pk;
    pk.setPolicy(AwdlPark::kPolicyAuto);
    AwdlPark::In in = park_in(kSeqUsDefault, 40u, 1000u);
    in.staKey = 7u;
    assert(!pk.want(in));
    in.nowMs = 4000u;
    assert(pk.want(in));
    pk.moved(true, false, 4000u);                     // strike 1: retry at 5000
    assert(pk.strikes == 1u && pk.fails == 1u && pk.retryMs == 5000u);
    in.nowMs = 4500u;
    assert(!pk.want(in));                             // calm starts again
    in.nowMs = 7500u;
    assert(pk.want(in));
    pk.moved(true, false, 7500u);                     // strike 2: retry at 9500
    assert(pk.strikes == 2u && pk.retryMs == 9500u);
    in.nowMs = 7600u;
    assert(!pk.want(in));
    in.nowMs = 10599u;
    assert(!pk.want(in));
    in.nowMs = 10600u;
    assert(pk.want(in));                              // calm since 7600 for 3 s, past 9500
    pk.reset();
    in.nowMs = 20000u;
    assert(!pk.want(in));
    in.nowMs = 23000u;
    assert(pk.want(in));
    pk.moved(true, true, 23000u);
    assert(pk.parked);
    // Parked, the firmware refuses the frames of the visits: back, and that is strike 3.
    in.refused = true;
    in.nowMs = 24000u;
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyRefused);
    pk.moved(false, true, 24000u);
    assert(!pk.parked && pk.strikes == 3u && pk.ended[AwdlPark::kWhyRefused] == 1u);
    in.refused = false;
    in.nowMs = 60000u;
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyGaveUp);
    pk.setPolicy(AwdlPark::kPolicyForce);             // the console forgets the failures; force still needs a station
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyNone);
    pk.setPolicy(AwdlPark::kPolicyAuto);
    for (int i = 0; i < 3; ++i) pk.moved(true, false, 60000u);
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyGaveUp);
    // Another association (or channel) is tried again.
    in.staKey = 8u;
    in.nowMs = 61000u;
    assert(!pk.want(in) && pk.why == AwdlPark::kWhyNone && pk.strikes == 0u);
    in.nowMs = 64000u;
    assert(pk.want(in));
}

// DFS channels are left alone by `auto`.
void test_park_dfs() {
    assert(!awdlDfsChan(36u) && !awdlDfsChan(48u) && awdlDfsChan(52u) && awdlDfsChan(64u) && awdlDfsChan(100u));
    assert(awdlDfsChan(144u) && !awdlDfsChan(149u) && !awdlDfsChan(165u) && !awdlDfsChan(6u));
    AwdlPark pk;
    pk.setPolicy(AwdlPark::kPolicyAuto);
    uint8_t seq[16];
    std::memcpy(seq, kSeqUsDefault, 16u);
    for (uint8_t &c : seq) c = c == 44u ? 100u : c;
    assert(!pk.want(park_in(seq, 100u, 1000u)) && pk.why == AwdlPark::kWhyDfs);
    pk.setPolicy(AwdlPark::kPolicyForce);
    assert(!pk.want(park_in(seq, 100u, 1000u)) && pk.why == AwdlPark::kWhyNone);
}

// A device heard lately that is on the AWDL channel in more than three slots keeps vdev 1 there.
void test_park_peer_busy() {
    AwdlPeerEntry peers[3] = {};
    for (AwdlPeerEntry &p : peers) {
        p.inUse = true;
        p.hasChanSeq = true;
        p.lastSeenMs = 10000u;
    }
    std::memcpy(peers[0].chanSeq, kSeqPhoneIdle, 16u);
    std::memcpy(peers[1].chanSeq, kSeqMacIdle, 16u);
    std::memcpy(peers[2].chanSeq, kSeqMacFind, 16u);
    assert(!awdlPeerBusy(peers, 2u, 149u, 40u, AwdlPark::kIdleSlots, 11000u, AwdlPark::kPeerMs));
    assert(awdlPeerBusy(peers, 3u, 149u, 40u, AwdlPark::kIdleSlots, 11000u, AwdlPark::kPeerMs));
    assert(!awdlPeerBusy(peers, 3u, 149u, 40u, AwdlPark::kIdleSlots, 15000u, AwdlPark::kPeerMs)); // not heard for kPeerMs
    std::memcpy(peers[2].chanSeq, kSeqMacSend, 16u);
    assert(awdlPeerBusy(peers, 3u, 149u, 40u, AwdlPark::kIdleSlots, 11000u, AwdlPark::kPeerMs));
    peers[2].hasChanSeq = false;
    assert(!awdlPeerBusy(peers, 3u, 149u, 40u, AwdlPark::kIdleSlots, 11000u, AwdlPark::kPeerMs));
}

// Slot counter and time left in it, from the master's phase or from the device the tablet synchronises through. A slot is
// 4 AWs of 16 TU (64 TU); an extended window starts at an AW number that is a multiple of 4.
void test_sync_slot_clock() {
    const uint64_t anchor = 5000000u;      // local TSF at the start of the slot with AWs 400..403
    const uint64_t now = anchor + 70u * kAwdlTuUs + 100u; // 6 TU and 100 us into the next slot
    uint16_t seq = 0u;
    uint32_t left = 0u;

    // A slot spans 4 x 16 TU. The last 2 TU of slot 0 must not start a visit to slot 2.
    AwdlEngineState local = {};
    local.isMaster = true;
    AwdlParkVisits visits;
    visits.mask = kAwdlParkIdleMask;
    assert(local.syncSlotClock(64000u, &seq, &left));
    assert(seq == 0u && left == 2048u);
    assert(visits.plan(seq, left) == 0u);
    assert(local.syncSlotClock(65536u, &seq, &left));
    assert(seq == 1u && left == 65536u);
    assert(visits.plan(seq, left) == 0u);
    assert(local.syncSlotClock(129024u, &seq, &left));
    assert(seq == 1u && left == 2048u);
    assert(visits.plan(seq, left) == 35u && visits.lastSeq == 2u);
    assert(local.syncSlotClock(131072u, &seq, &left));
    assert(seq == 2u && left == 65536u);
    assert(visits.plan(seq, left) == 0u);

    // The 16-bit AW counter wraps after 65536 windows of 16 TU.
    constexpr uint64_t wrapUs = 65536ULL * 16u * 1024u;
    assert(local.syncSlotClock(wrapUs - 1u, &seq, &left));
    assert(seq == 16383u && left == 1024u);
    assert(local.syncSlotClock(wrapUs, &seq, &left));
    assert(seq == 0u && left == 65536u);

    AwdlEngineState a = {};
    a.isMaster = false;
    assert(!a.syncSlotClock(now, &seq, &left));
    a.hasMasterSyncPhase = true;
    a.masterAwAnchorLocalUs = anchor;
    a.masterAwAnchorSeq = 399u;            // nextAwSeq of the slot's first AW (400) less one, as onRxActionBody() keeps it
    a.masterAwPeriodTu = 16u;
    a.masterPresenceMode = 4u;
    assert(a.syncSlotClock(now, &seq, &left));
    assert(seq == 101u && left == 58u * kAwdlTuUs); // whole TUs on this path
    assert(a.syncSlotClock(anchor + 62u * kAwdlTuUs, &seq, &left));
    assert(seq == 100u && left == 2u * kAwdlTuUs);

    AwdlEngineState b = {};
    b.isMaster = false;
    const uint8_t sync[6] = { 0x02, 0, 0, 0, 0, 9 };
    std::memcpy(b.syncAddr, sync, 6u);
    b.peers[3].inUse = true;
    std::memcpy(b.peers[3].mac, sync, 6u);
    assert(!b.syncSlotClock(now, &seq, &left)); // no phase of it yet
    b.peers[3].hasPhase = true;
    b.peers[3].awAnchorLocalUs = anchor;
    b.peers[3].awAnchorSeq = 400u;         // as updatePeerPhase() rounds it
    b.peers[3].awPeriodTu = 16u;
    assert(b.syncSlotClock(now, &seq, &left));
    assert(seq == 101u && left == 58u * kAwdlTuUs - 100u);
}

void test_park_visits() {
    AwdlPeerEntry peers[3] = {};
    for (AwdlPeerEntry &p : peers) {
        p.inUse = true;
        p.hasChanSeq = true;
    }
    std::memcpy(peers[0].chanSeq, kSeqPhoneIdle, 16u);
    std::memset(peers[1].chanSeq, 149, 16u); // a device in a transfer is on the channel in any slot
    std::memcpy(peers[2].chanSeq, kSeqMacIdle, 16u);
    const uint8_t unset[16] = {}; // no sequence set through the ioctl, as with wifip2pd on macOS 27
    // The master's slots 2 and 10 first.
    assert(awdlParkVisitMask(unset, kSeqMacIdle, peers, 3u, 149u, 40u, 3u) == 0x0404u);
    assert(awdlParkVisitMask(unset, kSeqMacIdle, peers, 3u, 149u, 40u, 1u) == 0x0004u);
    // The tablet as the master: the slots the idle devices share.
    assert(awdlParkVisitMask(unset, nullptr, peers, 3u, 149u, 40u, 3u) == 0x0404u);
    // The tablet as the master and no idle device heard (none, or only busy ones): the idle Mac's slots all the same.
    assert(awdlParkVisitMask(unset, nullptr, peers, 0u, 149u, 40u, 3u) == kAwdlParkIdleMask);
    assert(awdlParkVisitMask(unset, nullptr, peers + 1, 1u, 149u, 40u, 3u) == kAwdlParkIdleMask);
    assert(awdlParkVisitMask(nullptr, nullptr, nullptr, 0u, 149u, 40u, 1u) == 0x0004u);
    assert(awdlParkVisitMask(unset, nullptr, nullptr, 0u, 149u, 40u, 0u) == 0u);
    // A sequence a client set: its slot 8 after the master's, and before the idle devices' when the tablet is the master.
    assert(awdlParkVisitMask(kSeqUsDefault, kSeqMacIdle, peers, 3u, 149u, 40u, 3u) == 0x0504u);
    assert(awdlParkVisitMask(kSeqUsDefault, nullptr, peers, 3u, 149u, 40u, 2u) == 0x0104u);
    // A set sequence with nothing on the AWDL channel names no slot either.
    const uint8_t none[16] = { 44, 44, 44, 44, 44, 44, 44, 44, 44, 44, 44, 44, 44, 44, 44, 44 };
    assert(awdlParkVisitMask(none, nullptr, peers + 1, 1u, 149u, 40u, 3u) == kAwdlParkIdleMask);

    // The announced sequence: the visited slots, nothing elsewhere; a set sequence adds its station slots.
    uint8_t adv[16] = {};
    awdlParkAdvert(0x0404u, unset, 149u, 40u, adv);
    const uint8_t idle[16] = { 0, 0, 149, 0, 0, 0, 0, 0, 0, 0, 149, 0, 0, 0, 0, 0 };
    assert(std::memcmp(adv, idle, 16u) == 0);
    awdlParkAdvert(0x0504u, kSeqUsDefault, 149u, 40u, adv);
    const uint8_t expect[16] = { 44, 44, 149, 44, 44, 44, 0, 0, 149, 44, 149, 44, 44, 44, 0, 0 };
    assert(std::memcmp(adv, expect, 16u) == 0);
}

void test_park_visit_times() {
    AwdlParkVisits v;
    v.mask = 0x0004u; // slot 2
    assert(v.dwellMs == 32u && v.leadUs == 3000u);
    assert(v.plan(17u, 10000u) == 0u);      // slot 1, 10 ms before slot 2
    assert(v.plan(17u, 2500u) == 35u);      // the lead: from now through 32 ms of slot 2
    assert(v.plan(17u, 1000u) == 0u);       // once
    assert(v.plan(18u, kAwdlSlotUs - 5000u) == 0u);
    // A visit that missed its start goes while 20 ms of the dwell are left.
    assert(v.plan(34u, kAwdlSlotUs - 7000u) == 25u);
    v.have = false;
    assert(v.plan(34u, kAwdlSlotUs - 13000u) == 0u);
    // Slot numbers wrap.
    v.mask = 0x0001u;
    v.have = false;
    assert(v.plan(0xffffu, 1000u) == 33u);
    assert(v.plan(0u, kAwdlSlotUs - 1000u) == 0u);
}

// awdl0 marked down turns AWDL off whatever wifip2pd asks for; up resumes what it asked for.
void test_iface_down() {
    static struct sheng_awdl_ioctl_state st;
    const uint8_t mac[6] = { 0x02, 0, 0, 0, 0, 1 };
    sheng_awdl_state_init(&st, mac);
    struct Seen { int configures, lastEnable, link; uint32_t demand; } seen = { 0, -1, -1, 99u };
    struct sheng_awdl_ops ops = {};
    ops.ctx = &seen;
    ops.configure = [](void *c, int enable, uint32_t, const uint8_t *) -> int {
        auto *s = static_cast<Seen *>(c);
        s->configures++;
        s->lastEnable = enable;
        return 0;
    };
    ops.set_link = [](void *c, int up) { static_cast<Seen *>(c)->link = up; };
    ops.set_demand = [](void *c, uint32_t n) { static_cast<Seen *>(c)->demand = n; };
    st.sync_requested = 1u;
    sheng_awdl_sync_hardware(&st, &ops);
    assert(seen.configures == 1 && seen.lastEnable == 1 && seen.link == 1 && seen.demand == 0u);
    sheng_awdl_handle_iface(&st, &ops, 0);
    assert(seen.configures == 2 && seen.lastEnable == 0 && seen.link == 0 && st.iface_down == 1u);
    const char uid[] = "com.apple.airdrop";
    const uint8_t peer[6] = { 0x02, 0, 0, 0, 0, 2 };
    sheng_awdl_traffic_update(&st, uid, sizeof(uid) - 1u, peer, 1);
    sheng_awdl_sync_hardware(&st, &ops);
    assert(seen.configures == 2 && seen.demand == st.peer_traffic_active && st.peer_traffic_active == 1u);
    sheng_awdl_handle_iface(&st, &ops, 1);
    assert(seen.configures == 3 && seen.lastEnable == 1 && seen.link == 1 && st.iface_down == 0u);
    sheng_awdl_handle_iface(&st, &ops, 1);
    assert(seen.configures == 3);
}

// The country's default sequence is the driver's own; only one set through APPLE80211_IOC_AWDL_SYNC_CHANNEL_SEQUENCE is a
// request that parking follows.
void test_chanseq_requested() {
    static struct sheng_awdl_ioctl_state st;
    const uint8_t mac[6] = { 0x02, 0, 0, 0, 0, 1 };
    sheng_awdl_state_init(&st, mac);
    struct Seen { int calls, requested; uint16_t freqs[16]; size_t count; } seen = { 0, -1, {}, 0u };
    struct sheng_awdl_ops ops = {};
    ops.ctx = &seen;
    ops.set_chanseq = [](void *c, const uint16_t *f, size_t n, int requested) -> int {
        auto *s = static_cast<Seen *>(c);
        s->calls++;
        s->requested = requested;
        s->count = n;
        std::memcpy(s->freqs, f, (n < 16u ? n : 16u) * sizeof(uint16_t));
        return 0;
    };
    const struct sheng_awdl_errnos errnos = { 22, 45 };
    int32_t reqVal = 0;
    uint8_t cc[4] = { 'U', 'S', 0, 0 };
    uint32_t len = sizeof(cc);
    assert(sheng_awdl_handle_ioctl(&st, &ops, &errnos, 1, SHENG_A80211_COUNTRY_CODE, &reqVal, &len, cc, sizeof(cc)) == 0);
    assert(seen.calls == 1 && seen.requested == 0 && seen.count == 16u && seen.freqs[0] == 5220u && seen.freqs[2] == 5745u);
    assert(seen.freqs[1] == 0u && seen.freqs[8] == 2437u && st.chanseq[10] == 149u && !st.custom_chanseq);

    // apple80211_awdl_sync_channel_sequence, version 1: 16 slots of apple80211_channel from +12.
    uint8_t wire[SHENG_AWDL_CHANSEQ_WIRE_BYTES] = {};
    const uint32_t ver = 1u;
    std::memcpy(wire, &ver, 4u);
    wire[4] = 3u;
    wire[5] = 16u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        const uint32_t ch[3] = { 1u, kSeqMacIdle[i], kSeqMacIdle[i] ? (kSeqMacIdle[i] > 14u ? 0x10u : 0x08u) | 0x02u : 0u };
        std::memcpy(wire + 12u + i * 12u, ch, sizeof(ch));
    }
    len = sizeof(wire);
    assert(sheng_awdl_handle_ioctl(&st, &ops, &errnos, 1, SHENG_A80211_AWDL_SYNC_CHANSEQ, &reqVal, &len, wire, sizeof(wire)) == 0);
    assert(seen.calls == 2 && seen.requested == 1 && seen.count == 16u && seen.freqs[0] == 5200u && seen.freqs[2] == 5745u);
    assert(seen.freqs[8] == 2437u && seen.freqs[1] == 0u && st.custom_chanseq);

    // A requested sequence stays when the country changes.
    cc[0] = 'D';
    cc[1] = 'E';
    len = sizeof(cc);
    assert(sheng_awdl_handle_ioctl(&st, &ops, &errnos, 1, SHENG_A80211_COUNTRY_CODE, &reqVal, &len, cc, sizeof(cc)) == 0);
    assert(seen.calls == 2);

    // A sequence without any channel withdraws it: the country's default is in force again, not as a request.
    uint8_t empty[16] = {};
    len = sizeof(empty);
    assert(sheng_awdl_handle_ioctl(&st, &ops, &errnos, 1, SHENG_A80211_AWDL_SYNC_CHANSEQ, &reqVal, &len, empty, sizeof(empty)) == 0);
    assert(seen.calls == 3 && seen.requested == 0 && seen.count == 16u && !st.custom_chanseq);
    uint8_t de[16] = {};
    uint16_t deFreqs[16] = {};
    uint32_t m = 0u, sec = 0u;
    sheng_awdl_country_defaults(st.country_code, &m, &sec, de, deFreqs);
    assert(std::memcmp(st.chanseq, de, 16u) == 0 && std::memcmp(seen.freqs, deFreqs, sizeof(deFreqs)) == 0);
    // Without a client's sequence an empty one changes nothing, and a new country applies again.
    assert(sheng_awdl_handle_ioctl(&st, &ops, &errnos, 1, SHENG_A80211_AWDL_SYNC_CHANSEQ, &reqVal, &len, empty, sizeof(empty)) == 0);
    assert(seen.calls == 3);
    cc[0] = 'U';
    cc[1] = 'S';
    len = sizeof(cc);
    assert(sheng_awdl_handle_ioctl(&st, &ops, &errnos, 1, SHENG_A80211_COUNTRY_CODE, &reqVal, &len, cc, sizeof(cc)) == 0);
    assert(seen.calls == 4 && seen.requested == 0);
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
    test_service_tlvs_too_long();
    test_hw_peer_slots();
    test_shared_80mhz_block();
    test_peer_phase();
    test_shared_channel_wait();
    test_shared_channel_devices();
    test_unicast_queue();
    test_unicast_queue_lost_report();
    test_unicast_queue_address_change();
    test_phase_after_tsf_jump();
    test_unicast_pump();
    test_unicast_tune();
    test_unicast_rate_fallback();
    test_unicast_meter();
    test_unicast_mac_schedules();
    test_cold_device();
    test_self_away();
    test_ring_pump();
    test_ring_resend();
    test_ring_health();
    test_ring_amsdu();
    test_ring_transfer();
    test_hw_peer_kicked();
    test_ring_queue_limit();
    test_dead_device();
    test_restarts();
    test_vdev_flag();
    test_vdev_flag_needed();
    test_rate_control_reset();
    test_path_tally();
    test_hw_peer_wanted();
    test_en0_narrow();
    test_ring_driver();
    test_fast_amsdu();
    test_fast_transfer();
    test_auto_rate();
    test_auto_transfer();
    test_rx_meter();
    test_rx_format();
    test_mif_store();
    test_our_caps();
    test_mgmt_refusals();
    test_addba_resend();
    test_park_channels();
    test_park_decision();
    test_park_strikes();
    test_park_dfs();
    test_park_peer_busy();
    test_sync_slot_clock();
    test_park_visits();
    test_park_visit_times();
    test_iface_down();
    test_chanseq_requested();
    std::printf("PASS: awdl_host_test (AP/RAW guard + PSF/MIF + SUI + 16TU Sync + RSSI guard + RAW802.11<->Eth + TSF + LRU + IOUC ring + Core IOCTL + Continuity priority ASan+UBSan) 100%% OK!\n");
    return 0;
}
