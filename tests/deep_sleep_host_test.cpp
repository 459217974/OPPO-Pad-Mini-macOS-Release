// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515DeepSleepProto.h, and of the sequence in Opd2515DeepSleep.cpp against a model of the parts it switches.
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

static uint64_t gTick;                       // ms
static uint64_t hostTime() { return gTick; }
#define mach_absolute_time hostTime
typedef int IOLock;
static int gLocked;
static IOLock *IOLockAlloc() { static IOLock l; return &l; }
static void IOLockLock(IOLock *) { if (gLocked++ != 0) std::abort(); }
static void IOLockUnlock(IOLock *) { if (--gLocked != 0) std::abort(); }
static void IOSleep(unsigned ms) { gTick += ms; }
static void absolutetime_to_nanoseconds(uint64_t, uint64_t *ns) { *ns = 0; }

#define OPD2515_DEEP_SLEEP_HOST_TEST 1
#include "../board/opd2515/package/Opd2515DeepSleep.cpp"
#include "../board/opd2515/package/Opd2515LpmProto.h"

static int gFail = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++gFail; } } while (0)

// ---- the tablet ----
struct Tablet {
    // what goes wrong
    int gpuRc = 0, dispRc = 0, adsp = 1;
    bool island = true, video = true, camera = true, dogRuns = true, dogStops = true, pcie = true, aop = true, votes = true, displayComesBack = false;
    int freezeRc = 0;                        // of the first freeze, see opd2515_s2idle.c and opd2515_lpm_freeze()
    uint32_t dump = 0, wakeVotes = kVotesDone;
    uint64_t gpuNeeds = 0;                   // ms from "power again" to a GPU that runs, ~0: never
    bool cxStays = false;
    bool votesRefused = false;
    // state
    bool gpuOn = true, displayOn = true, dogHeld = false, dogOn = false, stopNext = false, videoLost = false;
    uint32_t dispSwitch = 0, sticky = 0;
    uint64_t dogFed = 0, cx = 0, gpuUpAt = 0;
    opd2515_lpm::RailDeep deep = { false, false, false, false, false, { 0x50014u, 0x50024u, 0x5003cu }, 9u, 10u };
    opd2515_lpm::RailVote rail[opd2515_lpm::kRailSetMax];
    uint32_t rails = 0, lastRails = 0;
    bool lastMmcx = false;
    bool everMmcx = false;
    std::string log;
};
static Tablet t;

extern "C" {
void sm8845_usbcon_printf(const char *, ...) {}
int opd2515_dispcold_sleep(int deep) {
    if (deep == 0 && t.dispSwitch == 0u) return 1;
    t.log += 'D';
    if (t.dispRc == 0) t.displayOn = false;
    return t.dispRc;
}
void opd2515_dispcold_wake(int rc) { if (rc == 0 || rc == -4) { t.log += 'd'; t.displayOn = true; } }
int opd2515_gpu_sleep_begin(uint32_t *ms) { *ms = 80u; t.log += 'G'; if (t.gpuRc == 0) t.gpuOn = false; return t.gpuRc; }
void opd2515_gpu_sleep_end(void) { t.log += 'g'; t.gpuOn = true; t.gpuUpAt = t.gpuNeeds == ~0ull ? ~0ull : gTick + t.gpuNeeds; }
int opd2515_gpu_sleep_back(void) { return t.gpuOn && gTick >= t.gpuUpAt ? 1 : 0; }
bool opd2515_video_idle(void) { return t.video; }
void opd2515_video_rail_lost(void) { t.videoLost = true; }
bool opd2515_camera_idle(void) { return t.camera; }
bool opd2515_rproc_island_ready(void) { return t.island; }
int opd2515_rproc_adsp_asleep(void) { return t.adsp; }
void opd2515_lpm_soc_ms(uint64_t ms[3]) { ms[0] = ms[1] = t.cx; ms[2] = gTick; }
void opd2515_lpm_rail_system(void) { t.deep.on = false; t.rails = opd2515_lpm::railSystemSet(t.rail, t.deep); }
uint32_t opd2515_lpm_deep_prepare(uint32_t parts, bool *rails, uint32_t *dump) {
    if ((parts & kPcieSm) && t.pcie) t.sticky |= kPcieSm;
    if ((parts & kAopCx) && t.aop) t.sticky |= kAopCx;
    *rails = t.votes;
    *dump = t.dump;
    return t.sticky & parts;
}
bool opd2515_lpm_deep_rails(uint32_t parts) {
    if (t.votesRefused) return false;
    t.deep.on = true;
    t.deep.buses = (parts & kBuses) != 0u;
    t.deep.nsp2 = (parts & kNsp2) != 0u;
    t.deep.mmcx = (parts & kMmcx) != 0u && !t.displayOn;
    t.rails = opd2515_lpm::railSystemSet(t.rail, t.deep);
    return t.deep.mmcx == ((parts & kMmcx) != 0u);
}
bool opd2515_lpm_deep_kept(void) { return t.deep.kept; }
uint32_t opd2515_lpm_deep_last(bool *mmcx, uint32_t *votes) { *mmcx = t.lastMmcx; *votes = t.wakeVotes; return t.lastRails; }
bool opd2515_lpm_guard_hold(bool *canStop) { *canStop = t.dogStops; t.dogHeld = t.dogOn = t.dogRuns; t.dogFed = gTick; return t.dogRuns; }
void opd2515_lpm_guard_feed(void) { if (t.dogHeld) t.dogFed = gTick; }
void opd2515_lpm_guard_release(void) { t.dogHeld = t.dogOn = false; }
void opd2515_lpm_guard_stop_next(bool stop) { t.stopNext = stop; }
}

// Opd2515Lpm.cpp's freeze. The watchdog must not bite in it.
static int freeze(uint32_t sec) {
    const int rc = t.freezeRc;
    t.freezeRc = 0;
    if (rc < -1) return rc;                   // the cores did not stop
    CHECK(!t.gpuOn || gTick >= t.gpuUpAt);    // never half way up
    if (t.displayComesBack) t.displayOn = true;
    const bool mmcx = t.deep.on && t.deep.mmcx, cold = !t.displayOn;
    const uint32_t n = mmcx && !cold ? t.rails - 1u : t.rails;
    CHECK(opd2515_lpm::railAllowed(t.rail, n, true, mmcx && cold));
    t.lastMmcx = false;
    for (uint32_t i = 0; i < n; ++i) if (t.rail[i].addr == opd2515_lpm::kRpmhMmcx) t.lastMmcx = true;
    if (t.lastMmcx) { CHECK(!t.displayOn && t.rail[n - 1u].addr == opd2515_lpm::kRpmhMmcx); t.everMmcx = true; }
    t.lastRails = n;
    if (t.deep.on && t.deep.buses) t.deep.kept = true;
    if (t.dogHeld && !t.stopNext) CHECK(sec * 1000u < opd2515_sleep_dog::kBiteMs);
    if (t.dogHeld && t.stopNext) CHECK(t.dogStops);
    gTick += sec * 1000u;
    if (t.deep.on && t.deep.buses && t.lastMmcx && !t.cxStays) t.cx += sec * 900u;
    t.dogFed = gTick;
    return rc;
}

struct Slept { int disp; uint32_t pieces, longest; bool deep; };
static Slept sleepFor(uint32_t sec, bool charge = true, bool usb = true, bool net = false, bool test = true) {
    t.log.clear();
    t.videoLost = t.everMmcx = false;
    opd2515_lpm_rail_system();
    Slept s = {};
    s.disp = opd2515_deep_begin(charge, usb, net, test, sec);
    s.deep = opd2515_deep_running();
    if (s.disp != -4 && s.disp != kStayAwake) {
        for (uint32_t gone = 0; gone < sec;) {
            uint32_t p = sec - gone < 300u ? sec - gone : 300u;
            p = opd2515_deep_piece(p);
            CHECK(p != 0u && p <= sec - gone);
            const int rc = freeze(p);
            opd2515_deep_piece_done(rc, rc < -1 ? 0u : p * 1000000000ull);
            gone += p;
            ++s.pieces;
            if (p > s.longest) s.longest = p;
            if (rc != 0) break;
        }
    }
    opd2515_deep_wake(s.disp);
    CHECK(t.gpuOn && (t.displayOn || s.disp == 1) && !t.dogHeld && !t.deep.on && gLocked == 0 && !opd2515_deep_running());
    CHECK(t.videoLost == t.everMmcx);
    return s;
}
static void reset(uint32_t parts = kAllParts, uint32_t guard = kGuardAuto) {
    t = {};
    g = {};
    opd2515_deep_sleep_parts = parts;
    opd2515_deep_sleep_guard = guard;
    opd2515_deep_sleep_net = 0u;
    CHECK(opd2515_deep_sleep_set(1u) == 0);
}
static const Record &last() { return g.log[(g.sleeps - 1u) % kRecords]; }

// ---- the decisions ----
static void testDecisions() {
    for (uint32_t p = 0; p <= 0x3ffu; ++p) {
        const uint32_t u = usableParts(p);
        CHECK((u & ~(p & kAllParts)) == 0u && ((u ^ (p & kAllParts)) & ~uint32_t(kMmcx)) == 0u);
        CHECK((u & kMmcx) == 0u || ((u & kDisplay) && (u & kWait)));
    }
    const Ask good = { false, true, true, true, true, true, false, false, false, 0u };
    CHECK(decide(good) == kDeep);
    Ask a = good; a.givenUp = true; CHECK(decide(a) == kNoGiveUp);
    a = good; a.island = false; CHECK(decide(a) == kNoIsland);
    a = good; a.chargeEnded = false; CHECK(decide(a) == kNoCharge);
    a = good; a.usbHalted = false; CHECK(decide(a) == kNoUsb);
    a = good; a.videoIdle = false; CHECK(decide(a) == kNoVideo);
    a = good; a.cameraIdle = false; CHECK(decide(a) == kNoCamera);
    a = good; a.net = true; CHECK(decide(a) == kNoNet); a.netAllowed = true; CHECK(decide(a) == kDeep);
    a = good; a.sec = 29u; CHECK(decide(a) == kNoShort); a.test = true; CHECK(decide(a) == kDeep); a = good; a.sec = 30u; CHECK(decide(a) == kDeep);
    for (uint32_t w = 0; w <= kWhys; ++w) CHECK(std::strlen(whyName(w)) > 0u);

    for (uint32_t sec = 3u; sec <= 300u; ++sec) for (uint32_t guard = 0; guard < kGuards; ++guard) for (uint32_t done = 0; done < 6u; ++done) for (bool can : {false, true}) {
        const Piece p = piece(sec, guard, done, can);
        CHECK(p.sec >= 3u && p.sec <= sec);
        CHECK(guard == kGuardNone || p.stop || p.sec * 1000u + 5000u < opd2515_sleep_dog::kBiteMs);
        CHECK(!p.stop || (guard == kGuardAuto && done >= kProvenSleeps && can && sec > kPieceSec));
        CHECK(guard != kGuardNone || (p.sec == sec && !p.stop));
    }
    Misses m = {};
    constexpr uint32_t all = kAllParts;
    m.note(all, all, true, 60000u, 0u); m.note(all, all, true, 60000u, 0u); m.note(all, all, true, 60000u, 50000u); CHECK(m.count == 0u && !m.givenUp);
    m.note(all, all & ~uint32_t(kAopCx), true, 60000u, 0u); m.note(all, all, true, 14999u, 0u); CHECK(m.count == 0u);   // these say nothing
    m.note(all, all & ~uint32_t(kAdsp), true, 60000u, 0u); CHECK(m.count == 0u);
    for (int i = 0; i < 3; ++i) { CHECK(!m.givenUp); m.note(all, all, true, 15000u, 0u); }
    CHECK(m.givenUp);
    for (const uint32_t asked : {all & ~uint32_t(kAdsp), uint32_t(kGpu | kBuses), all}) {   // a part left out on purpose, or no sleep record
        m = {};
        for (int i = 0; i < 3; ++i) { CHECK(!m.givenUp); m.note(asked, asked & ~uint32_t(kAdsp), false, 60000u, 0u); }
        CHECK(m.givenUp);
    }
    CHECK(votesState(0u, 0u, 0u, 7u) == kVotesNotSent && votesState(0u, 7u, 3u, 7u) == kVotesPending && votesState(0u, 7u, 7u, 7u) == kVotesDone);
    CHECK(votesState(0u, 1u, 0u, 7u) == kVotesPending && votesState(0u, 8u, 0u, 7u) == kVotesNotSent);
    // words of the sleep before prove nothing, whatever they read now
    for (uint32_t before = 1u; before < 8u; ++before) for (uint32_t done = 0; done < 8u; ++done) CHECK(votesState(before, 7u, done, 7u) == kVotesStale);
    CHECK(votesState(8u, 7u, 7u, 7u) == kVotesDone && votesState(7u, 0u, 7u, 7u) == kVotesNotSent);
    for (uint32_t v = 0; v < kVotesStates; ++v) CHECK(std::strlen(votesName(v)) > 1u && proven(1u, v, 5u) == (v == kVotesDone || v == kVotesAnswered));
    CHECK(!proven(0u, kVotesDone, 5u) && !proven(1u, kVotesDone, 0u));
    CHECK(sleeps(5u, 4u) && !sleeps(4u, 5u) && !sleeps(4u, 4u));
}

// ---- the sequence ----
static void testOffIsAsWithoutIt() {
    for (uint32_t sw : {0u, 1u}) {
        t = {}; g = {};
        CHECK(opd2515_deep_sleep_set(0u) == 0);
        t.dispSwitch = sw;
        const Slept s = sleepFor(600u);
        CHECK(!s.deep && s.disp == (sw ? 0 : 1) && s.pieces == 2u && s.longest == 300u && t.log == (sw ? "Dd" : ""));
        CHECK(t.sticky == 0u && !t.everMmcx && !t.dogOn && g.sleeps == 0u && t.lastRails == sizeof(opd2515_lpm::kRailSystemSleep) / 12u);
    }
}

static void testDeep() {
    reset();
    CHECK(t.sticky == (kPcieSm | kAopCx));
    for (uint32_t i = 0; i < 5u; ++i) {
        const Slept s = sleepFor(600u);
        CHECK(s.deep && s.disp == 0 && t.log == "GDdg" && t.everMmcx && last().done == kAllParts && last().why == kDeep);
        CHECK(i < 3u ? s.longest == 20u && s.pieces == 30u && last().unguarded == 0u : s.longest == 300u && s.pieces == 2u && last().unguarded == 2u);
        CHECK(last().soc[1] == 540000u && last().sleptMs == 600000u && last().rails == 30u);
    }
    static char buf[3072];
    std::memset(buf, 'x', sizeof(buf));
    opd2515_deep_format(buf, sizeof(buf));
    CHECK(std::strlen(buf) < sizeof(buf) - 1u && std::strstr(buf, "cxsd=540000ms") && std::strstr(buf, "\n#5 deep"));
    for (uint32_t i = 0; i < 20u; ++i) (void)sleepFor(20u);
    for (uint32_t cap = 1u; cap < sizeof(buf); cap += 97u) { std::memset(buf, 'x', sizeof(buf)); opd2515_deep_format(buf, cap); CHECK(std::strlen(buf) < cap && buf[cap] == 'x'); }
    // what a sleep has withdrawn stays withdrawn after the switch went off
    CHECK(opd2515_deep_sleep_set(0u) == 0);
    CHECK(!sleepFor(60u).deep && t.lastRails == 28u && t.deep.kept && !t.everMmcx);
}

static void testGuard() {
    reset(kAllParts, kGuardAlways); for (int i = 0; i < 5; ++i) CHECK(sleepFor(300u).longest == 20u);
    reset(kAllParts, kGuardNone); CHECK(sleepFor(300u).longest == 300u && last().unguarded == 0u);
    reset(); t.dogStops = false; for (int i = 0; i < 5; ++i) CHECK(sleepFor(300u).longest == 20u);
    reset(); t.dogRuns = false; CHECK(!sleepFor(300u).deep && last().why == kNoGuard && t.log.empty() && !t.everMmcx);
}

// The first piece ends early: the power key, an interrupt, or no stop at all.
static void testEndsEarly() {
    for (const int rc : {1, -1}) {
        reset();
        t.freezeRc = rc;
        const Slept s = sleepFor(300u);
        CHECK(s.deep && s.pieces == 1u && t.everMmcx && t.videoLost && last().pieces == 1u && last().sleptMs == 20000u && last().rails == 30u);
        CHECK(last().done == kAllParts && last().votes == kVotesDone && g.deep == 1u);
    }
    for (const int rc : {-2, -15}) {
        reset();
        (void)sleepFor(20u);
        t.freezeRc = rc;
        CHECK(sleepFor(300u).deep && !t.everMmcx && !t.videoLost && last().pieces == 0u && last().rails == 0u && last().votes == kVotesNotSent && g.deep == 1u);
    }
}

// The timer is only stopped after sleeps that came back from the deepest state.
static void testProven() {
    reset();
    for (int i = 0; i < 6; ++i) { t.freezeRc = -15; (void)sleepFor(300u); CHECK(g.deep == 0u && last().unguarded == 0u); }
    CHECK(sleepFor(300u).longest == 20u);
    reset(kAllParts & ~uint32_t(kAopCx));
    t.cxStays = true;
    for (int i = 0; i < 2; ++i) CHECK(sleepFor(300u).longest == 20u && g.deep == 0u);
    for (const uint32_t v : {uint32_t(kVotesNotSent), uint32_t(kVotesStale), uint32_t(kVotesRepaired)}) {
        reset();
        t.wakeVotes = v;
        for (int i = 0; i < 6; ++i) CHECK(sleepFor(300u).longest == 20u && g.deep == 0u && last().votes == v);
        t.wakeVotes = kVotesDone;
        for (int i = 0; i < 4; ++i) CHECK(sleepFor(300u).longest == (i < 3 ? 20u : 300u));
    }
    reset();
    t.wakeVotes = kVotesAnswered;                       // what this SoC gives
    for (int i = 0; i < 4; ++i) CHECK(sleepFor(300u).longest == (i < 3 ? 20u : 300u) && last().votes == kVotesAnswered);
}

// The GPU went off and a later step failed: it is up again before the cores stop, or they do not stop.
static void testGpuComesBackFirst() {
    for (int f = 0; f < 6; ++f) for (const uint64_t needs : {0ull, 300ull, 7000ull, ~0ull}) {
        reset();
        t.gpuNeeds = needs;
        if (f == 0) t.dispRc = -3;
        if (f == 1) t.dispRc = -5;
        if (f == 2) t.dispRc = -6;
        if (f == 3) t.dispRc = -4;
        if (f == 4) t.votes = false;
        if (f == 5) t.video = false;
        const uint32_t parts = f == 4 ? uint32_t(kGpu) : uint32_t(kAllParts);
        opd2515_deep_sleep_parts = parts;
        const Slept s = sleepFor(60u);
        const bool went = t.log.find('G') != std::string::npos, lost = went && needs == ~0ull;
        CHECK(!s.deep && !t.everMmcx && g.misses.givenUp == lost && went == (f < 4));
        CHECK(s.disp == (f == 3 ? -4 : lost ? kStayAwake : t.dispRc == 0 ? 1 : t.dispRc) && s.pieces == (lost || f == 3 ? 0u : 1u));
        if (lost) CHECK(last().why == kGpuLost);
    }
    // The display is off already and the votes are refused.
    for (const uint64_t needs : {300ull, ~0ull}) {
        reset();
        t.gpuNeeds = needs;
        t.votesRefused = true;
        const Slept s = sleepFor(60u);
        CHECK(!s.deep && t.log == "GDgd" && t.displayOn && s.disp == (needs == ~0ull ? -4 : 0) && s.pieces == (needs == ~0ull ? 0u : 1u));
    }
}

static void testDump() {
    for (uint32_t guard = 0; guard < kGuards; ++guard) {
        reset(kAllParts, guard);
        t.dump = opd2515_sleep_dog::kDumpSdiFailed;
        CHECK(sleepFor(60u).deep == (guard == kGuardNone));
        if (guard != kGuardNone) CHECK(last().why == kNoDump && t.log.empty() && !t.dogOn);
        t.dump = 0u;
        CHECK(sleepFor(60u).deep);
    }
}

// Every set of parts, with every step failing: mmcx is only withdrawn with the display off, and everything comes back.
static void testPartsAndFailures() {
    for (uint32_t parts = 0; parts <= kAllParts; ++parts) for (int f = 0; f < 14; ++f) {
        reset(parts);
        if (f == 1) t.gpuRc = -EBUSY;
        if (f == 2) t.gpuRc = -EIO;
        if (f == 3) t.gpuRc = 1;
        if (f == 4) t.dispRc = -7;
        if (f == 5) t.dispRc = -4;
        if (f == 6) t.adsp = 0;
        if (f == 7) t.adsp = -1;
        if (f == 8) { t.pcie = false; t.sticky = 0u; }
        if (f == 9) { t.aop = false; t.sticky = 0u; }
        if (f == 10) t.votes = false;
        if (f == 11) t.displayComesBack = true;
        if (f == 12) t.video = false;
        if (f == 13) t.gpuRc = -ETIMEDOUT;
        const Slept s = sleepFor(60u);
        const uint32_t use = usableParts(parts);
        const bool breaks = ((f == 1 || f == 2 || f == 13) && (use & kGpu)) || ((f == 4 || f == 5) && (use & kDisplay)) || (f == 6 && (use & kAdsp)) ||
                            (f == 8 && (use & kPcieSm)) || (f == 9 && (use & kAopCx)) || f == 10 || f == 12;
        CHECK(s.deep == !breaks);
        CHECK(t.everMmcx == (!breaks && f != 11 && (use & kMmcx) != 0u));
        CHECK(((last().done & kMmcx) != 0u) == t.everMmcx && (last().done & ~use) == 0u);
        if (!breaks && f == 0) CHECK(last().done == use);
        if ((f == 2 || f == 13) && (use & kGpu)) CHECK(s.disp == kStayAwake && s.pieces == 0u && g.misses.givenUp);
        if (f == 5 && (use & kDisplay)) CHECK(s.disp == -4 && s.pieces == 0u);
        if (breaks && s.disp != -4 && s.disp != kStayAwake) CHECK(s.pieces == 1u);   // an ordinary sleep instead
    }
}

static void testGivesUp() {
    reset();
    for (int i = 0; i < 3; ++i) { CHECK(sleepFor(60u).deep); g.log[0] = {}; }
    CHECK(!g.misses.givenUp);
    // CX stays on although everything was done
    for (int i = 0; i < 3; ++i) {
        t.log.clear();
        opd2515_lpm_rail_system();
        const int d = opd2515_deep_begin(true, true, false, true, 60u);
        CHECK(opd2515_deep_running());
        const uint32_t p = opd2515_deep_piece(60u);
        const uint64_t cx = t.cx;
        opd2515_deep_piece_done(freeze(p), 60000000000ull);
        t.cx = cx;
        opd2515_deep_wake(d);
    }
    CHECK(g.misses.givenUp && !sleepFor(60u).deep && last().why == kNoGiveUp && t.log.empty());
    CHECK(opd2515_deep_sleep_set(1u) == 0 && sleepFor(60u).deep);
    // the conditions that sysSleep() brings
    CHECK(!sleepFor(60u, false).deep && last().why == kNoCharge);
    CHECK(!sleepFor(60u, true, false).deep && last().why == kNoUsb);
    CHECK(!sleepFor(60u, true, true, true).deep && last().why == kNoNet);
    opd2515_deep_sleep_net = 1u;
    CHECK(sleepFor(60u, true, true, true).deep && !sleepFor(20u, true, true, false, false).deep);
}

int main() {
    testDecisions();
    testOffIsAsWithoutIt();
    testDeep();
    testGuard();
    testEndsEarly();
    testProven();
    testGpuComesBackFirst();
    testDump();
    testPartsAndFailures();
    testGivesUp();
    if (gFail) { std::fprintf(stderr, "deep_sleep_host_test: %d failure(s)\n", gFail); return 1; }
    std::printf("deep_sleep_host_test: ALL PASSED\n");
    return 0;
}
