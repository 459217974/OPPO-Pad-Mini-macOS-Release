// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for shared production Opd2515AuxProto.h.

#include <cassert>
#include <cstdio>

#include "../board/opd2515/package/Opd2515AuxProto.h"

using namespace opd2515_aux;

namespace {

void testRtcLogic() {
    assert(rtcDualReadStable(100u, 100u));
    assert(rtcDualReadStable(100u, 101u));
    assert(!rtcDualReadStable(100u, 102u));

    const uint32_t rtcSec = 50000u;
    const uint64_t targetUnix = 1797400000ULL; // 2026-12-16
    assert(rtcClassifyCell(0u, rtcSec) == kRtcCellEmpty);
    assert(rtcClassifyCell(0x12345678u, rtcSec) == kRtcCellForeign);

    uint32_t cell = 0u;
    // Refuse overwriting foreign cell!
    assert(!rtcComputeNewCell(rtcSec, targetUnix, 0x12345678u, &cell));
    // Accept writing into empty cell
    assert(rtcComputeNewCell(rtcSec, targetUnix, 0u, &cell));
    assert(cell == static_cast<uint32_t>(targetUnix - rtcSec));
    assert(rtcClassifyCell(cell, rtcSec) == kRtcCellValid);

    uint64_t wall = 0u;
    assert(rtcComputeWallSeconds(rtcSec + 3600u, cell, &wall));
    assert(wall == targetUnix + 3600ULL);
    // Allow updating existing valid offset cell
    uint32_t cell2 = 0u;
    assert(rtcComputeNewCell(rtcSec + 3600u, targetUnix + 3660ULL, cell, &cell2));
    assert(cell2 == cell + 60u);
}

void testChargeLimit() {
    ChargeLimitState st = {};
    chargeLimitInit(st, true, 80u);
    assert(st.limitPct == 80u);
    assert(!st.paused);

    // Below 80 -> no action
    assert(chargeLimitEval(st, true, true, 79u, false) == kChgActionNone);
    // Hit 80 -> pause
    assert(chargeLimitEval(st, true, true, 80u, false) == kChgActionPause);
    assert(st.paused);
    // Hysteresis: 78, 76 stay paused
    assert(chargeLimitEval(st, true, true, 78u, false) == kChgActionNone);
    assert(chargeLimitEval(st, true, true, 76u, false) == kChgActionNone);
    // Drop to 75 -> resume
    assert(chargeLimitEval(st, true, true, 75u, false) == kChgActionResume);
    assert(!st.paused);
    // Pause again at 82, then unplug -> auto-resume
    assert(chargeLimitEval(st, true, true, 82u, false) == kChgActionPause);
    assert(chargeLimitEval(st, true, false, 82u, false) == kChgActionResume);
    assert(!st.paused);
    // Pause again, then disable -> auto-resume
    assert(chargeLimitEval(st, true, true, 85u, false) == kChgActionPause);
    st.enabled = false;
    assert(chargeLimitEval(st, true, true, 85u, false) == kChgActionResume);
    assert(st.pauseCount == 3u && st.resumeCount == 3u);
}

// The charging firmware as far as prop 70 goes, driven as the battery driver does it: one evaluation per poll.
struct SwitchSim {
    ChargeSwitchState st = {};
    ChargeSwitchInput in = {};
    uint64_t ms = 1000u;
    int32_t  prop70 = 1;
    int      sendRc = 0;
    int32_t  res = 0;
    bool     lost = false; // no reply
    unsigned reads = 0u, on = 0u, off = 0u;

    SwitchSim() {
        in.onlineValid = in.online = in.valid = in.tempValid = true;
        in.status = 1;
        in.socPct = 70u;
        in.vbatMv = 4200;
        in.ibatMa = 1000;
        in.tempCentiC = 2500;
    }
    void run(ChargeSwitchAction act) {
        while (act != kSwitchNone) {
            const bool read = act == kSwitchRead;
            const int32_t val = act == kSwitchOn ? 1 : 0;
            ++(read ? reads : val ? on : off);
            if (sendRc != 0) return chargeSwitchSendFailed(st);
            if (!read && !lost && res == 0) prop70 = val;
            if (lost) return;
            act = read ? chargeSwitchOnReadReply(st, prop70, res, ms) : chargeSwitchOnWriteReply(st, res, ms);
        }
    }
    void poll(unsigned n = 1u, uint64_t step = 5000u) {
        while (n--) {
            run(chargeSwitchEval(st, in, ms));
            ms += step;
        }
    }
    void idle(int32_t mv, int32_t status = 2) {
        in.status = status;
        in.ibatMa = -2;
        in.vbatMv = mv;
    }
    void plug(bool on_) {
        in.online = on_;
        poll();
    }
};

void testRechargeThresholds() {
    const struct { int32_t t, rech, full; } k[] = {
        { -1, 0, 0 }, { 0, 4290, 4440 }, { 499, 4290, 4440 }, { 500, 4390, 4440 }, { 3499, 4390, 4440 },
        { 3500, 4370, 4420 }, { 4499, 4370, 4420 }, { 4500, 4030, 4080 }, { 5299, 4030, 4080 }, { 5300, 0, 0 },
    };
    for (const auto &r : k) assert(rechargeMv(r.t) == r.rech && fullMv(r.t) == r.full);
}

void testRecharge() {
    { // Charges to full, stays there, and is turned on again once the voltage has been low for 30 s.
        SwitchSim s;
        s.poll(20u);
        assert(s.reads == 0u && s.on == 0u && s.off == 0u);
        s.idle(4440, 4);
        s.in.socPct = 100u;
        s.prop70 = 0;
        s.poll(1000u);
        assert(s.reads == 0u && s.on == 0u);
        s.idle(4391);
        s.poll(100u);
        assert(s.reads == 0u);
        s.idle(4390);
        s.poll(6u);
        assert(s.reads == 0u);
        s.poll();
        assert(s.reads == 1u && s.on == 1u && s.prop70 == 1 && !chargeSwitchWritePending(s.st));
        s.in.status = 1;
        s.in.ibatMa = 340;
        s.poll(500u);
        assert(s.reads == 1u && s.on == 1u && s.st.resumes == 0u);
    }
    { // Reports in quick succession do not shorten the 30 s; a voltage that recovers starts them again.
        SwitchSim s;
        s.poll();
        s.idle(4300);
        s.prop70 = 0;
        s.poll(290u, 100u);
        s.idle(4400);
        s.poll(1u, 100u);
        s.idle(4300);
        s.poll(290u, 100u);
        assert(s.reads == 0u);
        s.poll(20u, 100u);
        assert(s.reads == 1u && s.on == 1u);
    }
    for (unsigned i = 0; i < 2u; ++i) { // The status or the current alone says that it is charging.
        SwitchSim s;
        s.idle(4100, i == 0u ? 1 : 2);
        if (i == 1u) s.in.ibatMa = kSwitchChargingMa;
        s.prop70 = 0;
        s.poll(100u);
        assert(s.reads == 0u && s.on == 0u);
    }
    { // Large load: prop 70 is 1, so nothing is written, and it is read every ten minutes at most.
        SwitchSim s;
        s.poll();
        s.idle(4100);
        s.in.ibatMa = -900;
        s.poll(720u); // one hour
        assert(s.reads >= 5u && s.reads <= 7u && s.on == 0u && s.off == 0u);
    }
    { // The firmware turns it off again each time: three resumes per plug, ten minutes apart.
        SwitchSim s;
        s.poll();
        s.idle(4100);
        uint64_t last = 0u;
        for (unsigned i = 0; i < 2000u; ++i) {
            const unsigned was = s.on;
            s.prop70 = 0;
            s.poll();
            if (s.on == was) continue;
            assert(last == 0u || s.ms - last >= kSwitchPauseMs);
            last = s.ms;
        }
        assert(s.on == 3u);
        s.plug(false);
        s.plug(true);
        assert(s.on == 4u);
    }
    { // Temperature: off below 0 C and from 53 C, lower limits when warm.
        const struct { int32_t t, mv; bool on; } k[] = {
            { -1, 3900, false }, { 5300, 3900, false }, { 100, 4300, false }, { 100, 4290, true },
            { 4000, 4371, false }, { 4000, 4370, true }, { 4600, 4031, false }, { 4600, 4030, true },
        };
        for (const auto &r : k) {
            SwitchSim s;
            s.poll();
            s.prop70 = 0;
            s.idle(r.mv);
            s.in.tempCentiC = r.t;
            s.poll(20u);
            assert(s.on == (r.on ? 1u : 0u));
        }
    }
    { // `batt suspend`, a charge pump session and missing values keep it out.
        for (unsigned i = 0; i < 3u; ++i) {
            SwitchSim s;
            s.poll();
            s.prop70 = 0;
            s.idle(4100);
            s.in.inputSuspended = i == 0u;
            s.in.fastCharging = i == 1u;
            s.in.valid = i != 2u;
            s.poll(100u);
            assert(s.reads == 0u && s.on == 0u);
        }
    }
}

void testRechargePlug() {
    { // Boot with the charger in and prop 70 left at 0: the first poll restores it, above the recharge voltage too.
        SwitchSim s;
        s.prop70 = 0;
        s.idle(4420);
        s.poll();
        assert(s.reads == 1u && s.on == 1u);
    }
    { // Full: left alone until the voltage drops.
        SwitchSim s;
        s.prop70 = 0;
        s.idle(4450);
        s.poll(50u);
        assert(s.reads == 0u && s.on == 0u);
    }
    { // Each plug-in is checked once.
        SwitchSim s;
        s.idle(4420);
        s.poll(50u);
        assert(s.reads == 1u && s.on == 0u);
        s.plug(false);
        s.poll(10u);
        s.prop70 = 0;
        s.plug(true);
        assert(s.reads == 2u && s.on == 1u);
    }
    { // One unanswered online question is not an unplug.
        SwitchSim s;
        s.idle(4420);
        s.poll();
        s.in.online = s.in.onlineValid = false;
        s.poll();
        s.in.online = s.in.onlineValid = true;
        s.poll();
        assert(s.reads == 1u);
    }
    { // The read gets no answer: three tries, then a pause.
        SwitchSim s;
        s.idle(4420);
        s.lost = true;
        s.poll(50u);
        assert(s.reads == 3u && s.on == 0u);
    }
}

void testSwitchLimitAndFailures() {
    { // Charge limit: one write each way, no recharge while paused.
        SwitchSim s;
        s.poll();
        s.in.limitPaused = true;
        s.idle(4100);
        s.poll(500u);
        assert(s.off == 1u && s.on == 0u && s.reads == 0u && s.prop70 == 0);
        // Another driver asks for charging: refused.
        assert(chargeSwitchRequestOn(s.st, s.ms) == kSwitchNone && !s.st.askOn);
        s.in.limitPaused = false;
        s.poll();
        assert(s.on == 1u && s.prop70 == 1);
        s.run(chargeSwitchRequestOn(s.st, s.ms));
        assert(s.on == 2u);
    }
    for (unsigned how = 0; how < 3u; ++how) { // The resume is refused by the queue, unanswered, or refused by the firmware.
        SwitchSim s;
        s.poll();
        s.in.limitPaused = true;
        s.poll();
        s.in.limitPaused = false;
        s.sendRc = how == 0u ? -1 : 0;
        s.lost = how == 1u;
        s.res = how == 2u ? 5 : 0;
        s.poll(3u);
        assert(s.on == 3u && s.prop70 == 0 && chargeSwitchWritePending(s.st));
        s.poll(100u);
        assert(s.on == 5u); // then a pause of ten minutes
        s.sendRc = 0;
        s.lost = false;
        s.res = 0;
        s.poll(30u);
        assert(s.on == 6u && s.prop70 == 1 && !chargeSwitchWritePending(s.st));
        s.poll(500u);
        assert(s.on == 6u);
    }
    { // A lost pause is sent again, and after five tries once a minute.
        SwitchSim s;
        s.poll();
        s.sendRc = -1;
        s.in.limitPaused = true;
        s.poll(5u);
        assert(s.off == 5u);
        s.poll(11u);
        assert(s.off == 5u);
        s.sendRc = 0;
        s.poll(2u);
        assert(s.off == 6u && s.prop70 == 0);
    }
    { // Unplugged while paused: the resume goes out without a charger as well.
        SwitchSim s;
        s.poll();
        s.in.limitPaused = true;
        s.poll();
        s.in.limitPaused = false;
        s.sendRc = -1;
        s.plug(false);
        s.sendRc = 0;
        s.poll();
        assert(s.on == 2u && s.prop70 == 1);
    }
    { // The limit is reached while prop 70 is being read: the answer 0 is its own pause, not a reason to resume.
        SwitchSim s;
        s.idle(4420);
        assert(chargeSwitchEval(s.st, s.in, s.ms) == kSwitchRead);
        s.in.limitPaused = true;
        assert(chargeSwitchEval(s.st, s.in, s.ms + 100u) == kSwitchOff);
        assert(chargeSwitchOnReadReply(s.st, 0, 0, s.ms + 200u) == kSwitchNone && s.st.resumes == 0u && !s.st.askOn);
    }
    { // The limit is released before the pause is answered: the resume waits for that answer.
        SwitchSim s;
        s.poll();
        s.in.limitPaused = true;
        assert(chargeSwitchEval(s.st, s.in, s.ms) == kSwitchOff);
        s.in.limitPaused = false;
        assert(chargeSwitchEval(s.st, s.in, s.ms + 100u) == kSwitchNone);
        assert(chargeSwitchOnWriteReply(s.st, 0, s.ms + 200u) == kSwitchOn);
        assert(chargeSwitchOnWriteReply(s.st, 0, s.ms + 300u) == kSwitchNone && !chargeSwitchWritePending(s.st));
    }
    { // The firmware restarts while paused: the pause is written again.
        SwitchSim s;
        s.poll();
        s.in.limitPaused = true;
        s.poll();
        chargeSwitchChannelDown(s.st);
        s.prop70 = 1;
        s.poll();
        assert(s.off == 2u && s.prop70 == 0);
    }
}

void testOverVoltage() {
    { // Three samples in a row turn charging off until the voltage has been at the recharge voltage for 30 s.
        SwitchSim s;
        s.in.vbatMv = 4501;
        s.poll(2u);
        s.in.vbatMv = 4500;
        s.poll();
        s.in.vbatMv = 4501;
        s.poll(2u);
        assert(s.off == 0u);
        s.poll();
        assert(s.off == 1u && s.prop70 == 0 && s.st.hold);
        s.idle(4391);
        s.poll(1000u);
        assert(s.on == 0u && s.reads == 0u && s.off == 1u);
        assert(chargeSwitchRequestOn(s.st, s.ms) == kSwitchNone);
        s.idle(4390);
        s.poll(6u);
        s.idle(4391); // starts the 30 s again
        s.poll();
        s.idle(4390);
        s.poll(6u);
        assert(s.on == 0u && s.st.hold);
        s.poll();
        assert(s.on == 1u && s.prop70 == 1 && !s.st.hold);
        s.poll(100u);
        assert(s.on == 1u && s.off == 1u);
    }
    { // Unplugged first: released at once.
        SwitchSim s;
        s.in.vbatMv = 4510;
        s.poll(3u);
        assert(s.off == 1u);
        s.plug(false);
        assert(s.on == 1u && s.prop70 == 1 && !s.st.hold);
    }
    { // The limit by temperature, left 2 C below where it starts.
        const struct { int32_t t, over; } k[] = {
            { -500, 4500 }, { 3499, 4500 }, { 3500, 4480 }, { 4499, 4480 }, { 4500, 4140 }, { 5300, 4140 },
        };
        for (const auto &r : k) assert(overMv(r.t) == r.over);
        assert(switchBandTemp(0, 3499) == 3499 && switchBandTemp(3500, 3300) == 3500 && switchBandTemp(3500, 3299) == 3299);
        assert(switchBandTemp(4600, 4300) == 4500 && switchBandTemp(4500, 4299) == 4299 && switchBandTemp(4600, 3400) == 3500);
        assert(switchBandTemp(3600, 4499) == 4499 && switchBandTemp(3600, 4500) == 4500);
        SwitchSim s;
        s.in.vbatMv = 4481;
        s.poll(10u);
        assert(s.off == 0u);
        s.in.tempCentiC = 3500;
        s.poll(3u);
        assert(s.off == 1u);
    }
    { // 4.3 V and 45 C: one stop however often the temperature crosses the limit, and charging again once it has cooled.
        SwitchSim s;
        s.in.vbatMv = 4300;
        s.in.tempCentiC = 4490;
        s.poll(10u);
        assert(s.off == 0u);
        for (unsigned i = 0; i < 200u; ++i) {
            s.in.tempCentiC = (i / 10u) % 2u ? 4310 : 4510;
            s.poll();
        }
        assert(s.off == 1u && s.on == 0u);
        s.in.tempCentiC = 4290;
        s.poll(6u);
        assert(s.on == 0u);
        s.poll();
        assert(s.on == 1u && s.prop70 == 1);
        for (unsigned i = 0; i < 200u; ++i) { // no second stop below 45 C
            s.in.tempCentiC = (i / 10u) % 2u ? 4290 : 4490;
            s.poll();
        }
        assert(s.off == 1u && s.on == 1u);
    }
    { // Missing values do not end the stop, and do not count towards the 30 s.
        SwitchSim s;
        s.in.vbatMv = 4510;
        s.poll(3u);
        s.idle(4300);
        s.in.valid = false;
        s.poll(20u);
        assert(s.on == 0u && s.st.hold);
        s.in.valid = true;
        s.poll(6u);
        assert(s.on == 0u);
        s.poll();
        assert(s.on == 1u);
    }
    { // Reports in quick succession count once; a charge pump session has its own limits.
        SwitchSim s;
        s.in.vbatMv = 4510;
        s.poll(20u, 100u);
        assert(s.off == 0u);
        s.in.fastCharging = true;
        s.poll(20u);
        assert(s.off == 0u && s.st.overCount == 0u);
    }
    { // The stop is sent until it is confirmed.
        SwitchSim s;
        s.in.vbatMv = 4510;
        s.res = 1;
        s.poll(5u);
        assert(s.off == 3u && s.prop70 == 1);
        s.res = 0;
        s.poll();
        assert(s.off == 4u && s.prop70 == 0);
    }
}

void testTemperatureStop() {
    const struct { bool asleep; int32_t in, stop, stay, go; } k[] = {
        { false, 5299, 5300, 5100, 5099 }, { true, 4499, 4500, 4300, 4299 }, { false, 0, -1, 199, 200 }, { true, 0, -1, 199, 200 },
    };
    for (const auto &r : k) {
        SwitchSim s;
        s.in.vbatMv = 3900;
        s.in.asleep = r.asleep;
        s.in.tempCentiC = r.in;
        s.poll(10u);
        assert(s.off == 0u && !s.st.hold);
        s.in.tempCentiC = r.stop;
        s.poll();
        assert(s.off == 1u && s.prop70 == 0 && s.st.hold && !s.st.overVolt);
        assert(chargeSwitchRequestOn(s.st, s.ms) == kSwitchNone);
        s.in.tempCentiC = r.stay;
        s.poll(100u);
        assert(s.on == 0u && s.off == 1u);
        s.in.tempCentiC = r.go;
        s.poll(100u);
        assert(s.on == 1u && s.off == 1u && s.prop70 == 1);
    }
    { // Stopped at 46 C asleep: awake that temperature is left to the current limits.
        SwitchSim s;
        s.in.vbatMv = 3900;
        s.in.tempCentiC = 4600;
        s.in.asleep = true;
        s.poll();
        assert(s.prop70 == 0);
        s.in.asleep = false;
        s.poll();
        assert(s.prop70 == 1);
    }
    { // One missed answer is nothing; a minute without a temperature is a stop, which ends with the next reading.
        SwitchSim s;
        s.poll();
        s.in.valid = s.in.tempValid = false;
        s.poll();
        s.in.valid = s.in.tempValid = true;
        s.poll();
        s.in.valid = s.in.tempValid = false;
        s.poll(12u);
        assert(s.off == 0u);
        s.poll();
        assert(s.off == 1u && s.prop70 == 0);
        s.poll(500u);
        assert(s.off == 1u && s.on == 0u);
        s.in.valid = s.in.tempValid = true;
        s.poll();
        assert(s.on == 1u && s.prop70 == 1);
    }
    { // A stop for the heat outlasts a lost temperature.
        SwitchSim s;
        s.in.tempCentiC = 5400;
        s.poll();
        s.in.valid = s.in.tempValid = false;
        s.poll(50u);
        assert(s.on == 0u && s.st.hold);
    }
    { // A charge pump session: a reading below 0 C and a lost one are its own business, heat is not.
        SwitchSim s;
        s.in.fastCharging = true;
        s.in.tempCentiC = -200;
        s.poll(20u);
        s.in.valid = s.in.tempValid = false;
        s.poll(50u);
        assert(s.off == 0u);
        s.in.valid = s.in.tempValid = true;
        s.in.tempCentiC = 5300;
        s.poll();
        assert(s.off == 1u);
    }
    { // Unplugged while hot: prop 70 does not stay at 0.
        SwitchSim s;
        s.in.tempCentiC = 5400;
        s.poll();
        s.plug(false);
        assert(s.on == 1u && s.prop70 == 1 && !s.st.hold);
    }
}

void testSwitchAsleep() {
    // Asleep the firmware reports every 30 s. Returns the number of battery checks in `n` reports.
    const auto sleep = [](SwitchSim &s, unsigned n) {
        unsigned checks = 0u;
        s.in.asleep = true;
        while (n--) {
            s.ms += 30000u;
            if (!chargeSwitchSleepDue(s.st, s.ms)) continue;
            ++checks;
            s.poll(1u, 0u);
        }
        return checks;
    };
    { // Nothing to do: six checks an hour.
        SwitchSim s;
        s.poll();
        s.idle(4430);
        assert(sleep(s, 120u) == 6u);
    }
    { // Low while asleep: seen within ten minutes, turned on with the second check.
        SwitchSim s;
        s.poll();
        s.idle(4430);
        s.poll();
        s.idle(4300);
        s.prop70 = 0;
        assert(sleep(s, 20u) <= 2u);
        assert(s.prop70 == 0 || s.on == 1u);
        assert(sleep(s, 1u) <= 1u && s.on == 1u && s.prop70 == 1);
    }
    { // Large load or a firmware that keeps refusing: the checks stay rare.
        SwitchSim s;
        s.poll();
        s.idle(4100);
        assert(sleep(s, 120u) <= 14u && s.on == 0u);
        s.prop70 = 0;
        s.res = 7;
        assert(sleep(s, 120u) <= 30u);
    }
    { // A resume that was not confirmed before the sleep is sent again there.
        SwitchSim s;
        s.poll();
        s.in.limitPaused = true;
        s.poll();
        s.in.limitPaused = false;
        s.lost = true;
        s.poll();
        s.lost = false;
        assert(sleep(s, 1u) == 1u && s.prop70 == 1);
    }
    { // Charging: a look every three minutes, off at 45 C, then every ten minutes, and on again below 43 C.
        SwitchSim s;
        s.in.vbatMv = 3900;
        s.poll();
        assert(sleep(s, 120u) == 20u && s.off == 0u);
        s.in.tempCentiC = 4500;
        assert(sleep(s, 6u) == 1u && s.off == 1u && s.prop70 == 0);
        s.idle(3900);
        s.in.tempCentiC = 4300;
        assert(sleep(s, 120u) <= 7u && s.on == 0u);
        s.in.tempCentiC = 4299;
        unsigned reports = 0u;
        while (s.on == 0u && reports < 21u) reports += (sleep(s, 1u), 1u);
        assert(reports <= 20u && s.on == 1u && s.prop70 == 1);
        s.in.status = 1; // the next look is three minutes later again
        assert(sleep(s, 5u) == 0u && sleep(s, 1u) == 1u);
    }
    { // Put to sleep at 46 C: the first report is enough.
        SwitchSim s;
        s.in.vbatMv = 3900;
        s.in.tempCentiC = 4600;
        s.poll();
        assert(s.off == 0u && sleep(s, 1u) == 1u && s.off == 1u);
    }
    { // An over-voltage stop ends asleep as well.
        SwitchSim s;
        s.in.vbatMv = 4510;
        s.poll(3u);
        s.idle(4390);
        assert(sleep(s, 7u) == 2u && s.on == 1u && s.prop70 == 1);
    }
    { // No temperature: looked at with every report until charging stops.
        SwitchSim s;
        s.poll();
        s.in.valid = s.in.tempValid = false;
        assert(sleep(s, 5u) == 0u && sleep(s, 3u) == 3u && s.off == 1u);
        assert(sleep(s, 20u) <= 4u && s.on == 0u);
        s.in.valid = s.in.tempValid = true;
        assert(sleep(s, 20u) >= 1u && s.on == 1u);
    }
}

void testAutoBrightness() {
    AutoBrightnessState st = {};
    autoBrightnessInit(st, 55u);
    st.enabled = true;

    // One room (about 22 lux), measured at 20/40/60/80% panel level
    const struct { uint32_t pct; int32_t raw; } kRoom[] = {
        { 5u, 22465 }, { 20u, 26805 }, { 40u, 40492 }, { 60u, 64083 }, { 80u, 101479 }
    };
    for (const auto &r : kRoom) {
        const int32_t comp = compensateUnderOledLux(r.raw, r.pct);
        assert(comp > 21000 && comp < 25000);
    }
    assert(compensateUnderOledLux(10000, 50u) == 0);
    assert(compensateUnderOledLux(200000, 100u) == 71000);
    // A reading at or below zero is dark, and the subtraction cannot overflow
    assert(compensateUnderOledLux(0, 55u) == 0);
    assert(compensateUnderOledLux(INT32_MIN, 100u) == 0);
    assert(luxToBrightnessPct(0) == 8u);
    assert(luxToBrightnessPct(200000) == 46u);
    assert(luxToBrightnessPct(5000000) == 100u);

    // Bright outdoor spike -> steps up smoothly (+4%/step every >=250ms)
    uint32_t out = 0u;
    assert(autoBrightnessUpdate(st, 5000000, 55u, 1000u, &out));
    assert(out == 59u);
    // Too soon (100ms later) -> throttled
    assert(!autoBrightnessUpdate(st, 5000000, 59u, 1100u, &out));
    // 300ms later -> next step
    assert(autoBrightnessUpdate(st, 5000000, 59u, 1300u, &out));
    assert(out == 63u);

    // Dark room -> steps down slower (-2%/step every >=500ms)
    assert(!autoBrightnessUpdate(st, 5000, 63u, 1600u, &out));
    assert(autoBrightnessUpdate(st, 5000, 63u, 1900u, &out));
    assert(out == 61u);
}

void testHallCover() {
    HallCoverState st = {};
    hallCoverInit(st, true);

    // First sample = open (1000 milli) -> init only, no action
    assert(hallCoverUpdate(st, 1000, 1000u) == kHallActionNone);
    assert(st.initialized && !st.closed);
    // Bounce within 150ms -> ignored
    assert(hallCoverUpdate(st, 0, 1050u) == kHallActionNone);
    // Valid close after >=150ms -> sleep
    assert(hallCoverUpdate(st, 0, 1200u) == kHallActionCloseSleep);
    assert(st.closed && st.closeCount == 1u);
    // Repeated closed -> no-op
    assert(hallCoverUpdate(st, 0, 1500u) == kHallActionNone);
    // Valid open -> wake
    assert(hallCoverUpdate(st, 1000, 2000u) == kHallActionOpenWake);
    assert(!st.closed && st.openCount == 1u);
}

} // namespace

int main() {
    testRtcLogic();
    testChargeLimit();
    testRechargeThresholds();
    testRecharge();
    testRechargePlug();
    testSwitchLimitAndFailures();
    testOverVoltage();
    testTemperatureStop();
    testSwitchAsleep();
    testAutoBrightness();
    testHallCover();
    std::printf("PASS: aux_host_test (5/5 suites: A7 RTC cell guard, A3.3 80%% charge limit, A3.4 recharge, A2.3 auto-brightness, A2.4 hall cover + ASan/UBSan)\n");
    return 0;
}
