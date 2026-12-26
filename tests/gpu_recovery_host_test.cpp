// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for Opd2515GpuRecoveryProto.h: when a hang counts, how often a restart is tried, and what the ring gets back.
#include "Opd2515GpuRecoveryProto.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace opd2515_gpu_recovery;

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

namespace {

constexpr uint32_t kRing = 256u;
constexpr uint32_t kSwitch = 0x51000000u, kFence = 0xfe000000u, kBody = 0xb0000000u;

// A ring as the driver fills it: [switch] body body fence. `run` executes it and checks every body's address space.
struct Ring {
    std::vector<uint32_t> words = std::vector<uint32_t>(kRing, 0u);
    std::vector<Job> jobs = std::vector<Job>(kJobs);
    Journal journal{jobs.data()};
    uint32_t at = 0u, space = kKernelSpace, issued = 0u;

    void push(uint32_t w) { words[at] = w; at = (at + 1u) % kRing; }
    uint32_t submit(uint32_t to) {
        const uint32_t start = at, f = ++issued;
        const bool switches = to == kKernelSpace || to != space;
        if (switches) push(kSwitch | (to & 0xffu));
        push(kBody | ((to & 0xffu) << 16) | f);
        push(kBody | ((to & 0xffu) << 16) | f);
        push(kFence | f);
        space = to;
        journal.note(f, to, start, at, kRing, switches);
        return f;
    }
    // Restarts with everything up to `retired` done. Returns the plan; `ran` gets the fences of the bodies that run.
    Plan restart(uint32_t retired, std::vector<uint32_t> &ran, uint32_t &endFence, uint32_t base = 0u,
                 bool hang = true) {
        Plan p;
        makePlan(p, journal, retired, issued, kRing, hang);
        const std::vector<uint32_t> saved = words;
        at = base;
        space = replay(p, journal, saved.data(), kRing, [&](uint32_t w) { push(w); },
                       [&](uint32_t s) { push(kSwitch | (s & 0xffu)); }, [&](uint32_t f) { push(kFence | f); },
                       [&] { return at; });
        run(base, p.firstFence(), ran, endFence);
        return p;
    }
    void run(uint32_t from, uint32_t fence, std::vector<uint32_t> &ran, uint32_t &endFence) {
        uint32_t now = kKernelSpace & 0xffu;
        ran.clear();
        for (uint32_t i = from; i != at; i = (i + 1u) % kRing) {
            const uint32_t w = words[i];
            if ((w & 0xff000000u) == kSwitch) {
                now = w & 0xffu;
            } else if ((w & 0xff000000u) == kFence) {
                CHECK((w & 0xffffu) >= fence);  // the fence never moves backwards
                fence = w & 0xffffu;
            } else {
                CHECK(((w >> 16) & 0xffu) == now);
                if (ran.empty() || ran.back() != (w & 0xffffu)) ran.push_back(w & 0xffffu);
            }
        }
        endFence = fence;
    }
};

using Fences = std::vector<uint32_t>;

void testStall() {
    StallWatch w{};
    uint64_t t = 50000u;
    w.note(t, 10u, 10u);
    CHECK(w.moved && !w.stalled());
    // Submitted at any time after an idle look: the first look that finds it starts the clock.
    t += 2000u;
    w.note(t, 11u, 10u);
    CHECK(!w.moved && !w.stalled());
    const uint64_t seen = t;
    while (t + 2016u < seen + kStallMs) {
        t += 2016u;
        w.note(t, 11u, 10u);
        CHECK(!w.stalled() && !w.justStalled());
    }
    w.note(seen + kStallMs - 1u, 12u, 10u);
    CHECK(!w.stalled());
    w.note(seen + kStallMs, 12u, 10u);
    CHECK(w.stalled() && w.justStalled());
    w.note(seen + kStallMs + 2000u, 12u, 10u);
    CHECK(w.stalled() && !w.justStalled());
    t = seen + kStallMs + 4000u;
    w.note(t, 12u, 11u);  // one fence of progress is enough
    CHECK(w.moved && !w.stalled());
    w.note(t + kStallMs - 1u, 12u, 11u);
    CHECK(!w.stalled());
    w.note(t + kStallMs, 12u, 11u);
    CHECK(w.justStalled());
    for (uint32_t i = 0u; i < 100u; ++i) w.note(t += 60000u, 12u, 12u);
    CHECK(!w.stalled() && !w.justStalled());
    // Cleared after a restart, with entries outstanding: the clock starts again.
    w = {};
    w.note(t, 20u, 12u);
    CHECK(!w.stalled());
}

void testLimit() {
    RestartLimit l{};
    for (uint64_t t = 0u; t < kMaxRestarts; ++t) {
        CHECK(l.allow(1000u + t));
        l.note(1000u + t);
    }
    CHECK(!l.allow(2000u));
    CHECK(!l.allow(1000u + kWindowMs - 1u));
    CHECK(l.allow(1000u + kWindowMs));
    l.note(1000u + kWindowMs);
    CHECK(!l.allow(1000u + kWindowMs));
    CHECK(l.allow(1001u + kWindowMs));
    l.reset();
    CHECK(l.allow(0u));
}

void testHealth() {
    SpaceHealth app{};
    app.hung();
    CHECK(app.faults == 1u && !app.banned);
    app.hung();
    CHECK(app.faults == 2u && app.banned);
    SpaceHealth server{};
    server.exempt = true;
    for (int i = 0; i < 5; ++i) server.hung();
    CHECK(server.hangs == 5u && server.faults == 0u && !server.banned);
}

void testGuiltyAppIsDropped() {
    Ring r;
    r.submit(1u);
    r.submit(2u);  // 2: hangs
    r.submit(1u);
    r.submit(2u);
    r.submit(3u);
    r.submit(3u);
    Fences ran;
    uint32_t end = 0u;
    const Plan p = r.restart(1u, ran, end);
    CHECK(p.complete && p.hang() && p.guiltySpace == 2u && p.firstFence() == 2u);
    CHECK(p.replayed == 3u && p.dropped == 2u);
    CHECK((ran == Fences{3u, 5u, 6u}) && end == 6u && r.space == 3u);
}

void testDriverEntryHangs() {
    Ring r;
    r.submit(1u);
    r.submit(kKernelSpace);  // 2: hangs
    r.submit(1u);
    r.submit(1u);
    Fences ran;
    uint32_t end = 0u;
    Plan p = r.restart(1u, ran, end);
    CHECK(p.guiltySpace == kKernelSpace && p.dropped == 1u);
    CHECK((ran == Fences{3u, 4u}) && end == 4u);
    // The hang is over and entry 3 is done: 4 hangs, 5 of the same application follows without a switch.
    r.submit(1u);
    r.submit(2u);
    p = r.restart(3u, ran, end);
    CHECK(p.guiltySpace == 1u && (ran == Fences{6u}) && end == 6u);
}

void testDroppedEntryIsNotBlamed() {
    Ring r;
    r.submit(1u);
    r.submit(1u);
    r.submit(1u);
    // Entry 2 is one that an earlier restart dropped: it has no words, so the hang is in entry 3.
    r.journal.note(2u, kKernelSpace, 0u, 0u, kRing, true);
    r.submit(2u);
    r.submit(1u);
    Fences ran;
    uint32_t end = 0u;
    const Plan p = r.restart(1u, ran, end);
    CHECK(p.firstFence() == 3u && p.guiltySpace == 1u);
    CHECK((ran == Fences{4u}) && end == 5u);
}

void testTailFence() {
    Ring r;
    r.submit(2u);
    r.submit(1u);
    r.submit(2u);
    r.submit(2u);
    Fences ran;
    uint32_t end = 0u;
    r.restart(0u, ran, end);
    CHECK((ran == Fences{2u}) && end == 4u && r.space == 1u);
    // The next submission of the same application has no switch, and a second hang still finds everything.
    r.submit(1u);
    r.submit(3u);
    const Plan p = r.restart(1u, ran, end, 200u);
    CHECK(p.complete && p.guiltySpace == 1u && (ran == Fences{6u}) && end == 6u);
}

void testOnlyGuilty() {
    Ring r;
    r.submit(1u);
    Fences ran;
    uint32_t end = 0u;
    const Plan p = r.restart(0u, ran, end);
    CHECK(p.replayed == 0u && ran.empty() && p.firstFence() == 1u && end == 1u && r.at == 0u);
    CHECK(r.space == kKernelSpace);
}

void testIdleRestart() {
    Ring r;
    r.submit(1u);
    Fences ran;
    uint32_t end = 0u;
    const Plan p = r.restart(1u, ran, end, 0u, false);
    CHECK(!p.hang() && p.complete && p.firstFence() == 1u && ran.empty() && end == 1u);
    r.submit(1u);
    r.run(0u, 1u, ran, end);
    CHECK((ran == Fences{2u}) && end == 2u);
}

void testUnknownEntryReplaysNothing() {
    Ring r;
    r.submit(1u);
    r.submit(2u);
    r.submit(3u);
    r.jobs[2].valid = false;
    Fences ran;
    uint32_t end = 0u;
    const Plan p = r.restart(0u, ran, end);
    CHECK(!p.complete && p.replayed == 0u && p.dropped == 3u && ran.empty() && end == 3u);
    CHECK(r.space == kKernelSpace && r.journal.find(3u) != nullptr);
}

// The fence moved between the decision and the end of the bus: what is done stays done, the rest runs, nobody is blamed.
void testSlowRingIsNotAHang() {
    Ring r;
    r.submit(1u);
    r.submit(2u);  // looked hung, and is done by the time the GPU is off
    r.submit(2u);
    r.submit(1u);
    Fences ran;
    uint32_t end = 0u;
    const Plan p = r.restart(2u, ran, end, 0u, false);
    CHECK(p.complete && !p.hang() && p.guiltySpace == kKernelSpace && p.firstFence() == 2u);
    CHECK(p.replayed == 2u && p.dropped == 0u && (ran == Fences{3u, 4u}) && end == 4u);
}

void testNoRoom() {
    Ring r;
    for (uint32_t i = 0u; i < 60u; ++i) r.submit(1u + (i & 1u) * i);  // 239 or 240 words
    Plan p;
    makePlan(p, r.journal, 0u, r.issued, kRing, true);
    CHECK(p.complete && p.hang() && p.replayed == 30u);
    makePlan(p, r.journal, 0u, r.issued, kRing, false);  // all fit, but not together with what a replay adds
    CHECK(p.complete && p.replayed == 0u && p.dropped == 60u && p.firstFence() == 0u);
}

// The CP fetched past the entry that hung, and submissions went on until they lay over the oldest outstanding words.
void testOverwrittenEntries() {
    Ring r;
    r.submit(1u);                                           // hangs, 4 words
    r.submit(2u);                                           // 4 words
    while (r.issued < 64u) r.submit(1u + (r.issued & 1u));  // 256 words: exactly the ring
    Plan p;
    makePlan(p, r.journal, 0u, r.issued, kRing, true);
    CHECK(p.complete && p.replayed == 32u);
    r.submit(1u);  // over the entry that hung, whose words nobody needs
    makePlan(p, r.journal, 0u, r.issued, kRing, true);
    CHECK(p.complete && p.guiltySpace == 1u && p.replayed == 32u);
    makePlan(p, r.journal, 0u, r.issued, kRing, false);  // without a hang that entry would have to run
    CHECK(!p.complete && p.replayed == 0u);
    r.submit(3u);  // over entry 2, which would have to run
    Fences ran;
    uint32_t end = 0u;
    p = r.restart(0u, ran, end);
    CHECK(!p.complete && p.guiltySpace == 1u && p.firstFence() == 1u);
    CHECK(p.replayed == 0u && p.dropped == 66u && ran.empty() && end == 66u);
}

void testWrap() {
    Ring r;
    r.at = kRing - 6u;
    r.submit(1u);
    r.submit(2u);
    r.submit(3u);
    Fences ran;
    uint32_t end = 0u;
    r.restart(0u, ran, end);
    CHECK((ran == Fences{2u, 3u}) && end == 3u);
}

// Many hangs in a row at random places: every body runs in its own address space, no innocent one is lost, and the last
// fence always comes back.
void testRandom() {
    uint32_t seed = 1u;
    const auto rnd = [&](uint32_t n) { seed = seed * 1103515245u + 12345u; return (seed >> 16) % n; };
    for (int round = 0; round < 2000; ++round) {
        Ring r;
        uint32_t retired = 0u;
        for (int hang = 0; hang < 8; ++hang) {
            // At most 40 entries of up to 5 words outstanding, so that every replay fits into the ring.
            for (uint32_t n = 1u + rnd(8u); n && r.issued - retired < 40u; --n) r.submit(rnd(6u) == 0u ? kKernelSpace : rnd(4u));
            retired += rnd(r.issued - retired);
            const bool hung = rnd(4u) != 0u;
            Fences want;
            Plan q;
            makePlan(q, r.journal, retired, r.issued, kRing, hung);
            for (uint32_t f = retired + 1u; f <= r.issued; ++f) {
                const Job *j = r.journal.find(f);
                bool body = false;  // an entry that only holds the fence of dropped ones has none
                for (uint32_t w = 0u; w < j->words; ++w) {
                    body = body || (r.words[(j->start + w) % kRing] & 0xff000000u) == kBody;
                }
                if (body && f != q.guiltyFence && (!hung || q.guiltySpace == kKernelSpace || j->space != q.guiltySpace)) {
                    want.push_back(f);
                }
            }
            Fences ran;
            uint32_t end = 0u;
            const Plan p = r.restart(retired, ran, end, 0u, hung);
            CHECK(p.complete && ran == want && end == r.issued);
            retired = p.firstFence();
            if (retired == r.issued) r.submit(0u);
        }
    }
}

void testInject() {
    CHECK(injectHere(kInjectApp, false) && !injectHere(kInjectApp, true));
    CHECK(injectHere(kInjectServer, true) && !injectHere(kInjectServer, false));
    CHECK(!injectHere(0u, false) && !injectHere(0u, true));
}

}  // namespace

void testSlices() {
    volatile uint32_t on = 1u;
    int offs = 0;
    const auto off = [&] { ++offs; };
    CHECK(!sliceOff(true, on, off) && on == 1u && offs == 0);  // a restart leaves an active slice alone
    CHECK(sliceOff(false, on, off) && on == 0u && offs == 1);
    CHECK(!sliceOff(false, on, off) && offs == 1);
}

void testScmBusy() {
    ScmBusy b{};
    CHECK(!b.again(0u) && !b.again(1u) && !b.again(static_cast<uint64_t>(-1)) && b.used == 0u);
    CHECK(b.again(0xfffffff4u));  // a 32-bit answer
    for (uint32_t i = 1u; i < kScmBusyTries; ++i) CHECK(b.again(static_cast<uint64_t>(-12LL)));
    CHECK(!b.again(static_cast<uint64_t>(-12LL)));  // a secure world that stays busy ends the call
    CHECK(kScmBusyTries * kScmBusyWaitMs >= 600u);  // Linux qcom_scm waits 20 times 30 ms
}

void testPowerCycle() {
    uint32_t used = 0u;
    int ons = 0, offs = 0;
    std::vector<uint32_t> waits;
    const auto wait = [&](uint32_t ms) { waits.push_back(ms); };
    CHECK(powerCycle(used, [&] { ++ons; return true; }, [&] { ++offs; return true; }, wait));
    CHECK(used == 1u && ons == 1 && offs == 0 && waits.empty());
    ons = 0;
    CHECK(powerCycle(used, [&] { return ++ons == 3; }, [&] { ++offs; return true; }, wait));
    CHECK(used == 3u && ons == 3 && offs == 2 && (waits == std::vector<uint32_t>{20u, 500u}));
    ons = offs = 0;
    CHECK(!powerCycle(used, [&] { ++ons; return false; }, [&] { ++offs; return true; }, wait));
    CHECK(used == kPowerTries && ons == 3 && offs == 2);
    // Not seen off: no further try, and no wait before giving up.
    ons = 0;
    waits.clear();
    CHECK(!powerCycle(used, [&] { ++ons; return false; }, [] { return false; }, wait));
    CHECK(used == 1u && ons == 1 && waits.empty());
}

static void testGiveUp() {
    // Off, the default: a hang is only reported, whatever the count says.
    CHECK(onHang(false, true) == OnHang::report && onHang(false, false) == OnHang::report);
    RestartLimit limit = {};
    for (uint32_t i = 0u; i < kMaxRestarts; ++i) {
        CHECK(onHang(true, limit.allow(1000u * i)) == OnHang::restart);
        limit.note(1000u * i);
    }
    CHECK(onHang(true, limit.allow(5000u)) == OnHang::giveUp);
    CHECK(onHang(true, limit.allow(kWindowMs)) == OnHang::restart);

    CHECK(!mayRestartTablet(0u, false) && !mayRestartTablet(kMinUpMs - 1u, false) && mayRestartTablet(kMinUpMs, false));
    CHECK(!mayRestartTablet(kMinUpMs, true));
    CHECK(forceCounts(kInjectLost, true) && !forceCounts(kInjectLost, false) && forceCounts(kInjectRestart, false) && !forceCounts(0u, true));

    uint32_t slept = 0u, waiting = 3u;
    const auto sleep = [&](uint32_t ms) { slept += ms; if (waiting != 0u) --waiting; };
    CHECK(allLeft([&] { return waiting; }, sleep) && slept == 3u * kLeaveStepMs);
    slept = 0u;
    CHECK(allLeft([] { return 0u; }, sleep) && slept == 0u);
    CHECK(!allLeft([] { return 1u; }, sleep) && slept == kLeaveMs);   // one that never leaves does not hold up the restart
    CHECK(kInjectLost < kInjectCount && !injectHere(kInjectLost, true) && !injectHere(kInjectLost, false));
}

static void testPowerDown() {
    PowerDown p = {};
    CHECK(!p.wanted());
    p.ask();
    CHECK(p.wanted() && !(p.seen() & kPowerIsOff));
    p.off();
    CHECK((p.seen() & kPowerIsOff) && !p.mayWake() && (p.seen() & kPowerIsOff));
    p.back();
    p.ask();                                                    // the next sleep, before the thread looked
    CHECK(!p.mayWake() && (p.seen() & kPowerIsOff));            // it is off for that one
    p.back();
    CHECK(p.mayWake() && p.seen() == 0u);
    p.ask();
    p.refuse();
    CHECK(!p.wanted() && !(p.seen() & kPowerIsOff));            // one answer to one question
    p.ask();
    CHECK(p.wanted());                                          // and a new one may be asked
    p.back();
    CHECK(!p.wanted());                                         // given up before the thread looked
    p.ask();
    p.back();                                                   // given up while it was going off
    p.off();
    CHECK(p.mayWake() && p.seen() == 0u);

    // Two threads: while a sleep has a GPU that is off, it never gets power.
    PowerDown q = {};
    uint32_t powered = 1u, stop = 0u, naps = 0u;
    std::thread gpu([&] {
        while (__atomic_load_n(&stop, __ATOMIC_SEQ_CST) == 0u) {
            if (!q.wanted()) { std::this_thread::yield(); continue; }
            __atomic_store_n(&powered, 0u, __ATOMIC_SEQ_CST);
            q.off();
            while (!q.mayWake()) std::this_thread::yield();
            __atomic_store_n(&powered, 1u, __ATOMIC_SEQ_CST);
        }
    });
    for (uint32_t i = 0u; i < 20000u; ++i) {
        q.ask();
        const uint32_t patience = i % 7u == 0u ? 1u : 1000000u;     // some give up at once
        for (uint32_t t = 0u; t < patience && !(q.seen() & kPowerIsOff); ++t) std::this_thread::yield();
        if (q.seen() & kPowerIsOff) {
            ++naps;
            for (uint32_t k = 0u; k < 20u; ++k) CHECK(__atomic_load_n(&powered, __ATOMIC_SEQ_CST) == 0u);
        }
        q.back();
    }
    __atomic_store_n(&stop, 1u, __ATOMIC_SEQ_CST);
    gpu.join();
    CHECK(naps > 10000u && q.wanted() == false);
}

int main() {
    testGiveUp();
    testStall();
    testLimit();
    testHealth();
    testGuiltyAppIsDropped();
    testDriverEntryHangs();
    testDroppedEntryIsNotBlamed();
    testTailFence();
    testOnlyGuilty();
    testIdleRestart();
    testUnknownEntryReplaysNothing();
    testSlowRingIsNotAHang();
    testNoRoom();
    testOverwrittenEntries();
    testWrap();
    testRandom();
    testInject();
    testSlices();
    testScmBusy();
    testPowerCycle();
    testPowerDown();
    std::puts("gpu_recovery_host_test: OK");
    return 0;
}
