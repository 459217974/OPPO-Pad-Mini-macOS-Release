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

// What the charging firmware (SoCCP) sent over its GLINK channel. Answers count the replies to our own questions and settings,
// including those to the requests that switch the reports off and on.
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

// kern.opd2515.sleep_battery_mute: the battery service of the charging firmware reports about every 30 s, awake and asleep, and each
// report wakes the CPUs. The request for them (op 0x04) has no field for a pace, and Android (oplus_chg_v2.ko) sends it once,
// keeps it over a suspend and takes each report as a wake event: the firmware chooses the pace. With the switch, a system sleep
// without a charger asks the firmware to stop the reports (op 0x05) and asks for them again (op 0x04) when the sleep ends or a
// charger is found. The checks of the charge need the reports and run only with a charger, and power that we give to a device on
// the port has reports of its own, so neither sleep mutes them. Asleep without a charger the battery driver asks the firmware
// nothing but whether a charger is there. The reports also carry the port's OTG and cable-ID changes (codes 0x50, 0x51, 0x53)
// that Opd2515Usb follows. The OTG changes follow power that we give, which keeps the reports on; a cable-ID change is not sent
// again, so when the reports come back the USB driver takes its cable ID as unknown, as after a report of one.
// A charger that comes meanwhile is found by asking: after a message of another service on the firmware's channel (USB-C), and
// at the end of a freeze once kLookEverySec of sleep have gone by since the last question that went out.
constexpr uint32_t kLookEverySec = 300u;

inline bool reportsOff(uint32_t mode, bool known, bool online, bool ownBus) { return mode != 0u && known && !online && !ownBus; }

struct Mute {
    bool off;            // as last asked of the firmware
    uint32_t turns;      // requests sent: off and on again
    uint32_t looks;      // questions about a charger that no report started and that went out
    uint32_t lookSec;    // seconds of sleep at the last one
    uint32_t others;     // messages of the other services on the channel, as counted then

    // Returns whether to send a request now: off when `off` has become true, on when it has become false. others: the messages
    // of the other services so far; only those that come after the reports went off lead to a question.
    bool step(bool want, uint32_t othersNow) {
        if (want == off) return false;
        off = want;
        if (want) this->others = othersNow;
        ++turns;
        return true;
    }
    // timeUp: a freeze ran its time. Whether to ask for a charger.
    bool due(bool timeUp, uint32_t othersNow, uint32_t sleptSec) const {
        return off && (othersNow != others || (timeUp && sleptSec - lookSec >= kLookEverySec));
    }
    // The question went out: the messages counted and the seconds of sleep when it was decided.
    void looked(uint32_t othersThen, uint32_t sleptSec) {
        others = othersThen;
        lookSec = sleptSec;
        ++looks;
    }
};

// At the end of a freeze that ran its time: whether to look at the firmware's messages before the next one. With CX off (deep) a
// message may not have woken the cores. With the reports off only when a question is due and the sleep goes on (not last).
inline bool freezeEndLook(bool deep, bool due, bool last) { return deep || (due && !last); }

// sysRemoteEvent(): the CPUs woke for a message of another processor, or a freeze ran its time (timeUp). Waits 50 ms for the
// threads that handle the messages, up to 200 ms for an answer about a charger that a report or our own question leads to, asks
// for a charger when the reports are off and a question is due (Mute::due), and settles. With the reports off every answer is to
// a question of ours, so also one that comes after the wait counts at the next event. The question counts as asked (Mute::looked)
// only when it went out: a refresh that finds a question of the driver still open sends nothing. ask() only signals the driver's
// work loop, which sends the question a little later; until asks() moves, an answer seen is to an earlier question and does not
// end the wait, else the CPUs would sleep with the question not counted and ask again at once at the next event.
// Env: sleep(ms), notifs(), answers(&online) (answers about a charger), others(), ask(), asks() (questions about a charger that
// went out), settle(seen, &online). *notifs: the reports seen, before and after. Returns the answers about a charger seen, read
// after the reports, so that an answer to a report that comes in between counts at the next event; *known: an answer counted.
template <class Env>
inline uint32_t remoteLook(Env &env, Mute &m, bool timeUp, uint32_t sleptSec, uint32_t *notifsSeen, uint32_t seen, bool *online,
                           bool *known) {
    const uint32_t notifs = *notifsSeen;
    const bool muted = m.off;
    bool asked = false;
    uint32_t others = 0u, asks = 0u, now = 0u;
    for (uint32_t ms = 0u; ms < 50u || (ms < 200u && (asked || env.notifs() != notifs)); ms += 2u) {
        env.sleep(2u);
        if (muted && !asked && m.due(timeUp, others = env.others(), sleptSec)) {
            asks = env.asks();
            env.ask();
            asked = true;
        }
        if ((muted || env.notifs() != notifs) && (!asked || env.asks() != asks) && env.answers(&now) != seen) {
            *online = now != 0u;
            *known = true;
            break;
        }
    }
    if (asked && env.asks() != asks) m.looked(others, sleptSec);
    env.settle(seen, online);
    *notifsSeen = env.notifs();
    const uint32_t seq = env.answers(&now);
    if (muted && seq != seen) {
        *online = now != 0u;
        *known = true;
    }
    return seq;
}

// The battery driver's side of kern.opd2515.sleep_battery_mute: what went out to the firmware, and what to send next. A start of
// the channel turns the reports on, as setChannelUp() asks for them. "Reports on" counts as done when the firmware has replied;
// until then a pass of the refresh timer sends it again, kOnTries times in all, and the pass after the last one without a reply
// gives up (kGiveUp) and says so once.
constexpr uint32_t kOnTries = 4u;
struct ReportsLink {
    enum Act : uint8_t { kNone, kSendOff, kSendOn, kGiveUp };
    bool off;          // the last request that went out stops the reports
    bool onOpen;       // it asks for them again, and the firmware has not replied yet
    uint32_t up;       // the channel's start it went out on
    uint32_t onAcks;   // replies to "reports on" counted when it went out
    uint32_t onTries;  // times it went out

    bool isOff(uint32_t upCnt) const { return off && up == upCnt; }
    // want: the reports wanted off; upCnt: starts of the channel; acks: replies to "reports on" so far; timer: a pass of the
    // refresh timer, the only one that sends "reports on" again.
    Act next(bool want, bool chanUp, uint32_t upCnt, uint32_t acks, bool timer) {
        if (!chanUp) return kNone;
        if (want) return isOff(upCnt) ? kNone : kSendOff;
        if (isOff(upCnt)) return kSendOn;
        if (!onOpen || up != upCnt) return kNone;
        if (acks != onAcks) {
            onOpen = false;
            return kNone;
        }
        if (!timer) return kNone;
        if (onTries < kOnTries) return kSendOn;
        onOpen = false;
        return kGiveUp;
    }
    // After next(): whether the request went out. One that could not be sent is tried again at the next pass. Returns whether the
    // reports came back on after they were off.
    bool done(Act a, bool sent, uint32_t upCnt, uint32_t acks) {
        if ((a != kSendOff && a != kSendOn) || !sent) return false;
        const bool resumed = a == kSendOn && isOff(upCnt);
        onTries = a == kSendOn && !resumed && onOpen && up == upCnt ? onTries + 1u : 1u;
        off = a == kSendOff;
        onOpen = a == kSendOn;
        up = upCnt;
        onAcks = acks;
        return resumed;
    }
};

} // namespace opd2515_wake

#endif // OPD2515_WAKE_SOURCE_H
