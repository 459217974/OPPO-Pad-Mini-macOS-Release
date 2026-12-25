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
    // One of the two missing for a moment: its step stays. Both missing, the thermal control is off: nothing stays.
    h = {};
    assert(chargeHeatStep(h, 0u, kThermalProfilePerf, 1000, 300) == 2u);
    assert(chargeHeatStep(h, 0u, kThermalProfilePerf, kTsensInvalidDeciC, 300) == 2u);
    assert(chargeHeatStep(h, 0u, kThermalProfilePerf, kTsensInvalidDeciC, kTsensInvalidDeciC) == 0u);
    assert(chargeHeatStep(h, 0u, kThermalProfilePerf, 400, 300) == 0u);
}

// A plain charger that holds its voltage up to holdMa, read every 500 ms, for so many rounds.
struct Plug {
    PlainBoost p = { 0, false, 0u, kPlainTop, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    uint64_t now = 100000u;
    int32_t holdMa = 3000, most = 0;
    bool mayRaise = true;
    void rounds(unsigned n) {
        for (unsigned i = 0u; i < n; ++i, now += 500u) {
            const int32_t mv = p.haveMa <= holdMa ? 4900 : 4300;
            const int32_t want = plainStep(p, mayRaise, mv, now - 20u, 3900, now);
            assert(want <= p.haveMa + 400);                            // never two steps at once
            plainSaid(p, want, now + 30u);
            if (want > most) most = want;
        }
    }
};
void testPlain() {
    Plug a;
    assert(plainRead(a.p, 500000, a.now));
    a.rounds(40u);
    assert(a.p.haveMa == 2000 && a.most == 2000 && plainRaised(a.p));
    a.now += kPlainFellMs;
    assert(!plainWatches(a.p, true, a.now));
    // Weak ones: the step below what they cannot hold, and no second try.
    const int32_t steps[] = { 500, 900, 1200, 1500, 1750 };
    for (unsigned i = 0u; i < 5u; ++i) {
        Plug b;
        b.holdMa = steps[i] + 10;
        assert(plainRead(b.p, -1, b.now));
        b.rounds(200u);
        assert(b.p.haveMa == steps[i] && b.p.top == i);
        assert(b.most == (i < 4u ? steps[i + 1u] : 2000));
    }
    // One low reading, and an old one, mean nothing.
    Plug c;
    assert(plainRead(c.p, 2000000, c.now) && c.p.step == kPlainTop);
    c.now += 1000u;
    assert(plainStep(c.p, true, 4300, c.now - 10u, 3900, c.now) == 2000);
    assert(plainStep(c.p, true, 4300, c.now - 10u, 3900, c.now + 500u) == 2000);
    assert(plainStep(c.p, true, 4300, c.now - 8u, 3900, c.now + 500u) == 2000);      // the same one, by a clock 2 ms off
    assert(plainStep(c.p, true, 4900, c.now + 900u, 3900, c.now + 1000u) == 2000);
    assert(plainStep(c.p, true, 4300, c.now + 1900u, 3900, c.now + 2000u) == 2000);
    assert(plainStep(c.p, true, 4300, c.now + 2400u, 3900, c.now + 2500u) == 1750);
    // Nothing is raised when it must not be; the input that is off is left alone.
    Plug d;
    d.mayRaise = false;
    assert(plainRead(d.p, 500000, d.now));
    d.rounds(40u);
    assert(d.p.haveMa == 500);
    assert(!plainWatches(d.p, false, d.now) && plainWatches(d.p, true, d.now));
    assert(!plainRead(d.p, 0, d.now) && !d.p.on);
    // It falls down: soon after a step up, or only for a moment, one step less. Later and for longer: nothing. For 10 s: another charger.
    struct { uint32_t after, away; uint8_t top; } falls[] = {
        { 5000u, 5000u, 4u }, { 60000u, 1000u, 4u }, { 60000u, 5000u, 5u }, { 5000u, 10000u, 5u } };
    for (const auto &f : falls) {
        Plug e;
        assert(plainRead(e.p, 500000, e.now));
        while (e.p.haveMa != 2000) e.rounds(1u);
        e.now = e.p.raisedAt + f.after;
        plainGone(e.p, e.now);
        plainGone(e.p, e.now + 400u);
        plainBack(e.p, e.now + f.away);
        assert(e.p.top == f.top && !e.p.on);
        e.now += f.away;
        assert(plainRead(e.p, 500000, e.now));
        e.rounds(100u);
        assert(e.p.haveMa == kPlainMa[f.top]);
    }
    // The limit is found lower right after a step up: VBUS was away and nobody saw it.
    Plug g;
    assert(plainRead(g.p, 500000, g.now));
    while (g.p.haveMa != 1500) g.rounds(1u);
    assert(plainRead(g.p, 500000, g.now + 2000u) && g.p.top == 2u && g.p.haveMa == 500);
}

} // namespace

int main() {
    testPlain();
    testHeat();
    testInputOff();
    testRelease();
    printf("charge_rules_host_test: ALL PASSED\n");
    return 0;
}
