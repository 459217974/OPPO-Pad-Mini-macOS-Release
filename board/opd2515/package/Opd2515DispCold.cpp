// SPDX-License-Identifier: BSD-2-Clause-Patent
// The display without power: hardware access for Opd2515DispColdProto.h, the switch for the system sleep, and a test without a sleep.
//
//   kern.opd2515.disp_cold=1       every system sleep switches the display off before the cores stop and builds it up again afterwards
//   kern.opd2515.disp_cold_test=n  now: n times panel off, display off and on, panel on; no system sleep
//   kern.opd2515.disp_cold_status, `dpu cold`   where it stands
//
// Whether the lanes rest, nobody is inside and no external display is on is Opd2515DpuProbe.cpp's part (opd2515_dpu_power_save).
// The power rail (MMCX) is not touched here; opd2515_dpu_is_cold() tells Opd2515Lpm.cpp whether nothing of the display needs it.
//
// Every load and store is a plain ldr/str (the hypervisor emulates part of this window and accepts no other form).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "Opd2515DispColdProto.h"

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
int  reboot_kernel(int howto, char *message);   // bsd/sys/reboot.h
bool opd2515_sys_asleep(void);

// Opd2515DpuProbe.cpp
int  opd2515_dpu_power_save(void);
int  opd2515_dpu_power_back(void);
void opd2515_dpu_set_panel_sleep(int sleep);
uint32_t opd2515_dpu_wake_miss(void);
uint32_t opd2515_dpu_frames(uint32_t ms);
uint32_t opd2515_dpu_cold_fault(void);

// Opd2515Buttons.cpp
int  opd2515_buttons_screen_hold(void);
void opd2515_buttons_screen_unhold(void);

int  opd2515_dispcold_save(void);
int  opd2515_dispcold_restore(void);
int  opd2515_dispcold_sleep(int deep);
void opd2515_dispcold_wake(int slept);
void opd2515_dispcold_no_picture(void);
int  opd2515_dispcold_test(uint32_t cycles, uint32_t holdMs);
void opd2515_dispcold_format(char *buf, uint32_t cap);

volatile uint32_t opd2515_disp_cold = 0u;       // kern.opd2515.disp_cold
}

namespace {

using namespace opd2515_dispcold;

volatile uint8_t *gVa, *gGccDisp;

__attribute__((noinline)) uint32_t load(volatile uint8_t *p) {
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}
__attribute__((noinline)) void store(volatile uint8_t *p, uint32_t v) {
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(p) : "memory");
}

struct Mmio {
    uint32_t rd(uint32_t off) { return load(gVa + off); }
    void wr(uint32_t off, uint32_t v) { store(gVa + off, v); }
    void memoryPath(bool on) {   // gcc_disp_hf_axi_clk, 0x12701c
        volatile uint8_t *p = gGccDisp + 0x1cu;
        store(p, on ? load(p) | 1u : load(p) & ~1u);
    }
    void delayUs(uint32_t us) { IODelay(us); }
    void sleepMs(uint32_t ms) { IOSleep(ms); }
};

Cold<Mmio> gCold = {{}, nullptr, 0u, "never off", "", {}, {}};
IOLock *gLock;                  // around gCold
uint32_t gSaves, gRebuilds, gFails, gOffUs, gOnUs;

struct {
    volatile uint32_t busy;
    uint32_t cycles, holdMs, done;
    int hold;                   // what opd2515_buttons_screen_hold() answered
    Cycle last;
    Verdict verdict;
} gTest = {0u, 0u, 0u, 0u, 0, {}, kNotRun};
volatile uint32_t gSleepRc = 1u;   // of the last system sleep; 1 = switch off
volatile uint32_t gLost;           // the display or its picture did not come back after a system sleep

volatile uint8_t *mapFor(uint64_t phys, uint32_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    IOMemoryMap *map = mem ? mem->map(kIOMapInhibitCache) : nullptr;   // kept
    if (mem) mem->release();
    return map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
}

// Under the panel's lock (gDsiLock), as every caller of save and restore.
bool ready() {
    if (!gLock) gLock = IOLockAlloc();
    if (!gVa) gVa = mapFor(kPhys, kSpan);
    if (!gGccDisp) gGccDisp = mapFor(0x00127000ULL, 0x1000u);
    if (!gCold.snap) gCold.snap = static_cast<uint32_t *>(IOMallocZeroData(kTotal * 4u));
    return gLock && gVa && gGccDisp && gCold.snap;
}

uint32_t usSince(uint64_t t0) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    return static_cast<uint32_t>(ns / 1000u);
}

bool startThread(thread_continue_t f) {
    thread_t th = nullptr;
    if (kernel_thread_start(f, nullptr, &th) != KERN_SUCCESS) return false;
    thread_deallocate(th);
    return true;
}

// One cycle with the panel's state held: the power key and a system sleep wait for its end.
__attribute__((noinline))
bool testCycle() {
    Cycle c = {};
    const int hold = opd2515_buttons_screen_hold();
    gTest.hold = hold;
    c.save = -8;
    if (hold >= 0 && !opd2515_sys_asleep()) {
        c.litBefore = hold == 1 ? 1u : 0u;
        if (c.litBefore) opd2515_dpu_set_panel_sleep(1);
        c.save = opd2515_dpu_power_save();
        if (c.save == 0) IOSleep(gTest.holdMs);
        if (owesRebuild(c.save)) {
            c.back = opd2515_dpu_power_back();
            for (uint32_t i = 0; c.back < 0 && i < 6u; ++i) {
                IOSleep(5000);
                c.back = opd2515_dpu_power_back();
            }
        }
        if (c.litBefore && c.back >= 0) {
            opd2515_dpu_set_panel_sleep(0);
            c.miss = opd2515_dpu_wake_miss();
            c.frames = opd2515_dpu_frames(200u);
        }
        c.fault = opd2515_dpu_cold_fault();
    }
    if (hold >= 0) opd2515_buttons_screen_unhold();
    gTest.last = c;
    gTest.verdict = judge(c);
    return gTest.verdict == kPassed;
}

void testThread(void *, wait_result_t) {
    for (; gTest.done < gTest.cycles; IOSleep(500)) {
        const bool ok = testCycle();
        const Cycle &c = gTest.last;
        sm8845_usbcon_printf("\r\n[dpu] cold test %u/%u: %s (save=%d back=%d off=%u us on=%u us frames=%u fsr=0x%x miss=%s)\r\n", gTest.done + 1u, gTest.cycles,
                             kVerdicts[gTest.verdict], c.save, c.back, gOffUs, gOnUs, c.frames, c.fault, kMissNames[c.miss % kMisses]);
        if (!ok) break;
        gTest.done++;
    }
    __atomic_store_n(&gTest.busy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

// One more try, with the panel's state held. True: the panel shows a picture, or it is off and its next wake looks at it again.
__attribute__((noinline))
bool againOnce() {
    const int hold = opd2515_buttons_screen_hold();
    const bool dark = opd2515_dpu_wake_miss() != kNoMiss;   // the display is on and the panel gets no picture: off and on once more
    if (dark) {
        if (hold == 1) opd2515_dpu_set_panel_sleep(1);
        (void)opd2515_dpu_power_save();
    }
    const int back = opd2515_dpu_power_back();
    if (dark && hold == 1) opd2515_dpu_set_panel_sleep(0);
    if (hold >= 0) opd2515_buttons_screen_unhold();
    return back >= 0 && opd2515_dpu_wake_miss() == kNoMiss;
}

// A tablet that runs without a picture: an orderly restart ends the applications and writes the files, as "Restart" does.
void lostThread(void *, wait_result_t) {
    for (uint32_t i = 0; i < 3u; ++i) {
        do IOSleep(5000); while (opd2515_sys_asleep());
        if (againOnce()) {
            __atomic_store_n(&gLost, 0u, __ATOMIC_RELEASE);
            thread_terminate(current_thread());
        }
    }
    sm8845_usbcon_printf("\r\n[dpu] the display did not come back after the sleep, restarting the tablet\r\n");
    IOLog("OPD2515-DPU: no display after the sleep (%s: %s; %s), restarting\n", gCold.step, gCold.failed, kMissNames[opd2515_dpu_wake_miss() % kMisses]);
    static char why[] = "display lost";
    const int rc = reboot_kernel(0, why);   // comes back only when a shutdown is already under way
    sm8845_usbcon_printf("\r\n[dpu] restart rc=%d\r\n", rc);
    thread_terminate(current_thread());
}

void startLost() {
    if (__atomic_exchange_n(&gLost, 1u, __ATOMIC_ACQ_REL) == 0u && !startThread(lostThread)) __atomic_store_n(&gLost, 0u, __ATOMIC_RELEASE);
}

}  // namespace

// 0 = stored and off; the panel sleeps and its lanes rest. Otherwise as Cold::save(), and -1: no memory or no mapping.
extern "C" int opd2515_dispcold_save(void) {
    if (!ready()) return -1;
    IOLockLock(gLock);
    const uint64_t t0 = mach_absolute_time();
    const int rc = gCold.save();
    gOffUs = usSince(t0);
    if (rc == 0) ++gSaves; else ++gFails;
    IOLockUnlock(gLock);
    return rc;
}

// 1 = rebuilt, 0 = nothing was off, negative = failed.
extern "C" int opd2515_dispcold_restore(void) {
    if (!gLock) return 0;
    IOLockLock(gLock);
    const uint64_t t0 = mach_absolute_time();
    const int rc = gCold.restore();
    if (rc != 0) gOnUs = usSince(t0);
    if (rc > 0) {
        ++gRebuilds;
        for (uint32_t i = 0; i < gCold.changes; ++i)
            sm8845_usbcon_printf("[dpu] cold 0x%05x: %08x -> %08x\r\n", gCold.changed[i].off, gCold.changed[i].was, gCold.changed[i].now);
    }
    if (rc < 0) ++gFails;
    IOLockUnlock(gLock);
    return rc;
}

// Before the cores stop, the panel already asleep. deep: a deep sleep asks for it, whatever the switch says. 1 = the switch is off, 0 = the display is off, negative: it is on as always, except
// -4: half off, the cores must not stop.
extern "C" int opd2515_dispcold_sleep(int deep) {
    int rc = 1;
    if (deep != 0 || __atomic_load_n(&opd2515_disp_cold, __ATOMIC_ACQUIRE) != 0u) {
        const int hold = opd2515_buttons_screen_hold();   // also waits for a test under way
        rc = hold == 0 ? opd2515_dpu_power_save() : -7;
        if (hold >= 0) opd2515_buttons_screen_unhold();
        if (rc != 0) sm8845_usbcon_printf("[dpu] the display stays on for this sleep: rc=%d %s %s\r\n", rc, gCold.step, gCold.failed);
    }
    __atomic_store_n(&gSleepRc, static_cast<uint32_t>(rc), __ATOMIC_RELEASE);
    return rc;
}

extern "C" void opd2515_dispcold_wake(int slept) {
    if (owesRebuild(slept) && opd2515_dpu_power_back() < 0) startLost();
}

// The panel woke after a rebuild and gets no picture. A test only reports it.
extern "C" void opd2515_dispcold_no_picture(void) {
    if (__atomic_load_n(&gTest.busy, __ATOMIC_ACQUIRE) == 0u) startLost();
}

// 0 = started, -1 = values out of range, -2 = a test runs or the system sleeps.
extern "C" int opd2515_dispcold_test(uint32_t cycles, uint32_t holdMs) {
    if (cycles == 0u || cycles > kMaxCycles || holdMs < kMinHoldMs || holdMs > kMaxHoldMs) return -1;
    if (opd2515_sys_asleep() || __atomic_load_n(&gLost, __ATOMIC_ACQUIRE) != 0u || __atomic_exchange_n(&gTest.busy, 1u, __ATOMIC_ACQ_REL) != 0u) return -2;
    gTest.cycles = cycles;
    gTest.holdMs = holdMs;
    gTest.done = 0u;
    gTest.verdict = kNotRun;
    gTest.last = {};
    if (startThread(testThread)) return 0;
    __atomic_store_n(&gTest.busy, 0u, __ATOMIC_RELEASE);
    return -2;
}

extern "C" __attribute__((noinline)) void opd2515_dispcold_format(char *buf, uint32_t cap) {
    const auto &c = gCold;
    const int n = snprintf(buf, cap, "switch=%u off=%u saves=%u rebuilds=%u fails=%u off_us=%u on_us=%u step=\"%s\" error=\"%s\" sleep_rc=%d lost=%u",
                           __atomic_load_n(&opd2515_disp_cold, __ATOMIC_ACQUIRE), c.pending, gSaves, gRebuilds, gFails, gOffUs, gOnUs, c.step, c.failed,
                           static_cast<int>(__atomic_load_n(&gSleepRc, __ATOMIC_ACQUIRE)), gLost);
    if (n < 0 || static_cast<uint32_t>(n) >= cap) return;
    const int m = snprintf(buf + n, cap - static_cast<uint32_t>(n), " diff=%u/%u/%u/%u first=0x%x/0x%x/0x%x/0x%x", c.diff[0], c.diff[1], c.diff[2], c.diff[3],
                           c.first[0], c.first[1], c.first[2], c.first[3]);
    if (m < 0 || static_cast<uint32_t>(n + m) >= cap) return;
    const Cycle &t = gTest.last;
    (void)snprintf(buf + n + m, cap - static_cast<uint32_t>(n + m), " test=%s %u/%u \"%s\" save=%d back=%d frames=%u fsr=0x%x miss=\"%s\"", gTest.busy ? "running" : "idle",
                   gTest.done, gTest.cycles, kVerdicts[gTest.verdict], t.save, t.back, t.frames, t.fault, kMissNames[opd2515_dpu_wake_miss() % kMisses]);
}
