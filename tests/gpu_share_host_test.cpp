// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the compositor's share of the GPU queue (Opd2515GpuShare.h): the rules, and a model of the one queue with and without them.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../board/opd2515/package/Opd2515GpuShare.h"

using namespace opd2515_gpu_share;

static int gFails = 0;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); ++gFails; } } while (0)

static void testApplies() {
    CHECK(!applies(0u, false, false, false));          // off: nobody is held
    CHECK(applies(kAuto, false, false, false) && applies(1u, false, false, false));
    CHECK(!applies(kAuto, true, false, false));        // the compositor itself
    CHECK(!applies(kAuto, false, true, false));        // NativeMetal bounds its own queue
    CHECK(!applies(kAuto, false, false, true));        // one wait a submission
    CHECK(!applies(kAuto + 1u, false, false, false));
    CHECK(most(3u, 9000000u) == 3u && most(kAuto, 0u) == 2u && most(kAuto, kLongNs) == 1u && most(kAuto, kLongNs - 1u) == 4u);
    CHECK(!draws(0u, 5u) && draws(1000u, 1000u + kDrawsNs) && !draws(1000u, 1001u + kDrawsNs));
    CHECK(!fullSpeed(0u, 0u) && !fullSpeed(7u, 9u) && fullSpeed(8u, 9u) && fullSpeed(9u, 9u) && fullSpeed(1u, 1u));
}

static void testJobs() {
    Share s = {};
    uint32_t oldest = 1u;
    CHECK(unfinished(s, [](uint32_t) { return false; }, oldest) == 0u && oldest == 0u);
    // Across the wrap of the fence counter; more jobs than are remembered drop the oldest ones.
    const uint32_t base = 0xfffffffdu;
    for (uint32_t i = 0; i < 10u; ++i) give(s, base + i == 0u ? 100u : base + i, i);
    CHECK(unfinished(s, [](uint32_t) { return false; }, oldest) == 8u && oldest == 0xffffffffu);
    CHECK(unfinished(s, [](uint32_t f) { return static_cast<int32_t>(f - 4u) <= 0; }, oldest) == 3u && oldest == 5u);

    // The length: the first reading as it is, shorter ones weigh more, a pause of the GPU is not a job.
    s = {};
    give(s, 1u, 0u);
    ended(s, 1u, 10000000u);
    CHECK(s.lengthNs == 10000000u);
    give(s, 2u, 1000000u);                              // began when job 1 ended
    ended(s, 2u, 12000000u);
    CHECK(s.lengthNs == 8000000u);
    give(s, 3u, 12000000u);
    ended(s, 3u, 12000000u + kNoJobNs + 1u);
    CHECK(s.lengthNs == 8000000u);
    ended(s, 77u, 13000000u);                           // not its own
    ended(s, 0u, 13000000u);
    CHECK(s.lengthNs == 8000000u);
}

static void testFrameFence() {
    CHECK(frameFence(50u, 0u, 40u) == 50u);             // the hand-over was not seen
    CHECK(frameFence(50u, 40u, 0u) == 40u);             // others added ten
    CHECK(frameFence(50u, 40u, 45u) == 45u);            // one of the compositor's own is among them
    CHECK(frameFence(50u, 40u, 40u) == 40u && frameFence(50u, 40u, 12u) == 40u);
    CHECK(frameFence(50u, 50u, 50u) == 50u);
    CHECK(frameFence(50u, 60u, 0u) == 50u);             // nonsense: everything up to now
    CHECK(frameFence(50u, 40u, 70u) == 40u);
    CHECK(frameFence(3u, 0xfffffff0u, 0u) == 0xfffffff0u && frameFence(3u, 0xfffffff0u, 1u) == 1u);  // across the wrap
}

// The queue: jobs run one after the other in the order they came.
struct Queue {
    uint64_t end[4096] = {};
    uint32_t last = 0u;
    uint32_t add(uint64_t now, uint64_t ns) {
        const uint64_t from = last != 0u && end[last] > now ? end[last] : now;
        end[++last] = from + ns;
        return last;
    }
    bool done(uint32_t f, uint64_t now) const { return end[f] <= now; }
};

struct Result { uint32_t frames, jobs; uint64_t longestHold; };

// Two seconds: the compositor draws a frame of 2 ms at 120 Hz once its last one is done, a program keeps eight jobs of `jobNs` going.
static Result run(uint32_t setting, uint64_t jobNs) {
    static Queue q;
    q = {};
    Share s = {};
    Result r = {};
    uint32_t mine[kJobs] = {}, frame = 0u;
    uint64_t heldFrom = 0u;
    for (uint64_t t = 0; t < 2000000000ULL; t += 50000u) {
        if (t % 8350000ULL == 0u && (frame == 0u || q.done(frame, t))) { frame = q.add(t, 2000000u); ++r.frames; }
        // The program's own rule: hand over a job when one of its eight is done.
        for (uint32_t k = 0; k < kJobs; ++k) {
            if (mine[k] != 0u && !q.done(mine[k], t)) continue;
            if (setting != 0u) {
                uint32_t oldest = 0u;
                for (uint32_t i = 0; i < kJobs; ++i)
                    if (s.job[i] != 0u && q.done(s.job[i], t)) ended(s, s.job[i], q.end[s.job[i]]);
                if (unfinished(s, [t](uint32_t f) { return q.done(f, t); }, oldest) >= most(setting, s.lengthNs)) {
                    if (heldFrom == 0u) heldFrom = t;
                    if (t - heldFrom < kHoldNs) break;  // held
                }
                if (heldFrom != 0u && t - heldFrom > r.longestHold) r.longestHold = t - heldFrom;
                heldFrom = 0u;
            }
            if (q.last + 2u >= 4096u) break;
            mine[k] = q.add(t, jobNs);
            give(s, mine[k], t);
            ++r.jobs;
        }
    }
    return r;
}

static void testQueue() {
    const Result off = run(0u, 11000000u), on = run(kAuto, 11000000u), one = run(1u, 11000000u);
    printf("11 ms jobs, 2 s: off %u frames %u jobs, by length %u/%u, one %u/%u\n", off.frames, off.jobs, on.frames, on.jobs, one.frames, one.jobs);
    CHECK(off.frames < 60u && on.frames >= 115u && one.frames >= 115u);
    CHECK(on.jobs * 10u >= off.jobs * 7u);              // the program keeps most of the GPU
    CHECK(on.longestHold <= kHoldNs);
    const Result shortOff = run(0u, 500000u), shortOn = run(kAuto, 500000u);
    printf("0.5 ms jobs, 2 s: off %u/%u, by length %u/%u\n", shortOff.frames, shortOff.jobs, shortOn.frames, shortOn.jobs);
    CHECK(shortOn.frames >= shortOff.frames && shortOn.jobs * 100u >= shortOff.jobs * 90u);
    CHECK(run(kAuto, 300000000u).longestHold <= kHoldNs);
}

int main() {
    testApplies();
    testJobs();
    testFrameFence();
    testQueue();
    printf("gpu_share_host_test: %s\n", gFails == 0 ? "ALL PASS" : "FAILED");
    return gFails == 0 ? 0 : 1;
}
