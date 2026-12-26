// SPDX-License-Identifier: BSD-2-Clause-Patent
// Decisions of the GPU hang recovery that need no hardware: when the ring counts as hung, how often a restart may be
// tried, which submissions are given to the ring again after a restart, and what happens to the one that hung.
// Shared by Opd2515GpuProbe.cpp and tests/gpu_recovery_host_test.cpp.
#pragma once

#include <stdint.h>

namespace opd2515_gpu_recovery {

constexpr uint32_t kKernelSpace   = 0xffffffffu;  // a ring entry of the driver itself, not of an application
constexpr uint64_t kStallMs       = 10000ULL;     // no retired fence for this long is a hang
constexpr uint32_t kMaxRestarts   = 3u;           // restarts tried within kWindowMs; a further hang ends in giveUp
constexpr uint64_t kWindowMs      = 600000ULL;
constexpr uint32_t kSpaceMaxHangs = 2u;           // an application that hung the GPU this often may not submit any more

// The ring runs in order, so the ring hangs when the retired fence stays the same while a newer one is outstanding.
// The time counts from the first look that finds an entry outstanding behind this fence. The entry was submitted before
// that look, so it always had at least kStallMs.
struct StallWatch {
    uint32_t fence;      // retired at the last look
    bool     waiting;    // an entry was outstanding at the last look
    bool     moved;      // the last look found the ring idle or a newer retired fence
    bool     first;      // the last look is the first one that found this hang
    uint64_t sinceMs;
    uint64_t forMs;

    void note(uint64_t nowMs, uint32_t issued, uint32_t retired) {
        const bool before = stalled();
        moved = issued == retired || retired != fence;
        if (moved || !waiting) sinceMs = nowMs;
        fence   = retired;
        waiting = issued != retired;
        forMs   = nowMs - sinceMs;
        first   = stalled() && !before;
    }
    bool stalled() const { return waiting && forMs >= kStallMs; }
    bool justStalled() const { return first; }
};

struct RestartLimit {
    uint64_t at[kMaxRestarts];
    uint32_t used;

    bool allow(uint64_t nowMs) const { return used < kMaxRestarts || nowMs - at[0] >= kWindowMs; }
    void note(uint64_t nowMs) {
        if (used == kMaxRestarts) {
            for (uint32_t i = 1u; i < kMaxRestarts; ++i) at[i - 1u] = at[i];
            --used;
        }
        at[used++] = nowMs;
    }
    void reset() { used = 0u; }
};

// What the watchdog does about a hang. Without the recovery it only reports. Once the restarts are used up, the GPU is
// switched off and stays off, and the tablet restarts.
enum class OnHang : uint8_t { report, restart, giveUp };
inline OnHang onHang(bool on, bool allowed) { return !on ? OnHang::report : allowed ? OnHang::restart : OnHang::giveUp; }

// When the tablet may restart because the GPU is lost. Not in the first minutes after a boot: a GPU that fails at every start
// would keep the tablet restarting, with no time to turn the recovery off over the network. Not during a system sleep: the
// restart needs the power management that is busy with it.
constexpr uint64_t kMinUpMs = 300000ULL;
inline bool mayRestartTablet(uint64_t upMs, bool asleep) { return upMs >= kMinUpMs && !asleep; }

// Without the GPU there is no picture and nobody can save or shut down by hand. An orderly restart ends the applications and
// writes the files, as "Restart" does. First every thread that waits for a fence has to leave the driver: a process with
// such a thread cannot end. `waiting()` counts them, `wait(ms)` sleeps. Returns whether all left in time.
constexpr uint32_t kLeaveMs = 5000u, kLeaveStepMs = 20u;
template <class Waiting, class Wait>
bool allLeft(Waiting waiting, Wait wait) {
    for (uint32_t ms = 0u; ms < kLeaveMs; ms += kLeaveStepMs) {
        if (waiting() == 0u) return true;
        wait(kLeaveStepMs);
    }
    return waiting() == 0u;
}

// Kept in each GPU address space. The window server is exempt from the ban and from the fault count: a driver that sees
// its own fault count change may give up its device, and without the window server there is no picture at all.
struct SpaceHealth {
    uint32_t hangs;
    uint32_t faults;     // reported to the application's driver by GetStatus
    bool     exempt;
    bool     banned;

    void hung() {
        ++hangs;
        if (exempt) return;
        ++faults;
        if (hangs >= kSpaceMaxHangs) banned = true;
    }
};

// One entry of the ring: where its words are and which address space it needs.
struct Job {
    uint32_t fence;
    uint32_t space;
    uint16_t start;
    uint16_t words;
    bool     switches;   // its words begin with a switch to `space`
    bool     valid;
};

constexpr uint32_t kJobs = 512u;  // more than fit into the ring: the smallest entry has 25 of its 8192 words

struct Journal {
    Job *jobs;  // kJobs of them

    void note(uint32_t fence, uint32_t space, uint32_t start, uint32_t end, uint32_t ringWords, bool switches) {
        if (!jobs) return;
        Job &j = jobs[fence % kJobs];
        j.fence    = fence;
        j.space    = space;
        j.start    = static_cast<uint16_t>(start);
        j.words    = static_cast<uint16_t>((end + ringWords - start) % ringWords);
        j.switches = switches;
        j.valid    = true;
    }
    const Job *find(uint32_t fence) const {
        const Job *j = jobs ? &jobs[fence % kJobs] : nullptr;
        return (j && j->valid && j->fence == fence) ? j : nullptr;
    }
};

struct Plan {
    uint32_t retired, issued;
    uint32_t guiltyFence;   // the entry that hung; `retired` when none did
    uint32_t guiltySpace;   // kKernelSpace: no application is to blame
    bool     complete;      // the words of every entry to replay are known and still in the ring; otherwise none is
    uint32_t replayed, dropped;

    bool hang() const { return guiltyFence != retired; }
    // The fence the restarted ring writes first. It ends the entry that hung. `retired` is read with the GPU off, so this
    // never moves the fence backwards.
    uint32_t firstFence() const { return guiltyFence; }
};

// What the application that hung the GPU still has in the ring is dropped with the entry that hung: it was built on
// results that do not exist. Entries of the driver itself are independent of each other. An entry without words is one
// that an earlier restart dropped.
inline bool dropped(const Plan &p, const Job &j) {
    if (j.words == 0u) return true;
    if (!p.hang()) return false;
    return j.fence == p.guiltyFence || (p.guiltySpace != kKernelSpace && j.space == p.guiltySpace);
}

constexpr uint32_t kReplayExtra = 32u;  // words a replay may add: one switch and one fence write

// `hang` false: the ring was stopped although it still made progress, so everything outstanding runs again and nobody is
// to blame.
//
// Room in the ring is counted from the CP's read pointer, and the CP fetches ahead of the entry it runs. New entries can
// therefore lie over the words of the oldest outstanding ones, which are then lost.
inline void makePlan(Plan &p, const Journal &journal, uint32_t retired, uint32_t issued, uint32_t ringWords, bool hang) {
    p = Plan{retired, issued, retired, kKernelSpace, true, 0u, 0u};
    const uint32_t count = issued - retired;
    if (count == 0u) return;
    uint32_t words = 0u, all = 0u, before = 0u;
    if (count > kJobs) p.complete = false;
    for (uint32_t i = 1u; p.complete && i <= count; ++i) {
        const Job *j = journal.find(retired + i);
        if (j) all += j->words;
    }
    const uint32_t lost = all > ringWords ? all - ringWords : 0u;  // of the oldest words
    for (uint32_t i = 1u; p.complete && i <= count; ++i) {
        const Job *j = journal.find(retired + i);
        if (!j) {
            p.complete = false;
            break;
        }
        if (hang && j->words != 0u && !p.hang()) {
            p.guiltyFence = j->fence;
            p.guiltySpace = j->space;
        } else if (!dropped(p, *j)) {
            if (before < lost) p.complete = false;
            ++p.replayed;
            words += j->words;
        }
        before += j->words;
    }
    if (hang && !p.hang()) p.guiltyFence = p.complete ? issued : retired + 1u;
    if (!p.complete || words + kReplayExtra >= ringWords) p.replayed = 0u;
    p.dropped = count - p.replayed;
}

// Gives the ring what the plan keeps, in the order it was submitted. `saved` is a copy of the ring from before the
// restart. `push(word)` appends to the ring, `switchTo(space)` appends a switch to an application's address space,
// `endFence(fence)` appends a write of the fence, which ends dropped entries behind the last replayed one, and `at()` is
// the place of the next word. The journal gets the new places, so that a second hang finds them.
// Returns the address space the ring is in afterwards; the restart leaves it in the driver's own.
//
// An entry without a switch of its own follows one of the same address space, so at most the first replayed entry needs a
// switch in front.
template <class Push, class SwitchTo, class EndFence, class At>
uint32_t replay(const Plan &p, Journal &journal, const volatile uint32_t *saved, uint32_t ringWords,
                Push push, SwitchTo switchTo, EndFence endFence, At at) {
    uint32_t space = kKernelSpace;
    uint32_t last = p.firstFence();
    const uint32_t count = p.issued - p.retired;
    for (uint32_t i = 1u; i <= count && count <= kJobs; ++i) {
        const Job *found = journal.find(p.retired + i);
        const Job job = found ? *found : Job{};
        const uint32_t fence = p.retired + i, start = at();
        if (p.replayed == 0u || !found || dropped(p, job)) {
            journal.note(fence, kKernelSpace, start, start, ringWords, true);
            continue;
        }
        const bool prefix = job.space != space && !job.switches;
        if (prefix) switchTo(job.space);
        for (uint32_t w = 0u; w < job.words; ++w) push(saved[(job.start + w) % ringWords]);
        space = job.space;
        last = fence;
        journal.note(fence, space, start, at(), ringWords, job.switches || prefix);
    }
    if (last != p.issued) {
        const uint32_t start = at();
        endFence(p.issued);
        journal.note(p.issued, space, start, at(), ringWords, false);
    }
    return space;
}

// A restart leaves the GPU's cache slices active: once they are switched off with the system running, the audio processor
// hangs for good about a second later. The activation finds them active and leaves them as they are.
// `off()` deactivates one slice. Returns whether it ran.
template <class Off>
bool sliceOff(bool restart, volatile uint32_t &on, Off off) {
    if (restart || __atomic_exchange_n(&on, 0u, __ATOMIC_ACQ_REL) == 0u) return false;
    off();
    return true;
}

// TrustZone answers QCOM_SCM_V2_EBUSY while it works for another processor. The call is made again from the start then,
// for about a second.
constexpr int32_t  kScmBusy        = -12;
constexpr uint32_t kScmBusyTries   = 40u;
constexpr uint32_t kScmBusyWaitMs  = 25u;

struct ScmBusy {
    uint32_t used;

    bool again(uint64_t x0) {
        if (static_cast<int32_t>(static_cast<uint32_t>(x0)) != kScmBusy || used >= kScmBusyTries) return false;
        ++used;
        return true;
    }
};

constexpr uint32_t kPasTries  = 3u;   // PAS_INIT_IMAGE of the zap shader
constexpr uint32_t kPasWaitMs = 50u;

// How often a restart tries to power the GPU up, and how long it stays off before a further try. The last pause lets the
// supplies fall.
constexpr uint32_t kPowerTries = 3u;
constexpr uint32_t kPowerWaitMs[kPowerTries] = {0u, 20u, 500u};

// `on()` brings the GPU up, `off()` takes its power away again and is true only when it is seen to be off. A GPU that may
// still be on is not tried again.
template <class On, class Off, class Wait>
bool powerCycle(uint32_t &used, On on, Off off, Wait wait) {
    for (used = 0u; used < kPowerTries;) {
        if (used != 0u) {
            if (!off()) return false;
            wait(kPowerWaitMs[used]);
        }
        ++used;
        if (on()) return true;
    }
    return false;
}

// kern.opd2515.gpu_recover_inject
enum Inject : uint32_t {
    kInjectRelease = 0u,  // lets a hang made by 1..3 go on without a restart
    kInjectKernel  = 1u,  // the ring waits for a value nobody writes, in an entry of the driver itself
    kInjectApp     = 2u,  // the same in the next submission of an application
    kInjectServer  = 3u,  // the same in the next submission of the window server
    kInjectRestart = 4u,  // a restart of an idle GPU, without a hang
    kInjectLost    = 5u,  // the same, but the GPU stays off as after a failed restart: the tablet restarts
    kInjectCount   = 6u,
};

// The watchdog's look at a forced restart: switching the GPU off for good is left out once the recovery was turned off.
inline bool forceCounts(uint32_t force, bool on) { return force != 0u && (force != kInjectLost || on); }

inline bool injectHere(uint32_t armed, bool exempt) {
    return armed == (exempt ? kInjectServer : kInjectApp);
}

// The GPU without power during a sleep. The sleep asks, the GPU's thread does it, and both see one word, so that "off" and
// "bring it back" cannot cross: a sleep that reads kPowerIsOff after it asked has a GPU that stays off until it calls back().
constexpr uint32_t kPowerAsked   = 1u;
constexpr uint32_t kPowerIsOff   = 2u;
constexpr uint32_t kPowerRefused = 4u;  // the GPU did not become idle; nothing was touched
struct PowerDown {
    uint32_t word;

    // The sleep's side.
    void ask() {
        __atomic_fetch_and(&word, ~kPowerRefused, __ATOMIC_SEQ_CST);
        __atomic_fetch_or(&word, kPowerAsked, __ATOMIC_SEQ_CST);
    }
    void back() { __atomic_fetch_and(&word, ~kPowerAsked, __ATOMIC_SEQ_CST); }
    uint32_t seen() const { return __atomic_load_n(&word, __ATOMIC_SEQ_CST); }

    // The GPU thread's side. off() once the power is gone, then mayWake() until it is true, and only then power again.
    bool wanted() const { return (seen() & (kPowerAsked | kPowerRefused)) == kPowerAsked; }
    void refuse() { __atomic_fetch_or(&word, kPowerRefused, __ATOMIC_SEQ_CST); }
    void off() { __atomic_fetch_or(&word, kPowerIsOff, __ATOMIC_SEQ_CST); }
    bool mayWake() {
        uint32_t w = seen();
        while ((w & kPowerAsked) == 0u) {
            if (__atomic_compare_exchange_n(&word, &w, w & ~kPowerIsOff, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return true;
        }
        return false;
    }
};

}  // namespace opd2515_gpu_recovery
