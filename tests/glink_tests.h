// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared-source Gate C host unit tests (ASan + UBSan) for QcomGlink.c.
// Included by tests/telemetry_host_test.cpp so Linux & macOS Gate C execute it automatically.
#pragma once

#include <cstdio>
#include <cstdint>
#include <cstring>

extern "C" {
#include "qcom/QcomGlink.h"
#include "qcom/QcomGlink.c"
}

namespace opd_glink_test {

struct MockLink {
    uint32_t d[4]; // d[0]=tx.tail, d[1]=tx.head, d[2]=rx.tail, d[3]=rx.head
    uint8_t  tx_buf[256];
    uint8_t  rx_buf[256];
    uint32_t kicks;
    uint32_t state_ups;
    uint32_t state_downs;
    uint32_t rx_count;
    uint32_t last_rx_len;
    uint8_t  last_rx[128];
};

static void mock_kick(void *ctx) { static_cast<MockLink *>(ctx)->kicks++; }
static void mock_state(void *ctx, QcomGlinkChannel *, int up) {
    auto *m = static_cast<MockLink *>(ctx);
    if (up) m->state_ups++;
    else m->state_downs++;
}
static void mock_recv(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    auto *m = static_cast<MockLink *>(ctx);
    m->rx_count++;
    m->last_rx_len = len;
    if (len <= sizeof(m->last_rx)) std::memcpy(m->last_rx, data, len);
}

static uint32_t rd32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

static void remote_push_rx(MockLink *m, const uint8_t *hdr, uint32_t hlen, const uint8_t *pay, uint32_t plen) {
    uint32_t head = m->d[3];
    for (uint32_t i = 0; i < hlen; ++i) { m->rx_buf[head] = hdr[i]; if (++head == sizeof(m->rx_buf)) head = 0; }
    for (uint32_t i = 0; i < plen; ++i) { m->rx_buf[head] = pay[i]; if (++head == sizeof(m->rx_buf)) head = 0; }
    head = (head + 7u) & ~7u;
    if (head >= sizeof(m->rx_buf)) head -= static_cast<uint32_t>(sizeof(m->rx_buf));
    m->d[3] = head;
}

static void remote_push_cmd(MockLink *m, uint16_t cmd, uint16_t p1, uint32_t p2) {
    uint8_t b[8] = {
        static_cast<uint8_t>(cmd), static_cast<uint8_t>(cmd >> 8),
        static_cast<uint8_t>(p1),  static_cast<uint8_t>(p1 >> 8),
        0, 0, 0, 0
    };
    wr32(b + 4, p2);
    remote_push_rx(m, b, 8u, nullptr, 0u);
}

static void remote_push_open(MockLink *m, uint16_t rcid, const char *name) {
    uint32_t n = static_cast<uint32_t>(std::strlen(name)) + 1u;
    uint8_t b[8] = { QCOM_GLINK_OPEN, 0, static_cast<uint8_t>(rcid), static_cast<uint8_t>(rcid >> 8), 0, 0, 0, 0 };
    wr32(b + 4, n);
    remote_push_rx(m, b, 8u, reinterpret_cast<const uint8_t *>(name), n);
}

static void remote_push_intent(MockLink *m, uint16_t rcid, uint32_t sz, uint32_t id) {
    uint8_t b[16] = { QCOM_GLINK_INTENT, 0, static_cast<uint8_t>(rcid), static_cast<uint8_t>(rcid >> 8), 0, 0, 0, 0 };
    wr32(b + 4, 1u);
    wr32(b + 8, sz);
    wr32(b + 12, id);
    remote_push_rx(m, b, 16u, nullptr, 0u);
}

static void remote_push_data(MockLink *m, uint16_t rcid, uint32_t liid, const uint8_t *pay, uint32_t len) {
    uint8_t b[16] = { QCOM_GLINK_TX_DATA, 0, static_cast<uint8_t>(rcid), static_cast<uint8_t>(rcid >> 8), 0, 0, 0, 0 };
    wr32(b + 4, liid);
    wr32(b + 8, len);
    wr32(b + 12, 0u);
    remote_push_rx(m, b, 16u, pay, len);
}

struct TxRec {
    uint16_t cmd;
    uint16_t p1;
    uint32_t p2;
    uint32_t p3;
    uint32_t p4;
};

static uint32_t remote_drain_tx(MockLink *m, TxRec *recs, uint32_t max_recs) {
    uint32_t cnt = 0;
    while (m->d[0] != m->d[1]) {
        uint8_t h[8];
        uint32_t t = m->d[0];
        for (uint32_t i = 0; i < 8u; ++i) h[i] = m->tx_buf[(t + i) % sizeof(m->tx_buf)];
        uint16_t cmd = static_cast<uint16_t>(h[0] | (h[1] << 8));
        uint16_t p1  = static_cast<uint16_t>(h[2] | (h[3] << 8));
        uint32_t p2  = rd32(h + 4);
        uint32_t adv = 8u, p3 = 0u, p4 = 0u;
        if (cmd == QCOM_GLINK_OPEN) {
            adv = (8u + (p2 & 0xffffu) + 7u) & ~7u;
        } else if (cmd == QCOM_GLINK_INTENT) {
            uint8_t extra[8];
            for (uint32_t i = 0; i < 8u; ++i) extra[i] = m->tx_buf[(t + 8u + i) % sizeof(m->tx_buf)];
            p3 = rd32(extra);
            p4 = rd32(extra + 4);
            adv = 8u + 8u * p2;
        } else if (cmd == QCOM_GLINK_TX_DATA || cmd == QCOM_GLINK_TX_DATA_CONT) {
            uint8_t extra[8];
            for (uint32_t i = 0; i < 8u; ++i) extra[i] = m->tx_buf[(t + 8u + i) % sizeof(m->tx_buf)];
            p3 = rd32(extra);
            p4 = rd32(extra + 4);
            adv = (16u + p3 + 7u) & ~7u;
        }
        if (recs && cnt < max_recs) {
            recs[cnt] = { cmd, p1, p2, p3, p4 };
        }
        cnt++;
        m->d[0] = (m->d[0] + adv) % static_cast<uint32_t>(sizeof(m->tx_buf));
    }
    return cnt;
}

static QcomGlinkChannel *setup_open_channel(MockLink *m, QcomGlink *g, uint8_t *storage,
                                            uint32_t features, uint32_t intent_cnt, int &fails) {
    std::memset(m, 0, sizeof(*m));
    QcomGlinkFifo tx = { &m->d[1], &m->d[0], m->tx_buf, static_cast<uint32_t>(sizeof(m->tx_buf)) };
    QcomGlinkFifo rx = { &m->d[3], &m->d[2], m->rx_buf, static_cast<uint32_t>(sizeof(m->rx_buf)) };
    qcom_glink_init(g, tx, rx, mock_kick, m);
    QcomGlinkClient cli = { mock_state, mock_recv };
    QcomGlinkChannel *ch = qcom_glink_channel(g, "IPCRTR", 64u, intent_cnt, storage, &cli, m, 1);
    if (!ch) { fails++; return nullptr; }
    qcom_glink_poll(g);
    remote_drain_tx(m, nullptr, 0);
    remote_push_cmd(m, QCOM_GLINK_VERSION, 1u, features);
    remote_push_cmd(m, QCOM_GLINK_VERSION_ACK, 1u, features);
    qcom_glink_poll(g);
    remote_drain_tx(m, nullptr, 0);
    remote_push_open(m, 10u, "IPCRTR");
    remote_push_cmd(m, QCOM_GLINK_OPEN_ACK, ch->lcid, 0u);
    qcom_glink_poll(g);
    remote_drain_tx(m, nullptr, 0);
    if (!ch->up) fails++;
    return ch;
}

static int run_all() {
    int fails = 0;
    auto check = [&](bool cond, const char *msg) {
        if (!cond) {
            std::fprintf(stderr, "FAIL [glink_tests]: %s\n", msg);
            fails++;
        }
    };

    // ---- 1. QcomGlink RX_DONE / RX_DONE_W_REUSE retry when TX FIFO full ----
    {
        MockLink m;
        QcomGlink g;
        uint8_t storage[2 * 64];
        QcomGlinkChannel *ch = setup_open_channel(&m, &g, storage, QCOM_GLINK_FEATURE_INTENT_REUSE, 2u, fails);
        check(ch != nullptr, "reuse channel up");

        m.d[0] = 0u;
        m.d[1] = static_cast<uint32_t>(sizeof(m.tx_buf)) - 24u;
        check(qcom_glink_tx_avail(&g.tx) == 0u, "tx_avail == 0");

        const uint8_t msg[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        remote_push_data(&m, 10u, 1u, msg, sizeof(msg));
        check(qcom_glink_poll(&g) == 1, "polled TX_DATA while TX full");
        check(m.rx_count == 1u && m.last_rx_len == 8u, "data delivered");
        check(g.rx_done_retries >= 1u && ch->local[0].done_pending == 1u, "done_pending recorded");
        check(g.notify_sent == 1u, "READ_NOTIF sent when RX_DONE blocked");

        // Remote drains TX FIFO -> next poll MUST flush RX_DONE_W_REUSE!
        m.d[0] = m.d[1];
        qcom_glink_poll(&g);
        TxRec recs[16];
        uint32_t n = remote_drain_tx(&m, recs, 16);
        bool sawDoneReuse = false;
        for (uint32_t i = 0; i < n; ++i) {
            if (recs[i].cmd == QCOM_GLINK_RX_DONE_W_REUSE && recs[i].p1 == ch->lcid && recs[i].p2 == 1u) {
                sawDoneReuse = true;
            }
        }
        check(sawDoneReuse && ch->local[0].done_pending == 0u, "RX_DONE_W_REUSE retried & cleared");

        // Non-reuse mode: must retry BOTH RX_DONE and INTENT re-advertise
        ch = setup_open_channel(&m, &g, storage, 0u, 2u, fails);
        m.d[0] = 0u;
        m.d[1] = static_cast<uint32_t>(sizeof(m.tx_buf)) - 24u;
        remote_push_data(&m, 10u, 1u, msg, sizeof(msg));
        check(qcom_glink_poll(&g) == 1, "polled TX_DATA non-reuse");
        m.d[0] = m.d[1];
        qcom_glink_poll(&g);
        n = remote_drain_tx(&m, recs, 16);
        bool sawDone = false, sawIntent = false;
        for (uint32_t i = 0; i < n; ++i) {
            if (recs[i].cmd == QCOM_GLINK_RX_DONE && recs[i].p1 == ch->lcid && recs[i].p2 == 1u) sawDone = true;
            if (recs[i].cmd == QCOM_GLINK_INTENT && recs[i].p1 == ch->lcid && recs[i].p4 == 1u) sawIntent = true;
        }
        check(sawDone && sawIntent, "non-reuse RX_DONE + INTENT re-advertise retried");
    }

    // ---- 2. QcomGlink remote intent dedup + RX_INTENT_REQ size escalation ----
    {
        MockLink m;
        QcomGlink g;
        uint8_t storage[2 * 64];
        QcomGlinkChannel *ch = setup_open_channel(&m, &g, storage, QCOM_GLINK_FEATURE_INTENT_REUSE, 2u, fails);

        remote_push_intent(&m, 10u, 32u, 7u);
        remote_push_intent(&m, 10u, 64u, 7u); // same ID updated in-place!
        qcom_glink_poll(&g);
        uint32_t cnt7 = 0u, sz7 = 0u;
        for (unsigned k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k) {
            if (ch->remote[k].valid && ch->remote[k].id == 7u) { cnt7++; sz7 = ch->remote[k].size; }
        }
        check(cnt7 == 1u && sz7 == 64u, "duplicate remote intent id=7 deduplicated & updated");

        uint8_t buf[96];
        std::memset(buf, 0x5a, sizeof(buf));
        check(qcom_glink_send(&g, ch, buf, 72u) == QcomGlinkAgain, "72B asks for intent");
        TxRec recs[16];
        uint32_t n = remote_drain_tx(&m, recs, 16);
        check(n == 1u && recs[0].cmd == QCOM_GLINK_RX_INTENT_REQ && recs[0].p2 == 72u, "asked 72B");

        // Escalate to 96B before 72B intent arrives -> must send fresh RX_INTENT_REQ(96)!
        check(qcom_glink_send(&g, ch, buf, 96u) == QcomGlinkAgain, "96B escalates intent ask");
        n = remote_drain_tx(&m, recs, 16);
        check(n == 1u && recs[0].cmd == QCOM_GLINK_RX_INTENT_REQ && recs[0].p2 == 96u, "escalated to 96B");

        // Same/smaller size does not spam duplicate requests
        check(qcom_glink_send(&g, ch, buf, 80u) == QcomGlinkAgain, "80B suppressed while 96B pending");
        check(remote_drain_tx(&m, recs, 16) == 0u, "no spam for <= intent_asked_size");
    }

    // ---- 3. QcomGlink atomic TX space check on CLOSE and RX_INTENT_REQ ----
    {
        MockLink m;
        QcomGlink g;
        uint8_t storage[2 * 64];
        (void)setup_open_channel(&m, &g, storage, QCOM_GLINK_FEATURE_INTENT_REUSE, 2u, fails);

        // Leave 8 B of tx_avail (enough for CLOSE_ACK, NOT CLOSE_ACK+CLOSE = 16 B)
        m.d[0] = 0u;
        m.d[1] = static_cast<uint32_t>(sizeof(m.tx_buf)) - 32u;
        check(qcom_glink_tx_avail(&g.tx) == 8u, "tx_avail == 8B");

        remote_push_cmd(&m, QCOM_GLINK_CLOSE, 10u, 0u);
        uint32_t headBefore = m.d[1];
        qcom_glink_poll(&g);

        uint32_t closeAcks = 0u, closes = 0u;
        m.d[0] = headBefore;
        TxRec recs[16];
        uint32_t n1 = remote_drain_tx(&m, recs, 16);
        for (uint32_t i = 0; i < n1; ++i) {
            if (recs[i].cmd == QCOM_GLINK_CLOSE_ACK) closeAcks++;
            if (recs[i].cmd == QCOM_GLINK_CLOSE) closes++;
        }
        check(closeAcks == 0u && closes == 0u, "CLOSE deferred cleanly when <16B TX room");

        qcom_glink_poll(&g);
        uint32_t n2 = remote_drain_tx(&m, recs, 16);
        for (uint32_t i = 0; i < n2; ++i) {
            if (recs[i].cmd == QCOM_GLINK_CLOSE_ACK) closeAcks++;
            if (recs[i].cmd == QCOM_GLINK_CLOSE) closes++;
        }
        check(closeAcks == 1u && closes == 1u && m.state_downs == 1u,
              "CLOSE emitted exactly 1 CLOSE_ACK + 1 CLOSE after TX drained");
    }

    return fails;
}

} // namespace opd_glink_test
