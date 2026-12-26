// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515SleepGuard.h against a model of the hypervisor's watchdog and of the secure world. The models follow Linux gunyah_wdt.c,
// qcom_scm.c: "off" is refused when it is off, and a bite only restarts the tablet with both switches of the dump off.
#include "../board/opd2515/package/Opd2515SleepGuard.h"

#include <cstdio>
#include <initializer_list>
#include <vector>

using namespace opd2515_sleep_dog;

static int gFail = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++gFail; } } while (0)

struct Hypervisor {
    bool there = true, on = false, refuseTime = false, refuseOn = false, liesOn = false, sticks = false, mute = false;
    uint64_t time = 0, now = 0, pinged = 0;
    Answer operator()(uint32_t fn, uint64_t a, uint64_t b) {
        if (!there) return {-1, 0, 0};
        switch (fn) {
        case 0x86000005u:
            if (a == 2u) { if (!on) return {-3, 0, 0}; if (sticks) return {0, 0, 0}; on = false; return {0, 0, 0}; }
            if (a == 3u) { if (refuseOn) return {-3, 0, 0}; if (!liesOn) on = true; pinged = now; return {0, 0, 0}; }
            return {-2, 0, 0};
        case 0x86000006u: if (mute) return {-3, 0, 0}; return {0, on ? 3u : 2u, now - pinged};
        case 0x86000007u: if (!on) return {-3, 0, 0}; pinged = now; return {0, 0, 0};
        case 0x86000008u: CHECK(a == b && a <= 0x8000u); if (refuseTime || on) return {-3, 0, 0}; time = a; return {0, 0, 0};
        default: CHECK(false); return {-1, 0, 0};
        }
    }
};

struct SecureWorld {
    uint64_t mode = 0x10u, sdi = 1u;                    // what the boot firmware of this tablet leaves
    int failsAt = -1, calls = 0;
    bool ignoresWrite = false, sdiSaysNo = false;
    std::vector<uint32_t> fns;
    Secure operator()(uint32_t svc, uint32_t cmd, uint32_t count, uint64_t a, uint64_t b) {
        fns.push_back((1u << 30) | (2u << 24) | (svc << 8) | cmd);
        if (calls++ == failsAt) return {-12, 0};
        if (svc == 5u) {
            CHECK(a == 0x01fd9000u && count == (cmd == 1u ? 1u : 2u));
            if (cmd == 1u) return {0, mode};
            if (!ignoresWrite) mode = b;
            return {0, 0};
        }
        CHECK(svc == 1u && cmd == 9u && count == 2u && a == 1u && b == 0u);
        if (sdiSaysNo) return {0, 1};
        sdi = 0u;
        return {0, 0};
    }
    bool biteRestarts() const { return (mode & 0x31u) == 0u && sdi == 0u; }
};

static void testDumpOff() {
    { SecureWorld w; const Secure m = dumpMode(w); CHECK(m.x0 == 0 && m.x1 == 0x10u && w.mode == 0x10u && w.calls == 1 && w.fns[0] == 0x42000501u); }
    for (uint64_t mode : {0x10ull, 0x30ull, 0x01ull, 0x31ull, 0x00ull, 0xabcd0010ull}) {
        SecureWorld w;
        w.mode = mode;
        CHECK(dumpOff(w) == kDumpIsOff && w.biteRestarts() && (w.mode & ~0x31ull) == (mode & ~0x31ull));   // the other bits belong to others
        CHECK((w.fns == std::vector<uint32_t>{0x42000501u, 0x42000502u, 0x42000501u, 0x42000109u}));
    }
    constexpr DumpOff kSays[] = {kDumpReadFailed, kDumpWriteFailed, kDumpStillOn, kDumpSdiFailed};
    for (int call = 0; call < 4; ++call) { SecureWorld w; w.failsAt = call; CHECK(dumpOff(w) == kSays[call]); }
    { SecureWorld w; w.ignoresWrite = true; CHECK(dumpOff(w) == kDumpStillOn); }
    { SecureWorld w; w.sdiSaysNo = true; CHECK(dumpOff(w) == kDumpSdiFailed); }
    // whatever goes wrong: never "off" while a bite would stop in the dump
    for (int call = -1; call < 4; ++call) for (int bits = 0; bits < 4; ++bits) {
        SecureWorld w;
        w.failsAt = call;
        w.ignoresWrite = (bits & 1) != 0;
        w.sdiSaysNo = (bits & 2) != 0;
        const bool off = dumpOff(w) == kDumpIsOff;
        CHECK(!off || w.biteRestarts());
    }
}

static void testArmAndStop() {
    { Hypervisor h; CHECK(arm(h) == 0 && h.on && h.time == 30000u && running(h)); h.now = 5000; CHECK(stop(h) && !h.on && stop(h)); }
    { Hypervisor h; h.on = true; h.now = 29000; CHECK(arm(h) == 0 && h.pinged == 29000); }   // it runs already (somebody else's): a full time from now
    { Hypervisor h; h.refuseTime = true; CHECK(arm(h) != 0 && !h.on); }
    { Hypervisor h; h.refuseOn = true; CHECK(arm(h) != 0 && !h.on); }
    { Hypervisor h; h.liesOn = true; CHECK(arm(h) == kDoesNotRun && !h.on); }
    { Hypervisor h; h.mute = true; CHECK(arm(h) == kDoesNotRun && !h.on); }                  // no state to read: not left running
    { Hypervisor h; h.there = false; CHECK(arm(h) != 0 && stop(h) && !running(h)); }
    { Hypervisor h; CHECK(arm(h) == 0); h.sticks = true; CHECK(!stop(h)); }                  // says yes and runs on: then it has to be fed
}

// A timer that bites after 32 ticks without a meal.
struct Timer {
    bool on = false, broken = false, stuck = false;
    uint32_t left = 0u;
    bool bit = false;
    void tick(uint32_t n) { while (n-- != 0u && on && !bit) bit = --left == 0u; }
};
struct Dog {
    Timer &t;
    void start() { if (!t.broken) { t.on = true; t.left = 32u; } }
    void stop() { if (!t.stuck) t.on = false; }
    void feed() { t.left = 32u; }
    bool runs() { return t.on; }
};

static void testTurns() {
    CHECK(awakeRound(true, false, true) == kFeed && awakeRound(true, false, false) == kStart);
    for (int k = 0; k < 4; ++k) CHECK(awakeRound(false, (k & 1) != 0, (k & 2) != 0) == kLeave);
    CHECK(awakeRound(true, true, true) == kLeave && awakeRound(true, true, false) == kLeave);
    {   // the switch off: a freeze and a feeder leave the timer alone
        Turns w = {}; Timer t; Dog d{t};
        w.take(d, false); CHECK(!w.round(d)); w.giveBack(d); CHECK(!w.round(d) && !t.on && !w.taken);
    }
    {   // a feeder that comes right after a freeze stopped the timer does not start it: the long freeze outlasts its period
        Turns w = {}; Timer t; Dog d{t};
        w.want(d, true); CHECK(t.on);
        w.take(d, false); CHECK(!t.on);
        CHECK(w.round(d) && !t.on);
        w.want(d, true); CHECK(!t.on);      // nor does the switch
        t.tick(300u); w.giveBack(d); CHECK(t.on && t.left == 32u && !t.bit);
        w.want(d, false); CHECK(!t.on && !w.round(d) && !t.on);
    }
    {   // a short freeze has a full period, and nobody feeds it
        Turns w = {}; Timer t; Dog d{t};
        w.want(d, true); t.tick(20u); w.take(d, true); CHECK(t.left == 32u);
        for (int i = 0; i < 8; ++i) { (void)w.round(d); t.tick(4u); }
        CHECK(t.bit);
    }
}

static void testDeepSleepHoldsIt() {
    for (const bool wanted : {false, true}) {
        Turns w = {}; Timer t; Dog d{t}; bool canStop = false;
        w.want(d, wanted);
        CHECK(w.hold(d, &canStop) && canStop && t.on && t.left == 32u);
        // stopped by the sleep itself: neither the freeze, the feeder nor the switch starts it
        d.stop();
        w.take(d, true); (void)w.round(d); w.want(d, wanted); w.giveBack(d); (void)w.round(d);
        CHECK(!t.on);
        // a hang between two steps: nobody else feeds it
        d.start();
        Timer hung = t; Dog x{hung};
        for (int i = 0; i < 8; ++i) { (void)w.round(x); hung.tick(4u); }
        CHECK(hung.bit);
        w.release(d); CHECK(t.on == wanted && !w.held);
        CHECK(w.round(d) == wanted);
    }
    {   // the switch changes meanwhile: the end of the sleep follows it
        Turns w = {}; Timer t; Dog d{t}; bool canStop = false;
        CHECK(w.hold(d, &canStop)); w.want(d, true); w.release(d); CHECK(t.on);
        CHECK(w.hold(d, &canStop)); w.want(d, false); CHECK(t.on); w.release(d); CHECK(!t.on);
    }
    { Turns w = {}; Timer t; t.broken = true; Dog d{t}; bool canStop = false; CHECK(!w.hold(d, &canStop) && !w.held && !t.on); }
    { Turns w = {}; Timer t; t.stuck = true; Dog d{t}; bool canStop = true; CHECK(w.hold(d, &canStop) && !canStop && t.on); }
}

// One freeze that stops the cores for `ms` at a time. The board's registers are only touched between up() and the next lie().
static void testNap() {
    for (const bool stops : {false, true}) {
        Timer t; Dog d{t}; Nap n = {};
        d.start(); t.tick(10u);
        CHECK(!n.up(d, true) && t.left == 22u);                                  // asked before the first stop: nothing slept
        n.lie(d, true, stops, 300000u); CHECK(t.on == !stops && n.stopped == stops && (stops || t.left == 32u));
        t.tick(stops ? 300u : 20u);
        CHECK(n.up(d, true) && t.on && t.left == 32u && !t.bit && !n.stopped);   // it runs before anything else is touched
        CHECK(!n.up(d, true));                                                   // once
        for (int i = 0; i < 60; ++i) {                                           // a held key: short stops, the timer runs on
            n.lie(d, true, stops, 50u); CHECK(t.on && t.left == 32u); t.tick(1u); CHECK(n.up(d, true) && t.on);
        }
        n.lie(d, true, stops, 300000u); n.lie(d, true, stops, 1000u); CHECK(t.on && !n.stopped && t.left == 32u);   // refused, then a short one
        n.lie(d, true, stops, kFedMs); CHECK(t.on);
        t.tick(40u); CHECK(t.bit);                                               // a hang in it ends in a restart
    }
    { Timer t; Dog d{t}; Nap n = {}; n.lie(d, false, true, 300000u); CHECK(!t.on && n.up(d, false) && !t.on && !n.up(d, false)); }   // not ours: left alone
    { Timer t; Dog d{t}; Nap n = {}; d.start(); t.tick(5u); n.lie(d, false, true, 300000u); (void)n.up(d, false); CHECK(t.on && t.left == 27u); }
    CHECK(kFedMs + 5000u < kBiteMs);
}

// Awake: off by default; with opd-dog=1 on by itself 180 s after the start, the time from which the start counts as good, unless somebody
// switched it by hand; and armed only with the memory dump off, read back.
static void testAwake() {
    CHECK(kAwakeDefault == 0u && !awakeAutoDue(kAwakeDefault, false));
    CHECK(kAwakeAfterS == 180u);
    CHECK(awakeAutoDue(1u, false) && awakeAutoDue(2u, false));
    CHECK(!awakeAutoDue(0u, false) && !awakeAutoDue(1u, true));
    CHECK(awakeMayArm(kDumpIsOff));
    for (uint32_t rc : {kDumpReadFailed, kDumpWriteFailed, kDumpStillOn, kDumpSdiFailed}) CHECK(!awakeMayArm(rc));
}

int main() {
    testAwake();
    testDumpOff();
    testArmAndStop();
    testTurns();
    testDeepSleepHoldsIt();
    testNap();
    if (gFail) { std::fprintf(stderr, "sleep_guard_host_test: %d failure(s)\n", gFail); return 1; }
    std::printf("sleep_guard_host_test: ALL PASSED\n");
    return 0;
}
