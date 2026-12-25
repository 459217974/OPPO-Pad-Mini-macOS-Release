// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) of Opd2515ChargeRules.h.
#undef NDEBUG
#include <cassert>
#include <cstdio>

#include "../board/opd2515/package/Opd2515ChargeRules.h"

using namespace opd2515_charge;

namespace {

void testInputOff() {
    InputAsk a = {};
    assert(!inputIsOff(a));
    inputSaid(a, 0, true, 10000u);
    assert(!inputIsOff(a));
    inputAnswered(a, 0);
    assert(inputIsOff(a));
    inputAnswered(a, -5);                       // an answer nobody waits for
    assert(inputIsOff(a));
    // On again: off no more from the moment it is said, and the answer to that is not one to a 0.
    inputSaid(a, -1, true, 20000u);
    assert(!inputIsOff(a));
    inputAnswered(a, 0);
    assert(!inputIsOff(a));
    // Two messages under way: the first answer is for the first one.
    inputSaid(a, -1, true, 30000u);
    inputSaid(a, 0, true, 30100u);
    inputAnswered(a, 0);
    assert(!inputIsOff(a));
    inputAnswered(a, 0);
    assert(inputIsOff(a));
    // Refused, and not even sent.
    inputSaid(a, 0, true, 40000u);
    inputAnswered(a, -22);
    assert(!inputIsOff(a));
    inputSaid(a, 0, false, 50000u);
    inputAnswered(a, 0);
    assert(!inputIsOff(a));
    // Lost: said again later, one answer is enough.
    inputSaid(a, 0, true, 60000u);
    inputSaid(a, 0, true, 60000u + kInputAgainMs);
    inputAnswered(a, 0);
    assert(inputIsOff(a));
    // The channel goes away: not off any more, and a late answer does not make it so.
    inputForgotten(a);
    assert(!inputIsOff(a));
    inputAnswered(a, 0);
    assert(!inputIsOff(a));
}

// The end of `batt suspend`.
void testRelease() {
    InputAsk a = {};
    inputSaid(a, 0, true, 10000u);
    inputHold(a, true);
    inputAnswered(a, 0);
    assert(a.held && !a.leaving && inputIsOff(a));
    // The -1 gets lost twice: it stays held, and is said again.
    for (uint64_t t = 20000u; t < 24000u; t += 2000u) {
        inputSaid(a, -1, true, t);
        inputRelease(a, true);
        assert(a.held && a.leaving && !inputIsOff(a));
    }
    inputSaid(a, -1, true, 24000u);
    inputRelease(a, true);
    inputAnswered(a, 0);
    assert(!a.held && !a.leaving);
    // Refused is not confirmed.
    inputSaid(a, 0, true, 30000u);
    inputHold(a, true);
    inputSaid(a, -1, true, 32000u);
    inputRelease(a, true);
    inputAnswered(a, -22);
    assert(a.held && a.leaving);
    // Something else said meanwhile (the charging thread's limit) does not count as the end.
    inputSaid(a, 500000, true, 34000u);
    inputAnswered(a, 0);
    assert(a.held && a.leaving);
    // Suspended again before the end was confirmed: that holds.
    inputSaid(a, 0, true, 36000u);
    inputHold(a, true);
    inputAnswered(a, 0);
    assert(a.held && !a.leaving);
    // Without the guard it is over at once; and nothing is due when nothing was held.
    inputRelease(a, false);
    assert(!a.held && !a.leaving);
    inputRelease(a, true);
    assert(!a.held && !a.leaving);
}

// Every step of the die and of the case, in each profile, up and down.
void testHeat() {
    using namespace opd2515_power;
    for (uint8_t profile = 0u; profile < 3u; ++profile) {
        const ThermalPolicyParams &own = thermalPolicyParams(profile), &bal = thermalPolicyParams(kThermalProfileBalanced);
        ChargeHeat h = {};
        uint8_t ownDie = 0u, balDie = 0u;
        int32_t ownGear = -1, balGear = -1;
        for (int32_t t = 0; t <= 2 * 900; ++t) {
            const int32_t up = t <= 900 ? t : 1800 - t;                // 0..90 K and back
            const int32_t die = 250 + up, shell = 200 + up / 2;
            ownDie = diePressureStepProfile(die, ownDie, own);
            balDie = diePressureStepProfile(die, balDie, bal);
            ownGear = shellGearStep(ownGear, shell + own.shellOffsetDeciC);
            balGear = shellGearStep(balGear, shell + bal.shellOffsetDeciC);
            const uint8_t oc = shellGearPressure(ownGear), bc = shellGearPressure(balGear);
            const uint8_t mine = ownDie > oc ? ownDie : oc, theirs = balDie > bc ? balDie : bc;
            assert(chargeHeatStep(h, mine, profile, die, shell) == (mine > theirs ? mine : theirs));
        }
    }
    ChargeHeat h = {};
    // The performance profile at 42 C and at 90 C in the chip: 0 by its own limits, 1 for charging.
    assert(chargeHeatStep(h, 0u, kThermalProfilePerf, 500, 420) == 1u);
    h = {};
    assert(chargeHeatStep(h, 0u, kThermalProfilePerf, 900, 300) == 1u);
    // Nothing known: the governor's word, also when it is blind and says 3. And the balanced profile is the governor's own.
    h = {};
    assert(chargeHeatStep(h, 0u, kThermalProfilePerf, kTsensInvalidDeciC, kTsensInvalidDeciC) == 0u);
    assert(chargeHeatStep(h, 3u, kThermalProfilePerf, kTsensInvalidDeciC, kTsensInvalidDeciC) == 3u);
    assert(chargeHeatStep(h, 0u, kThermalProfileBalanced, 1000, 500) == 0u);
}

} // namespace

int main() {
    testHeat();
    testInputOff();
    testRelease();
    printf("charge_rules_host_test: ALL PASSED\n");
    return 0;
}
