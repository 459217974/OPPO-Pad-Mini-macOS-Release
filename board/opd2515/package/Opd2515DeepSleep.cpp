// SPDX-License-Identifier: BSD-2-Clause-Patent
// Deep sleep: a system sleep in which the core rail (CX) and the crystal go off. sysSleep() in Opd2515ThermalPower.cpp calls it around
// its freezes; the votes and the watchdog are in Opd2515Lpm.cpp, the decisions in Opd2515DeepSleepProto.h.
//
//   kern.opd2515.deep_sleep         1 = every system sleep that can be a deep one is; 0 = none is
//   kern.opd2515.deep_sleep_parts   opd2515_deep::Part, each can be left out
//   kern.opd2515.deep_sleep_guard   opd2515_deep::Guard
//   kern.opd2515.deep_sleep_net     1 = also with "wake for network access" in effect
//   kern.opd2515.deep_sleep_status  the last sleeps
//
// Order: watchdog, audio processor, GPU, display, votes; backwards after the sleep. If a step fails, what was switched off comes back
// and the sleep is an ordinary one. Its reason is in the status.
#ifndef OPD2515_DEEP_SLEEP_HOST_TEST   // tests/deep_sleep_host_test.cpp brings its own
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#endif
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include "Opd2515DeepSleepProto.h"
#include "Opd2515SleepGuard.h"

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
int  opd2515_dispcold_sleep(int deep);
void opd2515_dispcold_wake(int slept);
int  opd2515_gpu_sleep_begin(uint32_t *ms);
void opd2515_gpu_sleep_end(void);
bool opd2515_video_idle(void);
void opd2515_video_rail_lost(void);
bool opd2515_camera_idle(void);
bool opd2515_rproc_island_ready(void);
int  opd2515_rproc_adsp_asleep(void);
void opd2515_lpm_soc_ms(uint64_t ms[3]);
void opd2515_lpm_rail_system(void);
uint32_t opd2515_lpm_deep_prepare(uint32_t parts, bool *rails, uint32_t *dump);
bool opd2515_lpm_deep_rails(uint32_t parts);
bool opd2515_lpm_deep_kept(void);
uint32_t opd2515_lpm_deep_last(bool *mmcx, uint32_t *votes);
bool opd2515_lpm_guard_hold(bool *canStop);
void opd2515_lpm_guard_feed(void);
void opd2515_lpm_guard_release(void);
void opd2515_lpm_guard_stop_next(bool stop);

int  opd2515_deep_sleep_get(void);
int  opd2515_deep_sleep_set(uint32_t on);
int  opd2515_deep_begin(bool chargeEnded, bool usbHalted, bool net, bool test, uint32_t sec);
bool opd2515_deep_running(void);
uint32_t opd2515_deep_piece(uint32_t sec);
void opd2515_deep_piece_done(int rc, uint64_t sleptNs);
void opd2515_deep_wake(int disp);
void opd2515_deep_format(char *buf, uint32_t cap);

volatile uint32_t opd2515_deep_sleep_parts = opd2515_deep::kAllParts;
volatile uint32_t opd2515_deep_sleep_guard = opd2515_deep::kGuardAuto;
volatile uint32_t opd2515_deep_sleep_net = 0u;
}

namespace {

using namespace opd2515_deep;

struct Record {
    uint32_t why, asked, done;      // Why, and Part twice
    int32_t  adsp, gpu, disp;       // 1 = not asked for
    uint32_t gpuMs, dispMs, backMs; // off, off, on
    uint32_t pieces, unguarded;     // freezes, and those with the timer stopped
    uint32_t rails, votes;          // of the last freeze
    uint64_t sleptMs, soc[3];       // aosd, cxsd, ddr
};
constexpr uint32_t kRecords = 8u;

volatile uint32_t gOn;              // kern.opd2515.deep_sleep
IOLock *gLock;                      // around the rest, except in the sleep's own thread between begin and wake
struct {
    Record log[kRecords];
    uint32_t sleeps;                // records so far
    uint32_t deep;                  // deep sleeps that ended
    Misses misses;
    uint32_t prepared, dump;
    bool rails;                     // the votes are ready
    // the sleep under way
    bool open, running, guarded, canStop, gpuOff, mmcx;
    Record now;
    uint64_t soc[3], sleptNs;
} g;

uint32_t load(volatile uint32_t *v) { return __atomic_load_n(v, __ATOMIC_ACQUIRE); }

uint32_t msSince(uint64_t t0) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    return static_cast<uint32_t>(ns / 1000000u);
}

void prepare(uint32_t parts) { g.prepared = opd2515_lpm_deep_prepare(parts, &g.rails, &g.dump); }

// It falls asleep by itself a moment after the last sound.
int adspWait() {
    int s = opd2515_rproc_adsp_asleep();
    for (uint32_t ms = 0u; s == 0 && ms < 1500u; ms += 20u) {
        IOSleep(20);
        s = opd2515_rproc_adsp_asleep();
    }
    return s;
}

// The steps before the cores stop. Everything that kDeep needs is off when it is returned.
__attribute__((noinline))
Why descend(uint32_t parts) {
    Record &r = g.now;
    if (load(&opd2515_deep_sleep_guard) != kGuardNone) {
        g.guarded = opd2515_lpm_guard_hold(&g.canStop);
        if (!g.guarded) return kNoGuard;
    }
    if ((parts & kAdsp) != 0u) {
        r.adsp = adspWait();
        if (r.adsp == 0) return kNoAdsp;
        if (r.adsp > 0) r.done |= kAdsp;
    }
    opd2515_lpm_guard_feed();
    if ((parts & kGpu) != 0u) {
        r.gpu = opd2515_gpu_sleep_begin(&r.gpuMs);
        if (r.gpu < 0) return r.gpu == -EBUSY || r.gpu == -ENOTSUP ? kNoGpu : kGpuLost;
        g.gpuOff = r.gpu == 0;
        r.done |= kGpu;
    }
    opd2515_lpm_guard_feed();
    if ((parts & kDisplay) != 0u) {
        const uint64_t t0 = mach_absolute_time();
        r.disp = opd2515_dispcold_sleep(1);
        r.dispMs = msSince(t0);
        if (r.disp != 0) return r.disp == -4 ? kHalfOff : kNoDisplay;
        r.done |= kDisplay;
    }
    opd2515_lpm_guard_feed();
    if (!opd2515_video_idle()) return kNoVideo;
    if (!opd2515_camera_idle()) return kNoCamera;
    if (!opd2515_lpm_deep_rails(parts)) return kNoRails;
    r.done |= parts & (kBuses | kNsp2 | kWait);
    return kDeep;
}

void gpuBack() {
    if (g.gpuOff) opd2515_gpu_sleep_end();
    g.gpuOff = false;
}

}  // namespace

extern "C" int opd2515_deep_sleep_get(void) { return static_cast<int>(load(&gOn)); }

// Written again, it also takes back "given up". 0, or -1 without memory.
extern "C" int opd2515_deep_sleep_set(uint32_t on) {
    if (!gLock) gLock = IOLockAlloc();
    if (!gLock) return -1;
    IOLockLock(gLock);
    if (!g.open) {
        g.misses = {};
        if (on != 0u) prepare(usableParts(load(&opd2515_deep_sleep_parts)));
    }
    __atomic_store_n(&gOn, on, __ATOMIC_RELEASE);
    IOLockUnlock(gLock);
    return 0;
}

// In place of opd2515_dispcold_sleep(), and with its answers; the caller hands the answer to opd2515_deep_wake(). sec: until the next
// alarm, 0 for none. kStayAwake as well: the GPU did not answer, the cores must not stop.
extern "C" int opd2515_deep_begin(bool chargeEnded, bool usbHalted, bool net, bool test, uint32_t sec) {
    if (load(&gOn) == 0u) return opd2515_dispcold_sleep(0);
    IOLockLock(gLock);
    g.open = true;
    IOLockUnlock(gLock);
    const uint32_t parts = usableParts(load(&opd2515_deep_sleep_parts));
    g.now = {};
    g.now.adsp = g.now.gpu = g.now.disp = 1;
    g.now.asked = parts;
    g.running = g.guarded = g.gpuOff = g.mmcx = false;
    g.sleptNs = 0u;
    opd2515_lpm_guard_stop_next(false);
    opd2515_lpm_soc_ms(g.soc);
    const Ask ask = { g.misses.givenUp, opd2515_rproc_island_ready(), chargeEnded, usbHalted, opd2515_video_idle(), opd2515_camera_idle(),
                      net, load(&opd2515_deep_sleep_net) != 0u, test, sec };
    Why why = decide(ask);
    if (why == kDeep) {
        prepare(parts);
        g.now.done = g.prepared;
        why = !g.rails || (g.prepared ^ (parts & kStickyParts)) != 0u ? kNoPrepare : descend(parts);
    }
    g.now.why = why;
    g.running = why == kDeep;
    if (g.running) return g.now.disp;
    sm8845_usbcon_printf("[pm] no deep sleep: %s\r\n", whyName(why));
    opd2515_lpm_rail_system();
    gpuBack();
    if (g.guarded) opd2515_lpm_guard_release();
    g.guarded = false;
    if (why == kGpuLost) {
        g.misses.givenUp = true;
        return kStayAwake;
    }
    if (why == kHalfOff || g.now.disp == 0) return g.now.disp;
    return (parts & kDisplay) != 0u && why == kNoDisplay ? g.now.disp : opd2515_dispcold_sleep(0);
}

extern "C" bool opd2515_deep_running(void) { return g.running; }

// The length of the next freeze.
extern "C" uint32_t opd2515_deep_piece(uint32_t sec) {
    if (!g.running) return sec;
    const Piece p = piece(sec, g.guarded ? load(&opd2515_deep_sleep_guard) : uint32_t(kGuardNone), g.deep, g.canStop);
    opd2515_lpm_guard_stop_next(p.stop);
    opd2515_lpm_guard_feed();
    if (p.stop) ++g.now.unguarded;
    return p.sec;
}

extern "C" void opd2515_deep_piece_done(int rc, uint64_t sleptNs) {
    if (!g.running || (rc != 0 && rc != -1)) return;
    bool mmcx = false;
    g.now.rails = opd2515_lpm_deep_last(&mmcx, &g.now.votes);
    g.mmcx = g.mmcx || mmcx;
    if (mmcx) g.now.done |= kMmcx;
    g.sleptNs += sleptNs;
    ++g.now.pieces;
}

// The display first. disp: what opd2515_deep_begin() returned.
extern "C" void opd2515_deep_wake(int disp) {
    if (!g.open) {
        opd2515_dispcold_wake(disp);
        return;
    }
    Record &r = g.now;
    opd2515_lpm_guard_feed();
    const uint64_t t0 = mach_absolute_time();
    opd2515_dispcold_wake(disp);
    r.backMs = msSince(t0);
    gpuBack();
    if (g.mmcx) opd2515_video_rail_lost();
    if (g.guarded) opd2515_lpm_guard_release();
    r.sleptMs = g.sleptNs / 1000000u;
    opd2515_lpm_soc_ms(r.soc);
    for (uint32_t i = 0; i < 3u; ++i) r.soc[i] -= g.soc[i];
    IOLockLock(gLock);
    if (g.running) {
        opd2515_lpm_rail_system();
        ++g.deep;
        g.misses.note(r.done, r.sleptMs, r.soc[1]);
    }
    g.log[g.sleeps++ % kRecords] = r;
    g.running = g.guarded = g.open = false;
    IOLockUnlock(gLock);
}

__attribute__((noinline))
static int formatRecord(char *buf, uint32_t cap, uint32_t at) {
    const Record &r = g.log[at % kRecords];
    return snprintf(buf, cap, "\n#%u %s: parts=0x%x/0x%x adsp=%d gpu=%d/%ums disp=%d/%ums/%ums slept=%llums aosd=%llums cxsd=%llums ddr=%llums"
                    " pieces=%u unguarded=%u rails=%u votes=%s", at + 1u, whyName(r.why), r.done, r.asked, r.adsp, r.gpu, r.gpuMs, r.disp, r.dispMs,
                    r.backMs, (unsigned long long)r.sleptMs, (unsigned long long)r.soc[0], (unsigned long long)r.soc[1],
                    (unsigned long long)r.soc[2], r.pieces, r.unguarded, r.rails, kVotesNames[r.votes & 3u]);
}

extern "C" void opd2515_deep_format(char *buf, uint32_t cap) {
    if (!gLock) {
        (void)snprintf(buf, cap, "on=0");
        return;
    }
    IOLockLock(gLock);
    int n = snprintf(buf, cap, "on=%u deep=%u misses=%u given_up=%u prepared=0x%x votes_ready=%u buses_kept=%u dump=%s", load(&gOn), g.deep, g.misses.count,
                     g.misses.givenUp ? 1u : 0u, g.prepared, g.rails ? 1u : 0u, opd2515_lpm_deep_kept() ? 1u : 0u,
                     opd2515_sleep_dog::dumpOffName(g.dump));
    for (uint32_t k = g.sleeps > kRecords ? g.sleeps - kRecords : 0u; k < g.sleeps && n >= 0 && static_cast<uint32_t>(n) < cap; ++k) {
        const int m = formatRecord(buf + n, cap - static_cast<uint32_t>(n), k);
        n = m < 0 ? m : n + m;
    }
    IOLockUnlock(gLock);
}
