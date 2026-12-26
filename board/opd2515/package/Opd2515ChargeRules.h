// SPDX-License-Identifier: BSD-2-Clause-Patent
// Small rules of the charging code, without the kernel: tests/charge_rules_host_test.cpp compiles the same code.
#ifndef OPD2515_CHARGE_RULES_H
#define OPD2515_CHARGE_RULES_H

#include <stdint.h>

#include "Opd2515PowerProto.h"

namespace opd2515_charge {

// ---- The charger's input (property 5: 0 = off, -1 = on again, more = its limit in uA) ----
// Reading it back does not tell whether it is off, so what counts is the answer to the last message. The battery driver sends them all
// (Opd2515Battery.cpp) and its loop alone uses this.
constexpr uint64_t kInputLateMs  = 900u;    // an answer that takes longer is not waited for any more
constexpr uint32_t kInputAgainMs = 1000u;   // so often is a message repeated that nobody has confirmed: later than kInputLateMs
struct InputAsk {
    int32_t  want;      // what it was told last
    uint32_t open;      // messages without an answer yet
    bool     sure;      // the answer to the last one was "done"
    bool     held;      // somebody has switched the input off (`batt suspend`)
    bool     leaving;   // and on again, which the firmware has not confirmed
    uint64_t at;
};

static inline void inputSaid(InputAsk &a, int32_t val, bool sent, uint64_t now) {
    if (now - a.at >= kInputLateMs) a.open = 0u;
    a.at = now;
    a.want = val;
    a.sure = false;
    if (sent) a.open++;
}

// Answers come in the order of the messages: only the last one says how things are now.
static inline void inputAnswered(InputAsk &a, int32_t res) {
    if (a.open == 0u || --a.open != 0u) return;
    a.sure = res == 0;
    if (a.sure && a.leaving && a.want == -1) a.held = a.leaving = false;
}

// The channel is gone: a firmware that has started again knows nothing of what was said.
static inline void inputForgotten(InputAsk &a) {
    a.sure = false;
    a.open = 0u;
}

static inline bool inputIsOff(const InputAsk &a) { return a.sure && a.want == 0; }

// `batt suspend` and its end. confirm: the end counts once the firmware has confirmed it, and is said again until then (a.leaving).
static inline void inputHold(InputAsk &a, bool sent) {
    a.held = sent;
    a.leaving = false;
}
static inline void inputRelease(InputAsk &a, bool confirm) {
    if (confirm && a.held) a.leaving = true;
    else a.held = a.leaving = false;
}

// ---- How warm the tablet is for charging, 0..3 ----
// A profile that lets the processor run hotter does not let the charger do the same: the limits of the balanced profile hold as well, whichever
// says more. In the balanced profile this is the governor's own pressure. Without either temperature, as with the thermal control off, the
// governor's word counts alone and no step is kept.
struct ChargeHeat {
    int32_t gear = -1;    // of the case, by the balanced limits; -1 = none
    uint8_t die = 0u;
};
static inline uint8_t chargeHeatStep(ChargeHeat &h, uint8_t pressure, uint8_t profile, int32_t dieDeciC, int32_t caseDeciC) {
    using namespace opd2515_power;
    if (dieDeciC <= kTsensInvalidDeciC && caseDeciC <= kTsensInvalidDeciC) {
        h = {};
        return pressure;
    }
    const ThermalPolicyParams &pol = thermalPolicyParams(kThermalProfileBalanced);
    h.die = diePressureStepProfile(dieDeciC, h.die, pol);
    if (caseDeciC > kTsensInvalidDeciC) h.gear = shellGearStep(h.gear, caseDeciC + pol.shellOffsetDeciC);
    if (profile == kThermalProfileBalanced) return pressure;
    const uint8_t c = shellGearPressure(h.gear);
    const uint8_t own = h.die > c ? h.die : c;
    return own > pressure ? own : pressure;
}

// ---- A plain 5 V wall charger ----
// The firmware takes 0.5 A from it until somebody says more. The stock driver asks for 10 W, 2 A at 5 V, in steps, and goes one step back when
// VBUS gives way. Only for a charger that the firmware calls type 2 (D+ and D- joined, no data) in this very round: a computer's port never
// gets more than kPlainMa[0] from here.
constexpr uint16_t kPlainMa[] = { 500u, 900u, 1200u, 1500u, 1750u, 2000u };
constexpr uint8_t  kPlainTop = sizeof(kPlainMa) / sizeof(kPlainMa[0]) - 1u;
constexpr uint8_t  kPlainLow = 2u;             // so many low readings in a row: a step back
constexpr uint8_t  kPlainMute = 3u;            // so many rounds without the type: back to the first step
constexpr uint32_t kPlainSettleMs = 200u;      // VBUS counts so long after a limit was confirmed
constexpr uint32_t kPlainSameMs = 100u;        // two times of reading closer than this are one reading: they come from two clocks
constexpr uint32_t kPlainFellMs = 15000u;      // VBUS gone so soon after a step up: because of it
constexpr uint32_t kPlainBlinkMs = 3000u;      // gone for less than this: the charger, not a hand
constexpr uint32_t kPlainForgetMs = 10000u;    // gone for longer: another charger
constexpr uint32_t kPlainLookMs = 10000u;      // so often is the limit read back
struct PlainBoost {
    int32_t  haveMa;     // the limit this code has had confirmed or has read while it was at work; 0 = none
    bool     on;         // at work, haveMa is what the firmware has
    uint8_t  step, top;  // top: this charger holds no more
    uint8_t  low, mute;
    uint64_t raisedAt, saidAt, seenAt, goneAt, lookedAt;
};

static inline void plainFell(PlainBoost &p) { p.top = p.step != 0u ? static_cast<uint8_t>(p.step - 1u) : 0u; }

// The limit was read: at the beginning, after a session or a sleep, and every kPlainLookMs. False: the input is off, nothing is to be done.
static inline bool plainRead(PlainBoost &p, int32_t ua, uint64_t now) {
    p.lookedAt = now;
    if (ua == 0) { p.on = false; return false; }
    const int32_t ma = ua < 0 ? kPlainMa[0] : ua / 1000;
    if (p.on && ma == p.haveMa) return true;
    // Less than was confirmed: VBUS was away for a moment that nobody saw.
    if (p.on && ma < p.haveMa && p.raisedAt != 0u && now - p.raisedAt < kPlainFellMs) plainFell(p);
    p.haveMa = ma;
    p.step = 0u;
    while (p.step < p.top && kPlainMa[p.step + 1u] <= ma) p.step++;
    p.low = 0u;
    p.raisedAt = 0u;
    p.saidAt = now;
    p.on = true;
    return true;
}

// One round with a plain charger. vbusAt: when VBUS was read. The answer is the limit it shall have, in mA.
static inline int32_t plainStep(PlainBoost &p, bool mayRaise, int32_t vbusMv, uint64_t vbusAt, int32_t vbatMv, uint64_t now) {
    if (p.haveMa != kPlainMa[p.step] || vbusAt < p.seenAt + kPlainSameMs || vbusAt <= p.saidAt + kPlainSettleMs) return kPlainMa[p.step];
    p.seenAt = vbusAt;
    if (vbusMv < (vbatMv > 4100 ? 4550 : 4500)) {
        if (++p.low >= kPlainLow && p.step != 0u) {
            plainFell(p);
            p.step = p.top;
            p.low = 0u;
            p.raisedAt = 0u;
        }
    } else {
        p.low = 0u;
        if (mayRaise && p.step < p.top) {
            p.step++;
            p.raisedAt = now;
        }
    }
    return kPlainMa[p.step];
}

static inline void plainSaid(PlainBoost &p, int32_t ma, uint64_t now) {
    p.haveMa = ma;
    p.saidAt = now;
}

static inline void plainGone(PlainBoost &p, uint64_t now) {
    if (p.goneAt == 0u) p.goneAt = now;
}

// There is power again.
static inline void plainBack(PlainBoost &p, uint64_t now) {
    if (p.goneAt == 0u) return;
    const uint64_t away = now - p.goneAt;
    if (away >= kPlainForgetMs) p.top = kPlainTop;
    else if (p.step != 0u && (away < kPlainBlinkMs || (p.raisedAt != 0u && p.goneAt - p.raisedAt < kPlainFellMs))) plainFell(p);
    p.goneAt = 0u;
    p.step = 0u;
    p.raisedAt = 0u;
    p.on = false;
}

// VBUS is read every 500 ms while something may change. Not for hours because charging is paused and no step up is allowed.
static inline bool plainWatches(const PlainBoost &p, bool mayRaise, uint64_t now) {
    return p.on && ((mayRaise && p.step < p.top) || (p.low != 0u && p.step != 0u) || (p.raisedAt != 0u && now - p.raisedAt < kPlainFellMs));
}

// What is left to be undone: a limit above the first step.
static inline bool plainRaised(const PlainBoost &p) { return p.haveMa > kPlainMa[0]; }

} // namespace opd2515_charge

#endif // OPD2515_CHARGE_RULES_H
