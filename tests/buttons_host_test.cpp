// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host unit tests for the power key's long press, the presses that only light the panel and the dynamic volume keys
// (Opd2515ButtonsProto.h).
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

// The poll thread's debounce and the panel: a release turns it off or on, a press that ended system sleep
// or began in the dark only on.
struct Screen {
    WakePress wake;
    PressStart start;
    KeyLevel  key = KeyLevel::Up;
    bool      cand = false, stable = false, on = true, woke = false;
    unsigned  count = 0, releases = 0;

    void run(unsigned polls) {
        while (polls--) {
            const bool down = key == KeyLevel::Down; // an unreadable key reads as up
            pressStartStep(start, down, cand, stable, !on);
            if (down == cand) { if (count < 2u) ++count; } else { cand = down; count = 1u; }
            if (woke) { woke = false; wakePressBegin(wake); }
            if (count >= 2u && cand != stable) {
                stable = cand;
                if (!stable) { ++releases; on = !on || wake.held || start.dark; }
            }
            wakePressStep(wake, key, stable);
        }
    }
    void press(unsigned polls) { key = KeyLevel::Down; run(polls); key = KeyLevel::Up; run(8u); }
};

void testReleaseAfterWake() {
    for (unsigned polls : {2u, 8u, 199u, 201u, 4000u}) { // 50 ms to 100 s
        Screen s;
        s.key = KeyLevel::Down; // down before the first poll
        s.woke = true;
        s.run(polls);
        s.key = KeyLevel::Up;
        s.run(8u);
        CHECK(s.releases == 1u && s.on);
        s.press(4u); // the next presses are ordinary
        CHECK(s.releases == 2u && !s.on);
        s.press(4u);
        CHECK(s.releases == 3u && s.on);
    }
    { // debounced as down since before the sleep
        Screen s;
        s.key = KeyLevel::Down;
        s.run(8u);
        s.woke = true;
        s.run(400u);
        s.key = KeyLevel::Up;
        s.run(8u);
        CHECK(s.releases == 1u && s.on);
    }
    { // the wake is noted in the poll that sees the release
        Screen s;
        s.key = KeyLevel::Down;
        s.run(8u);
        s.key = KeyLevel::Up;
        s.run(1u);
        s.woke = true;
        s.run(8u);
        CHECK(s.releases == 1u && s.on);
        s.press(4u);
        CHECK(!s.on);
    }
}

// Released before the first poll, or a wake by the cover or the charger: the next press is an ordinary one.
void testWakeWithoutKey() {
    Screen s;
    s.woke = true;
    s.run(3u);
    s.press(4u);
    CHECK(s.releases == 1u && !s.on);
}

// The panel is lit some time after the wake. A press that begins before that and ends after it is meant to light it.
void testPressBeforePanelLights() {
    for (unsigned lit : {1u, 2u, 10u, 200u}) { // polls the key is down before the panel lights
        for (unsigned up : {2u, 3u, 8u}) {     // and up before the press, the wake press being over
            Screen s;
            s.on = false;
            s.woke = true;
            s.run(up);
            s.key = KeyLevel::Down;
            s.run(lit);
            s.on = true; // the wake, the cover or the charger
            s.run(8u);
            s.key = KeyLevel::Unknown; // a stray sample is not a new press
            s.run(1u);
            s.key = KeyLevel::Down;
            s.run(8u);
            s.key = KeyLevel::Up;
            s.run(8u);
            CHECK(s.releases == 1u && s.on);
            s.press(4u);
            CHECK(s.releases == 2u && !s.on);
            s.press(4u);
            CHECK(s.releases == 3u && s.on);
        }
    }
}

// A wake by the network or an alarm is not noted and leaves the panel dark: the first press lights it, the next does not.
void testPressAfterDarkWake() {
    Screen s;
    s.on = false;
    s.run(8u);
    s.press(4u);
    CHECK(s.on);
    s.press(4u);
    CHECK(!s.on);
}

void testWakePressUnreadableKey() {
    Screen s;
    s.key = KeyLevel::Down;
    s.woke = true;
    s.run(8u);
    s.key = KeyLevel::Unknown;
    s.run(8u);
    s.key = KeyLevel::Down;
    s.run(8u);
    s.key = KeyLevel::Up; // one stray sample
    s.run(1u);
    s.key = KeyLevel::Down;
    s.run(8u);
    s.key = KeyLevel::Up;
    s.run(8u);
    CHECK(s.on);
    s.press(4u);
    CHECK(!s.on);
}

// macOS's display on lights only a panel that went off for macOS and has not changed since.
void testScreenSource() {
    for (int lid = -1; lid <= 1; ++lid) {
        CHECK(allowsScreenAction(true, ScreenSource::Automatic, lid));
        CHECK(allowsScreenAction(false, ScreenSource::Automatic, lid) == (lid != 1));
        CHECK(allowsScreenAction(false, ScreenSource::Key, lid));
        CHECK(allowsScreenAction(false, ScreenSource::PowerToggle, lid));
        CHECK(allowsScreenAction(true, ScreenSource::PowerToggle, lid));
    }
}

void testMacLightsPanel() {
    CHECK(macLightsPanel(true, 7u, 7u));
    CHECK(!macLightsPanel(false, 7u, 7u)); // already on
    CHECK(!macLightsPanel(true, 7u, 9u));  // the power key turned it on and off again
    CHECK(!macLightsPanel(true, 7u, 8u));
}

// The volume key that sits higher, or further right, raises the volume (and, with power held, the brightness).
void testVolumeKeysSwapped() {
    CHECK(!volumeKeysSwapped(0u, true));  // portrait: Vol+ right of Vol-
    CHECK(volumeKeysSwapped(1u, true));   // landscape: Vol+ below Vol-
    CHECK(volumeKeysSwapped(2u, true));   // portrait upside down: Vol+ left of Vol-
    CHECK(!volumeKeysSwapped(3u, true));  // landscape: Vol+ above Vol-
    for (uint32_t rot = 0u; rot < 4u; ++rot) {
        CHECK(!volumeKeysSwapped(rot, false)); // dynamic volume keys off: the keys keep their labels
        CHECK(volumeKeysSwapped(rot, true) == volumeKeysSwapped(rot + 4u, true)); // only the low two bits count
        CHECK(volumeKeysSwapped(rot, true) != volumeKeysSwapped(rot + 2u, true)); // turning the tablet over trades them
    }
}

void testVolumePress() {
    for (bool swap : {false, true}) {
        for (uint32_t power : {0u, 1u}) {
            for (uint32_t key : {2u, 4u}) {
                VolumePress press;
                const uint32_t physical = power | key;
                const uint32_t first = power | (swap ? 6u - key : key);
                const uint32_t other = first ^ 6u;
                CHECK(press.map(physical, power, power, swap) == first);
                CHECK(press.map(physical, first, power, !swap) == first); // rotation during debounce
                CHECK(press.map(physical, first, first, !swap) == first);
                CHECK(press.map(power, first, first, !swap) == power);
                CHECK(press.map(physical, power, first, !swap) == first); // release bounce
                CHECK(press.map(power | 6u, first, first, !swap) == (power | 6u));
                CHECK(press.map(physical ^ 6u, power | 6u, power | 6u, !swap) == other);
                CHECK(press.map(power, other, other, !swap) == power);
                CHECK(press.map(power, power, other, !swap) == power);
                CHECK(press.map(physical, power, power, !swap) == other); // next press
            }
        }
    }
}

void testPowerChord() {
    for (uint32_t volume : {2u, 4u, 6u}) {
        for (uint32_t first : {0u, 1u, volume}) {
            for (uint32_t last : {0u, 1u, volume}) {
                const uint32_t both = 1u | volume;
                bool used = powerPressConsumed(0u, first, false);
                used = powerPressConsumed(first, both, used);
                used = powerPressConsumed(both, last, used);
                if (last == 1u) used = powerPressConsumed(last, 0u, used);
                CHECK(used); // lifting power must not also toggle the screen
                CHECK(!powerPressConsumed(0u, 1u, used)); // a new, independent press
            }
        }
        // Volume is already up in the first stable sample with power down.
        CHECK(!powerPressConsumed(volume, 1u, true));
    }
    CHECK(!powerPressConsumed(1u, 0u, false));
    CHECK(powerPressConsumed(1u, 0u, true)); // the long press consumed it
}

void testVolumeHandoff() {
    for (uint32_t power : {0u, 1u}) {
        for (uint32_t first : {2u, 4u}) {
            const uint32_t other = first ^ kVolumeMask;
            for (bool overlap : {false, true}) {
                VolumePress volume;
                uint32_t previous = power;
                auto step = [&](uint32_t now, bool release, uint32_t press) {
                    const auto edge = volume.transition(now & ~previous, previous & ~now);
                    CHECK(edge.release == release);
                    CHECK(edge.press == press);
                    previous = now;
                };
                step(power | first, false, first);
                step(power | first, false, 0u);
                if (overlap) {
                    step(power | kVolumeMask, true, other);
                    step(power | other, false, 0u); // the old key lifts
                } else {
                    step(power | other, true, other);
                }
                step(other | (power ^ 1u), false, 0u); // only the power key changes
                step(power | other, false, 0u);
                step(power, true, 0u);
                step(power, false, 0u);
                step(power | first, false, first);
                step(power | kVolumeMask, true, other);
                step(power | first, true, 0u); // the new key lifts first
                step(power, false, 0u);
                step(power | kVolumeMask, false, 4u);
                step(power, true, 0u);
            }
        }
    }
}

} // namespace

int main() {
    testReleaseAfterWake();
    testWakeWithoutKey();
    testPressBeforePanelLights();
    testPressAfterDarkWake();
    testWakePressUnreadableKey();
    testDuration();
    testDisabled();
    testVolumeCombination();
    testPressThatWakes();
    testPressAcrossSleep();
    testDarkPanel();
    testUnreadableKey();
    testClockBackwards();
    testScreenSource();
    testMacLightsPanel();
    testVolumeKeysSwapped();
    testVolumePress();
    testPowerChord();
    testVolumeHandoff();
    std::puts("PASS: buttons_host_test (2.5 s hold, setting off, volume combinations, press that wakes, dark panel, unreadable key, release after a wake, press before the panel lights, cover at wake, macOS's display on, dynamic volume keys, power chords, volume handoff)");
    return 0;
}
