// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host C++ unit test suite for OPD2515 Bluetooth H4 / QCA IBS /
// Orne NVM / macOS 27.3 bluetoothd shims / BLE 5.0+ lerdy / silent-peripheral lesec.
// Compiles directly against board/opd2515/package/Opd2515BtProto.h under ASan+UBSan.
#include "Opd2515BtProto.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

namespace {

struct EmitLog {
    std::vector<std::vector<uint8_t>> pkts;
    static void emit(void *ctx, const uint8_t *p, uint32_t n) {
        auto *self = static_cast<EmitLog *>(ctx);
        self->pkts.emplace_back(p, p + n);
    }
};

void test_nvm_patcher() {
    // Type 4 wrapper -> Type 2 inner payload with tag 17, tag 27, tag 2
    uint8_t nv[8 + (12 + 4) + (12 + 2) + (12 + 6)] = {};
    const uint32_t innerLen = (12 + 4) + (12 + 2) + (12 + 6);
    nv[0] = 4u; // wrapper
    nv[4] = 2u; // NVM TLV
    nv[5] = innerLen & 0xffu;
    nv[6] = (innerLen >> 8) & 0xffu;
    nv[7] = (innerLen >> 16) & 0xffu;
    // Tag 17 (len 4)
    nv[8] = 17u; nv[10] = 4u; nv[8 + 12] = 0x15u; nv[8 + 13] = 0x00u;
    // Tag 27 (len 2)
    uint32_t off27 = 8 + 16;
    nv[off27] = 27u; nv[off27 + 2] = 2u; nv[off27 + 12] = 0x00u;
    // Tag 2 (len 6)
    uint32_t off2 = off27 + 14;
    nv[off2] = 2u; nv[off2 + 2] = 6u;

    const uint8_t mac[6] = { 0x02, 0x25, 0x15, 0x07, 0x75, 0x01 };
    uint32_t flags = opd_bt_patch_orne_nvm(nv, sizeof(nv), true, true, 0x11u, mac);
    assert(flags == 7u);
    assert(nv[8 + 12] == 0x95u); // bit 7 IBS ON
    assert(nv[8 + 13] == 0x11u); // 3.2 Mbaud
    assert(nv[off27 + 12] == 0x01u); // sleep ON
    assert(nv[off2 + 12] == 0x01u && nv[off2 + 17] == 0x02u); // LSB-first BD_ADDR

    // Disable IBS & sleep -> clears bit 7 and bit 0
    flags = opd_bt_patch_orne_nvm(nv, sizeof(nv), false, false, 0x11u, nullptr);
    assert(flags == 3u);
    assert(nv[8 + 12] == 0x15u);
    assert(nv[off27 + 12] == 0x00u);

    // Truncated/malformed NVM must never read OOB
    uint8_t tiny[4] = { 4, 0, 0, 0 };
    assert(opd_bt_patch_orne_nvm(tiny, sizeof(tiny), true, true, 0x11u, mac) == 0u);
    uint8_t badlen[12] = { 4, 0, 0, 0, 2, 0xff, 0xff, 0, 17, 0, 4, 0 };
    assert(opd_bt_patch_orne_nvm(badlen, sizeof(badlen), true, true, 0x11u, mac) == 0u);
}

struct MockIbsLink {
    OpdBtIbs *ibs = nullptr;
    OpdBtChipFramer *framer = nullptr;
    std::vector<uint8_t> tx;
    std::vector<uint8_t> rx;
    size_t rxPos = 0;
    uint32_t ms = 1000;
    bool respondToWake = true;
    int wakeDelayRetries = 0;
    int wakesSeen = 0;

    static void tx1(void *ctx, uint8_t b) {
        auto *m = static_cast<MockIbsLink *>(ctx);
        m->tx.push_back(b);
        if (b == OPD_BT_IBS_WAKE_IND && m->respondToWake) {
            if (m->wakesSeen++ >= m->wakeDelayRetries) {
                m->rx.push_back(OPD_BT_IBS_WAKE_ACK);
            }
        }
    }
    static bool rx1(void *ctx, uint8_t *out) {
        auto *m = static_cast<MockIbsLink *>(ctx);
        if (m->rxPos >= m->rx.size()) return false;
        *out = m->rx[m->rxPos++];
        return true;
    }
    static void on_ibs(void *ctx, uint8_t b) {
        auto *m = static_cast<MockIbsLink *>(ctx);
        opd_bt_ibs_in(m->ibs, &ops(), m, b);
    }
    static void feed_rx(void *ctx, uint8_t b) {
        auto *m = static_cast<MockIbsLink *>(ctx);
        opd_bt_chip_feed_byte(m->framer, b, on_ibs, nullptr, m);
    }
    static uint32_t now_ms(void *ctx) {
        return static_cast<MockIbsLink *>(ctx)->ms;
    }
    static void pause_us(void *ctx, uint32_t us) {
        (void)us;
        static_cast<MockIbsLink *>(ctx)->ms += 25u;
    }
    static const OpdBtIbsOps &ops() {
        static const OpdBtIbsOps kOps = { tx1, rx1, feed_rx, now_ms, pause_us };
        return kOps;
    }
};

void test_symmetric_ibs() {
    OpdBtIbs ibs;
    uint8_t cbuf[OPD_BT_PKT_MAX];
    OpdBtChipFramer cf;
    opd_bt_chip_framer_init(&cf, cbuf, sizeof(cbuf));
    opd_bt_ibs_reset(&ibs, true, 1000u);

    MockIbsLink link;
    link.ibs = &ibs;
    link.framer = &cf;
    link.wakeDelayRetries = 1; // ACK arrives on 2nd retry!

    assert(opd_bt_ibs_wake(&ibs, &MockIbsLink::ops(), &link));
    assert(ibs.on && ibs.tx == 2u && ibs.wake_out == 2u && ibs.wake_retry == 1u && ibs.ack_in == 1u);

    // Chip sends 0xFE (chip->host sleep): MUST NOT clear host->chip tx==2!
    opd_bt_ibs_in(&ibs, &MockIbsLink::ops(), &link, OPD_BT_IBS_SLEEP_IND);
    assert(ibs.rx == 0u && ibs.tx == 2u && ibs.slp_in == 1u);

    // Chip sends 0xFD (chip->host wake): host immediately replies 0xFC, rx=1, tx unchanged
    size_t txBefore = link.tx.size();
    opd_bt_ibs_in(&ibs, &MockIbsLink::ops(), &link, OPD_BT_IBS_WAKE_IND);
    assert(ibs.rx == 1u && ibs.tx == 2u && ibs.wake_in == 1u && ibs.ack_out == 1u);
    assert(link.tx.size() == txBefore + 1u && link.tx.back() == OPD_BT_IBS_WAKE_ACK);

    // 2000ms idle -> host sends 0xFE and drops tx=0
    link.ms = ibs.last_tx_ms + 1999u;
    opd_bt_ibs_tick(&ibs, &MockIbsLink::ops(), &link);
    assert(ibs.tx == 2u && ibs.slp_out == 0u);
    link.ms = ibs.last_tx_ms + 2000u;
    opd_bt_ibs_tick(&ibs, &MockIbsLink::ops(), &link);
    assert(ibs.tx == 0u && ibs.slp_out == 1u && link.tx.back() == OPD_BT_IBS_SLEEP_IND);

    // 3 wakes without ACK -> safe fallback disables IBS cleanly
    link.respondToWake = false;
    assert(!opd_bt_ibs_wake(&ibs, &MockIbsLink::ops(), &link));
    assert(!ibs.on && ibs.tx == 0u && ibs.fallback_off == 1u);
    // Subsequent wakes fail open immediately
    assert(opd_bt_ibs_wake(&ibs, &MockIbsLink::ops(), &link));
}

void test_h4_framers_and_resync() {
    // Host framer: oversize ACL packet skips exact payload bytes without misparsing them
    uint8_t hbuf[OPD_BT_PKT_MAX];
    OpdBtHostFramer hf;
    opd_bt_host_framer_init(&hf, hbuf, OPD_BT_PKT_MAX);
    EmitLog hlog;
    auto onHost = [](void *ctx, uint8_t *p, uint32_t n) { EmitLog::emit(ctx, p, n); };

    // Oversize ACL len = 5000 (> 4400) containing fake 0x01 bytes inside payload
    uint8_t bigHdr[5] = { 0x02, 0x01, 0x00, 5000 & 0xff, 5000 >> 8 };
    for (uint8_t b : bigHdr) opd_bt_host_feed_byte(&hf, b, onHost, &hlog);
    assert(hf.oversize == 1u && hf.skip == 5000u);
    for (int i = 0; i < 5000; ++i) opd_bt_host_feed_byte(&hf, 0x01, onHost, &hlog);
    assert(hf.skip == 0u && hlog.pkts.empty());
    // Next real HCI_Reset parses cleanly!
    const uint8_t rst[4] = { 0x01, 0x03, 0x0c, 0x00 };
    for (uint8_t b : rst) opd_bt_host_feed_byte(&hf, b, onHost, &hlog);
    assert(hlog.pkts.size() == 1u && hlog.pkts[0].size() == 4u);

    // Large valid 4096B A2DP ACL packet fits inside 4400B buffer
    std::vector<uint8_t> bigValid(5 + 4096, 0xaa);
    bigValid[0] = 0x02; bigValid[1] = 0x05; bigValid[2] = 0x20;
    bigValid[3] = 4096 & 0xff; bigValid[4] = 4096 >> 8;
    for (uint8_t b : bigValid) opd_bt_host_feed_byte(&hf, b, onHost, &hlog);
    assert(hlog.pkts.size() == 2u && hlog.pkts[1].size() == 5u + 4096u);

    // Chip framer: 0x59 Encryption Change v2 accepted; stray 0x04 followed by IBS 0xFD routed to IBS
    uint8_t cbuf[OPD_BT_PKT_MAX];
    OpdBtChipFramer cf;
    opd_bt_chip_framer_init(&cf, cbuf, OPD_BT_PKT_MAX);
    EmitLog clog;
    std::vector<uint8_t> ibsBytes;
    auto onIbs = [](void *ctx, uint8_t b) { static_cast<std::vector<uint8_t> *>(ctx)->push_back(b); };
    auto onChip = [](void *ctx, uint8_t *p, uint32_t n) { EmitLog::emit(ctx, p, n); };

    opd_bt_chip_feed_byte(&cf, 0x04, onIbs, onChip, &ibsBytes);
    opd_bt_chip_feed_byte(&cf, 0xfd, onIbs, onChip, &ibsBytes); // stray 0x04 + real IBS WAKE_IND
    assert(cf.stray == 1u && ibsBytes.size() == 1u && ibsBytes[0] == 0xfdu);

    const uint8_t encV2[8] = { 0x04, 0x59, 0x05, 0x00, 0x05, 0x00, 0x01, 0x10 };
    for (uint8_t b : encV2) opd_bt_chip_feed_byte(&cf, b, nullptr, onChip, &clog);
    assert(clog.pkts.size() == 1u && clog.pkts[0][1] == 0x59u);
}

void test_hci_shims_and_soft_rewrite() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;

    // 1. Broadcom 0xFC79 answered locally with BCM_4378 (0x98) and recorded in vsc_stats
    uint8_t vsc[4] = { 0x01, 0x79, 0xfc, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, vsc, sizeof(vsc), 100u, EmitLog::emit, &host));
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 16u && host.pkts[0][7] == 0x98u);
    uint8_t vsc2[8] = { 0x01, 0x57, 0xfd, 0x04, 0x01, 0xaa, 0xbb, 0xcc };
    assert(!opd_bt_process_host_pkt(&e, vsc2, sizeof(vsc2), 101u, EmitLog::emit, &host));
    assert(!opd_bt_process_host_pkt(&e, vsc2, sizeof(vsc2), 102u, EmitLog::emit, &host));
    assert(e.vsc_stat_count == 2u && e.vsc_stats[0].op == 0xfc79u && e.vsc_stats[0].count == 1u);
    assert(e.vsc_stats[1].op == 0xfd57u && e.vsc_stats[1].count == 2u && e.vsc_stats[1].last_plen == 4u &&
           e.vsc_stats[1].first_p4[0] == 0x01u && e.vsc_stats[1].first_p4[3] == 0xccu);

    // 2. Selective 0x2074: bit 38 answered locally; bit 32 forwarded to chip!
    uint8_t hf38[6] = { 0x01, 0x74, 0x20, 0x02, 38u, 0x01u };
    assert(!opd_bt_process_host_pkt(&e, hf38, sizeof(hf38), 100u, EmitLog::emit, &host));
    uint8_t hf32[6] = { 0x01, 0x74, 0x20, 0x02, 32u, 0x01u };
    assert(opd_bt_process_host_pkt(&e, hf32, sizeof(hf32), 100u, EmitLog::emit, &host));

    // 3. 0x0C6D Simultaneous byte cleared; 0x2001 mask widened to 0x0086fa7f
    uint8_t leHost[6] = { 0x01, 0x6d, 0x0c, 0x02, 0x01, 0x01 };
    assert(opd_bt_process_host_pkt(&e, leHost, sizeof(leHost), 100u, EmitLog::emit, &host));
    assert(leHost[5] == 0x00u);

    uint8_t leMask[12] = { 0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x3f, 0xff, 0xfb, 0x8f, 0x80 };
    assert(opd_bt_process_host_pkt(&e, leMask, sizeof(leMask), 100u, EmitLog::emit, &host));
    assert(leMask[4] == 0x7fu && leMask[5] == 0xfau && leMask[6] == 0x86u &&
           leMask[7] == 0x00u && leMask[8] == 0x00u && leMask[9] == 0x00u &&
           leMask[10] == 0x00u && leMask[11] == 0x00u);

    // 4. 0x0E soft-rewrite with exact return lengths (0x203a = 2B read, 0x203b = 1B read)
    host.pkts.clear();
    uint8_t ccBad[7] = { 0x04, 0x0e, 0x04, 0x01, 0x3a, 0x20, 0x01 };
    opd_bt_process_chip_pkt(&e, ccBad, sizeof(ccBad), 100u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 9u && host.pkts[0][2] == 6u && host.pkts[0][6] == 0u);

    // 5. 0x0F Command Status status=0x01 rewritten to 0x0E Command Complete status=0!
    host.pkts.clear();
    uint8_t csBad[7] = { 0x04, 0x0f, 0x04, 0x01, 0x01, 0x4e, 0x20 }; // 0x204e
    opd_bt_process_chip_pkt(&e, csBad, sizeof(csBad), 100u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0][1] == 0x0eu && host.pkts[0][4] == 0x4eu &&
           host.pkts[0][5] == 0x20u && host.pkts[0][6] == 0x00u);
    assert(e.chip_err_count == 2u && e.chip_errs[0].op == 0x203au && e.chip_errs[0].soft_fixed == 1u);
    assert(e.chip_errs[1].op == 0x204eu && e.chip_errs[1].soft_fixed == 1u);
    // Unhandled chip error (0x1407 status=0x02) recorded with soft_fixed=0
    uint8_t ccErr[7] = { 0x04, 0x0e, 0x04, 0x01, 0x07, 0x14, 0x02 };
    opd_bt_process_chip_pkt(&e, ccErr, sizeof(ccErr), 100u, EmitLog::emit, &host);
    assert(e.chip_err_count == 3u && e.chip_errs[2].op == 0x1407u && e.chip_errs[2].status == 0x02u && e.chip_errs[2].soft_fixed == 0u);
    opd_bt_engine_clear_vsc_stats(&e);
    assert(e.vsc_stat_count == 0u && e.chip_err_count == 0u);

    // 6. 0x1002 Read_Local_Supported_Commands patches octet 18 |= 0x0c
    host.pkts.clear();
    uint8_t sup[7 + 64] = {};
    sup[0] = 0x04; sup[1] = 0x0e; sup[2] = 68; sup[3] = 1; sup[4] = 0x02; sup[5] = 0x10; sup[6] = 0;
    opd_bt_process_chip_pkt(&e, sup, sizeof(sup), 100u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && (host.pkts[0][7 + 18] & 0x0cu) == 0x0cu);

    // 7. LE handle lifecycle: 0x3E sub 0x29 adds handle -> ACL PB rewritten & ISO retyped -> 0x03 BR/EDR evicts!
    uint8_t leConn[10] = { 0x04, 0x3e, 0x07, 0x29, 0x00, 0x05, 0x00, 0x00, 0, 0 };
    opd_bt_process_chip_pkt(&e, leConn, sizeof(leConn), 200u, EmitLog::emit, &host);
    assert(opd_bt_is_le_handle(&e, 5u));

    uint8_t aclOut[10] = { 0x02, 0x05, 0x20, 0x05, 0x00, 0x01, 0x00, 0x04, 0x00, 0x02 }; // PB=10
    assert(opd_bt_process_host_pkt(&e, aclOut, sizeof(aclOut), 210u, EmitLog::emit, &host));
    assert((aclOut[2] & 0x30u) == 0u && e.pb_fix == 1u);

    host.pkts.clear();
    uint8_t isoIn[9] = { 0x05, 0x05, 0x20, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00 };
    opd_bt_process_chip_pkt(&e, isoIn, sizeof(isoIn), 220u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0][0] == 0x02u && e.iso_fix == 1u);

    // BR/EDR Connection Complete reusing handle 5 evicts it from LE table
    uint8_t brConn[7] = { 0x04, 0x03, 0x04, 0x00, 0x05, 0x00, 0x01 };
    opd_bt_process_chip_pkt(&e, brConn, sizeof(brConn), 230u, EmitLog::emit, &host);
    assert(!opd_bt_is_le_handle(&e, 5u));
}

void test_lerdy_and_lesec() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;

    // BLE 5.0 mouse connects on handle 5 (central, role=0)
    uint8_t leConn[10] = { 0x04, 0x3e, 0x07, 0x0a, 0x00, 0x05, 0x00, 0x00, 0, 0 };
    opd_bt_process_chip_pkt(&e, leConn, sizeof(leConn), 1000u, EmitLog::emit, &host);

    // Remote features: bit 5 (DLE) + bit 8 (2M)
    uint8_t remFeat[15] = { 0x04, 0x3e, 0x0c, 0x04, 0x00, 0x05, 0x00, 0x21, 0x01, 0, 0, 0, 0, 0, 0 };
    opd_bt_process_chip_pkt(&e, remFeat, sizeof(remFeat), 1000u, EmitLog::emit, &host);
    assert(opd_bt_lerdy_waiting(&e));

    // +750ms -> synthetic LE Data Length Change (0x07, 27B/328us)
    host.pkts.clear();
    opd_bt_engine_tick(&e, 1750u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 14u &&
           host.pkts[0][1] == 0x3eu && host.pkts[0][3] == 0x07u && e.lerdy_inj_len == 1u);

    // +1500ms -> synthetic LE PHY Update Complete (0x0C, 1M/1M)
    host.pkts.clear();
    opd_bt_engine_tick(&e, 2500u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 9u &&
           host.pkts[0][1] == 0x3eu && host.pkts[0][3] == 0x0cu && e.lerdy_inj_phy == 1u);

    // Now host starts GATT ATT Exchange_MTU_Request (opcode 0x02 on CID 4): cancels lerdy step 3 AND arms lesec!
    uint8_t attMtu[12] = { 0x02, 0x05, 0x00, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x02, 0x00, 0x02 };
    assert(opd_bt_process_host_pkt(&e, attMtu, sizeof(attMtu), 2600u, EmitLog::emit, &host));
    assert(e.lerdy_host_started == 1u && !opd_bt_lerdy_waiting(&e));
    assert(opd_bt_lesec_waiting(&e));

    // +1500ms silent -> lesec injects ONE ATT Error_Response (0x01) for req 0x02, err 0x05!
    host.pkts.clear();
    opd_bt_engine_tick(&e, 4100u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 14u &&
           host.pkts[0][0] == 0x02u && host.pkts[0][9] == 0x01u &&
           host.pkts[0][10] == 0x02u && host.pkts[0][13] == 0x05u && e.lesec_injected == 1u);

    // Late duplicate ATT MTU Response (opcode 0x03) from peripheral is dropped cleanly!
    host.pkts.clear();
    uint8_t lateRsp[12] = { 0x02, 0x05, 0x20, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x03, 0x17, 0x00 };
    opd_bt_process_chip_pkt(&e, lateRsp, sizeof(lateRsp), 4200u, EmitLog::emit, &host);
    assert(host.pkts.empty() && e.lesec_dropped_late == 1u);

    // HCI_Reset (0x0C03) clears all links
    uint8_t rstCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 };
    opd_bt_process_chip_pkt(&e, rstCc, sizeof(rstCc), 4300u, EmitLog::emit, &host);
    assert(e.le_handle_count == 0u && !opd_bt_lerdy_waiting(&e) && !opd_bt_lesec_waiting(&e));
}

void test_ble_multiadv_vsc_translation() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;

    // 1. _BCM_CreateMultipleAdvInstance (0xFD48) allocates unique IDs 1, 2
    uint8_t cr1[4] = { 0x01, 0x48, 0xfd, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, cr1, sizeof(cr1), 100u, EmitLog::emit, &host));
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 8u && host.pkts[0][6] == 0x00u && host.pkts[0][7] == 1u);
    assert(!opd_bt_process_host_pkt(&e, cr1, sizeof(cr1), 101u, EmitLog::emit, &host));
    assert(host.pkts.size() == 2u && host.pkts[1][7] == 2u);

    // 2. Update random addr (0xFD4E) + SetData (0xFD4B) + Enable (0xFD4D) for instance 1 (Apple AirDrop Continuity)
    uint8_t addr1[11] = { 0x01, 0x4e, 0xfd, 0x07, 1u, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xc1 };
    assert(!opd_bt_process_host_pkt(&e, addr1, sizeof(addr1), 102u, EmitLog::emit, &host));
    uint8_t data1[37] = { 0x01, 0x4b, 0xfd, 33u, 1u, 11u, 0x02, 0x01, 0x1a, 0x07, 0xff, 0x4c, 0x00, 0x05, 0x12, 0x00, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, data1, sizeof(data1), 103u, EmitLog::emit, &host));
    uint8_t en1[6] = { 0x01, 0x4d, 0xfd, 2u, 1u, 1u };
    assert(!opd_bt_process_host_pkt(&e, en1, sizeof(en1), 104u, EmitLog::emit, &host));

    // Tick translates into Legacy LE Adv: 0x2005 -> 0x2006 -> 0x2008 -> 0x200a (1 in-flight at a time!)
    host.pkts.clear();
    opd_bt_engine_tick(&e, 110u, EmitLog::emit, &host);
    const uint16_t expectOps[4] = { 0x2005u, 0x2006u, 0x2008u, 0x200au };
    for (uint32_t i = 0; i < 4u; ++i) {
        uint8_t cmd[OPD_BT_CHIP_Q_PKT_MAX] = {};
        uint32_t len = 0u;
        assert(opd_bt_pop_chip_cmd(&e, 110u + i * 5u, cmd, &len));
        assert(opd_bt_rd16(cmd + 1u) == expectOps[i]);
        // While 1 cmd is in-flight, next pop blocks cleanly
        uint8_t dummy[OPD_BT_CHIP_Q_PKT_MAX] = {};
        uint32_t dlen = 0u;
        assert(!opd_bt_pop_chip_cmd(&e, 111u + i * 5u, dummy, &dlen));
        // Simulate chip Command Complete -> MUST be absorbed (0 leaked to host!)
        uint8_t cc[7] = { 0x04, 0x0e, 0x04, 0x01, cmd[1], cmd[2], 0x00 };
        opd_bt_process_chip_pkt(&e, cc, sizeof(cc), 112u + i * 5u, EmitLog::emit, &host);
        assert(host.pkts.empty());
    }
    assert(e.hw_adv_on == 1u && e.madv_cc_ok == 4u && e.madv_cc_err == 0u);

    // 3. Remove instance 1 (0xFD49) -> sends 0x200a disable (0x00)
    uint8_t rm1[5] = { 0x01, 0x49, 0xfd, 1u, 1u };
    assert(!opd_bt_process_host_pkt(&e, rm1, sizeof(rm1), 200u, EmitLog::emit, &host));
    opd_bt_engine_tick(&e, 210u, EmitLog::emit, &host);
    uint8_t dis[OPD_BT_CHIP_Q_PKT_MAX] = {};
    uint32_t disLen = 0u;
    assert(opd_bt_pop_chip_cmd(&e, 210u, dis, &disLen));
    assert(opd_bt_rd16(dis + 1u) == 0x200au && dis[4] == 0x00u && e.hw_adv_on == 0u);
    uint8_t disCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x0a, 0x20, 0x00 };
    opd_bt_process_chip_pkt(&e, disCc, sizeof(disCc), 212u, EmitLog::emit, &host);

    // 4. Real macOS 27.3 sequence while LE Scan (0x200C=1) is active:
    //    0xFD48 (plen=7 with random LE_Address) + 0xFD4A (plen=8 with chan_map @ p[10]) + 0xFD4B + 0xFD4D
    //    MUST bracket 0x2005 with 0x200C(0) .. 0x200C(1) so WCN7750 never returns 0x0C Command Disallowed!
    uint8_t scanOn[6] = { 0x01, 0x0c, 0x20, 0x02, 0x01, 0x01 };
    assert(opd_bt_process_host_pkt(&e, scanOn, sizeof(scanOn), 300u, EmitLog::emit, &host));
    assert(e.host_le_scan_on == 1u && e.host_le_scan_dup == 1u && e.host_cmd_inflight_cnt == 1u);
    uint8_t scanOnCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x0c, 0x20, 0x00 };
    opd_bt_process_chip_pkt(&e, scanOnCc, sizeof(scanOnCc), 301u, EmitLog::emit, &host);
    assert(e.hw_le_scan_on == 1u && e.host_cmd_inflight_cnt == 0u);

    uint8_t crAddr[11] = { 0x01, 0x48, 0xfd, 0x07, 0x01, 0x33, 0x1e, 0x03, 0x44, 0x55, 0x66 };
    host.pkts.clear();
    assert(!opd_bt_process_host_pkt(&e, crAddr, sizeof(crAddr), 305u, EmitLog::emit, &host));
    uint8_t inst = host.pkts[0][7];
    assert(inst == 1u && e.madv[0].has_addr == 1u && e.madv[0].addr[0] == 0x33u);

    uint8_t prm8[12] = { 0x01, 0x4a, 0xfd, 0x08, inst, 0x22, 0x01, 0x22, 0x01, 0x03, 0x05, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, prm8, sizeof(prm8), 306u, EmitLog::emit, &host));
    assert(e.madv[0].min_int == 0x0122u && e.madv[0].chan_map == 0x05u);
    assert(!opd_bt_process_host_pkt(&e, data1, sizeof(data1), 307u, EmitLog::emit, &host));
    assert(!opd_bt_process_host_pkt(&e, en1, sizeof(en1), 308u, EmitLog::emit, &host));

    host.pkts.clear();
    opd_bt_engine_tick(&e, 310u, EmitLog::emit, &host);
    const uint16_t expectScanBracket[6] = { 0x200cu, 0x2005u, 0x200cu, 0x2006u, 0x2008u, 0x200au };
    for (uint32_t i = 0; i < 6u; ++i) {
        uint8_t cmd[OPD_BT_CHIP_Q_PKT_MAX] = {};
        uint32_t len = 0u;
        assert(opd_bt_pop_chip_cmd(&e, 310u + i * 5u, cmd, &len));
        assert(opd_bt_rd16(cmd + 1u) == expectScanBracket[i]);
        if (i == 0u) assert(cmd[4] == 0x00u); // scan pause
        if (i == 2u) assert(cmd[4] == 0x01u && cmd[5] == 0x01u); // scan resume
        if (i == 3u) assert(cmd[9] == 0x01u && cmd[17] == 0x05u); // random own_addr + chan_map
        uint8_t cc[7] = { 0x04, 0x0e, 0x04, 0x01, cmd[1], cmd[2], 0x00 };
        opd_bt_process_chip_pkt(&e, cc, sizeof(cc), 312u + i * 5u, EmitLog::emit, &host);
    }
    assert(e.hw_adv_on == 1u && e.madv_cc_err == 0u);
}

void test_nvm_iterator() {
    // 1. Type 4 wrapper -> Type 2 inner payload with 3 tags (17, 36, 83)
    uint8_t nv[8 + (12 + 4) + (12 + 2) + (12 + 3)] = {};
    const uint32_t innerLen = (12 + 4) + (12 + 2) + (12 + 3);
    nv[0] = 4u;
    nv[4] = 2u;
    nv[5] = innerLen & 0xffu;
    nv[6] = (innerLen >> 8) & 0xffu;
    nv[7] = (innerLen >> 16) & 0xffu;
    // Tag 17 (len 4)
    nv[8] = 17u; nv[10] = 4u; nv[20] = 0x15u; nv[21] = 0x11u;
    // Tag 36 (len 2)
    uint32_t o36 = 8u + 16u;
    nv[o36] = 36u; nv[o36 + 2] = 2u; nv[o36 + 12] = 0xaa; nv[o36 + 13] = 0x55;
    // Tag 83 (len 3)
    uint32_t o83 = o36 + 14u;
    nv[o83] = 83u; nv[o83 + 2] = 3u; nv[o83 + 12] = 0x01; nv[o83 + 13] = 0x02; nv[o83 + 14] = 0x03;

    struct Seen {
        std::vector<uint16_t> ids;
        std::vector<uint16_t> lens;
        std::vector<uint8_t> firsts;
    } seen;
    auto cb = [](void *ctx, uint32_t idx, uint16_t tid, const uint8_t *d, uint16_t len) {
        auto *s = static_cast<Seen *>(ctx);
        assert(idx == s->ids.size());
        s->ids.push_back(tid);
        s->lens.push_back(len);
        s->firsts.push_back(len ? d[0] : 0u);
    };
    uint8_t wrap = 0u;
    uint32_t cnt = opd_bt_iter_orne_nvm(nv, sizeof(nv), &wrap, cb, &seen);
    assert(wrap == 4u && cnt == 3u);
    assert(seen.ids[0] == 17u && seen.lens[0] == 4u && seen.firsts[0] == 0x15u);
    assert(seen.ids[1] == 36u && seen.lens[1] == 2u && seen.firsts[1] == 0xaau);
    assert(seen.ids[2] == 83u && seen.lens[2] == 3u && seen.firsts[2] == 0x01u);
    assert(opd_bt_nvm_is_audio_tag(16u) && opd_bt_nvm_is_audio_tag(36u) && opd_bt_nvm_is_audio_tag(83u));
    assert(!opd_bt_nvm_is_audio_tag(2u));

    // 2. Direct Type 2 container (no Type 4 wrapper)
    uint8_t nv2[4 + 12 + 2] = {};
    nv2[0] = 2u; nv2[1] = 14u;
    nv2[4] = 44u; nv2[6] = 2u; nv2[16] = 0xde; nv2[17] = 0xad;
    Seen seen2;
    assert(opd_bt_iter_orne_nvm(nv2, sizeof(nv2), &wrap, cb, &seen2) == 1u);
    assert(wrap == 2u && seen2.ids[0] == 44u && seen2.firsts[0] == 0xdeu);

    // 3. Truncated / overflow lengths must never read OOB
    uint8_t bad1[6] = { 4, 0, 0, 0, 2, 0 };
    assert(opd_bt_iter_orne_nvm(bad1, sizeof(bad1), &wrap, cb, &seen2) == 0u);
    uint8_t bad2[20] = { 2, 16, 0, 0, 17, 0, 0xff, 0x00 }; // tlen=255 > remaining 4B
    Seen seen3;
    assert(opd_bt_iter_orne_nvm(bad2, sizeof(bad2), &wrap, cb, &seen3) == 0u && seen3.ids.empty());
}

void test_tx_guard_self_heal() {
    OpdBtTxGuard g;
    opd_bt_txguard_init(&g);
    assert(!opd_bt_txguard_should_skip_tx(&g));
    assert(opd_bt_txguard_tx_timeout_ms(&g, 16u) == OPD_BT_TXGUARD_BASE_TO_MS + 1u);

    // 1-2 transient failures followed by TX ok do NOT trip the fuse
    assert(!opd_bt_txguard_on_fail(&g, 1000u));
    assert(opd_bt_txguard_tx_timeout_ms(&g, 16u) == OPD_BT_TXGUARD_FAST_TO_MS + 1u);
    assert(!opd_bt_txguard_on_fail(&g, 1040u));
    assert(!g.wedged && g.consec_fail == 2u && g.trips == 0u);
    opd_bt_txguard_on_ok(&g);
    assert(g.consec_fail == 0u && !g.wedged);

    // 3 consecutive failures trip the fuse immediately, arm HW error + recovery, and short-circuit TX
    assert(!opd_bt_txguard_on_fail(&g, 2000u));
    assert(!opd_bt_txguard_on_fail(&g, 2040u));
    assert(opd_bt_txguard_on_fail(&g, 2080u));
    assert(g.wedged && g.trips == 1u && g.recover_pending && opd_bt_txguard_should_skip_tx(&g));
    assert(opd_bt_txguard_take_hw_err(&g));
    assert(!opd_bt_txguard_take_hw_err(&g)); // one-shot

    // Recovery succeeds -> clears wedged & consec_fail; fresh client right after does NOT double-recover
    opd_bt_txguard_begin_recovery(&g, 2100u);
    assert(!g.recover_pending && g.consec_recoveries == 1u);
    opd_bt_txguard_end_recovery(&g, true);
    assert(!g.wedged && g.recoveries == 1u);
    assert(!opd_bt_txguard_on_fresh_client(&g, true, 2200u));

    // Cooldown prevents immediate thrashing within 3000ms of last recovery
    assert(!opd_bt_txguard_on_fail(&g, 2500u));
    assert(!opd_bt_txguard_on_fail(&g, 2540u));
    assert(opd_bt_txguard_on_fail(&g, 2580u));
    assert(g.wedged && !g.recover_pending); // inside 3000ms cooldown

    // Fresh client after cooldown triggers clean recovery even from wedged state
    assert(!opd_bt_txguard_on_fresh_client(&g, true, 4000u)); // still < 2100 + 3000
    assert(opd_bt_txguard_on_fresh_client(&g, true, 5200u));
    assert(g.recover_pending && g.consec_recoveries == 0u);
    opd_bt_txguard_begin_recovery(&g, 5200u);
    opd_bt_txguard_end_recovery(&g, true);
    opd_bt_txguard_on_ok(&g);
    assert(g.consec_recoveries == 0u && !g.wedged);

    // Exhausting OPD_BT_TXGUARD_MAX_AUTO consecutive auto-recoveries stops runaway loops
    uint32_t t = 10000u;
    for (uint32_t k = 0u; k < OPD_BT_TXGUARD_MAX_AUTO; ++k) {
        t += 4000u;
        assert(!opd_bt_txguard_on_fail(&g, t));
        assert(!opd_bt_txguard_on_fail(&g, t + 40u));
        assert(opd_bt_txguard_on_fail(&g, t + 80u));
        assert(g.recover_pending);
        opd_bt_txguard_begin_recovery(&g, t + 100u);
        opd_bt_txguard_end_recovery(&g, true); // no healthy TX -> consec_recoveries increments
    }
    t += 4000u;
    assert(!opd_bt_txguard_on_fail(&g, t));
    assert(!opd_bt_txguard_on_fail(&g, t + 40u));
    assert(opd_bt_txguard_on_fail(&g, t + 80u));
    assert(g.wedged && !g.recover_pending); // auto-recovery budget exhausted
}

void test_sco_hfp_telemetry() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;
    assert(e.sco_conn_hdl == 0xffffu);

    // 1. Read_Buffer_Size (0x1005) CC: aclLen=1021, scoLen=240, aclNum=8, scoNum=4
    uint8_t rbs[14] = { 0x04, 0x0e, 0x0b, 0x01, 0x05, 0x10, 0x00,
                        0xfd, 0x03, 240u, 0x08, 0x00, 0x04, 0x00 };
    opd_bt_process_chip_pkt(&e, rbs, sizeof(rbs), 100u, EmitLog::emit, &host);
    assert(e.sco_buf_len == 240u && e.sco_buf_num == 4u);

    // 2. Write_Voice_Setting (0x0C26 = 0x0063 transparent) + Write_SCO_Flow_Control_Enable (0x0C2F = 1)
    uint8_t wvs[6] = { 0x01, 0x26, 0x0c, 0x02, 0x63, 0x00 };
    assert(opd_bt_process_host_pkt(&e, wvs, sizeof(wvs), 110u, EmitLog::emit, &host));
    assert(e.sco_last_voice_setting == 0x0063u);

    uint8_t sfc[5] = { 0x01, 0x2f, 0x0c, 0x01, 0x01 };
    assert(opd_bt_process_host_pkt(&e, sfc, sizeof(sfc), 115u, EmitLog::emit, &host));
    assert(e.sco_flow_ctrl_en == 1u);

    // 3. Setup_Synchronous_Connection (0x0428, 17B params, voice_setting=0x0003)
    uint8_t ssc[21] = { 0x01, 0x28, 0x04, 17u,
                        0x01, 0x00, 0x40, 0x1f, 0x00, 0x00, 0x40, 0x1f, 0x00, 0x00,
                        0x0d, 0x00, 0x03, 0x00, 0x02, 0xc0, 0x03 };
    assert(opd_bt_process_host_pkt(&e, ssc, sizeof(ssc), 120u, EmitLog::emit, &host));
    assert(e.sco_setup_cmds == 1u && e.sco_last_op == 0x0428u && e.sco_last_voice_setting == 0x0003u);

    // 4. Synchronous_Connection_Complete (0x2C): status=0, hdl=0x0002, rxLen=60, txLen=60, airMode=3 (transparent/mSBC)
    uint8_t scc[20] = { 0x04, 0x2c, 0x11, 0x00, 0x02, 0x00,
                        0xf3, 0xe3, 0xf0, 0x29, 0x98, 0xbc,
                        0x02, 0x0c, 0x02, 60u, 0x00, 60u, 0x00, 0x03 };
    opd_bt_process_chip_pkt(&e, scc, sizeof(scc), 130u, EmitLog::emit, &host);
    assert(e.sco_conn_hdl == 0x0002u && e.sco_conn_status == 0u &&
           e.sco_rx_pkt_len == 60u && e.sco_tx_pkt_len == 60u && e.sco_air_mode == 3u);

    // 5. SCO H4 TX/RX + Number_Of_Completed_Packets (0x13) for SCO handle 0x0002
    uint8_t scoOut[64] = { 0x03, 0x02, 0x00, 60u };
    assert(opd_bt_process_host_pkt(&e, scoOut, sizeof(scoOut), 140u, EmitLog::emit, &host));
    assert(e.sco_tx == 1u);
    uint8_t scoIn[64] = { 0x03, 0x02, 0x00, 60u };
    opd_bt_process_chip_pkt(&e, scoIn, sizeof(scoIn), 145u, EmitLog::emit, &host);
    assert(e.sco_rx == 1u);

    uint8_t nocp[12] = { 0x04, 0x13, 0x09, 0x02,
                         0x01, 0x00, 0x05, 0x00,  // ACL handle 1 (ignored for sco_nocp)
                         0x02, 0x00, 0x03, 0x00 }; // SCO handle 2 (+3)
    opd_bt_process_chip_pkt(&e, nocp, sizeof(nocp), 150u, EmitLog::emit, &host);
    assert(e.sco_nocp == 3u);

    // 6. Disconnection Complete (0x05) on handle 0x0002 clears sco_conn_hdl
    uint8_t disc[7] = { 0x04, 0x05, 0x04, 0x00, 0x02, 0x00, 0x13 };
    opd_bt_process_chip_pkt(&e, disc, sizeof(disc), 160u, EmitLog::emit, &host);
    assert(e.sco_conn_hdl == 0xffffu);
}

void test_sco_enh_translation_and_tag28() {
    // 1. Tag 28 (0x001C) patcher (Type 4 + Type 2 + safety)
    uint8_t nv4[8 + 12 + 4] = {};
    nv4[0] = 4u; nv4[1] = 20u;
    nv4[4] = 2u; nv4[5] = 16u;
    nv4[8] = 28u; nv4[10] = 4u;
    nv4[20] = 0x02u; nv4[21] = 0x02u; nv4[22] = 0x2cu; nv4[23] = 0x01u;
    assert(opd_bt_patch_orne_nvm_tag28_hci(nv4, sizeof(nv4)));
    assert(nv4[20] == 0x01u && nv4[21] == 0x01u && nv4[22] == 0x2cu && nv4[23] == 0x01u);

    uint8_t nv2[4 + 12 + 2] = {};
    nv2[0] = 2u; nv2[1] = 14u;
    nv2[4] = 28u; nv2[6] = 2u; nv2[16] = 0x02u; nv2[17] = 0x02u;
    assert(opd_bt_patch_orne_nvm_tag28_hci(nv2, sizeof(nv2)));
    assert(nv2[16] == 0x01u && nv2[17] == 0x01u);

    uint8_t nvShort[4 + 12 + 1] = {};
    nvShort[0] = 2u; nvShort[1] = 13u; nvShort[4] = 28u; nvShort[6] = 1u;
    assert(!opd_bt_patch_orne_nvm_tag28_hci(nvShort, sizeof(nvShort)));

    // 2. 0x0428 -> 0x043D translation: mode=1 on-chip mSBC (0x05) <-> 16kHz 16-bit Linear PCM (32000 B/s)
    const uint8_t sscMsbc[21] = {
        0x01, 0x28, 0x04, 17u,
        0x0b, 0x00,                   // handle = 0x000B
        0x40, 0x1f, 0x00, 0x00,       // tx_bw = 8000
        0x40, 0x1f, 0x00, 0x00,       // rx_bw = 8000
        0x0d, 0x00,                   // max_latency = 13ms
        0x03, 0x00,                   // voice_setting = 0x0003 (Transparent/WBS)
        0x02,                         // retrans_effort = 2
        0xc0, 0x03                    // pkt_type = 0x03C0
    };
    uint8_t enh[63] = {};
    assert(opd_bt_build_enh_sco_from_0428(sscMsbc, sizeof(sscMsbc), false, 1u, enh) == 63u);
    assert(enh[0] == 0x01u && opd_bt_rd16(enh + 1u) == 0x043du && enh[3] == 59u);
    assert(opd_bt_rd16(enh + 4u) == 0x000bu);
    assert(opd_bt_rd16(enh + 6u) == 8000u && opd_bt_rd16(enh + 10u) == 8000u);
    assert(enh[14] == 0x05u && enh[19] == 0x05u);         // airFmt = mSBC (on-chip codec!)
    assert(opd_bt_rd16(enh + 24u) == 60u && opd_bt_rd16(enh + 26u) == 60u);
    assert(opd_bt_rd16(enh + 28u) == 32000u && opd_bt_rd16(enh + 32u) == 32000u);
    assert(enh[36] == 0x04u && enh[41] == 0x04u);         // hostFmt = Linear PCM
    assert(opd_bt_rd16(enh + 46u) == 16u && opd_bt_rd16(enh + 48u) == 16u);
    assert(enh[50] == 0x02u && enh[51] == 0x02u);         // PCM fmt = 2's complement
    assert(enh[54] == 0x00u && enh[55] == 0x00u);         // Input/Output_Data_Path = HCI
    assert(opd_bt_rd16(enh + 58u) == 13u);                // Max_Latency
    assert(opd_bt_rd16(enh + 60u) == 0x03c0u);            // Packet_Type
    assert(enh[62] == 0x02u);                             // Retransmission_Effort

    // 2b. mode=2 Transparent passthrough (air=0x03, host=0x03, 8000 B/s)
    assert(opd_bt_build_enh_sco_from_0428(sscMsbc, sizeof(sscMsbc), true, 2u, enh) == 63u);
    assert(enh[14] == 0x03u && enh[19] == 0x03u && enh[36] == 0x03u && enh[41] == 0x03u);
    assert(opd_bt_rd16(enh + 28u) == 8000u && opd_bt_rd16(enh + 46u) == 8u && enh[50] == 0x00u);

    // 3. 0x0428 -> 0x043D translation (CVSD Linear PCM vs wbs_hint override vs mode=4 force CVSD)
    uint8_t sscCvsd[21];
    memcpy(sscCvsd, sscMsbc, sizeof(sscCvsd));
    sscCvsd[16] = 0x60u; sscCvsd[17] = 0x00u; // CVSD voice_setting=0x0060
    assert(opd_bt_build_enh_sco_from_0428(sscCvsd, sizeof(sscCvsd), false, 1u, enh) == 63u);
    assert(enh[14] == 0x02u && enh[19] == 0x02u);         // airFmt = CVSD
    assert(opd_bt_rd16(enh + 28u) == 16000u && opd_bt_rd16(enh + 32u) == 16000u);
    assert(enh[36] == 0x04u && enh[41] == 0x04u);         // hostFmt = Linear PCM
    assert(opd_bt_rd16(enh + 46u) == 16u && opd_bt_rd16(enh + 48u) == 16u);
    assert(enh[50] == 0x02u && enh[51] == 0x02u);         // PCM fmt = 2's complement
    assert(enh[54] == 0x00u && enh[55] == 0x00u);         // HCI data path

    // wbs_hint=true promotes even vs=0x0060 to on-chip mSBC (0x05 -> Linear PCM 32000 B/s)
    assert(opd_bt_build_enh_sco_from_0428(sscCvsd, sizeof(sscCvsd), true, 1u, enh) == 63u);
    assert(enh[14] == 0x05u && enh[36] == 0x04u && opd_bt_rd16(enh + 28u) == 32000u);

    // mode=4 forces CVSD even when vs=0x0003 & wbs_hint=true
    assert(opd_bt_build_enh_sco_from_0428(sscMsbc, sizeof(sscMsbc), true, 4u, enh) == 63u);
    assert(enh[14] == 0x02u && enh[36] == 0x04u && opd_bt_rd16(enh + 28u) == 16000u);

    // Reject short / wrong opcode
    assert(opd_bt_build_enh_sco_from_0428(sscMsbc, 20u, false, 1u, enh) == 0u);

    // 4. Broadcom 0xFD02 sets sco_wbs_hint; 0x0F CS rewrites 0x043D -> 0x0428; internal 0x0C2F CC absorbed
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;
    assert(e.sco_mode == 1u && !e.sco_wbs_hint);

    uint8_t wbsOn[6] = { 0x01, 0x02, 0xfd, 0x02, 0x01, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, wbsOn, sizeof(wbsOn), 10u, EmitLog::emit, &host));
    assert(e.sco_wbs_hint);
    assert(host.pkts.size() == 1u && host.pkts[0][6] == 0x00u);

    host.pkts.clear();
    e.sco_enh_pending = true;
    uint8_t csOk[7] = { 0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04 };
    opd_bt_process_chip_pkt(&e, csOk, sizeof(csOk), 20u, EmitLog::emit, &host);
    assert(!e.sco_enh_pending);
    assert(host.pkts.size() == 1u && opd_bt_rd16(host.pkts[0].data() + 5u) == 0x0428u);
    assert(e.chip_err_count == 0u);

    // Non-zero CS (0x12) still rewrites back to 0x0428 for bluetoothd AND records 0x043D error
    host.pkts.clear();
    e.sco_enh_pending = true;
    uint8_t csErr[7] = { 0x04, 0x0f, 0x04, 0x12, 0x01, 0x3d, 0x04 };
    opd_bt_process_chip_pkt(&e, csErr, sizeof(csErr), 30u, EmitLog::emit, &host);
    assert(!e.sco_enh_pending);
    assert(host.pkts.size() == 1u && opd_bt_rd16(host.pkts[0].data() + 5u) == 0x0428u && host.pkts[0][3] == 0x12u);
    assert(e.chip_err_count == 1u && e.chip_errs[0].op == 0x043du && e.chip_errs[0].status == 0x12u);

    // Internally-sent 0x0C2F CC is absorbed without confusing bluetoothd
    host.pkts.clear();
    e.sco_fc_pending = true;
    uint8_t fcCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x2f, 0x0c, 0x00 };
    opd_bt_process_chip_pkt(&e, fcCc, sizeof(fcCc), 40u, EmitLog::emit, &host);
    assert(!e.sco_fc_pending && host.pkts.empty());
}

void test_hci_scan_serialization_bug3() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;

    // 1. Concurrent Multi-Adv rotation + host 0x200C(0) -> 0x200B (exact Bug #3 race):
    //    Host turns scan ON and chip ACKs -> hw_le_scan_on=1
    uint8_t scanOn[6] = { 0x01, 0x0c, 0x20, 0x02, 0x01, 0x01 };
    assert(opd_bt_process_host_pkt(&e, scanOn, sizeof(scanOn), 100u, EmitLog::emit, &host));
    assert(e.host_cmd_inflight_cnt == 1u && e.hw_le_scan_on == 0u);
    uint8_t scanCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x0c, 0x20, 0x00 };
    opd_bt_process_chip_pkt(&e, scanCc, sizeof(scanCc), 101u, EmitLog::emit, &host);
    assert(e.hw_le_scan_on == 1u && e.host_cmd_inflight_cnt == 0u);

    // Multi-Adv queues [0x200C(0), 0x2005, 0x200C(1), 0x2006, 0x2008, 0x200A]
    uint8_t cr1[11] = { 0x01, 0x48, 0xfd, 0x07, 0x01, 0x11, 0x22, 0x33, 0x44, 0x55, 0xc1 };
    assert(!opd_bt_process_host_pkt(&e, cr1, sizeof(cr1), 102u, EmitLog::emit, &host));
    uint8_t en1[6] = { 0x01, 0x4d, 0xfd, 0x02, 1u, 1u };
    assert(!opd_bt_process_host_pkt(&e, en1, sizeof(en1), 103u, EmitLog::emit, &host));
    opd_bt_engine_tick(&e, 105u, EmitLog::emit, &host);

    // Pop 0x200C(0) -> madv_scan_paused=1; chip ACKs -> hw_le_scan_on=0, madv_scan_paused still 1
    uint8_t cmd[OPD_BT_CHIP_Q_PKT_MAX] = {};
    uint32_t clen = 0u;
    assert(opd_bt_pop_chip_cmd(&e, 106u, cmd, &clen));
    assert(opd_bt_rd16(cmd + 1u) == 0x200cu && cmd[4] == 0x00u && e.madv_scan_paused == 1u);
    opd_bt_process_chip_pkt(&e, scanCc, sizeof(scanCc), 107u, EmitLog::emit, &host);
    assert(e.hw_le_scan_on == 0u && e.madv_scan_paused == 1u);

    // Pop 0x2005 and ACK
    assert(opd_bt_pop_chip_cmd(&e, 108u, cmd, &clen) && opd_bt_rd16(cmd + 1u) == 0x2005u);
    uint8_t addrCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x05, 0x20, 0x00 };
    opd_bt_process_chip_pkt(&e, addrCc, sizeof(addrCc), 109u, EmitLog::emit, &host);

    // Now suppose host sends 0x200C(0) while internal 0x200C(1) is still queued in chip_q:
    // MUST purge queued 0x200C(1), locally ACK 0x200C(0) (since hw_le_scan_on==0), and clear madv_scan_paused!
    host.pkts.clear();
    uint8_t scanOff[6] = { 0x01, 0x0c, 0x20, 0x02, 0x00, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, scanOff, sizeof(scanOff), 110u, EmitLog::emit, &host));
    assert(host.pkts.size() == 1u && opd_bt_rd16(host.pkts[0].data() + 4u) == 0x200cu && host.pkts[0][6] == 0x00u);
    assert(e.host_le_scan_on == 0u && e.hw_le_scan_on == 0u && e.madv_scan_paused == 0u && e.host_cmd_inflight_cnt == 0u);

    // Next popped internal command MUST be 0x2006 (NOT stale 0x200C(1)!), and host 0x200B blocks internal pop while inflight
    uint8_t scanParam[11] = { 0x01, 0x0b, 0x20, 0x07, 0x01, 0x40, 0x00, 0x30, 0x00, 0x01, 0x00 };
    assert(opd_bt_process_host_pkt(&e, scanParam, sizeof(scanParam), 111u, EmitLog::emit, &host));
    assert(e.host_cmd_inflight_cnt == 1u);
    assert(!opd_bt_pop_chip_cmd(&e, 112u, cmd, &clen)); // blocked while host 0x200B inflight!
    uint8_t paramCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x0b, 0x20, 0x00 };
    opd_bt_process_chip_pkt(&e, paramCc, sizeof(paramCc), 113u, EmitLog::emit, &host);
    assert(e.host_cmd_inflight_cnt == 0u);
    assert(opd_bt_pop_chip_cmd(&e, 114u, cmd, &clen) && opd_bt_rd16(cmd + 1u) == 0x2006u);

    // 2. 0x0F Command Status (incl. rewritten 0x043D -> 0x0428) decrements host_cmd_inflight_cnt
    opd_bt_engine_clear_links(&e);
    uint8_t ssc[21] = { 0x01, 0x28, 0x04, 17u };
    assert(opd_bt_process_host_pkt(&e, ssc, sizeof(ssc), 200u, EmitLog::emit, &host));
    assert(e.host_cmd_inflight_cnt == 1u);
    e.sco_enh_pending = true;
    uint8_t cs[7] = { 0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04 };
    opd_bt_process_chip_pkt(&e, cs, sizeof(cs), 201u, EmitLog::emit, &host);
    assert(e.host_cmd_inflight_cnt == 0u);

    // 3. Pipelined host 0x200C(1) + 0x200C(0): second 0x200C(0) MUST be forwarded (NOT locally acked!)
    //    because host_scan_q_cnt == 1 (first 0x200C(1) is still in flight on the chip)!
    opd_bt_engine_clear_links(&e);
    assert(opd_bt_process_host_pkt(&e, scanOn, sizeof(scanOn), 300u, EmitLog::emit, &host));
    assert(e.host_scan_q_cnt == 1u && e.hw_le_scan_on == 0u);
    assert(opd_bt_process_host_pkt(&e, scanOff, sizeof(scanOff), 301u, EmitLog::emit, &host));
    assert(e.host_scan_q_cnt == 2u && e.host_cmd_inflight_cnt == 2u);
    // First CC completes 0x200C(1) -> hw_le_scan_on=1; second CC completes 0x200C(0) -> hw_le_scan_on=0
    opd_bt_process_chip_pkt(&e, scanCc, sizeof(scanCc), 302u, EmitLog::emit, &host);
    assert(e.hw_le_scan_on == 1u && e.host_scan_q_cnt == 1u && e.host_cmd_inflight_cnt == 1u);
    opd_bt_process_chip_pkt(&e, scanCc, sizeof(scanCc), 303u, EmitLog::emit, &host);
    assert(e.hw_le_scan_on == 0u && e.host_scan_q_cnt == 0u && e.host_cmd_inflight_cnt == 0u);

    // 4. Redundant host 0x200C(0) when hw_le_scan_on == 0 & no scan inflight -> locally acked
    host.pkts.clear();
    assert(!opd_bt_process_host_pkt(&e, scanOff, sizeof(scanOff), 305u, EmitLog::emit, &host));
    assert(host.pkts.size() == 1u && host.pkts[0][6] == 0x00u && e.host_cmd_inflight_cnt == 0u);

    // 5. Internal 0x0C2F queued via chip_q clears intern_inflight_op on CC without wedging
    uint8_t fcCmd[5] = { 0x01, 0x2f, 0x0c, 0x01, 0x01 };
    assert(opd_bt_push_chip_cmd(&e, fcCmd, sizeof(fcCmd)));
    assert(opd_bt_pop_chip_cmd(&e, 400u, cmd, &clen) && opd_bt_rd16(cmd + 1u) == 0x0c2fu);
    assert(e.intern_inflight_op == 0x0c2fu);
    host.pkts.clear();
    uint8_t fcCc2[7] = { 0x04, 0x0e, 0x04, 0x01, 0x2f, 0x0c, 0x00 };
    opd_bt_process_chip_pkt(&e, fcCc2, sizeof(fcCc2), 401u, EmitLog::emit, &host);
    assert(e.intern_inflight_op == 0u && host.pkts.empty());

    // 6. A refused internal 0x2005 leaves the confirmed address in place and asks for a retry
    const uint8_t held[6] = { 9, 9, 9, 9, 9, 9 };
    e.hw_rand_addr_valid = 1u;
    memcpy(e.hw_rand_addr, held, 6u);
    uint8_t randCmd[10] = { 0x01, 0x05, 0x20, 0x06, 1, 2, 3, 4, 5, 6 };
    assert(opd_bt_push_chip_cmd(&e, randCmd, sizeof(randCmd)));
    assert(opd_bt_pop_chip_cmd(&e, 500u, cmd, &clen) && opd_bt_rd16(cmd + 1u) == 0x2005u);
    uint8_t addrFailCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x05, 0x20, 0x0c };
    opd_bt_process_chip_pkt(&e, addrFailCc, sizeof(addrFailCc), 501u, EmitLog::emit, &host);
    assert(e.hw_rand_addr_valid == 1u && memcmp(e.hw_rand_addr, held, 6u) == 0);
    assert(e.madv_addr_wait == 1u && e.intern_inflight_op == 0u);
}

// Simulated controller for the bring-up retry loop. Status values are the ones an OPD2515 on
// OPD2515_16.0.10.500(CN01) returned for ornbtfw10.tlv: "bad CC at seg 837 (found=1 st=1)" and
// "(found=1 st=16)"; the same unit accepted ornbtfw10.mbn.
struct FwAttempt { bool found; int status; };

struct FwRun { bool ok; bool use_mbn; std::vector<bool> tried_mbn; };

template <typename Ctl>
FwRun run_bringup(bool start_mbn, Ctl ctl) {
    FwRun run{};
    OpdBtFwRetry r;
    opd_bt_fw_retry_init(&r, start_mbn);
    for (;;) {
        run.tried_mbn.push_back(r.use_mbn);
        assert(run.tried_mbn.size() <= 3u);
        FwAttempt a = ctl(r.use_mbn, (unsigned)run.tried_mbn.size());
        if (a.found && a.status == 0) { run.ok = true; break; }
        if (!opd_bt_fw_retry_failed(&r, opd_bt_fw_rejected(a.found, a.status))) break;
    }
    run.use_mbn = r.use_mbn;
    return run;
}

void test_rampatch_container_retry() {
    using V = std::vector<bool>;
    for (int st : { 1, 16 }) {
        // Controller that refuses .tlv and accepts .mbn: up on the second attempt, choice kept.
        FwRun a = run_bringup(false, [st](bool mbn, unsigned) { return FwAttempt{ true, mbn ? 0 : st }; });
        assert(a.ok && a.use_mbn && (a.tried_mbn == V{ false, true }));
        // Mirror case.
        FwRun b = run_bringup(true, [st](bool mbn, unsigned) { return FwAttempt{ true, mbn ? st : 0 }; });
        assert(b.ok && !b.use_mbn && (b.tried_mbn == V{ true, false }));
    }
    // .tlv accepted first time: .mbn is never tried.
    FwRun c = run_bringup(false, [](bool, unsigned) { return FwAttempt{ true, 0 }; });
    assert(c.ok && !c.use_mbn && (c.tried_mbn == V{ false }));
    // No Command Complete (timeout / HW error): same container, two attempts.
    FwRun d = run_bringup(false, [](bool, unsigned) { return FwAttempt{ false, -1 }; });
    assert(!d.ok && !d.use_mbn && (d.tried_mbn == V{ false, false }));
    // .tlv-only controller with one spurious rejection still gets its second .tlv attempt.
    FwRun e = run_bringup(false, [](bool mbn, unsigned n) { return FwAttempt{ true, (mbn || n == 1u) ? 1 : 0 }; });
    assert(e.ok && !e.use_mbn && (e.tried_mbn == V{ false, true, false }));
    // Timeout, then rejection: the other container is still tried.
    FwRun f = run_bringup(false, [](bool mbn, unsigned n) {
        return n == 1u ? FwAttempt{ false, -1 } : FwAttempt{ true, mbn ? 0 : 1 }; });
    assert(f.ok && f.use_mbn && (f.tried_mbn == V{ false, false, true }));
    // Both refused: bounded, and the initial choice is restored for the next power-on.
    for (bool start : { false, true }) {
        FwRun g = run_bringup(start, [](bool, unsigned) { return FwAttempt{ true, 1 }; });
        assert(!g.ok && g.use_mbn == start && g.tried_mbn.size() == 3u);
    }
}

// Ticks the engine at `t` and answers every queued internal command. `st2005` is the chip's
// answer to 0x2005. Returns the commands the chip received.
std::vector<std::vector<uint8_t>> run_madv(OpdBtEngine &e, EmitLog &host, uint32_t t, uint8_t st2005 = 0u) {
    std::vector<std::vector<uint8_t>> out;
    opd_bt_engine_tick(&e, t, EmitLog::emit, &host);
    uint8_t cmd[OPD_BT_CHIP_Q_PKT_MAX] = {};
    uint32_t len = 0u;
    while (opd_bt_pop_chip_cmd(&e, t, cmd, &len)) {
        out.emplace_back(cmd, cmd + len);
        const uint8_t st = opd_bt_rd16(cmd + 1u) == 0x2005u ? st2005 : 0u;
        uint8_t cc[7] = { 0x04, 0x0e, 0x04, 0x01, cmd[1], cmd[2], st };
        opd_bt_process_chip_pkt(&e, cc, sizeof(cc), t, EmitLog::emit, &host);
    }
    return out;
}

const std::vector<uint8_t> *find_op(const std::vector<std::vector<uint8_t>> &v, uint16_t op) {
    for (const auto &p : v) {
        if (opd_bt_rd16(p.data() + 1u) == op) return &p;
    }
    return nullptr;
}

// Enables instance `inst` with a random address ending in `tag` and payload byte `tag`.
void madv_enable(OpdBtEngine &e, EmitLog &host, uint8_t inst, uint8_t tag) {
    uint8_t ad[11] = { 0x01, 0x4e, 0xfd, 0x07, inst, tag, tag, tag, tag, tag, 0xc1 };
    uint8_t dt[7] = { 0x01, 0x4b, 0xfd, 0x03, inst, 1u, tag };
    uint8_t en[6] = { 0x01, 0x4d, 0xfd, 0x02, inst, 1u };
    assert(!opd_bt_process_host_pkt(&e, ad, sizeof(ad), 0u, EmitLog::emit, &host));
    assert(!opd_bt_process_host_pkt(&e, dt, sizeof(dt), 0u, EmitLog::emit, &host));
    assert(!opd_bt_process_host_pkt(&e, en, sizeof(en), 0u, EmitLog::emit, &host));
}

void start_conn_wait(OpdBtEngine &e, EmitLog &host, uint32_t t) {
    uint8_t conn[29] = { 0x01, 0x0d, 0x20, 0x19 };
    assert(opd_bt_process_host_pkt(&e, conn, sizeof(conn), t, EmitLog::emit, &host));
    uint8_t cs[7] = { 0x04, 0x0f, 0x04, 0x00, 0x01, 0x0d, 0x20 };
    opd_bt_process_chip_pkt(&e, cs, sizeof(cs), t, EmitLog::emit, &host);
    assert(e.le_conn_creating);
}

void test_madv_during_conn_wait() {
    EmitLog host;
    uint8_t cancelled[22] = { 0x04, 0x3e, 0x13, 0x01, 0x02 };

    // 1. Two slots keep rotating while 0x200D is pending: payloads change, 0x2005 is never sent
    //    and the address in use stays the confirmed random one.
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    madv_enable(e, host, 1u, 0x11u);
    auto v = run_madv(e, host, 1000u);
    assert(find_op(v, 0x2005u) && (*find_op(v, 0x2008u))[5] == 0x11u && e.hw_rand_addr[0] == 0x11u);
    start_conn_wait(e, host, 1001u);
    madv_enable(e, host, 2u, 0x22u);
    bool seen11 = false, seen22 = false;
    for (uint32_t t = 1500u; t < 4000u; t += 100u) {
        v = run_madv(e, host, t);
        assert(!find_op(v, 0x2005u));
        if (v.empty()) continue;
        assert((*find_op(v, 0x2006u))[9] == 0x01u);
        const uint8_t tag = (*find_op(v, 0x2008u))[5];
        seen11 |= (tag == 0x11u);
        seen22 |= (tag == 0x22u);
    }
    assert(seen11 && seen22 && e.hw_rand_addr[0] == 0x11u);

    // A peer connecting to us (role 1) does not end our own connection attempt
    uint8_t incoming[22] = { 0x04, 0x3e, 0x13, 0x01, 0x00, 0x45, 0x00, 0x01 };
    opd_bt_process_chip_pkt(&e, incoming, sizeof(incoming), 4000u, EmitLog::emit, &host);
    assert(e.le_conn_creating);

    // 2. Once the wait ends, the slot's own address is programmed
    uint8_t off1[6] = { 0x01, 0x4d, 0xfd, 0x02, 1u, 0u };
    assert(!opd_bt_process_host_pkt(&e, off1, sizeof(off1), 4001u, EmitLog::emit, &host));
    v = run_madv(e, host, 4002u);
    assert(!find_op(v, 0x2005u) && (*find_op(v, 0x2008u))[5] == 0x22u);
    assert(run_madv(e, host, 5000u).empty()); // a single slot is not reprogrammed over and over
    opd_bt_process_chip_pkt(&e, cancelled, sizeof(cancelled), 5001u, EmitLog::emit, &host);
    assert(!e.le_conn_creating);
    v = run_madv(e, host, 5002u);
    assert(find_op(v, 0x2005u) && (*find_op(v, 0x2005u))[4] == 0x22u && e.hw_rand_addr[0] == 0x22u);

    // 3. No random address in the chip yet: a slot with an address is held back, a slot without
    //    one still goes out, and the held one follows after the wait.
    opd_bt_engine_init(&e);
    start_conn_wait(e, host, 100u);
    madv_enable(e, host, 1u, 0x33u);
    v = run_madv(e, host, 500u);
    assert(!find_op(v, 0x2006u) && !find_op(v, 0x2005u) && e.hw_adv_on == 0u);
    uint8_t en2[6] = { 0x01, 0x4d, 0xfd, 0x02, 2u, 1u };
    assert(!opd_bt_process_host_pkt(&e, en2, sizeof(en2), 501u, EmitLog::emit, &host));
    v = run_madv(e, host, 502u);
    assert((*find_op(v, 0x2006u))[9] == 0x00u && !find_op(v, 0x2005u));
    opd_bt_process_chip_pkt(&e, cancelled, sizeof(cancelled), 1000u, EmitLog::emit, &host);
    v = run_madv(e, host, 1001u);
    assert(find_op(v, 0x2005u) && (*find_op(v, 0x2006u))[9] == 0x01u);

    // 4. 0x200D goes out between queueing and sending 0x2005: it is dropped together with the
    //    advertising that relied on it.
    opd_bt_engine_init(&e);
    madv_enable(e, host, 1u, 0x44u);
    opd_bt_engine_tick(&e, 1000u, EmitLog::emit, &host);
    assert(e.chip_q_count > 0u);
    start_conn_wait(e, host, 1001u);
    uint8_t cmd[OPD_BT_CHIP_Q_PKT_MAX] = {};
    uint32_t len = 0u;
    assert(!opd_bt_pop_chip_cmd(&e, 1002u, cmd, &len) && e.hw_adv_on == 0u && !e.hw_rand_addr_valid);
    //    With a confirmed address the advertising survives and keeps using it.
    opd_bt_engine_init(&e);
    madv_enable(e, host, 1u, 0x55u);
    (void)run_madv(e, host, 1000u);
    madv_enable(e, host, 1u, 0x66u);
    opd_bt_engine_tick(&e, 1100u, EmitLog::emit, &host);
    start_conn_wait(e, host, 1101u);
    v = run_madv(e, host, 1102u);
    assert(!find_op(v, 0x2005u) && (*find_op(v, 0x2008u))[5] == 0x66u && e.hw_adv_on == 1u);
    assert(e.hw_rand_addr[0] == 0x55u);

    // 5. A refused 0x2005 without a confirmed address: nothing is advertised, and it is retried
    opd_bt_engine_init(&e);
    madv_enable(e, host, 1u, 0x77u);
    v = run_madv(e, host, 1000u, 0x0cu);
    assert(find_op(v, 0x2005u) && !find_op(v, 0x2006u) && e.hw_adv_on == 0u);
    assert(run_madv(e, host, 1100u).empty());
    v = run_madv(e, host, 1400u);
    assert(find_op(v, 0x2005u) && find_op(v, 0x200au) && e.hw_rand_addr[0] == 0x77u && e.hw_adv_on == 1u);
}

// A peer connecting to an advertising slot stops advertising in the controller. bluetoothd then turns
// its other instances off and enables all of them again; every slot has to go out again after that,
// also when the only slot is enabled a second time without having been turned off.
void test_madv_restart_after_peer_connects() {
    uint8_t incoming[22] = { 0x04, 0x3e, 0x13, 0x01, 0x00, 0x45, 0x00, 0x01 };
    auto enable = [](OpdBtEngine &e, EmitLog &host, uint8_t inst, uint8_t on, uint32_t t) {
        uint8_t en[6] = { 0x01, 0x4d, 0xfd, 0x02, inst, on };
        assert(!opd_bt_process_host_pkt(&e, en, sizeof(en), t, EmitLog::emit, &host));
    };
    for (uint8_t slots = 1u; slots <= 2u; ++slots) {
        EmitLog host;
        OpdBtEngine e;
        opd_bt_engine_init(&e);
        madv_enable(e, host, 1u, 0x11u);
        if (slots == 2u) madv_enable(e, host, 2u, 0x22u);
        (void)run_madv(e, host, 1000u);
        assert(e.hw_adv_on == 1u);
        opd_bt_process_chip_pkt(&e, incoming, sizeof(incoming), 1100u, EmitLog::emit, &host);
        if (slots == 2u) enable(e, host, 2u, 0u, 1101u);
        enable(e, host, 1u, 1u, 1102u);
        if (slots == 2u) enable(e, host, 2u, 1u, 1103u);

        bool seen11 = false, seen22 = false;
        for (uint32_t t = 1110u; t < 2500u; t += 100u) {
            const auto v = run_madv(e, host, t);
            const auto *data = find_op(v, 0x2008u);
            if (!data) continue;
            assert(v.back()[1] == 0x0au && v.back()[4] == 0x01u); // ends with advertising enabled
            seen11 |= ((*data)[5] == 0x11u);
            seen22 |= ((*data)[5] == 0x22u);
        }
        assert(seen11 && seen22 == (slots == 2u) && e.hw_adv_on == 1u);
    }
}

// Controller model for the paused-radio transactions. It enforces the Core 5.4 Vol 4 Part E rules
// the engine relies on by itself: 0x2005 (7.8.4) and the Resolving List commands (7.8.38..7.8.44,
// 7.8.77) are refused with 0x0C while advertising, scanning or initiating, a second connection
// attempt is refused with 0x0C, and a cancelled one ends with Connection Complete status 0x02.
constexpr int kLost = -1;    // executed, but the answer never arrives
constexpr int kIgnored = -2; // neither executed nor answered
constexpr int kLate = -3;    // executed, answered after the engine stopped waiting

struct ChipModel {
    struct Peer { uint8_t type; uint8_t addr[6]; uint8_t irk[16]; bool dev_mode; };
    bool adv = false, scan = false, init = false, res = false, addr_set = false;
    uint8_t addr[6] = {};
    std::vector<Peer> peers;
    size_t cap = 32u;
    uint32_t cancel_ms = 225u;
    bool lose_cancel_event = false;
    std::map<uint16_t, std::deque<int>> faults;  // next answers to an opcode, 0 = normal
    std::map<uint16_t, uint32_t> answer_ms;      // answer time of an opcode, default 1 ms
    std::map<uint16_t, int> always;              // answer to every such opcode
    bool one_addr_per_key = false;               // Core 5.4 Vol 4 Part E 7.8.38: a second address for a key gets 0x12
    std::vector<std::vector<uint8_t>> log;
    std::deque<std::pair<uint32_t, std::vector<uint8_t>>> out;

    int find(const uint8_t *p) const {
        for (size_t i = 0; i < peers.size(); ++i) {
            if (peers[i].type == p[0] && memcmp(peers[i].addr, p + 1, 6u) == 0) return (int)i;
        }
        return -1;
    }
    uint8_t run(const std::vector<uint8_t> &c, uint32_t t) {
        const uint16_t op = opd_bt_rd16(c.data() + 1u);
        const bool busy = adv || scan || init;
        const uint8_t *p = c.data() + 4u;
        switch (op) {
        case 0x200au: adv = p[0] != 0u; return 0u;
        case 0x200cu: scan = p[0] != 0u; return 0u;
        case 0x2005u:
            if (busy) return 0x0cu;
            memcpy(addr, p, 6u);
            addr_set = true;
            return 0u;
        case 0x2006u: return adv ? 0x0cu : 0u;
        case 0x200du: case 0x2043u:
            if (init) return 0x0cu;
            init = true;
            return 0u;
        case 0x200eu:
            if (!init) return 0x0cu;
            if (lose_cancel_event) init = false;
            else out.push_back({ t + cancel_ms, { 0x04, 0x3e, 0x07, 0x0a, 0x02, 0, 0, 0, 0, 0 } });
            return 0u;
        case 0x202du: if (busy) return 0x0cu; res = p[0] != 0u; return 0u;
        case 0x2029u: if (busy || res) return 0x0cu; peers.clear(); return 0u;
        case 0x2028u: {
            if (busy || res) return 0x0cu;
            int i = find(p);
            if (i < 0) return 0x02u;
            peers.erase(peers.begin() + i);
            return 0u;
        }
        case 0x2027u: {
            assert(c.size() == 43u);
            if (busy || res) return 0x0cu;
            if (find(p) >= 0) return 0x12u;
            for (const auto &q : peers) {
                if (one_addr_per_key && memcmp(q.irk, p + 7, 16u) == 0 && opd_bt_rd16(q.irk) != 0u) return 0x12u;
            }
            if (peers.size() >= cap) return 0x07u;
            Peer n{};
            n.type = p[0];
            memcpy(n.addr, p + 1, 6u);
            memcpy(n.irk, p + 7, 16u);
            for (int k = 0; k < 16; ++k) assert(p[23 + k] == 0u); // no local IRK
            peers.push_back(n);
            return 0u;
        }
        case 0x204eu: {
            assert(c.size() == 12u);
            if (busy || res) return 0x0cu;
            int i = find(p);
            if (i < 0) return 0x02u;
            peers[(size_t)i].dev_mode = p[7] == 1u;
            return 0u;
        }
        case 0x0c03u:
            adv = scan = init = res = addr_set = false;
            peers.clear();
            return 0u;
        default: return 0u;
        }
    }
    void receive(const std::vector<uint8_t> &c, uint32_t t) {
        const uint16_t op = opd_bt_rd16(c.data() + 1u);
        log.push_back(c);
        int f = 0;
        auto q = faults.find(op);
        if (q != faults.end() && !q->second.empty()) {
            f = q->second.front();
            q->second.pop_front();
        } else if (always.count(op)) {
            f = always[op];
        }
        const uint8_t st = (f > 0) ? (uint8_t)f : (f == kIgnored ? (uint8_t)0u : run(c, t));
        if (f == kLost || f == kIgnored) return;
        const uint32_t at = t + (f == kLate ? 700u : (answer_ms.count(op) ? answer_ms[op] : 1u));
        if (op == 0x200du || op == 0x2043u) out.push_back({ at, { 0x04, 0x0f, 0x04, st, 0x01, c[1], c[2] } });
        else out.push_back({ at, { 0x04, 0x0e, 0x04, 0x01, c[1], c[2], st } });
    }
};

// The worker loop around the engine: chip packets, host commands unless they are held, tick, send.
struct Rig {
    OpdBtEngine e;
    EmitLog host;
    ChipModel chip;
    std::deque<std::vector<uint8_t>> to_send;
    uint32_t t = 1000u;
    uint32_t held = 0u, max_held = 0u;

    Rig() {
        opd_bt_engine_init(&e);
        opd_bt_rlist_probed(&e, 0, 32u);
    }

    void step() {
        for (size_t i = 0; i < chip.out.size();) {
            if (chip.out[i].first > t) { ++i; continue; }
            std::vector<uint8_t> p = chip.out[i].second;
            chip.out.erase(chip.out.begin() + (long)i);
            if (p[1] == 0x3eu && p[4] == 0x02u) chip.init = false;
            opd_bt_process_chip_pkt(&e, p.data(), (uint32_t)p.size(), t, EmitLog::emit, &host);
        }
        while (!to_send.empty() && !opd_bt_host_cmd_deferred(&e)) {
            std::vector<uint8_t> p = to_send.front();
            to_send.pop_front();
            held = 0u;
            // The worker stamps host packets a little after the tick's own clock
            if (opd_bt_process_host_pkt(&e, p.data(), (uint32_t)p.size(), t + 1u, EmitLog::emit, &host)) {
                chip.receive(p, t);
            }
        }
        opd_bt_engine_tick(&e, t, EmitLog::emit, &host);
        uint8_t cmd[OPD_BT_CHIP_Q_PKT_MAX] = {};
        uint32_t len = 0u;
        if (opd_bt_pop_chip_cmd(&e, t, cmd, &len)) chip.receive({ cmd, cmd + len }, t);
        held = opd_bt_host_cmd_deferred(&e) ? held + 1u : 0u;
        if (held > max_held) max_held = held;
        // An entry the chip would only recognize by its private address is never active
        for (const auto &p : chip.peers) assert(p.dev_mode || !chip.res);
        ++t;
    }
    void run(uint32_t ms) { while (ms-- > 0u) step(); }
    void send(std::vector<uint8_t> p) { to_send.push_back(std::move(p)); }

    int host_cc(uint16_t op) const { // status of the last Command Complete the host saw, or -1
        for (size_t i = host.pkts.size(); i-- > 0u;) {
            const auto &p = host.pkts[i];
            if (p[1] == 0x0eu && opd_bt_rd16(p.data() + 4u) == op) return p[6];
        }
        return -1;
    }
    size_t host_count(uint8_t evt, uint16_t op) const {
        size_t n = 0u;
        for (const auto &p : host.pkts) {
            if (p[1] == evt && opd_bt_rd16(p.data() + (evt == 0x0eu ? 4u : 5u)) == op) n++;
        }
        return n;
    }
    size_t sent(uint16_t op) const {
        size_t n = 0u;
        for (const auto &c : chip.log) n += (opd_bt_rd16(c.data() + 1u) == op) ? 1u : 0u;
        return n;
    }
    std::vector<uint16_t> ops() const {
        std::vector<uint16_t> v;
        for (const auto &c : chip.log) v.push_back(opd_bt_rd16(c.data() + 1u));
        return v;
    }

    void add_irk(uint8_t tag, uint8_t key = 0u) {
        std::vector<uint8_t> p = { 0x01, 0xe9, 0xfc, 24u, 0x02u };
        p.insert(p.end(), 16u, key ? key : (uint8_t)(tag ^ 0x80u));
        p.push_back(0x01u);
        p.insert(p.end(), 6u, tag);
        send(p);
    }
    void remove_irk(uint8_t tag) {
        std::vector<uint8_t> p = { 0x01, 0xe9, 0xfc, 8u, 0x03u, 0x01u };
        p.insert(p.end(), 6u, tag);
        send(p);
    }
    void accept_list(uint8_t tag) {
        std::vector<uint8_t> p = { 0x01, 0x11, 0x20, 0x07, 0x01u };
        p.insert(p.end(), 6u, tag);
        send(p);
    }
    // Scan, Multi-Adv slot 1 and an accept-list connection attempt all active, as macOS leaves them
    void busy_radio() {
        send({ 0x01, 0x0c, 0x20, 0x02, 0x01, 0x00 });
        send({ 0x01, 0x4b, 0xfd, 0x03, 0x01, 0x01, 0x5a });
        send({ 0x01, 0x4d, 0xfd, 0x02, 0x01, 0x01 });
        run(50u);
        std::vector<uint8_t> conn(58u, 0u);
        conn[0] = 0x01; conn[1] = 0x43; conn[2] = 0x20; conn[3] = 54u; conn[4] = 0x01;
        send(conn);
        run(50u);
        assert(chip.scan && chip.adv && chip.init && e.le_conn_creating);
        chip.log.clear();
        host.pkts.clear();
    }
    bool has_peer(uint8_t tag) const {
        const uint8_t key[7] = { 1u, tag, tag, tag, tag, tag, tag };
        return chip.find(key) >= 0;
    }
    // The property every failure has to keep: nothing is held, a host command reaches the chip
    // and is answered, and what was paused is running again.
    void expect_released(bool radio_was_busy) {
        assert(e.txn.state == OPD_BT_TXN_IDLE && !opd_bt_host_cmd_deferred(&e));
        assert(max_held <= OPD_BT_TXN_TOTAL_MS + 500u);
        host.pkts.clear();
        send({ 0x01, 0x07, 0x20, 0x00 });
        run(5u);
        assert(to_send.empty() && host_cc(0x2007u) == 0);
        if (radio_was_busy) assert(chip.scan && chip.init && chip.adv && e.hw_le_scan_on && e.le_conn_creating);
    }
};

void test_rlist_updates() {
    // 1. One IRK on an idle radio: 0x2027 + 0x204E (Device) + 0x202D(1), nothing leaks to the host
    Rig r;
    r.add_irk(0x21u);
    r.run(20u);
    assert(r.host.pkts.size() == 1u && r.host_cc(0xfce9u) == 0);
    assert((r.ops() == std::vector<uint16_t>{ 0x2027u, 0x204eu, 0x202du }));
    assert(r.has_peer(0x21u) && r.chip.peers[0].irk[0] == 0xa1u && r.chip.peers[0].dev_mode && r.chip.res);
    // The key stays out of the table `bt vsc` prints
    assert(r.e.vsc_stats[0].op == 0xfce9u && r.e.vsc_stats[0].first_p4[0] == 0x02u);
    for (int k = 1; k < 4; ++k) assert(r.e.vsc_stats[0].first_p4[k] == 0u);

    // 2. The same IRK again changes nothing
    r.chip.log.clear();
    r.add_irk(0x21u);
    r.run(100u);
    assert(r.chip.log.empty());

    // 3. Everything active: cancel, pause, update, resume, and the host notices none of it
    r.busy_radio();
    r.add_irk(0x22u);
    r.run(600u);
    assert((r.ops() == std::vector<uint16_t>{ 0x200eu, 0x200au, 0x200cu, 0x202du, 0x2027u, 0x204eu, 0x202du,
                                              0x200cu, 0x2043u, 0x2006u, 0x2008u, 0x200au }));
    assert(r.host.pkts.size() == 1u && r.has_peer(0x22u) && r.chip.res && r.e.txn_fails == 0u);
    r.expect_released(true);

    // 4. A real connection wins the race against the cancel: it is reported and not repeated
    r.chip.log.clear();
    r.host.pkts.clear();
    r.chip.faults[0x200eu] = { 0x0c };
    r.remove_irk(0x22u);
    while (r.sent(0x200eu) == 0u) r.step();
    r.chip.init = false;
    r.chip.out.push_front({ r.t, { 0x04, 0x3e, 0x07, 0x0a, 0x00, 0x41, 0x00, 0x00, 0x00, 0x00 } });
    r.run(1500u);
    assert(r.host.pkts.size() == 2u && r.host.pkts[1][1] == 0x3eu && r.host.pkts[1][4] == 0x00u);
    assert(r.sent(0x2043u) == 0u && !r.chip.init && !r.has_peer(0x22u) && r.chip.scan);

    // 5. Clear empties the chip and turns resolution off; so does a reset for the engine's copy
    r.send({ 0x01, 0xe9, 0xfc, 1u, 0x04u });
    r.run(100u);
    assert(r.chip.peers.empty() && !r.chip.res && r.e.hw_res_en == 0u);
    r.add_irk(0x23u);
    r.run(100u);
    assert(r.has_peer(0x23u));
    r.send({ 0x01, 0x03, 0x0c, 0x00 });
    r.run(100u);
    assert(r.chip.peers.empty() && opd_bt_hw_rlist_count(&r.e) == 0u && r.e.hw_res_en == 0u);

    // 6. More peers than one batch: the host gets its turn in between, and all arrive
    Rig m;
    m.busy_radio();
    for (uint8_t i = 1u; i <= 20u; ++i) m.add_irk(i);
    m.run(3000u);
    assert(m.chip.peers.size() == 20u && m.chip.res && m.sent(0x2043u) == 3u);
    m.expect_released(true);

    // 7. `bt rlist 0` empties the chip list and stays off; `bt rlist 1` brings it back
    opd_bt_rlist_set_enabled(&m.e, false, m.t);
    m.run(1000u);
    assert(m.chip.peers.empty() && !m.chip.res);
    m.add_irk(0x30u);
    m.run(500u);
    assert(m.chip.peers.empty());
    m.expect_released(true);
    opd_bt_rlist_set_enabled(&m.e, true, m.t);
    m.run(3000u);
    assert(m.chip.peers.size() == 21u && m.chip.res);
}

void test_rlist_selection() {
    // Size query: capped, unsupported, or unanswered
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    opd_bt_rlist_probed(&e, 0, 200u);
    assert(e.rlist_supported == 1u && e.hw_rlist_cap == OPD_BT_RLIST_MAX);
    opd_bt_rlist_probed(&e, 0x01, 0u);
    assert(e.rlist_supported == 0u);
    opd_bt_rlist_probed(&e, -1, 0u);
    assert(e.rlist_supported == 1u && e.hw_rlist_cap == 8u);

    // A chip with two places: newest first
    Rig r;
    r.chip.cap = 2u;
    opd_bt_rlist_probed(&r.e, 0, 2u);
    r.add_irk(0x01u);
    r.add_irk(0x02u);
    r.run(100u);
    assert(r.has_peer(0x01u) && r.has_peer(0x02u));
    // With a connection pending, a peer that is not waited for does not interrupt it
    r.accept_list(0x01u);
    r.busy_radio();
    r.add_irk(0x03u);
    r.run(500u);
    assert(r.sent(0x200eu) == 0u && r.has_peer(0x01u) && r.has_peer(0x02u));
    // An accept-listed one does, and replaces the one that is not
    r.accept_list(0x03u);
    r.run(1000u);
    assert(r.has_peer(0x01u) && r.has_peer(0x03u) && !r.has_peer(0x02u));
    r.expect_released(true);

    // The chip holds fewer entries than it said: 0x07 lowers the limit, the rest works
    Rig c;
    c.chip.cap = 3u;
    for (uint8_t i = 1u; i <= 6u; ++i) c.add_irk(i);
    c.run(500u);
    assert(c.chip.peers.size() == 3u && c.e.hw_rlist_cap == 3u && c.chip.res);
    c.expect_released(false);

    // One refused entry does not keep the others out
    Rig b;
    b.chip.faults[0x2027u] = { 0x12 };
    b.add_irk(0x01u);
    b.add_irk(0x02u);
    b.run(500u);
    assert(b.chip.peers.size() == 1u && b.chip.res && b.sent(0x2027u) == 2u);
}

// A device that was paired again: a new address, its old key, and the old entry still in the host's list
void test_rlist_one_key_two_addresses() {
    constexpr uint8_t kKey = 0x5a;
    for (bool old_first : { true, false }) {
        for (bool strict : { true, false }) { // a chip that takes both must end up the same
            Rig r;
            r.chip.one_addr_per_key = strict;
            r.add_irk(old_first ? 0x01u : 0x02u, kKey);
            r.run(old_first ? 200u : 0u); // loaded before the other arrives, or in one go
            r.add_irk(old_first ? 0x02u : 0x01u, kKey);
            r.add_irk(0x03u);
            r.run(500u);
            const uint8_t newer = old_first ? 0x02u : 0x01u, older = old_first ? 0x01u : 0x02u;
            assert(r.has_peer(newer) && !r.has_peer(older) && r.has_peer(0x03u) && r.chip.res);
            // The one the host waits for wins, whatever its age
            r.accept_list(older);
            r.run(500u);
            assert(r.has_peer(older) && !r.has_peer(newer) && r.has_peer(0x03u) && r.chip.res);
            // The other follows when it goes
            r.remove_irk(older);
            r.run(500u);
            assert(r.has_peer(newer) && !r.has_peer(older) && r.chip.peers.size() == 2u && r.chip.res);
            r.expect_released(false);
            for (const auto &x : r.e.rlist) assert(!x.used || !x.skip);
        }
    }
    // An entry the chip refused gets another try when any other one goes or gets a new key, and only then
    Rig s;
    s.chip.faults[0x2027u] = { 0x12 };
    s.add_irk(0x01u);
    s.run(200u);
    s.add_irk(0x02u);
    s.run(3000u);
    assert(!s.has_peer(0x01u) && s.has_peer(0x02u) && s.sent(0x2027u) == 2u);
    s.remove_irk(0x02u);
    s.run(200u);
    assert(s.has_peer(0x01u));
    Rig k;
    k.chip.faults[0x2027u] = { 0x12 };
    k.add_irk(0x01u);
    k.run(200u);
    k.add_irk(0x02u);
    k.run(200u);
    k.add_irk(0x02u, 0x77u);
    k.run(200u);
    assert(k.has_peer(0x01u) && k.has_peer(0x02u));
    // The all-zero key belongs to nobody: both entries are loaded
    Rig z;
    z.chip.one_addr_per_key = true;
    for (uint8_t tag : { uint8_t(1u), uint8_t(2u) }) {
        std::vector<uint8_t> p = { 0x01, 0xe9, 0xfc, 24u, 0x02u };
        p.insert(p.end(), 16u, 0u);
        p.push_back(0x01u);
        p.insert(p.end(), 6u, tag);
        z.send(p);
    }
    z.run(300u);
    assert(z.chip.peers.size() == 2u && z.chip.res);
    // With a connection pending the host's own attempt goes on around the exchange
    Rig b;
    b.chip.one_addr_per_key = true;
    b.add_irk(0x01u, kKey);
    b.run(200u);
    b.busy_radio();
    b.add_irk(0x02u, kKey);
    b.accept_list(0x02u);
    b.run(1500u);
    assert(b.has_peer(0x02u) && !b.has_peer(0x01u));
    b.expect_released(true);
}

std::vector<std::vector<uint8_t>> conn_events(const Rig &r) {
    std::vector<std::vector<uint8_t>> v;
    for (const auto &p : r.host.pkts) {
        if (p[1] == 0x3eu && (p[3] == 0x01u || p[3] == 0x0au)) v.push_back(p);
    }
    return v;
}

// The host's connection command was taken back for a list update and the chip does not accept it again
void test_conn_refused_after_update() {
    // 1. For good: the host hears it once, nothing is sent any more, and its next attempt works
    for (int st : { 0x01, 0x11, 0x12, 0x20, 0x30 }) {
        Rig r;
        r.busy_radio();
        r.chip.always[0x2043u] = st;
        r.add_irk(0x01u);
        r.run(60000u);
        const auto ev = conn_events(r);
        assert(r.sent(0x2043u) == 1u && ev.size() == 1u);
        // Core 5.4 Vol 4 Part E 7.7.65.10: 31 parameter bytes, subevent 0x0A, status, no handle
        assert(ev[0].size() == 34u && ev[0][2] == 31u && ev[0][3] == 0x0au && ev[0][4] == st);
        for (size_t i = 5; i < 34u; ++i) assert(ev[0][i] == 0u); // the accept list was used: no peer
        assert(!r.e.le_conn_creating && r.e.txn.rearm == 0u && r.has_peer(0x01u));
        r.chip.always.clear();
        std::vector<uint8_t> conn(58u, 0u);
        conn[0] = 0x01; conn[1] = 0x43; conn[2] = 0x20; conn[3] = 54u; conn[4] = 0x01;
        r.send(conn);
        r.run(1500u);
        assert(r.host_count(0x0fu, 0x2043u) == 1u);
        r.expect_released(true);
    }
    // 2. A peer asked for by address is named in the event, in both forms of the command
    for (bool ext : { false, true }) {
        Rig r;
        std::vector<uint8_t> c(ext ? 26u : 29u, 0u);
        c[0] = 0x01; c[1] = ext ? 0x43 : 0x0d; c[2] = 0x20; c[3] = (uint8_t)(c.size() - 4u);
        const uint8_t peer[7] = { 0x01, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xc6 };
        memcpy(c.data() + (ext ? 6u : 9u), peer, 7u);
        r.send(c);
        r.run(20u);
        r.chip.always[ext ? 0x2043u : 0x200du] = 0x12;
        r.add_irk(0x01u);
        r.run(3000u);
        const auto ev = conn_events(r);
        assert(ev.size() == 1u && memcmp(ev[0].data() + 8u, peer, 7u) == 0);
    }
    // 3. For the moment only: it is sent again until the chip takes it, and the host hears nothing
    for (int st : { 0x0c, 0x07, 0x09, 0x0b, 0x0d, 0x1f, kIgnored }) {
        Rig r;
        r.busy_radio();
        r.chip.faults[0x2043u] = { st, st };
        r.add_irk(0x01u);
        r.run(6000u);
        assert(conn_events(r).empty() && r.sent(0x2043u) == 3u);
        r.expect_released(true);
    }
    // 4. Cancelled by the host while it waits to be sent again: it stays away
    Rig h;
    h.busy_radio();
    h.chip.faults[0x2043u] = { 0x0c };
    h.add_irk(0x01u);
    h.run(600u);
    assert(h.sent(0x2043u) == 1u && h.e.txn.rearm == 1u);
    h.send({ 0x01, 0x0e, 0x20, 0x00 });
    h.run(5000u);
    assert(h.sent(0x2043u) == 1u && !h.chip.init && !h.e.le_conn_creating);
}

// A controller that refuses all legacy LE commands (Core 5.4 Vol 4 Part E 3.1.1) is reset, but not without end
void test_legacy_le_refused_reset() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;
    auto status = [&](uint16_t op, uint8_t st, uint32_t now) {
        uint8_t cs[7] = { 0x04, 0x0f, 0x04, st, 0x01, (uint8_t)op, (uint8_t)(op >> 8) };
        opd_bt_process_chip_pkt(&e, cs, sizeof(cs), now, EmitLog::emit, &host);
    };
    auto txpower = [&](uint8_t st, uint32_t now) {
        uint8_t cc[8] = { 0x04, 0x0e, 0x05, 0x01, 0x07, 0x20, st, 0x00 };
        opd_bt_process_chip_pkt(&e, cc, sizeof(cc), now, EmitLog::emit, &host);
    };
    // Off by default: it counts and never asks for a reset
    assert(e.le_reset_on == 0u);
    txpower(0x0c, 50u);
    assert(!opd_bt_le_refused_take(&e, 50u) && e.le_refused_hits == 1u && e.le_resets == 0u);
    // Switched on later, it acts on what it has seen; a healthy answer in between takes that back
    txpower(0x00, 60u);
    e.le_reset_on = 1u;
    assert(!opd_bt_le_refused_take(&e, 60u));
    // Single refusals while another attempt runs
    for (uint32_t i = 0; i < 500u; ++i) {
        status(0x200d, 0x0c, 200u + i);
        status(0x200d, 0x00, 200u + i);
        assert(!opd_bt_le_refused_take(&e, 200u + i));
    }
    assert(e.le_refused_hits == 1u);
    // The refused TX power read at the start is enough, once
    txpower(0x0c, 1000u);
    assert(opd_bt_le_refused_take(&e, 1000u) && !opd_bt_le_refused_take(&e, 1001u));
    // So is a long row of refused connection attempts; other commands neither count nor end it
    for (uint32_t i = 0; i < OPD_BT_LE_REFUSED_LIMIT; ++i) {
        assert(!opd_bt_le_refused_take(&e, 2000u + i));
        status(0x200d, 0x0c, 2000u + i);
        status(0x0406, 0x00, 2000u + i);
    }
    assert(opd_bt_le_refused_take(&e, 3000u));
    // Three resets, then only again ten minutes after the last one
    txpower(0x0c, 4000u);
    assert(opd_bt_le_refused_take(&e, 4000u));
    txpower(0x0c, 5000u);
    assert(!opd_bt_le_refused_take(&e, 5000u) && !opd_bt_le_refused_take(&e, 3999u + OPD_BT_LE_RESETS_FORGET_MS));
    assert(opd_bt_le_refused_take(&e, 4000u + OPD_BT_LE_RESETS_FORGET_MS) && e.le_resets == 1u);
    // What the engine keeps across a recovery: the budget, not the row
    txpower(0x0c, 5000u + OPD_BT_LE_RESETS_FORGET_MS);
    opd_bt_engine_clear_links(&e);
    assert(!opd_bt_le_refused_take(&e, 5000u + OPD_BT_LE_RESETS_FORGET_MS) && e.le_resets == 1u && e.le_reset_on == 1u);

    // The driver's own repeats of the host's command count as well
    Rig r;
    r.e.le_reset_on = 1u;
    std::vector<uint8_t> c(29u, 0u);
    c[0] = 0x01; c[1] = 0x0d; c[2] = 0x20; c[3] = 25u; c[8] = 0x01;
    r.send(c);
    r.run(20u);
    r.chip.always[0x200du] = 0x0c;
    r.add_irk(0x01u);
    r.run(20000u);
    assert(r.e.le_refused > 10u && r.e.le_refused < OPD_BT_LE_REFUSED_LIMIT && !opd_bt_le_refused_take(&r.e, r.t));
    r.run(60000u);
    assert(opd_bt_le_refused_take(&r.e, r.t));
    // An attempt the chip never stopped is refused once, for a good reason: not counted
    Rig n;
    n.send(c);
    n.run(20u);
    n.chip.faults[0x200eu] = { kIgnored };
    n.add_irk(0x01u);
    n.run(1200u);
    assert(n.sent(0x200du) == 2u && n.e.le_conn_creating && n.e.le_refused == 0u);
}

// SE_GENI_STATUS bit 12 (S_GENI_CMD_ACTIVE, Linux include/linux/soc/qcom/geni-se.h) is off while nothing is received
void test_rx_watch() {
    OpdBtRxWatch w = {};
    uint32_t t = 0xfffffff0u; // the millisecond counter wraps
    for (uint32_t i = 0; i < 100u; ++i) assert(!opd_bt_rx_watch(&w, 0x1000u | (i & 1u), t++));
    // A short gap is no stop
    for (uint32_t i = 0; i < 10u; ++i) assert(!opd_bt_rx_watch(&w, 0x0001u, t++));
    assert(!opd_bt_rx_watch(&w, 0x1000u, t++) && w.restarts == 0u);
    // A stop is mended once, and tried again only after a while if that did not help
    uint32_t starts = 0u;
    for (uint32_t i = 0; i < 100u; ++i) starts += opd_bt_rx_watch(&w, 0x0001u, t++) ? 1u : 0u;
    assert(starts >= 1u && starts <= 100u / OPD_BT_RX_STOPPED_MS && w.restarts == starts);
    assert(!opd_bt_rx_watch(&w, 0x1000u, t++));
    assert(!opd_bt_rx_watch(&w, 0x0000u, t++) && w.restarts == starts);
}

void test_rlist_failures_release_host() {
    // Unsupported, disallowed or out of memory in the middle of a batch of 20
    for (int st : { 0x01, 0x07, 0x0c, 0x11, 0x1f, kLost, kIgnored }) {
        Rig r;
        r.busy_radio();
        r.chip.faults[0x2027u] = { 0, 0, 0, st };
        for (uint8_t i = 1u; i <= 20u; ++i) r.add_irk(i);
        r.run(15000u);
        r.expect_released(true);
        if (st == 0x0c || st < 0) assert(r.chip.peers.size() == 20u && r.chip.res); // recovers
        if (st == 0x01 || st == 0x11) assert(r.e.rlist_supported == 0u);
    }
    // Every command of the transaction failing once, then for good
    for (uint16_t op : { 0x2027u, 0x2028u, 0x2029u, 0x202du, 0x204eu, 0x200au }) {
        for (int st : { 0x01, 0x07, 0x0c, 0x11, 0x1f, kLost, kIgnored, kLate }) {
            for (bool forever : { false, true }) {
                Rig r;
                r.add_irk(0x01u);
                r.add_irk(0x02u);
                r.run(100u);
                r.busy_radio();
                if (forever) r.chip.always[op] = st;
                else r.chip.faults[op] = { st };
                r.add_irk(0x03u);
                r.add_irk(0x02u, 0x77u); // changed key: remove and add again
                r.run(12000u);
                const size_t tries = r.sent(op);
                r.run(5000u);
                if (op != 0x200au) assert(r.sent(op) <= tries); // it gives up
                r.chip.always.clear();
                r.run(3000u);
                // The host only sees the answers to its own two commands
                assert(r.host.pkts.size() == 2u && r.host_count(0x0eu, 0xfce9u) == 2u);
                r.expect_released(true);
            }
        }
    }

    // Four failed updates in a row stop it; a new 0xFCE9 starts it again
    Rig f;
    f.busy_radio();
    f.chip.always[0x2027u] = 0x0c;
    f.add_irk(0x01u);
    f.run(10000u);
    assert(f.sent(0x2027u) == OPD_BT_RLIST_MAX_ERR && f.e.rlist_dirty == 0u);
    f.expect_released(true);
    f.chip.always.clear();
    f.add_irk(0x02u);
    f.run(1000u);
    assert(f.has_peer(0x01u) && f.has_peer(0x02u) && f.chip.res);

    // 0x204E refused in any way: the entry just added comes out again
    for (int st : { 0x01, 0x02, 0x0c, 0x11, 0x12, kIgnored }) {
        Rig p;
        p.add_irk(0x01u);
        p.run(100u);
        p.busy_radio();
        p.chip.faults[0x204eu] = { st };
        p.add_irk(0x02u);
        p.run(3000u);
        assert(!p.has_peer(0x02u));
        if (st == 0x01 || st == 0x11) {
            // No entry can get Device Privacy Mode: the whole list goes
            assert(p.chip.peers.empty() && !p.chip.res && p.sent(0x2029u) == 1u);
        } else {
            const std::vector<uint8_t> *rem = find_op(p.chip.log, 0x2028u);
            assert(rem && (*rem)[5] == 0x02u && p.has_peer(0x01u) && p.chip.res);
        }
        p.expect_released(true);
    }

    // The work runs out of time while the chip still owes the answer to 0x2027: resolution is not
    // turned on around the new entry, whether the answer comes or not (checked in every step)
    for (int st : { 0, kLost }) {
        Rig w;
        w.add_irk(0x01u);
        w.run(100u);
        w.busy_radio();
        w.chip.cancel_ms = 270u;
        w.chip.faults[0x200cu] = { kIgnored, kIgnored };
        w.chip.faults[0x2027u] = { st };
        w.chip.answer_ms[0x2027u] = 60u;
        w.add_irk(0x02u);
        w.run(1700u);
        assert(w.sent(0x2027u) == 1u && w.e.txn_fails == 1u);
        w.run(6000u);
        assert(w.has_peer(0x01u) && w.has_peer(0x02u) && w.chip.res);
        w.expect_released(true);
    }

    // And if it cannot be taken out either, resolution stays off: nobody is locked out
    Rig n;
    n.busy_radio();
    n.chip.always[0x204eu] = 0x0c;
    n.chip.always[0x2028u] = 0x0c;
    n.add_irk(0x02u);
    n.run(12000u);
    assert(n.has_peer(0x02u) && !n.chip.peers[0].dev_mode && !n.chip.res);
    n.expect_released(true);

    // The cancel's event is lost, or its answer, or the chip ignores it: the connection attempt is
    // sent again, or found still running, and the host never hears of a cancel
    for (int mode = 0; mode < 3; ++mode) {
        Rig c;
        c.busy_radio();
        if (mode == 0) c.chip.lose_cancel_event = true;
        if (mode == 1) c.chip.faults[0x200eu] = { kLost };
        if (mode == 2) c.chip.faults[0x200eu] = { kIgnored };
        c.add_irk(0x01u);
        c.run(1200u);
        assert(c.sent(0x2043u) == 1u);
        c.chip.lose_cancel_event = false;
        c.run(4000u);
        assert(c.has_peer(0x01u) && c.host_count(0x0fu, 0x2043u) == 0u);
        for (const auto &p : c.host.pkts) assert(p[1] != 0x3eu);
        c.expect_released(true);
    }
    // The event comes long after the transaction gave up: still ours, the attempt is sent again
    Rig l;
    l.busy_radio();
    l.chip.faults[0x200eu] = { kIgnored };
    l.add_irk(0x01u);
    l.run(1090u);
    assert(l.e.txn.state == OPD_BT_TXN_IDLE && l.e.txn.cancel_owed == 1u && l.e.le_conn_creating);
    l.e.rlist_dirty = 0u;
    l.chip.init = false;
    l.chip.out.push_back({ l.t, { 0x04, 0x3e, 0x07, 0x0a, 0x02, 0, 0, 0, 0, 0 } });
    l.run(1100u);
    for (const auto &p : l.host.pkts) assert(p[1] != 0x3eu);
    l.expect_released(true);

    // Resuming fails at first: scanning and the connection attempt are taken up again later
    for (int st : { 0x0c, 0x1f, kIgnored }) {
        Rig s;
        s.busy_radio();
        s.chip.faults[0x200cu] = { 0, st, st };
        s.chip.faults[0x2043u] = { 0x1f, kIgnored };
        s.add_irk(0x01u);
        s.run(6000u);
        assert(s.has_peer(0x01u));
        s.expect_released(true);
    }
    // Pausing the scan fails for good: the update is given up, the scan stays
    for (int st : { 0x0c, 0x1f, kIgnored }) {
        Rig s;
        s.busy_radio();
        s.chip.always[0x200cu] = st;
        s.add_irk(0x01u);
        s.run(20000u);
        assert(!s.has_peer(0x01u) && s.e.rlist_dirty == 0u);
        s.chip.always.clear();
        s.run(1500u);
        s.expect_released(true);
    }
    // Without a scan or a connection attempt from the host, none is started
    Rig q;
    q.chip.faults[0x2027u] = { 0x0c, kLost };
    q.add_irk(0x01u);
    q.run(5000u);
    assert(q.has_peer(0x01u) && !q.chip.scan && !q.chip.init && !q.chip.adv);
    // The host's own legacy advertising comes back as well
    q.send({ 0x01, 0x0a, 0x20, 0x01, 0x01 });
    q.run(10u);
    q.add_irk(0x02u);
    q.run(100u);
    assert(q.has_peer(0x02u) && q.chip.adv);
}

void test_host_rand_addr_deferral() {
    const std::vector<uint8_t> set = { 0x01, 0x05, 0x20, 0x06, 1, 2, 3, 4, 5, 0xc6 };

    // 1. Idle radio: straight through, and only the chip's answer makes the address valid
    Rig r;
    r.chip.faults[0x2005u] = { 0x0c };
    r.send(set);
    r.run(5u);
    assert(r.sent(0x2005u) == 1u && r.host_cc(0x2005u) == 0x0c && !r.e.hw_rand_addr_valid);
    r.send(set);
    r.run(5u);
    assert(r.host_cc(0x2005u) == 0 && r.e.hw_rand_addr_valid && r.e.hw_rand_addr[0] == 1u);

    // 2. 0x200E directly followed by 0x2005 while scanning and advertising: it waits for the event
    Rig c;
    c.busy_radio();
    c.send({ 0x01, 0x0e, 0x20, 0x00 });
    c.send(set);
    c.send({ 0x01, 0x07, 0x20, 0x00 }); // stays behind the 0x2005
    c.run(200u);
    assert(c.sent(0x2005u) == 0u && c.host_cc(0x2005u) == -1 && c.sent(0x2007u) == 0u);
    c.run(100u);
    assert(c.sent(0x2005u) == 1u && c.host_cc(0x2005u) == 0 && c.host_cc(0x2007u) == 0);
    assert(c.host_count(0x0eu, 0x2005u) == 1u && c.host_count(0x0eu, 0x200eu) == 1u);
    assert(c.chip.addr[0] == 1u && c.chip.scan && !c.chip.init);
    assert(!c.chip.adv); // the host gets time to use its address before a slot takes over
    std::vector<uint8_t> again(58u, 0u);
    again[0] = 0x01; again[1] = 0x43; again[2] = 0x20; again[3] = 54u;
    c.send(again);
    c.run(20u);
    assert(c.chip.init && c.chip.addr[0] == 1u && c.chip.adv);
    c.expect_released(true);

    // 3. Connection pending and not cancelled: the chip's refusal reaches the host at once
    Rig p;
    p.busy_radio();
    p.send(set);
    p.run(5u);
    assert(p.host_cc(0x2005u) == 0x0c && p.sent(0x200eu) == 0u);
    p.expect_released(true);

    // 4. Refused or unanswered: at most three tries, exactly one answer to the host
    for (int st : { 0x0c, 0x1f, kLost, kIgnored }) {
        for (int times : { 1, 9 }) {
            Rig f;
            f.send({ 0x01, 0x0c, 0x20, 0x02, 0x01, 0x00 });
            f.run(10u);
            for (int k = 0; k < times; ++k) f.chip.faults[0x2005u].push_back(st);
            f.send(set);
            f.run(4000u);
            assert(f.sent(0x2005u) <= OPD_BT_TXN_TRIES && f.host_count(0x0eu, 0x2005u) == 1u);
            const bool ok = (times == 1 && st != 0x1f);
            assert((f.host_cc(0x2005u) == 0) == ok && (f.e.hw_rand_addr_valid != 0u) == ok);
            assert(f.chip.scan);
            f.expect_released(false);
        }
    }

    // 5. The scan cannot be paused, or the host's cancel never completes
    for (int st : { 0x0c, 0x1f, kIgnored }) {
        Rig s;
        s.send({ 0x01, 0x0c, 0x20, 0x02, 0x01, 0x00 });
        s.run(10u);
        s.chip.always[0x200cu] = st;
        s.send(set);
        s.run(4000u);
        assert(s.sent(0x2005u) == 0u && s.host_cc(0x2005u) == 0x0c && s.host_count(0x0eu, 0x2005u) == 1u);
        s.chip.always.clear();
        s.run(1500u);
        assert(s.chip.scan);
        s.expect_released(false);
    }
    Rig l;
    l.busy_radio();
    l.chip.lose_cancel_event = true;
    l.send({ 0x01, 0x0e, 0x20, 0x00 });
    l.send(set);
    l.run(700u);
    assert(l.host_cc(0x2005u) == 0 && l.chip.scan);
    l.expect_released(false);

    // 6. `bt rlist 0`: passed on as it is
    Rig d;
    opd_bt_rlist_set_enabled(&d.e, false, d.t);
    d.send({ 0x01, 0x0c, 0x20, 0x02, 0x01, 0x00 });
    d.run(10u);
    d.send(set);
    d.run(5u);
    assert(d.host_cc(0x2005u) == 0x0c && d.sent(0x200cu) == 1u);
}

// Paused activities the chip does not take back at once, or that ended on their own meanwhile
void test_paused_radio_state() {
    const std::vector<uint8_t> scan_on = { 0x01, 0x0c, 0x20, 0x02, 0x01, 0x00 };
    const std::vector<uint8_t> scan_off = { 0x01, 0x0c, 0x20, 0x02, 0x00, 0x00 };
    const std::vector<uint8_t> adv_on = { 0x01, 0x0a, 0x20, 0x01, 0x01 };

    // 1. Scanning was resumed but the answer got lost: the host's "scan off" still reaches the chip
    Rig a;
    a.send(scan_on);
    a.run(10u);
    a.chip.faults[0x200cu] = { 0, kLost };
    a.add_irk(0x01u);
    a.run(600u);
    assert(a.e.txn.state == OPD_BT_TXN_IDLE);
    a.send(scan_off);
    a.run(2000u);
    assert(!a.chip.scan && a.host_cc(0x200cu) == 0);
    a.expect_released(false);

    // 2. A Multi-Adv address change pauses the scan and resuming it fails: it is taken up again
    for (int st : { 0x0c, 0x1f, kIgnored }) {
        Rig b;
        b.send(scan_on);
        b.run(10u);
        b.chip.faults[0x200cu] = { 0, st };
        madv_enable(b.e, b.host, 1u, 0x11u);
        b.run(3000u);
        assert(b.chip.addr[0] == 0x11u && b.chip.adv && b.chip.scan && b.e.hw_le_scan_on);
        b.expect_released(false);
    }

    // 3. The host's own advertising is taken up again when resuming it fails, unless the host
    //    turned it off by then
    for (int st : { 0x0c, 0x1f, kIgnored }) {
        for (bool stop : { false, true }) {
            Rig c;
            c.send(adv_on);
            c.run(10u);
            c.chip.faults[0x200au] = { 0, st, st };
            c.add_irk(0x01u);
            c.run(700u);
            assert(c.has_peer(0x01u) && !c.chip.adv);
            if (stop) c.send({ 0x01, 0x0a, 0x20, 0x01, 0x00 });
            c.run(5000u);
            assert(c.chip.adv == !stop);
            c.expect_released(false);
        }
    }

    // 4. A peer connected to the host's advertising, or the chip refused it: nothing to resume
    for (bool refused : { false, true }) {
        Rig d;
        if (refused) d.chip.faults[0x200au] = { 0x0c };
        d.send(adv_on);
        d.run(10u);
        if (!refused) {
            d.chip.adv = false; // advertising ends with the connection
            d.chip.out.push_back({ d.t, { 0x04, 0x3e, 0x07, 0x0a, 0x00, 0x45, 0x00, 0x01, 0x00, 0x00 } });
            d.run(5u);
        }
        d.add_irk(0x01u);
        d.run(3000u);
        assert(d.has_peer(0x01u) && !d.chip.adv);
        d.expect_released(false);
    }

    // 5. The only Multi-Adv slot fails to start again after an update, with a connection pending
    for (int st : { 0x0c, 0x1f, kIgnored }) {
        Rig f;
        f.busy_radio();
        f.chip.faults[0x200au] = { 0, st, st };
        f.add_irk(0x01u);
        f.run(800u);
        assert(f.has_peer(0x01u) && !f.chip.adv);
        f.run(5000u);
        f.expect_released(true);
        const size_t n = f.sent(0x200au);
        f.run(3000u);
        assert(f.sent(0x200au) == n);
    }
}

// Random answers to everything, with the host busy at the same time. kLate is left out: when the
// same opcode is sent again before the old answer arrives, HCI cannot tell the two answers apart.
void test_txn_random_faults() {
    uint32_t seed = 1u;
    auto rnd = [&seed](uint32_t n) {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 16) % n;
    };
    const uint16_t ops[] = { 0x2005u, 0x200cu, 0x200eu, 0x2027u, 0x2028u, 0x2029u, 0x202du, 0x204eu, 0x2043u, 0x200au };
    const int sts[] = { 0, 0x01, 0x07, 0x0c, 0x12, kLost, kIgnored };
    for (int round = 0; round < 150; ++round) {
        Rig r;
        r.t = 0xffffffffu - rnd(20000u); // the millisecond counter wraps
        const bool busy = rnd(2u) != 0u;
        if (busy) r.busy_radio();
        for (int k = 0; k < 40; ++k) {
            const uint16_t op = ops[rnd(10u)];
            const int st = sts[rnd(7u)];
            // 0x0C for 0x2043 means "already initiating": only the model itself can say that truthfully
            if (op != 0x2043u || st != 0x0c) r.chip.faults[op].push_back(st);
            if (rnd(2u)) r.add_irk((uint8_t)(1u + rnd(12u)), (uint8_t)(1u + rnd(3u)));
            if (rnd(4u) == 0u) r.remove_irk((uint8_t)(1u + rnd(12u)));
            if (rnd(6u) == 0u) r.send({ 0x01, 0x05, 0x20, 0x06, 1, 2, 3, 4, 5, 0xc6 });
            r.run(rnd(400u));
        }
        r.chip.faults.clear();
        r.run(20000u);
        assert(r.to_send.empty());
        // A refusal for good ends the host's attempt. It is told so, and tries again itself.
        const auto ev = conn_events(r);
        assert(ev.size() <= 1u);
        if (!ev.empty()) {
            assert(busy && (ev[0][4] == 0x01u || ev[0][4] == 0x12u) && !r.e.le_conn_creating && !r.chip.init);
            std::vector<uint8_t> conn(58u, 0u);
            conn[0] = 0x01; conn[1] = 0x43; conn[2] = 0x20; conn[3] = 54u; conn[4] = 0x01;
            r.send(conn);
            r.run(100u);
        }
        r.expect_released(busy);
    }
}

// Whatever is asked for in whatever state: after the worker has looked, only what it can do now keeps it awake, and nothing it can do is lost.
// "Can do" is what the loop in Opd2515Bluetooth.c serves: a start only while the controller is down, everything else only while it is up,
// and what has to be sent only while the TX guard lets it through.
void test_requests_never_keep_the_worker_awake_for_nothing() {
    for (uint32_t bits = 0; bits < 256u; ++bits) {
        OpdBtWork w = {};
        w.ctrl_up = bits & 1u; w.boot = bits & 2u; w.stop = bits & 4u; w.scan = bits & 8u; w.sco_flow = (bits & 16u) ? 1 : -1;
        const uint32_t txLen = (bits & 32u) ? 12u : 0u;
        const bool txPaused = bits & 64u;
        w.tx_off = bits & 128u;
        const OpdBtWork asked = w;
        opd_bt_work_drop_done(&w);
        const bool toSend = asked.sco_flow >= 0 || (txLen != 0u && !txPaused);
        const bool doable = asked.ctrl_up ? (asked.stop || asked.scan || (toSend && !asked.tx_off)) : asked.boot;
        assert(opd_bt_work_waits(&w, txLen, txPaused) == doable);
        assert(w.ctrl_up == asked.ctrl_up);
        if (asked.ctrl_up) assert(w.stop == asked.stop && w.scan == asked.scan && w.sco_flow == asked.sco_flow && w.boot == (asked.boot && asked.stop));
        else assert(w.boot == asked.boot);
    }
}

// bluetoothd reads kern.qbt_power_on while the worker is starting the controller: the read finds it down and asks for a start.
void test_power_on_read_during_a_start() {
    OpdBtWork w = {};
    w.sco_flow = -1;
    w.boot = true;              // the read
    w.ctrl_up = true;           // the start that was already running is through
    opd_bt_work_drop_done(&w);
    assert(!w.boot && !opd_bt_work_waits(&w, 0u, false));
}

// `bt down` and a start asked for in the same round: the loop stops the controller, then starts it. The start must not get lost.
void test_start_asked_for_beside_a_stop() {
    OpdBtWork w = {};
    w.sco_flow = -1;
    w.ctrl_up = w.boot = w.stop = true;
    opd_bt_work_drop_done(&w);
    assert(w.boot && w.stop);
    w.ctrl_up = w.stop = false; // the next round has stopped it
    opd_bt_work_drop_done(&w);
    assert(w.boot && opd_bt_work_waits(&w, 0u, false));
}

// Three failures right after a recovery: the guard trips and does not recover by itself. What is left to send has to wait.
void test_tripped_guard_lets_the_worker_sleep() {
    OpdBtTxGuard g;
    opd_bt_txguard_init(&g);
    opd_bt_txguard_begin_recovery(&g, 10000u);
    opd_bt_txguard_end_recovery(&g, true);
    for (uint32_t i = 1u; i <= OPD_BT_TXGUARD_TRIP_FAILS; ++i) (void)opd_bt_txguard_on_fail(&g, 10000u + i);
    assert(g.wedged && !g.recover_pending);
    OpdBtWork w = {};
    w.ctrl_up = true;
    w.tx_off = opd_bt_txguard_should_skip_tx(&g);
    w.sco_flow = 1;
    opd_bt_work_drop_done(&w);
    assert(!opd_bt_work_waits(&w, 12u, false));
    assert(w.sco_flow == 1);
    opd_bt_txguard_begin_recovery(&g, 20000u);
    opd_bt_txguard_end_recovery(&g, true);
    w.tx_off = opd_bt_txguard_should_skip_tx(&g);
    assert(opd_bt_work_waits(&w, 0u, false)); // now it is sent
}

} // namespace

int main() {
    test_power_on_read_during_a_start();
    test_start_asked_for_beside_a_stop();
    test_tripped_guard_lets_the_worker_sleep();
    test_requests_never_keep_the_worker_awake_for_nothing();
    test_rampatch_container_retry();
    test_nvm_patcher();
    test_nvm_iterator();
    test_symmetric_ibs();
    test_h4_framers_and_resync();
    test_hci_shims_and_soft_rewrite();
    test_lerdy_and_lesec();
    test_ble_multiadv_vsc_translation();
    test_tx_guard_self_heal();
    test_sco_hfp_telemetry();
    test_sco_enh_translation_and_tag28();
    test_hci_scan_serialization_bug3();
    test_madv_during_conn_wait();
    test_madv_restart_after_peer_connects();
    test_rlist_updates();
    test_rlist_selection();
    test_rlist_one_key_two_addresses();
    test_conn_refused_after_update();
    test_legacy_le_refused_reset();
    test_rx_watch();
    test_rlist_failures_release_host();
    test_paused_radio_state();
    test_host_rand_addr_deferral();
    test_txn_random_faults();
    std::printf("PASS: real-source Mac host BT suite (Rampatch container retry + Orne NVM + QCA IBS + H4 4400B + macOS 27.3 HCI shims + lerdy + lesec + BLE MultiAdv + Bug#3 Scan Serialization + TxGuard + HFP/SCO 0x043D) 100%% GREEN!\n");
    return 0;
}
