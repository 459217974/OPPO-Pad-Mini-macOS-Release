// SPDX-License-Identifier: BSD-2-Clause-Patent
// Drive the production monitor, lookup and command workers with a virtual clock.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using wait_result_t = int;
using JobFn = void (*)(void *, int);
using thread_t = void *;
using proc_t = int;
using IOReturn = int;
using natural_t = unsigned;
using vm_size_t = std::size_t;
constexpr int kIOReturnSuccess = 0, KERN_SUCCESS = 0;
constexpr int kIOMessageSystemWillRestart = 1, kIOMessageSystemWillPowerOff = 2;
struct IOService { static bool getPMRootDomain() { return true; } };
template<class... T> bool registerPrioritySleepWakeInterest(T...) { return true; }
struct IOLock { bool held = false; };
static IOLock lock;
static bool missingLock;
static IOLock *IOLockAlloc() { return missingLock ? nullptr : &lock; }
static void IOLockLock(IOLock *l);
static void IOLockUnlock(IOLock *l) { assert(l && l->held); l->held = false; }
static void *IOMallocData(size_t n) {
    static thread_local int slots[1024];
    assert(n <= sizeof(slots));
    return slots;
}
static void IOFreeData(void *, size_t) {}
static void thread_deallocate(thread_t) {}
static thread_t current_thread() { return nullptr; }
static void thread_terminate(thread_t) {}

struct EndOfTrace {};
struct Job;
thread_local Job *active = nullptr;
static unsigned nowMs = 0;
static unsigned timeoutArg = 120;
static unsigned arArg = 0;
static unsigned spawnFailures, spawnAttempts;
static uint32_t inMemoryCell;
static unsigned failedWrites = 0;
static std::vector<unsigned> writeTimes, resetTimes;
static std::vector<std::unique_ptr<Job>> jobs;
static unsigned walks;
static int (*command)(const char *) = nullptr;

// Only the worker selected by run() can execute. Handoffs order all accesses to
// the virtual clock and kernel substitutes. No scheduling point can hold the driver lock.
struct Job {
    std::mutex mutex;
    std::condition_variable handoff;
    bool running = false;
    const char *where = "start";
    bool finish = false, done = false;
    unsigned delay = 0, due = 0, calls = 0;
    bool holdName = false, holdStore = false, holdRead = false;
    int pid = 101;
    std::thread host;
    Job(JobFn fn, void *arg): host([this,fn,arg]{
        active = this;
        try { awaitTurn(); fn(arg, 0); } catch (const EndOfTrace &) {}
        done = true;
        where = "exit";
        yieldTurn();
    }) {}
    void awaitTurn() {
        std::unique_lock<std::mutex> guard(mutex);
        handoff.wait(guard, [&]{ return running; });
        if (finish) throw EndOfTrace{};
    }
    void yieldTurn() {
        std::lock_guard<std::mutex> guard(mutex);
        running = false;
        handoff.notify_one();
    }
    void suspend(const char *site, unsigned ms = 0) {
        assert(!lock.held);
        where = site;
        delay = ms;
        due = nowMs + ms;
        yieldTurn();
        awaitTurn();
    }
    void run(unsigned t) {
        assert(!done && !lock.held && t >= nowMs && t >= due);
        nowMs = t;
        std::unique_lock<std::mutex> guard(mutex);
        running = true;
        handoff.notify_one();
        handoff.wait(guard, [&]{ return !running; });
        assert(!lock.held);
    }
    ~Job() {
        if (!done) {
            std::lock_guard<std::mutex> guard(mutex);
            finish = running = true;
            handoff.notify_one();
        }
        host.join();
    }
};
static void IOLockLock(IOLock *l) {
    assert(l && !l->held);
    if (active && (active->holdStore || active->holdRead)) active->suspend("before_lock");
    l->held = true;
}
static int kernel_thread_start(JobFn fn, void *arg, thread_t *handle) {
    assert(!lock.held);
    ++spawnAttempts;
    if (spawnFailures) { --spawnFailures; return -1; }
    jobs.emplace_back(std::make_unique<Job>(fn, arg));
    *handle = jobs.back().get();
    return KERN_SUCCESS;
}
static void IOSleep(unsigned ms) { active->suspend("sleep", ms); }
static uint64_t mach_absolute_time() { return uint64_t(nowMs) * 1000000; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static int PE_parse_boot_argn(const char *name, uint32_t *value, size_t) {
    *value = !std::strcmp(name,"boot-guard-timeout") ? timeoutArg : arArg;
    return 1;
}
// A competing worker can run before locking or at an unprotected PID access.
static const void *pidAddress;
template<class T, class U>
void tracedStore(T *slot, U value, int order) {
    if (!lock.held && active && active->holdStore && static_cast<const volatile void *>(slot) == pidAddress)
        active->suspend("pre_store");
    __atomic_store_n(slot, value, order);
}
template<class T>
auto tracedLoad(T *slot, int order) {
    if (!lock.held && active && active->holdRead && static_cast<const volatile void *>(slot) == pidAddress)
        active->suspend("pre_read");
    return __atomic_load_n(slot, order);
}
#ifndef __printflike
#define __printflike(a,b) __attribute__((format(printf,a,b)))
#endif
#define __atomic_store_n(p,v,o) tracedStore((p),(v),(o))
#define __atomic_load_n(p,o) tracedLoad((p),(o))
#define OPD2515_BOOT_GUARD_HOST_TEST
#include "../board/opd2515/package/Opd2515BootGuard.cpp"
#undef OPD2515_BOOT_GUARD_HOST_TEST
#undef __atomic_load_n
#undef __atomic_store_n
extern "C" {
void sm8845_usbcon_printf(const char *, ...) { assert(!lock.held); }
void sm8845_usbcon_register_cmd(int (*fn)(const char *)) { command = fn; }
void sm8845_usbcon_register_leaving(void (*)(void)) {}
void sm8845_usbcon_psci_reset() { assert(!lock.held); resetTimes.push_back(nowMs); }
int opd2515_sdam71_read_u32(uint8_t, uint32_t *value, uint8_t *sz, uint8_t *ok) {
    assert(!lock.held);
    *value = inMemoryCell; *sz = 4; *ok = 1; return 0;
}
int opd2515_sdam71_write_u32_bg(uint32_t value, uint32_t *readback) {
    assert(!lock.held);
    writeTimes.push_back(nowMs);
    if (writeTimes.size() <= failedWrites) return -1;
    *readback = inMemoryCell = value;
    return 0;
}
int proc_iterate(unsigned flags, opd_bg_proc_iter_fn visit, void *ctx, opd_bg_proc_iter_fn, void *) {
    assert(!lock.held && flags == 5u);
    ++walks;
    return visit(active->pid, ctx);
}
int proc_pid(proc_t p) { return p; }
void proc_name(int pid, char *out, int len) {
    assert(!lock.held);
    ++active->calls;
    if (active->holdName) active->suspend("proc_name");
    std::snprintf(out, len, "%s", pid > 1 ? "WindowServer" : "other");
}
}

// Pending next-slot record from the documented bytes 47 1a 00 f8.
static constexpr uint32_t pending = 0xf8001a47u;
static void fresh(bool armed) {
    jobs.clear();
    gBg = {};
    pidAddress = &gBg.wsPid;
    nowMs = walks = spawnAttempts = spawnFailures = arArg = 0; timeoutArg = 120;
    missingLock = false; failedWrites = 0; writeTimes.clear(); resetTimes.clear();
    inMemoryCell = armed ? pending : 0;
}
static Job &start() {
    opd2515_boot_guard_init();
    assert(jobs.size() == 1 && command);
    Job &m = *jobs[0];
    m.run(0);
    assert(m.delay == 8000);
    return m;
}
static unsigned firstEvent(const std::vector<unsigned>& events) { return events.empty() ? 0 : events.front(); }
static void driveTo(Job &m, unsigned until) {
    for (unsigned i = 0; !m.done && m.delay && m.due <= until; ++i) {
        assert(i < 400);
        m.run(m.due);
    }
    nowMs = until;
}
// One long lookup must leave both status and timekeeping available.
static void blocked(bool armed, unsigned timeout, unsigned hil, unsigned reset) {
    fresh(armed);
    timeoutArg = timeout; arArg = hil;
    Job &m = start(); m.run(8000);
    Job &w = *jobs.at(1);
    w.holdName = true; w.run(8000);
    for (int i = 0; i < 2; ++i) {
        assert(command("bootguard status") == 1);
        jobs.back()->run(8000);
        assert(jobs.back()->done && !gBg.busy && walks == 1);
    }
    driveTo(m,620000);
    assert(firstEvent(resetTimes) == reset && writeTimes.empty());
    assert(!std::strcmp(w.where, "proc_name"));
    if (reset || !armed) assert(m.done);
    else assert(!m.done);
}

// Exercise boot-time HIL independently, including a deadline beyond passive exit.
enum class Fault { NoLock, NoWorker, Retry };
static void unavailable(Fault fault, bool hil) {
    fresh(!hil);
    arArg = hil ? 130u : 0u;
    missingLock = fault == Fault::NoLock;
    Job &m = start();
    spawnAttempts = 0;
    m.holdName = true;
    if (fault == Fault::NoWorker) spawnFailures = 1000;
    if (fault == Fault::Retry) spawnFailures = 2;
    driveTo(m,12000);
    if (fault == Fault::Retry) {
        assert(spawnAttempts == 3 && jobs.size() == 2);
        Job &w = *jobs[1];
        w.pid = 0;
        w.run(12000);
        assert(w.calls == 1 && gBg.looks == 1);
    }
    driveTo(m,132000);
    assert(m.done && firstEvent(resetTimes) == (hil ? 130150u : 120150u));
    assert(resetTimes.size() == 1 && writeTimes.empty());
    if (fault != Fault::Retry) assert(jobs.size() == 1 && walks == 0);
    if (fault == Fault::NoLock) assert(spawnAttempts == 0);
    if (fault == Fault::NoWorker) assert(spawnAttempts == (hil ? 62u : 57u));
    if (fault == Fault::Retry) assert(spawnAttempts == 3);
}

static void rounds(bool preStore, bool late) {
    fresh(false);
    auto &first = start();
    first.run(8000);
    Job &old = *jobs[1];
    old.holdName = true;
    old.holdStore = preStore;
    old.run(8000);
    assert(!std::strcmp(old.where, "proc_name"));
    // The old lookup returns around the passive monitor's final turn.
    driveTo(first,89999);
    if (preStore) old.run(89999);
    assert(!old.delay);
    old.holdName = old.holdStore = false;
    if (!late) old.run(89999);
    first.run(90000);
    assert(first.done && !gBg.monitorRunning);
    assert(command("bootguard autoreset 60") == 1);
    jobs[2]->run(90000);
    Job &second = *jobs[3];
    second.run(90000);
    Job &current = *jobs[4];
    current.pid = 202;
    current.run(90000);
    assert(gBg.wsPid == 202);
    unsigned count = gBg.looks;
    if (late) old.run(90001);
    const int pid = gBg.wsPid;
    unsigned delta = gBg.looks - count;
    if (!old.done) old.run(old.due);
    assert(writeTimes.empty() && resetTimes.empty());
    assert(pid == 202 && delta == 0 && old.calls == 1 && old.done);
}

// Round one ends after two replies. Only the three fresh replies in round two
// can establish a stable desktop, regardless of the old PIDs.
static void consecutiveReplies(int oldPid) {
    fresh(false);
    Job &first = start(); first.run(8000);
    Job &old = *jobs[1]; old.pid = oldPid;
    driveTo(first,86000);
    old.run(86000); first.run(88000);
    old.run(88000); first.run(90000);
    assert(first.done && !gBg.wdog.confirmed);
    assert(command("bootguard autoreset 60") == 1);
    jobs[2]->run(90000);
    Job &next = *jobs[3]; next.run(90000);
    for (unsigned i = 0; i < 3; ++i) {
        jobs[4]->run(90000 + 2000 * i);
        next.run(92000 + 2000 * i);
        assert(gBg.wdog.wsStableCnt == i + 1);
        assert(gBg.wdog.confirmed == (i == 2));
    }
    assert(writeTimes.empty() && resetTimes.empty());
}

// One negative and two positives, with publication on either side of the snapshot.
static void splitRead(bool interrupt) {
    fresh(true);
    auto &m = start();
    m.run(8000);
    Job &w = *jobs[1];
    w.pid = 0; w.run(8000);
    m.holdRead = true;
    m.run(10000);
    assert(!m.delay);
    m.holdRead = false;
    w.pid = 202;
    if (interrupt) w.run(10000);
    m.run(10000);
    if (!interrupt) w.run(10000);
    m.run(12000);
    w.run(12000);
    m.run(14000);
    assert(w.calls == 3 && gBg.looks == 3 && writeTimes.empty());
    assert(gBg.wdog.wsStableCnt == 2 && !gBg.wdog.healthy && !bgConfirmOnReset(gBg.wdog));
}
static void afterDesktop() {
    fresh(true);
    auto &m = start(); m.run(8000);
    Job &w = *jobs[1];
    for (unsigned t = 8000; t <= 12000; t += 2000) { w.run(t); m.run(t + 2000); }
    assert(gBg.wdog.healthy && bgConfirmOnReset(gBg.wdog));
    w.holdName = true; w.run(14000);
    driveTo(m,22000); assert(bgConfirmOnReset(gBg.wdog));
    driveTo(m,24000); assert(!bgConfirmOnReset(gBg.wdog) && bgConfirmOnLeaving(gBg.wdog));
    driveTo(m,74200);
    assert(firstEvent(resetTimes) == 74150 && writeTimes.empty());
}

// Two failed thread starts, then regular positive replies through confirmation.
static void recoveredLookup() {
    fresh(true);
    Job &m = start();
    spawnAttempts = 0;
    spawnFailures = 2;
    driveTo(m,12000);
    assert(spawnAttempts == 3 && jobs.size() == 2);
    for (unsigned t = 12000; t < 180000; t += 2000) {
        jobs[1]->run(t);
        m.run(t + 2000);
    }
    assert(m.done && gBg.wdog.confirmed && spawnAttempts == 3);
    assert(writeTimes == std::vector<unsigned>({180000}) && resetTimes.empty());
}

// Fresh negative replies use the configured timeout without the silence grace.
static void shortLimit() {
    fresh(true);
    timeoutArg = 30;
    Job &m = start(); m.run(8000);
    Job &w = *jobs[1]; w.pid = 0;
    for (unsigned t = 8000; t < 30000; t += 2000) {
        w.run(t);
        m.run(t + 2000);
    }
    driveTo(m,30150);
    assert(m.done && resetTimes == std::vector<unsigned>({30150}) && writeTimes.empty());
}

static void retry() {
    fresh(true);
    failedWrites = 4;
    auto &m = start(); m.run(8000);
    for (unsigned t = 8000; !m.done && t <= 190000; t += 2000) {
        if (jobs.size() == 2 && !jobs[1]->done) jobs[1]->run(t);
        m.run(t + 2000);
    }
    assert(m.done && gBg.wdog.confirmed && resetTimes.empty());
    assert(writeTimes == std::vector<unsigned>({180000,182000,184000,186000,188000}));
    fresh(true);
    failedWrites = 3;
    Job ctl([](void *,int){ assert(opd2515_boot_guard_ctl(1) != 0); }, nullptr);
    ctl.run(0); driveTo(ctl,100);
    assert(ctl.done && !gBg.wdog.confirmed);
    assert(writeTimes == std::vector<unsigned>({0,10,20}));
}
// The monitor may miss the negative reply between two positive streaks.
static void skippedReply(bool gap, bool delayed) {
    fresh(true);
    timeoutArg = 600;
    Job &m = start(); m.run(8000);
    Job &w = *jobs[1];
    driveTo(m,172000);
    w.run(172000); m.run(174000);
    w.run(174000); m.run(176000);
    assert(gBg.looks == 2 && gBg.wdog.wsStableCnt == 2);
    w.pid = gap ? 0 : 202;
    w.run(176000);
    if (!delayed) m.run(178000);
    w.pid = 202;
    w.run(178000); m.run(180000);
    assert(gBg.looks == 4 && resetTimes.empty());
    if (gap) {
        assert(!gBg.wdog.healthy && gBg.wdog.wsStableCnt == 1);
        assert(writeTimes.empty() && inMemoryCell == pending);
        w.run(180000); m.run(182000);
        assert(!gBg.wdog.healthy && writeTimes.empty());
        w.run(182000); m.run(184000);
    }
    assert(m.done && gBg.wdog.confirmed);
    assert(writeTimes == std::vector<unsigned>({gap ? 184000u : 180000u}));
}

// A direct switch requires current evidence. An ordered shutdown uses the
// historical healthy bit even when WindowServer has already exited.
static void restartAfterLogout(bool consumed, bool ordered) {
    fresh(true);
    Job &m = start(); m.run(8000);
    Job &w = *jobs[1];
    for (unsigned t = 8000; t <= 12000; t += 2000) { w.run(t); m.run(t + 2000); }
    assert(bgConfirmOnReset(gBg.wdog));
    w.pid = 0;
    w.run(14000);
    if (consumed) m.run(16000);
    if (ordered) {
        bgLeaving(nullptr,nullptr,kIOMessageSystemWillRestart,nullptr,nullptr,0);
        assert(writeTimes == std::vector<unsigned>({consumed ? 16000u : 14000u}));
        return;
    }
    bgSwitching();
    assert(writeTimes.empty() && inMemoryCell == pending && gBg.wdog.healthy);
    w.pid = 202;
    for (unsigned t = 16000; t <= 20000; t += 2000) {
        w.run(t);
        bgSwitching();
        assert(writeTimes.empty() && inMemoryCell == pending);
        m.run(t + 2000);
        bgSwitching();
        if (t < 20000) assert(writeTimes.empty() && inMemoryCell == pending);
    }
    assert(writeTimes == std::vector<unsigned>({22000}) && gBg.wdog.confirmed);
}

static void hilAfterReply(bool gap) {
    fresh(true);
    arArg = 60;
    Job &m = start(); m.run(8000);
    Job &w = *jobs[1];
    for (unsigned t = 8000; t <= 54000; t += 2000) { w.run(t); m.run(t + 2000); }
    w.pid = gap ? 0 : 202;
    w.run(56000);
    w.pid = 202;
    w.run(58000);
    m.run(60000);
    driveTo(m,60150);
    assert(m.done && resetTimes == std::vector<unsigned>({60150}));
    assert((inMemoryCell == pending) == gap && writeTimes.size() == (gap ? 0u : 1u));
}

static void runCommand(const char *line) {
    assert(command(line) == 1);
    Job &c = *jobs.back();
    c.run(nowMs);
    assert(c.done && !gBg.busy);
}

// Two retired monitors can have lookups stuck in proc_name. The third must
// keep the HIL deadline and retry when a slot becomes available.
static void saturatedLookups(bool release) {
    fresh(false);
    Job &first = start(); first.run(8000);
    Job &a = *jobs.back(); a.holdName = true; a.run(8000);
    driveTo(first,90000);
    assert(first.done && !a.done);
    runCommand("bootguard autoreset 60");
    Job &second = *jobs.back(); second.run(90000);
    Job &b = *jobs.back(); b.pid = 0; b.holdName = true; b.run(90000);
    runCommand("bootguard autoreset off");
    second.run(92000);
    assert(second.done && !b.done);
    runCommand("bootguard autoreset 60");
    Job &third = *jobs.back();
    unsigned attempts = spawnAttempts;
    third.run(92000); third.run(94000);
    assert(spawnAttempts == attempts && walks == 2 && gBg.looks == 0);
    if (release) {
        a.holdName = false; a.run(94000);
        assert(a.done && gBg.looks == 0 && gBg.wsPid == 0);
        spawnFailures = 1;
        third.run(96000);
        assert(spawnAttempts == attempts + 1 && jobs.back().get() == &third);
        third.run(98000);
        assert(spawnAttempts == attempts + 2 && jobs.back().get() != &third);
        Job &current = *jobs.back(); current.pid = 202;
        current.run(98000); third.run(100000);
        b.holdName = false; b.run(100000);
        assert(b.done && gBg.wsPid == 202 && gBg.looks == 1 && gBg.wdog.wsStableCnt == 1);
        current.run(100000); third.run(102000);
        current.run(102000); third.run(104000);
        assert(gBg.wdog.confirmed && gBg.looks == 3);
        current.run(104000);
        assert(current.done);
    }
    driveTo(third,152150);
    if (!release) assert(spawnAttempts == attempts && walks == 2);
    assert(third.done && resetTimes == std::vector<unsigned>({152150}) && writeTimes.empty());
}

int main() {
    for (bool gap : {false, true}) {
        skippedReply(gap,false);
        skippedReply(gap,true);
        hilAfterReply(gap);
    }
    for (bool consumed : {false, true}) {
        restartAfterLogout(consumed,false);
        restartAfterLogout(consumed,true);
    }
    saturatedLookups(false);
    saturatedLookups(true);
    blocked(true,120,0,120150);
    blocked(true,600,0,600150);
    blocked(true,30,0,66150); // 30 unanswered polls from 8s through 66s, then a 150ms wait.
    blocked(true,0,0,0);
    blocked(false,120,0,0);
    blocked(false,120,60,60150);
    for (auto fault : {Fault::NoLock, Fault::NoWorker, Fault::Retry}) {
        unavailable(fault,false);
        unavailable(fault,true);
    }
    rounds(false,false); rounds(false,true);
    rounds(true,false); rounds(true,true);
    consecutiveReplies(0); consecutiveReplies(101);
    splitRead(false); splitRead(true);
    afterDesktop();
    recoveredLookup();
    shortLimit();
    retry();
    jobs.clear();
    std::puts("PASS: boot_guard_driver_host_test (blocked lookup, HIL, lock and spawn failures, retry, rounds, snapshots, logout, lookup limits, confirmation)");
    return 0;
}
