// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for shared production Opd2515AuxProto.h.

#include <algorithm>
#include <cassert>
#include <cmath>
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

void testRtcBuildDateFloor() {
    // Expected values: UTC midnight of the civil date (calendar.timegm) minus 86400.
    assert(rtcParseCompileDateFloor("Dec 25 2026") == 1798070400ULL);
    assert(rtcParseCompileDateFloor("Jan  1 2026") == 1767139200ULL);
    assert(rtcParseCompileDateFloor("Feb 29 2028") == 1835308800ULL);
    assert(rtcParseCompileDateFloor("Mar  1 2028") == 1835395200ULL);
    // SOURCE_DATE_EPOCH=0, lower bound, localized, day-first, empty and null input.
    static const char *const kBadDates[] = {
        "Jan  1 1970", "Jan  1 2024", "2026年12月25日", "25 Dec 2026", ""
    };
    for (const char *bad : kBadDates) {
        assert(rtcParseCompileDateFloor(bad) == kRtcMinValidUnix);
    }
    assert(rtcParseCompileDateFloor(nullptr) == kRtcMinValidUnix);

    const uint64_t floorSec = 1798070400ULL;
    uint64_t wall = 0u;
    assert(rtcResolveWallSeconds(false, 50000u, 1798150000u, floorSec, wall) == kRtcWallFloorReadFail && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 0u, floorSec, wall) == kRtcWallFloorBadCell && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 0x12345678u, floorSec, wall) == kRtcWallFloorBadCell && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 1767225600u, floorSec, wall) == kRtcWallFloorStale && wall == floorSec);
    assert(rtcResolveWallSeconds(true, 50000u, 1798150000u, floorSec, wall) == kRtcWallHardware && wall == 1798200000ULL);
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
    // kern.opd2515.charge_limit_gap: charging starts again so far below the limit; 0 keeps 5.
    ChargeLimitState g = {};
    chargeLimitInit(g, true, 80u);
    g.gapPct = 20u;
    assert(chargeLimitEval(g, true, true, 80u, false) == kChgActionPause);
    assert(chargeLimitEval(g, true, true, 75u, false) == kChgActionNone);
    assert(chargeLimitEval(g, true, true, 61u, false) == kChgActionNone);
    assert(chargeLimitEval(g, true, true, 60u, false) == kChgActionResume);
    g.gapPct = 2u;
    assert(chargeLimitEval(g, true, true, 80u, false) == kChgActionPause && chargeLimitEval(g, true, true, 79u, false) == kChgActionNone);
    assert(chargeLimitEval(g, true, true, 78u, false) == kChgActionResume);
    g.gapPct = 0u;
    assert(chargeLimitEval(g, true, true, 80u, false) == kChgActionPause && chargeLimitEval(g, true, true, 76u, false) == kChgActionNone);
    assert(chargeLimitEval(g, true, true, 75u, false) == kChgActionResume);
    assert(chargeLimitGapValid(0) && chargeLimitGapValid(2) && chargeLimitGapValid(30));
    assert(!chargeLimitGapValid(1) && !chargeLimitGapValid(31) && !chargeLimitGapValid(-1));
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
    int32_t  fv = 4510;    // prop 104: what the firmware has
    unsigned fvWrites = 0u;
    int32_t  fvRes = 0;
    bool     follows = true;  // after a confirmed 0 the battery takes nothing, whatever `in` says

    SwitchSim() {
        in.onlineValid = in.online = in.valid = in.tempValid = true;
        in.status = 1;
        in.socPct = 70u;
        in.vbatMv = 4200;
        in.ibatMa = 1000;
        in.tempCentiC = 2500;
        in.inputValid = true;
        in.inputMa = 1200;
        in.inputLimitMa = 2000;
        in.port = 6;
    }
    void base(int32_t mv) { // the fast charging driver writes prop 104
        st.fvBaseMv = mv;
        writeFv();
    }
    void writeFv() {
        ++fvWrites;
        st.fvSentMv = chargeSwitchFvMv(st);
        if (fvRes == 0) fv = st.fvSentMv;
        else chargeSwitchFvRefused(st, ms);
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
            ChargeSwitchInput seen = in;
            if (follows && prop70 == 0 && st.confirmed && !st.target && seen.ibatMa > 0) seen.ibatMa = 0;
            run(chargeSwitchEval(st, seen, ms));
            if (chargeSwitchFvDue(st, in.fastCharging, ms)) writeFv();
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
    { // Full: found out from the voltage and no current, and left alone until the voltage drops.
        SwitchSim s;
        s.prop70 = 0;
        s.idle(4450);
        s.poll(50u);
        assert(s.reads == 0u && s.on == 0u && s.st.stop == kStopFull && s.prop70 == 0);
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

// The firmware has lost a confirmed "charging off" and charges again. Three looks with more than 100 mA into the battery, the first 5 s
// after the confirmed write, write it again; less, earlier, or during a session over the pumps, do not.
void testSwitchLostSetting() {
    SwitchSim s;
    s.poll();
    s.in.limitPaused = true;
    s.idle(4100);
    s.poll();
    assert(s.off == 1u && s.prop70 == 0 && s.st.confirmed && !s.st.target);
    s.follows = false;
    s.in.status = 1;
    s.in.ibatMa = 100;              // not more than 100 mA
    s.poll(10u);
    assert(s.off == 1u && s.st.oddResends == 0u);
    s.in.ibatMa = 800;              // the firmware charges again
    s.poll(2u);
    assert(s.off == 1u && s.st.oddCount == 2u);
    s.in.fastCharging = true;       // a session has its own rules
    s.poll();
    assert(s.off == 1u && s.st.oddCount == 0u);
    s.in.fastCharging = false;
    s.poll(3u);
    assert(s.off == 2u && s.st.oddResends == 1u && s.st.confirmed && s.prop70 == 0);
    s.ms -= 4000u;                  // within 5 s of that write nothing counts
    s.poll(4u, 1000u);
    assert(s.st.oddCount == 0u);
    s.poll(3u, 1000u);              // from 5 s on; looks closer than 4 s count once
    assert(s.off == 2u && s.st.oddCount == 1u);
    s.in.ibatMa = -50;
    s.poll(5u);
    assert(s.off == 2u && s.st.oddResends == 1u);
}

void testOverVoltage() {
    { // Five samples in a row above the hard limit turn charging off until the voltage has been at the recharge voltage for 30 s.
        SwitchSim s;
        s.in.vbatMv = 4509;
        s.poll(4u);
        s.in.vbatMv = 4508;
        s.poll();
        s.in.vbatMv = 4509;
        s.poll(4u);
        assert(s.off == 0u);
        s.poll();
        assert(s.off == 1u && s.prop70 == 0 && s.st.hold && s.st.stop == kStopOver);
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
        s.poll(5u);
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
        s.in.vbatMv = 4489;
        s.poll(10u);
        assert(s.off == 0u && s.st.fvTrimMv == 0);
        s.in.tempCentiC = 3500;
        s.poll(5u);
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
        s.poll(5u);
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
        assert(s.off == 0u && s.st.overCount == 0u && s.st.fvTrimMv == 0);
    }
    { // The stop is sent until it is confirmed.
        SwitchSim s;
        s.in.vbatMv = 4510;
        s.res = 1;
        s.poll(7u);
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
        assert(s.off == 1u && s.prop70 == 0 && s.st.hold && s.st.stop == kStopNone);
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
        s.poll(5u);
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

void testEndOfCharge() {
    const struct { int32_t t, fv; } k[] = { { -500, 4490 }, { 3499, 4490 }, { 3500, 4470 }, { 4499, 4470 }, { 4500, 4130 } };
    for (const auto &r : k) assert(chargeMv(r.t) == r.fv);
    { // The limit goes down by 8 mV for every three samples above 4500 mV, and up again only once charging is off.
        SwitchSim s;
        s.base(4490);
        s.in.vbatMv = 4501;
        s.poll(2u);
        s.in.vbatMv = 4500;
        s.poll();
        s.in.vbatMv = 4501;
        s.poll(2u);
        assert(s.fv == 4490);
        s.poll();
        assert(s.fv == 4482 && s.st.fvTrimMv == 8 && s.off == 0u);
        s.poll(3u);
        assert(s.fv == 4474 && s.fvWrites == 3u);
        s.base(4490); // the other driver writes its value again
        assert(s.fv == 4474);
        s.base(4300);
        assert(s.fv == 4284);
        s.base(4490);
        s.in.vbatMv = 4460;
        s.poll(20u);
        assert(s.fv == 4474);
        s.in.ibatMa = 401;
        s.res = 1;
        s.poll(8u);
        assert(s.st.stop == kStopFull && s.prop70 == 1 && s.fv == 4474);
        s.res = 0;
        s.poll();
        assert(s.prop70 == 0 && s.fv == 4474);
        s.poll();
        assert(s.fv == 4490 && s.st.fvTrimMv == 0);
        s.poll(100u);
        assert(s.off <= 4u && s.on == 0u);
    }
    { // A limit without effect: 48 mV at most, then charging stops. Without the other driver the table value is the start.
        SwitchSim s;
        s.in.vbatMv = 4505;
        s.poll(18u);
        assert(s.fv == 4442 && s.off == 0u);
        s.poll(3u);
        assert(s.off == 1u && s.st.stop == kStopOver && s.fv == 4442);
        s.poll();
        assert(s.fv == 4490);
    }
    for (unsigned how = 0; how < 3u; ++how) { // Unplugged, another port type, a charge pump session: the table value again.
        SwitchSim s;
        s.base(4490);
        s.in.vbatMv = 4502;
        s.poll(6u);
        assert(s.fv == 4474);
        s.in.vbatMv = 4300;
        if (how == 0u) {
            s.plug(false);
        } else if (how == 1u) {
            s.in.port = 0; // not known is not another type
            s.poll();
            assert(s.fv == 4474);
            s.in.port = 1;
            s.poll();
        } else {
            s.in.fastCharging = true;
            s.poll(10u);
            assert(s.fv == 4474 && s.st.fvTrimMv == 0); // nothing is written during the session
            s.in.fastCharging = false;
            s.poll();
        }
        assert(s.fv == 4490 && s.off == 0u);
    }
    { // Refused: again after a minute. A restart of the firmware: written again.
        SwitchSim s;
        s.in.vbatMv = 4502;
        s.fvRes = 5;
        s.poll(3u);
        s.in.vbatMv = 4490;
        s.poll(11u);
        assert(s.fvWrites == 1u && s.fv == 4510);
        s.fvRes = 0;
        s.poll(2u);
        assert(s.fvWrites == 2u && s.fv == 4482);
        s.fv = 4510;
        chargeSwitchChannelDown(s.st);
        s.poll(20u);
        assert(s.fvWrites == 3u && s.fv == 4482);
    }
    for (const int32_t t : { 0, 2500, 3500, 4500 }) assert(chargeMv(t) - kFvTrimMaxMv > fullMv(t));
    { // Too high while the limit is refused: one step only, and charging stops in the end.
        SwitchSim s;
        s.in.vbatMv = 4502;
        s.fvRes = 5;
        s.poll(20u);
        assert(s.st.fvTrimMv == 8 && s.fv == 4510 && s.off == 0u);
        s.fvRes = 0;
        s.poll(8u);
        assert(s.fv <= 4482 && s.fv >= 4474);
        SwitchSim n;
        n.in.vbatMv = 4502;
        n.fvRes = 5;
        n.poll(32u);
        assert(n.off == 0u && n.st.fvTrimMv == 8);
        n.poll();
        assert(n.off == 1u && n.st.stop == kStopOver);
    }
    { // Another temperature range starts from its table value.
        SwitchSim s;
        s.in.tempCentiC = 3600;
        s.in.vbatMv = 4485;
        s.poll(9u);
        assert(s.fv == 4446 && s.st.fvTrimMv == 24);
        s.in.vbatMv = 4430;
        s.in.tempCentiC = 3400;
        s.poll();
        assert(s.fv == 4446);
        s.in.tempCentiC = 2500;
        s.poll();
        assert(s.fv == 4490 && s.st.fvTrimMv == 0 && s.off == 0u);
    }
    const struct { int32_t mv, ma; bool inputValid; int32_t inputMa, limitMa; unsigned polls; bool full; } f[] = {
        { 4441, 401, true, 1299, 2000, 5u, false }, { 4441, 401, true, 1299, 2000, 6u, true },
        { 4441, 1, true, 100, 2000, 6u, true }, { 4440, 401, true, 900, 2000, 100u, false },
        { 4441, 402, true, 900, 2000, 100u, false }, { 4441, 0, true, 100, 2000, 10u, false },
        { 4441, 0, true, 100, 2000, 11u, true }, { 4441, -50, true, 900, 2000, 100u, false },
        { 4441, 300, true, 1300, 2000, 100u, false },  // the load takes all of the input
        { 4441, 300, true, 325, 500, 100u, false }, { 4441, 40, true, 324, 500, 6u, true },
        { 4441, 300, true, 900, 0, 100u, false }, { 4441, 40, true, 324, 0, 6u, true }, // the limit is not known
        { 4441, 40, false, 0, 2000, 100u, false },     // the input current is not known
    };
    for (const auto &r : f) {
        SwitchSim s;
        s.in.vbatMv = r.mv;
        s.in.ibatMa = r.ma;
        s.in.inputValid = r.inputValid;
        s.in.inputMa = r.inputMa;
        s.in.inputLimitMa = r.limitMa;
        s.poll(r.polls);
        assert((s.st.stop == kStopFull) == r.full && s.off == (r.full ? 1u : 0u));
    }
    { // One sample in between that is not small starts the count again.
        SwitchSim s;
        s.in.vbatMv = 4441;
        for (const int32_t ma : { 300, 500, 300 }) {
            s.in.ibatMa = ma;
            s.poll(ma == 500 ? 1u : 5u);
        }
        assert(s.off == 0u);
        s.poll();
        assert(s.off == 1u && s.st.stop == kStopFull);
    }
    for (unsigned i = 0; i < 4u; ++i) { // The charge limit, `batt suspend`, a stop for the heat and a session keep it out.
        SwitchSim s;
        s.in.vbatMv = 4502;
        s.in.ibatMa = 200;
        s.in.limitPaused = i == 0u;
        s.in.inputSuspended = i == 1u;
        s.in.tempCentiC = i == 2u ? 5400 : 2500;
        s.in.fastCharging = i == 3u;
        s.poll(50u);
        assert(s.st.stop == kStopNone && s.st.fvTrimMv == 0 && s.off == (i == 0u || i == 2u ? 1u : 0u));
    }
}

void testShownSoc() {
    ShownSoc s = {};
    uint64_t ms = 1000u;
    const auto at = [&](bool powered, bool stopped, uint32_t pct) {
        ms += 5000u;
        return shownSocEval(s, powered, stopped, pct, ms);
    };
    assert(at(true, false, 96u) == 96u && at(true, true, 96u) == 96u && !s.full);
    assert(at(true, false, 97u) == 97u);
    for (const uint32_t want : { 97u, 97u, 98u, 98u, 99u, 99u, 100u }) assert(at(true, true, 97u) == want && s.full); // 1% every 10 s
    for (uint32_t p = 97u; p >= 90u; --p) assert(at(true, p % 2u != 0u, p) == 100u); // charging again in between
    uint32_t last = 100u;
    for (unsigned i = 0; i < 80u; ++i) { // unplugged: 1% every 30 s down to the gauge
        const uint32_t now = at(false, false, 94u);
        assert(now == last || (now + 1u == last && i % 6u == 0u));
        last = now;
    }
    assert(last == 94u && at(false, false, 80u) == 80u && at(true, false, 98u) == 98u);
    for (unsigned i = 0; i < 5u; ++i) (void)at(true, true, 98u);
    assert(s.pct == 100u && at(true, false, 89u) == 100u && !s.full); // a load the charger cannot carry
    ms += 3600000u;
    assert(at(true, false, 85u) == 85u); // after a sleep
}

// A battery on a 5 V charger, with a gauge that reads above the voltage limit the charger works with.
struct FullSim : SwitchSim {
    ShownSoc shown = {};
    int32_t  offsetMv = 18, maxMa = 1800, loadMw = 1500;
    int32_t  uiMin = 101, uiMax = -1, maxMv = 0;
    double   pct = 95.0;
    bool     tableFv = true; // the fast charging driver runs

    double ocv() const { return 4300.0 + (pct - 95.0) * 34.0; }
    void model(double sec) {
        const double r = 0.04, inMw = 5.0 * in.inputLimitMa * 0.9;
        double ma = -loadMw / 4.4;
        in.inputMa = 0;
        if (in.online) {
            const double free = (inMw - loadMw) / 4.45, cv = (fv + offsetMv - ocv()) / r;
            ma = 0.0;
            if (prop70 != 0 && cv > 0.0) ma = std::min(std::min(cv, free), static_cast<double>(maxMa));
            if (free < 0.0) ma = free; // the battery helps out
            in.inputMa = static_cast<int32_t>(std::min(static_cast<double>(in.inputLimitMa), (loadMw + ma * 4.45) / 4.5));
        }
        in.ibatMa = static_cast<int32_t>(ma);
        in.status = !in.online ? 2 : ma > 0.0 ? 1 : 3;
        in.vbatMv = static_cast<int32_t>(ocv() + ma * r);
        pct += ma * sec / 3600.0 / 8152.0 * 100.0;
        if (st.stop != kStopNone && ma == 0.0) pct -= sec * 0.0004; // rests and drains
        in.socPct = static_cast<uint32_t>(pct > 99.4 ? 100.0 : pct + 0.5);
        if (in.vbatMv > maxMv) maxMv = in.vbatMv;
    }
    void step() {
        model(5.0);
        if (tableFv && in.online && st.fvBaseMv != chargeMv(in.tempCentiC)) base(chargeMv(in.tempCentiC));
        const int32_t ui = static_cast<int32_t>(shownSocEval(shown, in.online, st.stop != kStopNone, in.socPct, ms));
        if (ui < uiMin) uiMin = ui;
        if (ui > uiMax) uiMax = ui;
        poll();
    }
    template <class F> unsigned until(F done, unsigned max) {
        unsigned n = 0u;
        for (; n < max && !done(); ++n) step();
        return n;
    }
};

void testChargeToFull() {
    for (const int32_t offset : { 0, 18, 40 }) { // From 95% to full, hours of rest with recharges, then unplugged.
        FullSim s;
        s.offsetMv = offset;
        assert(s.until([&] { return s.st.stop != kStopNone; }, 5000u) < 5000u);
        assert(s.st.stop == kStopFull && s.off == 1u && s.in.socPct >= 97u && s.in.ibatMa <= kFullMa && s.in.ibatMa > 0);
        assert(s.maxMv <= 4490 + offset && s.in.vbatMv <= 4500 && s.st.fvTrimMv <= offset);
        s.step();
        s.step();
        assert(s.fv == 4490 && s.prop70 == 0 && s.shown.full);
        s.uiMin = 101;
        assert(s.until([&] { return s.on != 0u; }, 20000u) < 20000u);
        assert(s.in.vbatMv <= 4390 && s.prop70 == 1);
        assert(s.until([&] { return s.off == 2u; }, 20000u) < 20000u && s.st.stop == kStopFull);
        assert(s.uiMin == 100);
        s.until([&] { return s.in.vbatMv <= 4400; }, 20000u);
        s.in.online = false;
        int32_t last = 100;
        for (unsigned i = 0; i < 200u; ++i) {
            s.uiMin = 101;
            s.step();
            assert(s.uiMin <= last && s.uiMin >= last - 1);
            last = s.uiMin;
        }
        assert(last == static_cast<int32_t>(s.in.socPct) && s.prop70 == 1);
        s.in.online = true; // plugged in again: charges to full once more
        assert(s.until([&] { return s.st.stop == kStopFull; }, 5000u) < 5000u && s.off == 3u);
    }
    for (const bool known : { true, false }) { // The screen and the load take the input: not full, however small the current is.
        FullSim s;
        s.pct = 98.8;
        s.loadMw = 7800;
        const int32_t limit = s.in.inputLimitMa;
        for (unsigned i = 0; i < 700u; ++i) {
            s.model(5.0);
            assert(s.in.ibatMa > 0 && s.in.ibatMa <= kFullMa);
            if (!known) s.in.inputLimitMa = 0;
            s.poll();
            s.in.inputLimitMa = limit;
        }
        assert(s.in.vbatMv > 4440 && s.off == 0u && s.st.stop == kStopNone);
        s.loadMw = 9500;
        s.until([] { return false; }, 100u);
        assert(s.in.ibatMa < 0 && s.off == 0u);
        s.loadMw = 1000;
        assert(s.until([&] { return s.st.stop != kStopNone; }, 5000u) < 5000u && s.st.stop == kStopFull && s.in.vbatMv > 4480);
    }
    { // 35 C near full: the lower limits apply; back below 33 C those of 25 C.
        FullSim s;
        s.until([&] { return s.in.vbatMv > 4470; }, 5000u);
        assert(s.off == 0u);
        s.in.tempCentiC = 3500;
        s.step();
        s.step();
        assert(s.fv == 4470);
        s.in.tempCentiC = 3310;
        s.st.fvBaseMv = chargeMv(3310);
        s.poll();
        assert(s.fv == 4470);
        s.in.tempCentiC = 3500;
        assert(s.until([&] { return s.st.stop != kStopNone; }, 5000u) < 5000u && s.st.stop == kStopFull && s.in.vbatMv <= 4480);
        s.in.tempCentiC = 2500;
        s.step();
        s.step();
        assert(s.fv == 4490);
    }
    { // 45 C at 4.4 V: far above the hard limit of that range, so charging stops within 25 s and does not count as full.
        FullSim s;
        s.until([&] { return s.in.vbatMv > 4400; }, 5000u);
        s.in.tempCentiC = 4500;
        assert(s.until([&] { return s.off != 0u; }, 10u) <= 5u && s.st.stop == kStopOver && s.fv == 4130);
        assert(s.in.socPct < 97u && !s.shown.full && s.uiMax < 100);
    }
}

void testEndOfChargeAsleep() {
    // Asleep the firmware reports every 30 s. Returns how many reports pass until `done`.
    const auto sleep = [](FullSim &s, auto done, unsigned max) {
        s.in.asleep = true;
        unsigned n = 0u;
        while (n < max && !done()) {
            ++n;
            s.model(30.0);
            s.ms += 30000u;
            if (chargeSwitchSleepDue(s.st, s.ms)) s.poll(1u, 0u);
        }
        return n;
    };
    for (const bool worker : { true, false }) { // From 95% to full and to the recharge without waking.
        FullSim s;
        s.loadMw = 300;
        s.step();
        if (!worker) s.st.fvBaseMv = s.st.fvSentMv = 0;
        assert(sleep(s, [&] { return s.in.vbatMv > 4440 && s.in.ibatMa <= kFullMa; }, 2000u) < 2000u);
        assert(s.off == 0u && s.maxMv <= 4508);
        assert(sleep(s, [&] { return s.prop70 == 0; }, 10u) <= 3u && s.st.stop == kStopFull && s.in.vbatMv <= 4500);
        assert(sleep(s, [&] { return s.fv == 4490; }, 25u) <= 21u);
        assert(sleep(s, [&] { return s.on != 0u; }, 5000u) < 5000u && s.in.vbatMv <= 4390);
        s.in.asleep = false;
        s.step();
        assert(s.shown.pct >= 90u);
    }
    { // Too high: the limit goes down once a minute, and above the hard limit charging stops within two minutes.
        SwitchSim s;
        s.in.vbatMv = 4450;
        s.poll();
        s.in.asleep = true;
        s.in.vbatMv = 4503;
        for (unsigned i = 0; i < 4u; ++i) {
            s.ms += 30000u;
            assert(chargeSwitchSleepDue(s.st, s.ms));
            s.poll(1u, 0u);
        }
        assert(s.fv == 4474 && s.off == 0u);
        s.in.vbatMv = 4509;
        s.ms += 30000u;
        s.poll(1u, 0u);
        s.poll(5u, 4000u); // reports in quick succession count once
        assert(s.off == 0u);
        s.ms += 10000u;
        s.poll();
        assert(s.off == 1u && s.st.stop == kStopOver);
    }
    { // 35 C asleep: the lower limit is written without the other driver.
        SwitchSim s;
        s.base(4490);
        s.in.vbatMv = 4445;
        s.poll();
        s.in.asleep = true;
        s.in.tempCentiC = 3500;
        s.ms += 30000u;
        s.poll();
        assert(s.fv == 4470 && s.off == 0u);
    }
}

void testAmbientLightReport() {
    // Panel light is 129 lux * (pct / 100)^2.2: the table holds that curve at every 10% to 0.1 lux
    for (uint32_t pct = 0u; pct <= 100u; pct += 10u) {
        const double model = 129000.0 * std::pow(pct / 100.0, 2.2);
        assert(std::fabs(oledLeakMilliLux(pct) - model) < 100.0);
    }
    for (uint32_t pct = 1u; pct <= 100u; ++pct) assert(oledLeakMilliLux(pct) >= oledLeakMilliLux(pct - 1u));

    // One room (about 22 lux) on OPD2515, read at five panel levels: what is left is the room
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

    // Every reading of the room goes to macOS as the room's lux, whatever level macOS set
    AmbientLightReport st = {};
    ambientLightRestart(st);
    uint32_t lux = 0u;
    uint64_t ms = 5000u;
    for (const auto &r : kRoom) {
        assert(ambientLightReading(st, r.raw, r.pct, ms += 200u, &lux));
        assert(lux >= 21u && lux <= 25u);
    }
    assert(st.reports == 5u && st.skipped == 0u);
    // Lux are rounded: 71.0 at 100% from 200 raw, 0.4 -> 0, 0.5 -> 1
    assert(ambientLightReading(st, 200000, 100u, ms, &lux) && lux == 71u);
    assert(ambientLightReading(st, 400, 0u, ms, &lux) && lux == 0u);
    assert(ambientLightReading(st, 500, 0u, ms, &lux) && lux == 1u);

    // After the screen comes on the sensor reads zero until it has integrated once (klog after each wake: raw=0, then the
    // room). Those zeros are not a dark room.
    ambientLightRestart(st);
    lux = 99u;
    assert(!ambientLightReading(st, 0, 20u, ms, &lux) && lux == 99u);
    assert(ambientLightReading(st, 26805, 20u, ms + 300u, &lux) && lux == 23u);
    // Later zeros are a dark room
    assert(ambientLightReading(st, 0, 20u, ms + 600u, &lux) && lux == 0u);

    // A dark room reads zero from the start: only the first kAlsStartZeros readings are left out
    ambientLightRestart(st);
    const uint32_t skipped = st.skipped;
    for (uint32_t i = 0u; i < kAlsStartZeros; ++i) assert(!ambientLightReading(st, 0, 5u, ms + i, &lux));
    assert(ambientLightReading(st, 0, 5u, ms + 2u, &lux) && lux == 0u);
    assert(st.skipped == skipped + kAlsStartZeros);
}

void testAmbientLightTicks() {
    // macOS gets a sample every report interval (the timer of Opd2515AmbientLight). Before the stream has given one,
    // there is nothing to send.
    AmbientLightReport st = {};
    ambientLightRestart(st);
    uint32_t lux = 77u;
    uint64_t ms = 10000u;
    for (int i = 0; i < 20; ++i) assert(!ambientLightTick(st, ms += 200u, &lux));
    assert(lux == 77u && st.reports == 0u);

    // The stream sends a reading only when it changes: a steady room still reaches macOS every interval
    assert(ambientLightReading(st, 40492, 40u, ms, &lux) && lux == 23u);
    for (int i = 0; i < 10; ++i) {
        lux = 0u;
        assert(ambientLightTick(st, ms += 200u, &lux) && lux == 23u);
    }
    assert(st.reports == 1u);

    // A dark room at wake: the stream gives one or two zeros and then nothing more. A zero goes to macOS
    // kAlsStartZeroMs after the first, as a tick or as a later reading, so CoreBrightness gets its first sample.
    ambientLightRestart(st);
    const uint64_t t0 = ms += 200u;
    assert(!ambientLightReading(st, 0, 30u, t0, &lux));
    assert(!ambientLightTick(st, t0 + 200u, &lux));
    assert(!ambientLightReading(st, 0, 30u, t0 + 400u, &lux));
    assert(!ambientLightTick(st, t0 + kAlsStartZeroMs - 1u, &lux));
    lux = 99u;
    assert(ambientLightTick(st, t0 + kAlsStartZeroMs, &lux) && lux == 0u && st.started && st.reports == 2u);
    assert(ambientLightTick(st, t0 + kAlsStartZeroMs + 200u, &lux) && lux == 0u && st.reports == 2u);

    // One zero, then the second only after kAlsStartZeroMs: that one is the dark room
    ambientLightRestart(st);
    assert(!ambientLightReading(st, 0, 30u, t0, &lux));
    lux = 99u;
    assert(ambientLightReading(st, 0, 30u, t0 + kAlsStartZeroMs, &lux) && lux == 0u);

    // A room that lights up within the wait is sent as it is, and no zero goes out
    ambientLightRestart(st);
    assert(!ambientLightReading(st, 0, 30u, t0, &lux));
    assert(ambientLightReading(st, 30000, 30u, t0 + 500u, &lux) && lux == 21u);
    assert(ambientLightTick(st, t0 + 2000u, &lux) && lux == 21u);

    // The stream restarts with the screen: the last room is not sent again before a new reading
    ambientLightRestart(st);
    assert(!ambientLightTick(st, t0 + 5000u, &lux));
}

void testAmbientLightInterval() {
    // corebrightnessd's ReportInterval runs the stream: 200000 us with the display on, 0 with it off
    assert(ambientLightStreamWanted(200000u, false, false));
    assert(!ambientLightStreamWanted(0u, false, false));
    // A system wake that leaves the screen off, and a sleeping system, keep it off whatever macOS asked for
    assert(!ambientLightStreamWanted(200000u, false, true));
    assert(!ambientLightStreamWanted(200000u, true, false));
    assert(!ambientLightStreamWanted(200000u, true, true));
    // The service's timer runs at the interval, within 100 ms .. 1 s, and not at all for 0
    assert(ambientLightTickUs(0u) == 0u);
    assert(ambientLightTickUs(200000u) == 200000u && ambientLightTickUs(378080u) == 378080u);
    assert(ambientLightTickUs(1u) == 100000u && ambientLightTickUs(5000000u) == 1000000u);
    assert(ambientLightTickUs(UINT32_MAX) == 1000000u);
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
    testRtcBuildDateFloor();
    testChargeLimit();
    testRechargeThresholds();
    testRecharge();
    testRechargePlug();
    testSwitchLimitAndFailures();
    testSwitchLostSetting();
    testOverVoltage();
    testTemperatureStop();
    testSwitchAsleep();
    testEndOfCharge();
    testShownSoc();
    testChargeToFull();
    testEndOfChargeAsleep();
    testAmbientLightReport();
    testAmbientLightTicks();
    testAmbientLightInterval();
    testHallCover();
    std::printf("PASS: aux_host_test (5/5 suites: A7 RTC cell guard + build-date floor, A3.3 80%% charge limit, A3.4 end of charge + recharge, A2.3 ambient light for macOS, A2.4 hall cover + ASan/UBSan)\n");
    return 0;
}
