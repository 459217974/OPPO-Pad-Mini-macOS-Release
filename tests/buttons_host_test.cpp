// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host unit tests for the power key's long press (Opd2515ButtonsProto.h).
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include "Opd2515ButtonsProto.h"

using namespace opd2515_buttons;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

namespace {

// The poll thread's view of the keys, sampled every stepMs.
struct Rig {
    PowerHold hold;
    PowerHoldSample in = { true, false, false, KeyLevel::Up, false, 1000000000ULL };
    uint32_t stepMs = 25u;

    // Runs for ms and returns how many shutdowns were asked for.
    int run(uint32_t ms) {
        int fired = 0;
        for (uint32_t t = 0; t < ms; t += stepMs) {
            fired += powerHoldStep(hold, in) ? 1 : 0;
            in.nowNs += static_cast<uint64_t>(stepMs) * 1000000ULL;
        }
        return fired;
    }
    int press(uint32_t ms) {
        in.power = KeyLevel::Down;
        const int fired = run(ms);
        in.power = KeyLevel::Up;
        return fired + run(200u);
    }
};

void testDuration() {
    Rig r;
    CHECK(r.run(200u) == 0);
    CHECK(r.press(100u) == 0);
    CHECK(r.press(2500u) == 0);  // the last sample is 2475 ms after the first
    CHECK(r.press(2525u) == 1);  // and here 2500 ms
    CHECK(r.press(20000u) == 1); // once per press
    CHECK(r.press(100u) == 0);
    for (int i = 0; i < 50; ++i) CHECK(r.press(100u) == 0); // taps do not add up
}

void testDisabled() {
    Rig r;
    r.in.enabled = false;
    CHECK(r.run(200u) == 0);
    CHECK(r.press(20000u) == 0);
    // Switched on while the key is down: that press does not count, the next one does.
    r.in.power = KeyLevel::Down;
    CHECK(r.run(5000u) == 0);
    r.in.enabled = true;
    CHECK(r.run(10000u) == 0);
    r.in.power = KeyLevel::Up;
    CHECK(r.run(200u) == 0);
    CHECK(r.press(3000u) == 1);
    // Switched off before the time is up.
    r.in.power = KeyLevel::Down;
    CHECK(r.run(2000u) == 0);
    r.in.enabled = false;
    CHECK(r.run(5000u) == 0);
}

void testVolumeCombination() {
    Rig r;
    CHECK(r.run(200u) == 0);
    r.in.power = KeyLevel::Down;
    CHECK(r.run(500u) == 0);
    r.in.volume = true;
    CHECK(r.run(200u) == 0);
    r.in.volume = false;
    CHECK(r.run(10000u) == 0); // the volume key is up again, the power key is not
    r.in.power = KeyLevel::Up;
    CHECK(r.run(200u) == 0);
    r.in.volume = true; // volume first
    CHECK(r.run(200u) == 0);
    CHECK(r.press(10000u) == 0);
    r.in.volume = false;
    CHECK(r.run(200u) == 0);
    CHECK(r.press(3000u) == 1);
}

void testPressThatWakes() {
    for (uint32_t wakingMs : { 0u, 25u, 1000u, 4000u }) {
        for (uint32_t stepMs : { 15u, 25u, 30u, 150u }) {
            Rig r;
            r.stepMs = stepMs;
            CHECK(r.run(1000u) == 0);
            r.in.asleep = true; // threads run for a while before the CPUs stop
            CHECK(r.run(600u) == 0);
            r.in.power = KeyLevel::Down; // the CPUs were stopped: the key is down when they run again
            CHECK(r.run(wakingMs) == 0);
            r.in.asleep = false;
            CHECK(r.run(30000u) == 0);
            r.in.power = KeyLevel::Up;
            CHECK(r.run(600u) == 0);
            CHECK(r.press(3000u) == 1); // a new press works
        }
    }
}

void testPressAcrossSleep() {
    Rig r;
    CHECK(r.run(200u) == 0);
    r.in.power = KeyLevel::Down;
    CHECK(r.run(2000u) == 0);
    r.in.asleep = true;
    CHECK(r.run(1000u) == 0);
    r.in.asleep = false;
    CHECK(r.run(10000u) == 0);
}

void testDarkPanel() {
    Rig r;
    CHECK(r.run(200u) == 0);
    r.in.screenOff = true;
    CHECK(r.run(200u) == 0);
    CHECK(r.press(20000u) == 0);
    // Something else lights the panel while the key is down: that press does not count, the next one does.
    r.in.power = KeyLevel::Down;
    CHECK(r.run(5000u) == 0);
    r.in.screenOff = false;
    CHECK(r.run(20000u) == 0);
    r.in.power = KeyLevel::Up;
    CHECK(r.run(200u) == 0);
    CHECK(r.press(3000u) == 1);
    // The panel goes dark, for one sample or for good, before the time is up.
    for (uint32_t darkMs : { 25u, 5000u }) {
        r.in.power = KeyLevel::Down;
        CHECK(r.run(2000u) == 0);
        r.in.screenOff = true;
        CHECK(r.run(darkMs) == 0);
        r.in.screenOff = false;
        CHECK(r.run(20000u) == 0);
        r.in.power = KeyLevel::Up;
        CHECK(r.run(200u) == 0);
    }
}

void testUnreadableKey() {
    Rig r;
    CHECK(r.run(200u) == 0);
    r.in.power = KeyLevel::Down;
    CHECK(r.run(2000u) == 0);
    r.in.power = KeyLevel::Unknown; // the time starts again
    CHECK(r.run(50u) == 0);
    r.in.power = KeyLevel::Down;
    CHECK(r.run(2000u) == 0);
    CHECK(r.run(1000u) == 1);

    // Failed reads and a single stray sample after a wake are not a release.
    r.in.asleep = true;
    CHECK(r.run(200u) == 0);
    r.in.asleep = false;
    r.in.power = KeyLevel::Unknown;
    CHECK(r.run(500u) == 0);
    r.in.power = KeyLevel::Down;
    CHECK(r.run(5000u) == 0);
    r.in.power = KeyLevel::Up;
    CHECK(r.run(25u) == 0);
    r.in.power = KeyLevel::Down;
    CHECK(r.run(5000u) == 0);
}

void testClockBackwards() {
    Rig r;
    CHECK(r.run(200u) == 0);
    r.in.power = KeyLevel::Down;
    CHECK(r.run(1000u) == 0);
    r.in.nowNs = 1000ULL;
    CHECK(r.run(2500u) == 0);
    CHECK(r.run(25u) == 1);
}

} // namespace

int main() {
    testDuration();
    testDisabled();
    testVolumeCombination();
    testPressThatWakes();
    testPressAcrossSleep();
    testDarkPanel();
    testUnreadableKey();
    testClockBackwards();
    std::puts("PASS: buttons_host_test (2.5 s hold, setting off, volume combinations, press that wakes, dark panel, unreadable key)");
    return 0;
}
