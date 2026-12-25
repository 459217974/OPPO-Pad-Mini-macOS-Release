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
// says more. In the balanced profile this is the governor's own pressure.
struct ChargeHeat {
    int32_t gear = -1;    // of the case, by the balanced limits; -1 = none
    uint8_t die = 0u;
};
static inline uint8_t chargeHeatStep(ChargeHeat &h, uint8_t pressure, uint8_t profile, int32_t dieDeciC, int32_t caseDeciC) {
    using namespace opd2515_power;
    const ThermalPolicyParams &pol = thermalPolicyParams(kThermalProfileBalanced);
    h.die = diePressureStepProfile(dieDeciC, h.die, pol);
    if (caseDeciC > kTsensInvalidDeciC) h.gear = shellGearStep(h.gear, caseDeciC + pol.shellOffsetDeciC);
    if (profile == kThermalProfileBalanced) return pressure;
    const uint8_t c = shellGearPressure(h.gear);
    const uint8_t own = h.die > c ? h.die : c;
    return own > pressure ? own : pressure;
}

} // namespace opd2515_charge

#endif // OPD2515_CHARGE_RULES_H
