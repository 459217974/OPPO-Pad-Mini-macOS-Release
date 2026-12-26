// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): which processor's message ended a sleep of the CPUs (kern.opd2515.sleep_wakes).
//
// Every remote processor rings the CPUs through one interrupt (kIntidIpcc). ipccIrqHandler() in Opd2515Rproc.cpp reads the
// doorbell's id from the IPCC, clears it there and hands the value to WakeLog; nothing here touches a register.
// Used by the driver and by tests/lpm_host_test.cpp. The includer brings snprintf().
#ifndef OPD2515_WAKE_SOURCE_H
#define OPD2515_WAKE_SOURCE_H

#include <stddef.h>
#include <stdint.h>

namespace opd2515_wake {

struct Source {
    uint32_t id; // client << 16 | signal, as the IPCC reports it. Signal 0 is GLINK (for the AOP: QMP), 2 is SMP2P.
    const char *name;
};
// The doorbells that ensureIrqs() enables.
constexpr Source kSources[] = {
    { 0u << 16 | 0u,  "aop-qmp" },
    { 13u << 16 | 2u, "soccp-smp2p" },
    { 13u << 16 | 0u, "soccp-glink" },
    { 3u << 16 | 2u,  "adsp-smp2p" },
    { 3u << 16 | 0u,  "adsp-glink" },
    { 17u << 16 | 2u, "wpss-smp2p" },
    { 17u << 16 | 0u, "wpss-glink" },
};
constexpr uint32_t kKnown = sizeof(kSources) / sizeof(kSources[0]);
constexpr uint32_t kOther = kKnown;       // an id that is not in the table
constexpr uint32_t kEmpty = kKnown + 1u;  // the interrupt came and the IPCC had no doorbell pending
constexpr uint32_t kCounts = kKnown + 2u;
constexpr uint32_t kNoId = 0xffffffffu;

inline uint32_t sourceOf(uint32_t id) {
    if (id == kNoId) return kEmpty;
    for (uint32_t i = 0; i < kKnown; ++i) {
        if (kSources[i].id == id) return i;
    }
    return kOther;
}

inline const char *sourceName(uint32_t i) { return i < kKnown ? kSources[i].name : i == kOther ? "other" : "empty"; }

struct Counts {
    uint32_t wakes[kCounts]; // the first doorbell read after the interrupt had ended a sleep of the CPUs
    uint32_t rings[kCounts]; // every doorbell read
};

inline Counts since(const Counts &now, const Counts &then) {
    Counts d = {};
    for (uint32_t i = 0; i < kCounts; ++i) {
        d.wakes[i] = now.wakes[i] - then.wakes[i];
        d.rings[i] = now.rings[i] - then.rings[i];
    }
    return d;
}

// woke() runs with interrupts masked and all other CPUs parked, take() in the interrupt handler that follows, which is the
// only writer of the counts. Several doorbells may wait by then; the IPCC does not tell which of them was first.
struct WakeLog {
    Counts   n;
    uint32_t armed;
    uint32_t lastId;  // of the last wake
    uint32_t otherId; // the last one that is not in the table

    void woke() { __atomic_store_n(&armed, 1u, __ATOMIC_RELEASE); }

    // first: the first read of this run of the handler. kNoId counts only there: it ends every other run as well.
    void take(uint32_t id, bool first) {
        const uint32_t i = sourceOf(id);
        if (i == kOther) otherId = id;
        if (i != kEmpty || first) __atomic_fetch_add(&n.rings[i], 1u, __ATOMIC_RELAXED);
        if (!first || __atomic_exchange_n(&armed, 0u, __ATOMIC_ACQ_REL) == 0u) return;
        lastId = id;
        __atomic_fetch_add(&n.wakes[i], 1u, __ATOMIC_RELAXED);
    }
};

// Appends at `at`, returns the new length. Never more than cap - 1 characters.
template <typename... Args>
inline uint32_t append(char *buf, uint32_t cap, uint32_t at, const char *fmt, Args... args) {
    if (at + 1u >= cap) return at;
    const int n = snprintf(buf + at, cap - at, fmt, args...);
    if (n < 0) return at;
    return static_cast<uint32_t>(n) >= cap - at ? cap - 1u : at + static_cast<uint32_t>(n);
}

// "ipcc=10 soccp-glink=9/21 adsp-glink=1/1": wakes, and for each source that rang its wakes and rings.
inline uint32_t formatCounts(char *buf, uint32_t cap, uint32_t at, const Counts &c) {
    uint32_t sum = 0u;
    for (uint32_t i = 0; i < kCounts; ++i) sum += c.wakes[i];
    at = append(buf, cap, at, "ipcc=%u", sum);
    for (uint32_t i = 0; i < kCounts; ++i) {
        if ((c.wakes[i] | c.rings[i]) != 0u) at = append(buf, cap, at, " %s=%u/%u", sourceName(i), c.wakes[i], c.rings[i]);
    }
    return at;
}

// What the charging firmware (SoCCP) sent over its GLINK channel.
struct BatteryMsgs {
    uint32_t reports;  // notifications of the battery service: sent without a question
    uint32_t answers;  // to our questions and settings
    uint32_t others;   // for the other services on the channel (USB-C)
    uint32_t lastCode; // of the last report, 0 without one
};

inline BatteryMsgs since(const BatteryMsgs &now, const BatteryMsgs &then) {
    return { now.reports - then.reports, now.answers - then.answers, now.others - then.others,
             now.reports != then.reports ? now.lastCode : 0u };
}

// kern.opd2515.sleep_battery_settle: with it, the CPUs stop only when our questions to the charging firmware are answered.
// Two looks in a row, because the next question may follow a moment after an answer.
constexpr uint32_t kSettleStepMs = 2u;
constexpr uint32_t kSettleMaxMs = 200u;
struct Settle {
    uint32_t ms;
    uint32_t idle;
    // Returns whether to wait another kSettleStepMs.
    bool wait(bool asking) {
        idle = asking ? 0u : idle + 1u;
        if (idle >= 2u || ms >= kSettleMaxMs) return false;
        ms += kSettleStepMs;
        return true;
    }
};

// Whether a charger is there after the wait: the newest answer counts, and without one what was known before.
inline bool onlineAfter(bool known, uint32_t seen, uint32_t seq, bool answer) { return seq != seen ? answer : known; }

} // namespace opd2515_wake

#endif // OPD2515_WAKE_SOURCE_H
