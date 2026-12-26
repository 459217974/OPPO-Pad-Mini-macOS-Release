// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): B5 Deep Sleep (LPM) Read-Only Telemetry & Sleep-Hint Driver.
//
// Zero MMIO reads/writes at boot.
//   - `lpm stats`: strictly read-only ISV=1 dump of rpmh-stats-v4 (0x0c3f0000).
//   - `lpm idle`:  prints PSCI OSI extended counters (cl5/ss3 denied, c4 fallback, cluster masks).
//   - `lpm sleep`: shows current sleep-hint flag & DDR sleep floor status.
#include "Opd2515Lpm.h"
#include "Opd2515LpmProto.h"
#include "Opd2515DeepSleepProto.h"
#include "Opd2515SleepGuard.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/debug.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_set_grid(uint32_t grid_ms);
uint32_t opd2515_psci_idle_get_mode(void);
void opd2515_psci_idle_get_stats(uint64_t *wfi_cnt, uint64_t *c4_cnt, uint64_t *cl5_cnt, uint64_t *ss3_cnt,
                                 uint64_t *wfi_ns, uint64_t *c4_ns, uint64_t *cl5_ns, uint64_t *ss3_ns,
                                 uint64_t *fails, uint64_t *ui_skips, int32_t *last_err, uint32_t *osi);
}

extern "C" {
struct opd2515_s2idle_ops {
    void (*quiesce)(void);
    int  (*poll)(void);
    void (*active)(void);
    void (*arm)(uint64_t cval);
    int  (*irq)(uint32_t id);
};
int  opd2515_buttons_wake_ready(void);
int  opd2515_buttons_wake_arm(void);
int  opd2515_buttons_wake_ack(void);
uint32_t opd2515_buttons_wake_status(void);
void opd2515_buttons_wake_disarm(void);
void opd2515_buttons_wake_print(void);
int  opd2515_qmp_send(const char *msg);
int  opd2515_cmddb_lookup(const char *name, uint32_t *out_addr);
unsigned opd2515_rpmh_votes(uint32_t *addrs, uint32_t *vals, unsigned max);
int opd2515_s2idle_enter(uint32_t max_ms, uint32_t poll_ms, const struct opd2515_s2idle_ops *ops, uint64_t out[6]);
int opd2515_buttons_power_level(void);
int opd2515_buttons_power_ready(void);
int  opd2515_rpmh_hold(void);
void opd2515_rproc_print_sleep_stats(void);
void opd2515_rpmh_unhold(void);
void opd2515_wakes_ipcc(void);
int  opd2515_rpmh_vote_held(const uint32_t *addrs, const uint32_t *vals, unsigned count);
uint32_t sm8845_ufs_get_inflight(void);
int  sm8845_ufs_hibern8(bool enter);
int  sm8845_ufs_auto_hibern8_hold(bool hold);
int  opd2515_dpout_is_hw_on(void);
bool opd2515_dpu_is_cold(void);
void sm8845_usbcon_psci_reset(void);
int  opd2515_cmddb_arc_level(const char *name, uint32_t level, uint32_t *addr, uint32_t *idx);
int  opd2515_rpmh_vote_zero(const uint32_t *addrs, unsigned count);
int64_t opd2515_scm_plain(uint32_t service, uint32_t command, uint32_t count, uint64_t a, uint64_t b, uint64_t *answer);
void opd2515_bt_uart_stop(void);
void opd2515_bt_uart_start(void);
}

using namespace opd2515_lpm;

namespace {

enum LpmCmdMask : uint32_t {
    kCmdStats = 1u << 0,
    kCmdIdle  = 1u << 1,
    kCmdRaw   = 1u << 2,
    kCmdVx    = 1u << 3,
    kCmdSub   = 1u << 4,
    kCmdWake  = 1u << 5,
    kCmdVotes = 1u << 8,
    kCmdMon   = 1u << 9,
};

struct LpmState {
    bool              inited;
    thread_call_t     workCall;
    volatile uint32_t pending;
    volatile uint32_t sleeping;
    QuietState        quiet;        // governor thread only
    volatile uint32_t gridMs;
    volatile uint32_t gridAtMs;     // when gridMs was decided
};

static LpmState gLpm = {};

uint64_t lpmNowMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

// The votes a freeze hands to the RSC.
static RailVote gRail[kRailSetMax];
static uint32_t gRailCount = 0u;
// A deep sleep (Opd2515DeepSleep.cpp). Changed only by the sleep's own thread, and by opd2515_lpm_deep_prepare() before the first one.
static RailDeep gDeep = {};
static bool gDeepWait = false;       // the wake votes wait for each other
static bool gDeepReady = false;      // gDeep has its addresses and levels
struct DeepFreeze {
    uint32_t rails;                  // votes that this freeze sent, 0: none
    bool     waited;                 // the sets in the RSC were written with gDeepWait
    bool     mmcx;                   // the display's rail was among them
    bool     stopDog;                // the watchdog stands while the cores do
    uint32_t doneBefore;             // wake votes that read as completed before the cores stopped
    uint32_t votes;                  // opd2515_deep::Votes, the highest one of this freeze
};
static DeepFreeze gDeepFreeze = {};

__attribute__((noinline))
uint32_t lpmRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t val;
    volatile uint32_t *addr = reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

__attribute__((noinline))
void lpmWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + off;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(a) : "memory");
}

__attribute__((noinline))
void dumpIdle() {
    uint64_t wfiC = 0, c4C = 0, cl5C = 0, ss3C = 0;
    uint64_t wfiNs = 0, c4Ns = 0, cl5Ns = 0, ss3Ns = 0, fails = 0, uiSk = 0;
    uint64_t cl5Den = 0, ss3Den = 0, c4Fb = 0;
    uint32_t osi = 0, idleM = 0, cl0M = 0, cl1M = 0;
    int32_t lastErr = 0;
    opd2515_psci_idle_get_stats(&wfiC, &c4C, &cl5C, &ss3C, &wfiNs, &c4Ns, &cl5Ns, &ss3Ns,
                                &fails, &uiSk, &lastErr, &osi);
    opd2515_psci_idle_get_ext(&cl5Den, &ss3Den, &c4Fb, &idleM, &cl0M, &cl1M);
    const uint64_t tot = wfiNs + c4Ns + cl5Ns + ss3Ns;
    sm8845_usbcon_printf(
        "\r\n[lpm] idle: mode=%u osi=%u sleeping=%u masks(idle=0x%02x cl0=0x%02x cl1=0x%02x)\r\n"
        "[lpm] cnts: wfi=%llu(%u%%) c4=%llu(%u%%) cl5=%llu(%u%%) ss3=%llu(%u%%)\r\n"
        "[lpm] race: cl5_den=%llu ss3_den=%llu c4_fb=%llu ui_skip=%llu fail=%llu err=%d\r\n",
        opd2515_psci_idle_get_mode(), osi, __atomic_load_n(&gLpm.sleeping, __ATOMIC_ACQUIRE),
        idleM, cl0M, cl1M,
        (unsigned long long)wfiC, tot ? static_cast<uint32_t>((wfiNs * 100ULL) / tot) : 0u,
        (unsigned long long)c4C,  tot ? static_cast<uint32_t>((c4Ns  * 100ULL) / tot) : 0u,
        (unsigned long long)cl5C, tot ? static_cast<uint32_t>((cl5Ns * 100ULL) / tot) : 0u,
        (unsigned long long)ss3C, tot ? static_cast<uint32_t>((ss3Ns * 100ULL) / tot) : 0u,
        (unsigned long long)cl5Den, (unsigned long long)ss3Den, (unsigned long long)c4Fb,
        (unsigned long long)uiSk, (unsigned long long)fails, lastErr);
}

__attribute__((noinline))
void dumpRpmhStats(bool raw) {
    IODeviceMemory *mem = IODeviceMemory::withRange(kRpmhStatsPhys, kRpmhStatsSize);
    if (!mem) { sm8845_usbcon_printf("\r\n[lpm] rpmh-stats: IODeviceMemory failed\r\n"); return; }
    IOMemoryMap *map = mem->map(static_cast<IOOptionBits>(kIOMapReadOnly) | static_cast<IOOptionBits>(kIOMapInhibitCache));
    mem->release();
    if (!map) { sm8845_usbcon_printf("\r\n[lpm] rpmh-stats: map failed\r\n"); return; }
    volatile uint8_t *va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());

    if (raw) {
        sm8845_usbcon_printf("\r\n[lpm] rpmh-stats@0x%llx raw (0x000..0x200):\r\n",
                             static_cast<unsigned long long>(kRpmhStatsPhys));
        for (uint32_t off = 0u; off < 0x200u; off += 16u) {
            sm8845_usbcon_printf("  +0x%03x: %08x %08x %08x %08x\r\n", off,
                                 lpmRd32(va, off), lpmRd32(va, off + 4u),
                                 lpmRd32(va, off + 8u), lpmRd32(va, off + 12u));
        }
    } else {
        // Verified live on SM8845P (OPD2515) Boot #198:
        //   +0x000..+0x008: section header offsets (0x040 AOSS hdr, 0x048 stats base, 0x0a8 end)
        //   +0x048: 'aosd', +0x068: 'cxsd', +0x088: 'ddr ' (stride 0x20: 4cc, cnt, enter64, exit64, accum64)
        //   +0x100: live ddr_stats entries (stride 0x10: [mhz<<16|type], cnt, accum_lo, accum_hi)
        sm8845_usbcon_printf("\r\n[lpm] rpmh-stats@0x%llx (aoss=0x%08x):\r\n",
                             static_cast<unsigned long long>(kRpmhStatsPhys), lpmRd32(va, 0x040u));
        for (uint32_t off = 0x048u; off < 0x0a8u; off += 0x20u) {
            const uint32_t st  = lpmRd32(va, off + 0x00u);
            if (!isPrintable4cc(st)) continue;
            const uint32_t cnt = lpmRd32(va, off + 0x04u);
            const uint64_t acc = static_cast<uint64_t>(lpmRd32(va, off + 0x18u)) |
                                 (static_cast<uint64_t>(lpmRd32(va, off + 0x1cu)) << 32);
            char tag[5] = {
                static_cast<char>((st >> 0) & 0xffu), static_cast<char>((st >> 8) & 0xffu),
                static_cast<char>((st >> 16) & 0xffu), static_cast<char>((st >> 24) & 0xffu), '\0',
            };
            sm8845_usbcon_printf("  stat '%s': cnt=%u accum=%llums\r\n",
                                 tag, cnt, static_cast<unsigned long long>(qtimerTicksToMs(acc)));
        }
        sm8845_usbcon_printf("[lpm] ddr_stats (+0x100):\r\n");
        for (uint32_t off = 0x100u; off < 0x200u; off += 0x10u) {
            const uint32_t w0  = lpmRd32(va, off + 0x00u);
            const uint32_t cnt = lpmRd32(va, off + 0x04u);
            if (w0 == 0u && cnt == 0u) continue;
            const uint32_t mhz = w0 >> 16;
            const uint64_t acc = static_cast<uint64_t>(lpmRd32(va, off + 0x08u)) |
                                 (static_cast<uint64_t>(lpmRd32(va, off + 0x0cu)) << 32);
            sm8845_usbcon_printf("  %4u MHz (0x%04x): cnt=%u accum=%llums\r\n",
                                 mhz, w0 & 0xffffu, cnt, static_cast<unsigned long long>(qtimerTicksToMs(acc)));
        }
    }
    map->release();
}

// qcom,sys-pm-violators: which subsystems kept the SoC out of its low-power modes. Read-only, non-zero words.
__attribute__((noinline))
void dumpViolators() {
    IODeviceMemory *mem = IODeviceMemory::withRange(kSysPmVxPhys, kSysPmVxSize);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!map) return;
    volatile uint8_t *va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    sm8845_usbcon_printf("\r\n[lpm] sys-pm-violators@0x%llx (non-zero words)\r\n", (unsigned long long)kSysPmVxPhys);
    for (uint32_t off = 0; off < kSysPmVxSize; off += 4u) {
        const uint32_t v = lpmRd32(va, off);
        if (v != 0u) sm8845_usbcon_printf("[lpm] vx+0x%03x = 0x%08x\r\n", off, v);
    }
    map->release();
}

volatile uint8_t *gPdc = nullptr;
volatile uint8_t *gRsc = nullptr;

bool mapBlock(uint64_t phys, volatile uint8_t **va) {
    if (*va) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, 0x10000);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!map) return false;
    *va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    return true;
}

constexpr uint64_t kGccPhys = 0x00100000ULL;
volatile uint8_t *gGcc = nullptr;

bool mapGcc() {
    if (gGcc) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(kGccPhys, 0x100000);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (map) gGcc = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()); // stays mapped
    return gGcc != nullptr;
}

// `lpm wdt on`: the hypervisor's watchdog restarts the tablet when the kernel hangs, awake or in a freeze of up to kWdtFreezeMaxMs; a
// longer freeze runs without it. A deep sleep holds the same timer. The SoC's own watchdog at 0x17600000 does not take its enable bit.
namespace dog = opd2515_sleep_dog;
dog::Turns gTurns = {};             // under gWdtLock
dog::Nap gNap = {};                 // of the freeze under way
IOLock *gWdtLock = nullptr;
struct WdtHold {
    IOLock *const lock = gWdtLock;
    WdtHold() { if (lock) IOLockLock(lock); }
    ~WdtHold() { if (lock) IOLockUnlock(lock); }
    WdtHold(const WdtHold &) = delete;
    WdtHold &operator=(const WdtHold &) = delete;
};
// `lpm clk <mask>`: clock groups that a freeze stops (GccGroup).
uint32_t gClkWanted = kGccAll;
bool gClkUsbHalted = false;
thread_call_t gWdtCall = nullptr;

dog::Answer dogSmc(uint32_t fn, uint64_t a1, uint64_t a2) {
    register uint64_t x0 __asm__("x0") = fn;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
    return { static_cast<int32_t>(x0), x1, x2 };
}

struct Watchdog {
    void start() { (void)dog::arm(dogSmc); }
    void stop() { (void)dog::stop(dogSmc); }
    void feed() { (void)dogSmc(dog::kPing, 0u, 0u); }
    bool runs() { return dog::running(dogSmc); }
};

void wdtPet(thread_call_param_t, thread_call_param_t) {
    {
        const WdtHold hold;
        if (!gTurns.round(Watchdog())) return;
    }
    uint64_t at = 0;
    clock_interval_to_deadline(4, kSecondScale, &at);
    (void)thread_call_enter_delayed(gWdtCall, at);
}

void wdtSet(bool on) {
    if (!gWdtCall) gWdtCall = thread_call_allocate(wdtPet, nullptr);
    on = on && gWdtCall != nullptr;
    {
        const WdtHold hold;
        gTurns.want(Watchdog(), on);
    }
    if (on) wdtPet(nullptr, nullptr);
}

bool wdtWanted() {
    const WdtHold hold;
    return gTurns.wanted;
}

dog::Secure dogScm(uint32_t service, uint32_t command, uint32_t count, uint64_t a, uint64_t b);
uint32_t gDumpRc = dog::kDumpReadFailed;   // what a bite of the watchdog finds (opd2515_sleep_dog::DumpOff), until the tablet restarts
IOLock *gDumpLock = nullptr;

uint32_t dumpOffOnce() {
    if (gDumpLock) IOLockLock(gDumpLock);
    if (gDumpRc != dog::kDumpIsOff) gDumpRc = dog::dumpOff(dogScm);
    const uint32_t rc = gDumpRc;
    if (gDumpLock) IOLockUnlock(gDumpLock);
    return rc;
}

bool gWdtTouched = false;                  // switched by hand: the automatic start leaves it alone
thread_call_t gWdtAutoCall = nullptr;

// On only with the memory dump off. True: it is as asked.
bool wdtSwitch(bool on, bool byHand) {
    if (byHand) gWdtTouched = true;
    if (on && !dog::awakeMayArm(dumpOffOnce())) return false;
    wdtSet(on);
    return wdtWanted() == on;
}

void wdtAuto(thread_call_param_t, thread_call_param_t) {
    if (gWdtTouched) return;
    const bool ok = wdtSwitch(true, false);
    sm8845_usbcon_printf("\r\n[lpm] watchdog for the time awake: %s (dump %s)\r\n", ok ? "on" : "NOT on", dog::dumpOffName(gDumpRc));
}

// A freeze takes the timer, and gives it back when the threads run again.
void wdtTake(uint32_t ms) {
    const WdtHold hold;
    gTurns.take(Watchdog(), ms <= kWdtFreezeMaxMs);
}

void wdtGiveBack() {
    const WdtHold hold;
    gTurns.giveBack(Watchdog());
}

dog::Secure dogScm(uint32_t service, uint32_t command, uint32_t count, uint64_t a, uint64_t b) {
    dog::Secure s = {};
    s.x0 = opd2515_scm_plain(service, command, count, a, b, &s.x1);
    return s;
}

__attribute__((noinline))
void dumpWake() {
    opd2515_buttons_wake_print();
    if (!mapBlock(kPdcPhys, &gPdc) || !mapBlock(kApssRscPhys, &gRsc)) return;
    sm8845_usbcon_printf("[lpm] pdc ver=%08x cfg1=%08x | rsc id=%08x cfg=%08x next=%08x:%08x cntv=%llx cntp=%llx\r\n",
                         lpmRd32(gPdc, kPdcVersion), lpmRd32(gPdc, kPdcCfg + 4u),
                         lpmRd32(gRsc, 0u), lpmRd32(gRsc, 0x0cu), lpmRd32(gRsc, kRscNextWakeHi), lpmRd32(gRsc, kRscNextWakeLo),
                         __builtin_arm_rsr64("CNTVCT_EL0"), __builtin_arm_rsr64("CNTPCT_EL0"));
    for (uint32_t t = 0; t < 8u; ++t) {
        sm8845_usbcon_printf("[lpm] tcs%u enable=%04x cmd0=%05x:%08x\r\n", t, lpmRd32(gRsc, tcsCmdOffset(t, 0u, kTcsCmdEnable)),
                             lpmRd32(gRsc, tcsCmdOffset(t, 0u, kTcsCmdAddr)), lpmRd32(gRsc, tcsCmdOffset(t, 0u, kTcsCmdData)));
    }
    for (uint32_t i = 0; i < gRailCount; ++i) {
        sm8845_usbcon_printf("[lpm] rail 0x%05x sleep=0x%x wake=0x%x\r\n", gRail[i].addr, gRail[i].sleep, gRail[i].wake);
    }
}

uint32_t gVoteAddr[96], gVoteVal[96];

void dumpVotes() {
    const unsigned n = opd2515_rpmh_votes(gVoteAddr, gVoteVal, 96u);
    for (unsigned i = 0; i < n; ++i) sm8845_usbcon_printf("[lpm] vote 0x%05x = 0x%08x\r\n", gVoteAddr[i], gVoteVal[i]);
}

void onWork(thread_call_param_t, thread_call_param_t) {
    for (;;) {
        const uint32_t m = __atomic_exchange_n(&gLpm.pending, 0u, __ATOMIC_ACQ_REL);
        if (m == 0u) break;
        if (m & kCmdIdle)  dumpIdle();
        if (m & kCmdStats) dumpRpmhStats(false);
        if (m & kCmdRaw)   dumpRpmhStats(true);
        if (m & kCmdVx)    dumpViolators();
        if (m & kCmdSub)   opd2515_rproc_print_sleep_stats();
        if (m & kCmdWake)  dumpWake();
        if (m & kCmdVotes) dumpVotes();
        if (m & kCmdMon) {
            // The AOP then notes in the violators table who keeps the SoC's rails up, once a second.
            const int rc = opd2515_qmp_send("{class: lpm_mon, type: cxpc, dur: 1000, flush: 5, ts_adj: 1}");
            sm8845_usbcon_printf("\r\n[lpm] rail monitor on rc=%d\r\n", rc);
        }
    }
}

void queueCmd(uint32_t bits) {
    __atomic_fetch_or(&gLpm.pending, bits, __ATOMIC_ACQ_REL);
    if (gLpm.workCall) thread_call_enter(gLpm.workCall);
}

bool parseHex(const char *&p, uint64_t &v) {
    while (*p == ' ') ++p;
    if (p[0] == '0' && p[1] == 'x') p += 2;
    const char *s = p;
    v = 0u;
    for (;; ++p) {
        const char c = *p;
        if (c >= '0' && c <= '9')      v = v * 16u + static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16u + static_cast<uint64_t>(c - 'a' + 10);
        else break;
    }
    return p != s && (*p == '\0' || *p == ' ');
}

// Milliseconds since the start of the SoC in its three low-power states: aosd, cxsd (core rail off), ddr (self-refresh).
extern "C" void opd2515_lpm_soc_ms(uint64_t ms[3]) {
    static volatile uint8_t *va = nullptr;
    if (!va) {
        IODeviceMemory *mem = IODeviceMemory::withRange(kRpmhStatsPhys, kRpmhStatsSize);
        IOMemoryMap *map = mem ? mem->map(static_cast<IOOptionBits>(kIOMapReadOnly) | static_cast<IOOptionBits>(kIOMapInhibitCache)) : nullptr;
        OSSafeReleaseNULL(mem);
        if (map) va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()); // stays mapped
    }
    for (uint32_t i = 0; i < 3u; ++i) {
        const uint32_t off = 0x048u + 0x20u * i;
        ms[i] = va ? qtimerTicksToMs(static_cast<uint64_t>(lpmRd32(va, off + 0x18u)) |
                                     (static_cast<uint64_t>(lpmRd32(va, off + 0x1cu)) << 32)) : 0u;
    }
}

extern "C" void opd2515_lpm_rail_system(void) {
    gDeep.on = false;
    gDeepWait = false;
    gRailCount = railSystemSet(gRail, gDeep);
}

int cmdLpm(const char *line) {
    if (!line || strncmp(line, "lpm", 3) != 0) return 0;
    const char *arg = line + 3;
    if (*arg != '\0' && *arg != ' ') return 0;
    while (*arg == ' ') ++arg;
    if (*arg == '\0' || strcmp(arg, "idle") == 0) queueCmd(kCmdIdle);
    else if (strcmp(arg, "stats") == 0)           queueCmd(kCmdStats);
    else if (strncmp(arg, "clk ", 4) == 0) {
        const char *p = arg + 4;
        uint64_t v = 0;
        if (parseHex(p, v)) gClkWanted = static_cast<uint32_t>(v) & kGccAll;
        sm8845_usbcon_printf("\r\n[lpm] clk=0x%x\r\n", gClkWanted);
    }
    else if (strcmp(arg, "wdt on") == 0 || strcmp(arg, "wdt off") == 0) {
        (void)wdtSwitch(arg[5] == 'n', true);
        sm8845_usbcon_printf("\r\n[lpm] wdt=%u for freezes up to %u ms, dump %s\r\n", wdtWanted() ? 1u : 0u, kWdtFreezeMaxMs,
                             dog::dumpOffName(gDumpRc));
    }
    else if (strcmp(arg, "raw") == 0)             queueCmd(kCmdRaw);
    else if (strcmp(arg, "vx") == 0)              queueCmd(kCmdVx);
    else if (strcmp(arg, "sub") == 0)             queueCmd(kCmdSub);
    else if (strcmp(arg, "wake") == 0)            queueCmd(kCmdWake);
    else if (strcmp(arg, "mon") == 0)             queueCmd(kCmdMon);
    else if (strcmp(arg, "votes") == 0)           queueCmd(kCmdVotes);
    else if (strcmp(arg, "all") == 0)             queueCmd(kCmdIdle | kCmdStats);
    else {
        sm8845_usbcon_printf("\r\n[lpm] usage: lpm <idle|stats|raw|vx|sub|wake|votes|mon|clk|wdt|all>\r\n");
    }
    return 1;
}

} // namespace

// ---- suspend-to-idle: the board side of 0043-opd2515-s2idle-core.patch ----
// The drivers keep their peripherals running, so every SPI is masked at the distributor while the CPUs are
// stopped. A masked line stays pending and reaches its handler after the enables are written back.
namespace {

constexpr uint64_t kGicdPhys       = 0x17000000ULL;
constexpr uint32_t kGicdCtlr       = 0x000u;
constexpr uint32_t kGicdTyper      = 0x004u;
constexpr uint32_t kGicdIsenabler  = 0x100u;
constexpr uint32_t kGicdIcenabler  = 0x180u;
constexpr uint32_t kGicdIspendr    = 0x0200u;
constexpr uint32_t kGicdIcpendr    = 0x280u;
constexpr uint32_t kGicdRwp        = 1u << 31;
constexpr uint32_t kGicdPriority   = 0x400u;
constexpr uint32_t kGicdConfig     = 0xc00u;
constexpr uint32_t kGicdRouter     = 0x6000u;
constexpr uint32_t kGicdWords      = 32u;

volatile uint8_t *gGicd = nullptr;
uint32_t  gGicdWordCount = 0;
uint32_t  gGicdSaved[kGicdWords];
FreezeKey gFreezeKey;

// The DDR and LLCC votes for the frozen time. UFS reads are only correct with the high vote, so the low one is
// sent after every thread has stopped with no UFS request in flight, and the high one before any thread runs again.
struct FreezeDdr {
    uint32_t addr[2];
    uint32_t low[2];
    uint32_t high[2];
    bool     want;
    bool     lowered;
    int      rc;
};
FreezeDdr gFreezeDdr;

// The DPU core clock (disp_cc_mdss_mdp_clk). The panel is asleep and no thread can program the DPU while frozen, and
// the MDSS power domain stays on, so the registers keep their contents with the clock stopped.
constexpr uint64_t kDispccMdpPhys = 0x09baa000ULL; // DISPCC 0x09ba2000 + 0x8000
constexpr uint32_t kMdpCbcr       = 0x010u;
constexpr uint32_t kCbcrOff       = 1u << 31;

struct FreezeMdp {
    uint32_t saved;
    bool     want;
    bool     stopped;
    bool     cold;     // the whole display is off already (kern.opd2515.disp_cold)
    int      rc;
};
FreezeMdp gFreezeMdp;
volatile uint8_t *gDispcc = nullptr;

bool mdpWait(uint32_t off) {
    for (uint32_t i = 0; i < 500u; ++i) {
        if ((lpmRd32(gDispcc, kMdpCbcr) & kCbcrOff) == off) return true;
        IODelay(2);
    }
    return false;
}

void gicdSync() {
    for (uint32_t i = 0; i < 100000u && (lpmRd32(gGicd, kGicdCtlr) & kGicdRwp) != 0u; ++i) {}
}

// Wake sources that reach the CPUs through the PDC: the power key's interrupt, and the RSC's wake timer.
struct FreezeWake {
    bool     want;
    bool     rail;
    bool     ufs;
    bool     railSent;
    bool     remote;
    bool     net;
    int      ufsRc;    // 1 not asked for, 0 the storage link slept, <0 it stayed up
    int      rc;       // 1 not asked for, 0 armed, <0 the key interrupt could not be armed
    uint32_t irqs;
    uint32_t idle;     // of these, the ones raised without a power key event at the PMIC
    uint32_t status;   // what the PMIC reported with the last one
};
FreezeWake gFreezeWake;
constexpr uint32_t kFreezeIdleIrqs = 64u;

void pdcEnable(uint32_t pin, bool on) {
    const uint32_t cfg = kPdcCfg + 4u * pin;
    if (lpmRd32(gPdc, kPdcVersion) >= kPdcVersion32) {
        lpmWr32(gPdc, cfg, kPdcLevelHigh | (on ? kPdcCfgEnable : 0u));
        return;
    }
    const uint32_t bank = kPdcEnableBank + 4u * (pin / 32u), bit = 1u << (pin % 32u), v = lpmRd32(gPdc, bank);
    lpmWr32(gPdc, cfg, (lpmRd32(gPdc, cfg) & ~7u) | kPdcLevelHigh);
    lpmWr32(gPdc, bank, on ? v | bit : v & ~bit);
}

// Same priority and target as an SPI the kernel uses, level triggered.
void wakeSpiEnable(bool on) {
    constexpr uint32_t id = kIntidSpmi0, word = id / 32u, bit = 1u << (id % 32u);
    if (!on) {
        lpmWr32(gGicd, kGicdIcenabler + 4u * word, bit);
        gicdSync();
        return;
    }
    uint32_t like = 0u;
    for (uint32_t w = 1; w < gGicdWordCount && like == 0u; ++w) {
        if (gGicdSaved[w] != 0u) like = 32u * w + static_cast<uint32_t>(__builtin_ctz(gGicdSaved[w]));
    }
    if (like == 0u) return;
    const uint32_t prio = (lpmRd32(gGicd, kGicdPriority + (like & ~3u)) >> (8u * (like & 3u))) & 0xffu;
    const uint32_t old = lpmRd32(gGicd, kGicdPriority + (id & ~3u));
    lpmWr32(gGicd, kGicdPriority + (id & ~3u), (old & ~(0xffu << (8u * (id & 3u)))) | (prio << (8u * (id & 3u))));
    const uint32_t cfg = lpmRd32(gGicd, kGicdConfig + 4u * (id / 16u));
    lpmWr32(gGicd, kGicdConfig + 4u * (id / 16u), cfg & ~(3u << (2u * (id % 16u))));
    const uint64_t me = __builtin_arm_rsr64("MPIDR_EL1") & 0xffffffULL; // the loop runs on the boot CPU
    lpmWr32(gGicd, kGicdRouter + 8u * id, static_cast<uint32_t>(me));
    lpmWr32(gGicd, kGicdRouter + 8u * id + 4u, 0u);
    lpmWr32(gGicd, kGicdIsenabler + 4u * word, bit);
}

struct RscIo {
    uint32_t rd(uint32_t off) { return lpmRd32(gRsc, off); }
    void wr(uint32_t off, uint32_t v) { lpmWr32(gRsc, off, v); }
};

void railOn(uint32_t count) {
    RscIo io;
    const unsigned votes = opd2515_rpmh_votes(gVoteAddr, gVoteVal, 96u);
    gDeepFreeze.waited = gDeepWait;
    railSetsWrite(io, gRail, count, gDeepWait, [votes](const RailVote &r) { return railWakeVote(r, gVoteAddr, gVoteVal, votes); });
    gDeepFreeze.rails = count;
}

void railOff() {
    RscIo io;
    railSetsOff(io, gDeepFreeze.waited);
}

// After the cores stood still in a deep sleep, before anything else is touched: the RSC sends the wake votes while the cores come up, and the buses and rails
// behind them must stand first. Votes that do not complete, or of which nothing is reported, are sent once more from here and answered. Without CX and MX
// nothing can go on.
__attribute__((noinline))
void deepVotesBack() {
    RscIo io;
    DeepFreeze &f = gDeepFreeze;
    const uint32_t all = f.rails >= 32u ? ~0u : (1u << f.rails) - 1u;
    uint32_t sent = 0u, done = 0u, votes = opd2515_deep::kVotesPending;
    for (uint32_t i = 0; i < 1000u && votes == opd2515_deep::kVotesPending; ++i) {
        if (i != 0u) IODelay(10);
        railSetsSeen(io, f.rails, &sent, &done);
        votes = opd2515_deep::votesState(f.doneBefore, sent, done, all);
    }
    const bool again = votes != opd2515_deep::kVotesDone;
    if (votes == opd2515_deep::kVotesPending) votes = opd2515_deep::kVotesRepaired;
    if (votes == opd2515_deep::kVotesNotSent) votes = opd2515_deep::kVotesAnswered;
    if (votes > f.votes) f.votes = votes;
    if (!again) return;
    const uint32_t addrs[3] = { kRpmhCx, kRpmhMx, kRpmhMmcx }, vals[3] = { gDeep.cx, gDeep.mx, kMmcxWake };
    if (opd2515_rpmh_vote_held(addrs, vals, f.mmcx ? 3u : 2u) != 0) sm8845_usbcon_psci_reset();
}

// Before each stop of the cores, and the first thing after it.
__attribute__((noinline))
void coresStop(uint64_t cval) {
    if (gDeep.on && gFreezeWake.railSent) {
        RscIo io;
        uint32_t sent = 0u;
        railSetsSeen(io, gDeepFreeze.rails, &sent, &gDeepFreeze.doneBefore);
    }
    const uint64_t now = __builtin_arm_rsr64("CNTVCT_EL0"), frq = __builtin_arm_rsr64("CNTFRQ_EL0");
    gNap.lie(Watchdog(), gTurns.held, gDeepFreeze.stopDog, cval > now ? (cval - now) * 1000u / frq : 0u);
}

void coresRun() {
    if (gNap.up(Watchdog(), gTurns.held) && gDeep.on && gFreezeWake.railSent) deepVotesBack();
}

void wakeSpiClear() {
    lpmWr32(gGicd, kGicdIcpendr + 4u * (kIntidSpmi0 / 32u), 1u << (kIntidSpmi0 % 32u));
    gicdSync();
}

void wakeKeyArm() {
    gFreezeWake.rc = opd2515_buttons_wake_arm();
    if (gFreezeWake.rc != 0) return;
    pdcEnable(kPdcPinSpmi0, true);
    wakeSpiClear();
    wakeSpiEnable(true);
}

void freezeArm(uint64_t cval) {
    if (gFreezeWake.want) {
        lpmWr32(gRsc, kRscNextWakeLo, static_cast<uint32_t>(cval));
        lpmWr32(gRsc, kRscNextWakeHi, rscNextWakeHi(cval));
    }
    coresStop(cval);
}

// The distributor is virtual: a delivered interrupt stays pending, whatever GICD_ICPENDR is told, until it is acknowledged
// and ended here. The PMIC side is cleared in between, so that the line is low when the interrupt ends.
void irqEnd(uint32_t id) {
    const uint32_t got = static_cast<uint32_t>(__builtin_arm_rsr64("S3_0_C12_C12_0") & 0xffffffu); // ICC_IAR1_EL1
    if (got == id) {
        __builtin_arm_wsr64("S3_0_C12_C12_1", got); // ICC_EOIR1_EL1
        __asm__ volatile("isb");
    }
}

int freezeIrq(uint32_t id) {
    coresRun();
    if (gFreezeWake.net && id == kIntidWifiCe2) {
        irqEnd(id);
        return 0; // ends the sleep
    }
    if (id == kIntidIpcc) opd2515_wakes_ipcc(); // ends it too, and stays pending for its handler
    if (!gFreezeWake.want || id != kIntidSpmi0) return 0;
    const uint32_t got = static_cast<uint32_t>(__builtin_arm_rsr64("S3_0_C12_C12_0") & 0xffffffu); // ICC_IAR1_EL1
    gFreezeWake.irqs++;
    gFreezeWake.status = opd2515_buttons_wake_status();
    // The line may be reported without a key event. Those do not wake, up to a limit so that a stuck line cannot hang the loop.
    const bool idle = gFreezeWake.status == 0u && opd2515_buttons_power_level() != 1 && gFreezeWake.idle < kFreezeIdleIrqs;
    if (idle) {
        gFreezeWake.idle++;
    } else {
        (void)opd2515_buttons_wake_ack();
        wakeSpiEnable(false);
        freezeKeyIrq(gFreezeKey);
    }
    if (got == id) {
        __builtin_arm_wsr64("S3_0_C12_C12_1", got); // ICC_EOIR1_EL1
        __asm__ volatile("isb");
    }
    return 1;
}

void freezeLowerDdr() {
    FreezeDdr &d = gFreezeDdr;
    if (!d.want) return;
    if (sm8845_ufs_get_inflight() != 0u) {
        d.rc = -16;
        return;
    }
    d.lowered = true;
    d.rc = opd2515_rpmh_vote_held(&d.addr[0], &d.low[0], 1u);
    if (d.rc == 0) d.rc = opd2515_rpmh_vote_held(&d.addr[1], &d.low[1], 1u);
}

// Everything the system runs from is behind this link.
void freezeUfsBack() {
    int rc = -1;
    for (uint32_t t = 0; rc != 0 && t < 3u; ++t) rc = sm8845_ufs_hibern8(false);
    if (rc != 0) panic("opd2515-lpm: the UFS link did not leave HIBERN8 after the freeze (rc=%d)", rc);
}

struct FreezeClk {
    uint32_t groups;
    uint32_t late;                         // branches that did not report a stop
    uint32_t saved[kGccGateCount];
    uint32_t running[(kGccBranchCount + 31u) / 32u]; // what still ran at the end of the sleep
    uint32_t lateVal[4];                             // the first late branches' registers at that time
};
FreezeClk gFreezeClk;

bool clkWait(uint32_t offset, bool off) {
    for (uint32_t i = 0; i < 200u; ++i) {
        if (((lpmRd32(gGcc, offset) >> 31) != 0u) == off) return true;
        IODelay(1);
    }
    return false;
}

__attribute__((noinline))
void clkStop() {
    FreezeClk &c = gFreezeClk;
    c.groups = gGcc ? gccGroupsAllowed(gClkWanted, gFreezeWake.ufsRc == 0, gFreezeMdp.stopped || gFreezeMdp.cold, gClkUsbHalted) : 0u;
    if (c.groups == 0u) return;
    if ((c.groups & kGccBus) != 0u) opd2515_bt_uart_stop();
    for (uint32_t i = 0; i < kGccGateCount; ++i) {
        const GccGate &g = kGccGates[i];
        if ((g.group & c.groups) == 0u) continue;
        c.saved[i] = lpmRd32(gGcc, g.offset);
        if ((c.saved[i] & g.mask) == 0u) continue;
        lpmWr32(gGcc, g.offset, c.saved[i] & ~g.mask);
        if (g.branch && !clkWait(g.offset, true)) c.late |= 1u << i;
    }
}

__attribute__((noinline))
void clkStart() {
    FreezeClk &c = gFreezeClk;
    if (c.groups != 0u) {
        for (uint32_t i = 0; i < kGccBranchCount; ++i) {
            if ((lpmRd32(gGcc, kGccBranches[i]) >> 31) == 0u) c.running[i / 32u] |= 1u << (i % 32u);
        }
        for (uint32_t i = 0, n = 0; i < kGccGateCount && n < 4u; ++i) {
            if ((c.late >> i) & 1u) c.lateVal[n++] = lpmRd32(gGcc, kGccGates[i].offset);
        }
    }
    for (uint32_t n = kGccGateCount; c.groups != 0u && n-- > 0u;) {
        const GccGate &g = kGccGates[n];
        if ((g.group & c.groups) == 0u || (c.saved[n] & g.mask) == 0u) continue;
        lpmWr32(gGcc, g.offset, c.saved[n]);
        if (!g.branch) IODelay(g.group == kGccPll ? 200u : 5u);
        else if (!clkWait(g.offset, false) && g.group == kGccUfs) panic("opd2515-lpm: storage clock 0x%x did not restart", g.offset);
    }
    if ((c.groups & kGccBus) != 0u) opd2515_bt_uart_start();
}

__attribute__((noinline))
void clkPrint() {
    const FreezeClk &c = gFreezeClk;
    if (gClkWanted == 0u) return;
    sm8845_usbcon_printf("[lpm] clk groups=0x%x late=0x%x (%08x %08x %08x %08x) running:", c.groups, c.late,
                         c.lateVal[0], c.lateVal[1], c.lateVal[2], c.lateVal[3]);
    for (uint32_t i = 0; i < kGccBranchCount; ++i) {
        if ((c.running[i / 32u] >> (i % 32u)) & 1u) sm8845_usbcon_printf(" %05x", kGccBranches[i]);
    }
    sm8845_usbcon_printf("\r\n");
}

void freezeQuiesce() {
    for (uint32_t w = 1; w < gGicdWordCount; ++w) {
        gGicdSaved[w] = lpmRd32(gGicd, kGicdIsenabler + 4u * w);
        if (gGicdSaved[w] != 0u) lpmWr32(gGicd, kGicdIcenabler + 4u * w, gGicdSaved[w]);
    }
    gicdSync();
    if (gFreezeWake.want) wakeKeyArm();
    if (gFreezeWake.remote) lpmWr32(gGicd, kGicdIsenabler + 4u * (kIntidIpcc / 32u), 1u << (kIntidIpcc % 32u));
    if (gFreezeWake.net) lpmWr32(gGicd, kGicdIsenabler + 4u * (kIntidWifiCe2 / 32u), 1u << (kIntidWifiCe2 % 32u));
    FreezeMdp &m = gFreezeMdp;
    if (m.want) {
        m.saved = lpmRd32(gDispcc, kMdpCbcr);
        if ((m.saved & 1u) != 0u) {
            m.stopped = true;
            lpmWr32(gDispcc, kMdpCbcr, m.saved & ~1u);
            m.rc = mdpWait(kCbcrOff) ? 0 : -60;
        }
    }
    freezeLowerDdr();
    if (gFreezeWake.ufs) {
        gFreezeWake.ufsRc = sm8845_ufs_hibern8(true);
        if (gFreezeWake.ufsRc != 0 && gFreezeWake.ufsRc != -16) freezeUfsBack();
    }
    // Read here, where no thread can bring the display back any more. mmcx is the last vote.
    const bool cold = opd2515_dpu_is_cold(), mmcx = gDeep.on && gDeep.mmcx;
    const uint32_t rails = mmcx && !cold ? gRailCount - 1u : gRailCount;
    gFreezeWake.railSent = gFreezeWake.rail && railAllowed(gRail, rails, gFreezeWake.ufsRc == 0, mmcx && cold);
    clkStop();
    if (gFreezeWake.railSent) {
        gDeepFreeze.mmcx = mmcx && cold;
        railOn(rails); // after the memory votes: the wake set restores what stands now
        if (gDeep.on && gDeep.buses) gDeep.kept = true;
    }
}

int freezePoll() {
    coresRun();
    const int level = opd2515_buttons_power_level();
    return static_cast<int>(freezeKeyPoll(gFreezeKey, level >= 0, level == 1));
}

void freezeActive() {
    coresRun();
    if (gFreezeWake.net) lpmWr32(gGicd, kGicdIcenabler + 4u * (kIntidWifiCe2 / 32u), 1u << (kIntidWifiCe2 % 32u));
    if (gFreezeWake.railSent) railOff();
    clkStart();
    if (gFreezeWake.want) {
        lpmWr32(gRsc, kRscNextWakeHi, 0u);
        wakeSpiEnable(false);
        opd2515_buttons_wake_disarm();
        pdcEnable(kPdcPinSpmi0, false);
        wakeSpiClear();
    }
    FreezeDdr &d = gFreezeDdr;
    for (uint32_t i = 0; d.lowered && i < 2u; ++i) {
        int rc = -1;
        for (uint32_t t = 0; rc != 0 && t < 5u; ++t) rc = opd2515_rpmh_vote_held(&d.addr[i], &d.high[i], 1u);
        if (rc != 0) panic("opd2515-lpm: DDR vote %u not restored after the freeze (rc=%d)", i, rc);
    }
    if (gFreezeWake.ufsRc == 0) freezeUfsBack();
    if (gFreezeMdp.stopped) {
        lpmWr32(gDispcc, kMdpCbcr, gFreezeMdp.saved);
        if (!mdpWait(0u)) panic("opd2515-lpm: the DPU clock did not restart after the freeze");
    }
    for (uint32_t w = 1; w < gGicdWordCount; ++w) {
        if (gGicdSaved[w] != 0u) lpmWr32(gGicd, kGicdIsenabler + 4u * w, gGicdSaved[w]);
    }
    gicdSync();
}

const struct opd2515_s2idle_ops kFreezeOps = { freezeQuiesce, freezePoll, freezeActive, freezeArm, freezeIrq };

} // namespace

static bool mapGicd() {
    if (gGicd) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(kGicdPhys, 0x10000);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!map) return false;
    volatile uint8_t *va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    const uint32_t words = (lpmRd32(va, kGicdTyper) & 31u) + 1u;
    gGicdWordCount = words < kGicdWords ? words : kGicdWords;
    gGicd = va;
    return true;
}

// Ends a Wi-Fi interrupt left from before this sleep; it would end the sleep at once. Call before the chip suspends.
// Returns whether there was one.
extern "C" bool opd2515_lpm_net_drain(void) {
    if (!mapGicd()) return false;
    constexpr uint32_t id = kIntidWifiCe2, word = 4u * (id / 32u), bit = 1u << (id % 32u);
    const boolean_t on = ml_set_interrupts_enabled(FALSE);
    const uint32_t route = lpmRd32(gGicd, kGicdRouter + 8u * id);
    lpmWr32(gGicd, kGicdRouter + 8u * id, static_cast<uint32_t>(__builtin_arm_rsr64("MPIDR_EL1") & 0xffffffULL));
    // Edge triggered, as in live.dts: the chip writes to the GIC's doorbell once and never withdraws a level.
    const uint32_t cfg = kGicdConfig + 4u * (id / 16u);
    lpmWr32(gGicd, cfg, lpmRd32(gGicd, cfg) | (2u << (2u * (id % 16u))));
    lpmWr32(gGicd, kGicdIcpendr + word, bit);
    lpmWr32(gGicd, kGicdIsenabler + word, bit);
    gicdSync();
    bool left = false;
    for (uint32_t i = 0; i < 20u && !left; ++i) {
        __asm__ volatile("isb");
        left = (__builtin_arm_rsr64("S3_0_C12_C12_2") & 0xffffffu) == id; // ICC_HPPIR1_EL1
        if (left) irqEnd(id);
        else IODelay(1);
    }
    lpmWr32(gGicd, kGicdIcenabler + word, bit);
    gicdSync();
    lpmWr32(gGicd, kGicdRouter + 8u * id, route);
    (void)ml_set_interrupts_enabled(on);
    return left;
}

extern "C" bool opd2515_buttons_screen_hold_off(void);
extern "C" void opd2515_buttons_screen_unhold(void);

// Returns -15 while the panel is on and -16 while an external display is on. ddr: { LLCC, DDR } x { address, low vote, high vote }, or null to leave the votes
// alone. ddrRc: 1 not asked for, 0 lowered, <0 not lowered.
extern "C" int opd2515_lpm_freeze(uint32_t sec, uint64_t out[6], const uint32_t ddr[2][3], int *ddrRc,
                                  int stopMdp, int *mdpRc, uint32_t wake) {
    if (!opd2515_buttons_power_ready()) return -10;
    gFreezeWake = {};
    gFreezeWake.want = (wake & 1u) != 0u;
    gFreezeWake.rail = (wake & 2u) != 0u && gRailCount != 0u;
    gFreezeWake.ufs = (wake & 4u) != 0u;
    gFreezeWake.remote = (wake & 8u) != 0u;
    gFreezeWake.net = (wake & 16u) != 0u;
    gFreezeWake.ufsRc = 1;
    gFreezeWake.rc = 1;
    if (wake != 0u && (!opd2515_buttons_wake_ready() || !mapBlock(kPdcPhys, &gPdc) || !mapBlock(kApssRscPhys, &gRsc))) return -13;
    if (!mapGicd()) return -11;
    if (stopMdp && !gDispcc) {
        IODeviceMemory *mem = IODeviceMemory::withRange(kDispccMdpPhys, 0x1000);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) return -12;
        gDispcc = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    }
    gFreezeClk = {};
    if (gClkWanted != 0u) (void)mapGcc();
    gFreezeMdp = {};
    gFreezeMdp.want = stopMdp != 0;
    gFreezeMdp.rc = 1;
    gFreezeKey = {};
    gFreezeDdr = {};
    gFreezeDdr.rc = 1;
    if (ddr) {
        for (uint32_t i = 0; i < 2u; ++i) {
            gFreezeDdr.addr[i] = ddr[i][0];
            gFreezeDdr.low[i]  = ddr[i][1];
            gFreezeDdr.high[i] = ddr[i][2];
        }
        gFreezeDdr.want = true;
        gFreezeDdr.rc = -22;
    }
    // Turning the panel off also stops the external display, in a worker. Its stream reads memory through the same DPU clock.
    for (uint32_t t = 0; opd2515_dpout_is_hw_on() && t < 200u; ++t) IOSleep(10);
    // The link takes the freeze's HIBERN8 command only with the controller's own idle timer off.
    if (sm8845_ufs_auto_hibern8_hold(true) != 0) {
        gFreezeWake.ufs = false;
        gFreezeWake.ufsRc = -17;
    }
    // No request may be in flight in the RSC while its sleep sets are written or its low votes are sent.
    if (opd2515_rpmh_hold() != 0) {
        (void)sm8845_ufs_auto_hibern8_hold(false);
        return -14;
    }
    // The DPU reads memory while the panel is on. Without its clock and with the memory in self-refresh, that stalls the SoC.
    if (!opd2515_buttons_screen_hold_off()) {
        opd2515_rpmh_unhold();
        (void)sm8845_ufs_auto_hibern8_hold(false);
        return -15;
    }
    if (opd2515_dpout_is_hw_on()) {
        opd2515_buttons_screen_unhold();
        opd2515_rpmh_unhold();
        (void)sm8845_ufs_auto_hibern8_hold(false);
        sm8845_usbcon_printf("[lpm] no freeze: the external display is still on\r\n");
        return -16;
    }
    if (opd2515_dpu_is_cold()) {
        gFreezeMdp.cold = true;
        gFreezeMdp.want = false;
    }
    const uint32_t ms = clampFreezeSec(sec) * 1000u;
    const bool stopDog = gDeepFreeze.stopDog;
    gDeepFreeze = {};
    gDeepFreeze.stopDog = stopDog;
    gNap = {};
    wdtTake(ms);
    const int rc = opd2515_s2idle_enter(ms, gFreezeWake.want ? ms : kFreezePollMs, &kFreezeOps, out);
    wdtGiveBack();
    opd2515_buttons_screen_unhold();
    opd2515_rpmh_unhold();
    (void)sm8845_ufs_auto_hibern8_hold(false);
    if (wake != 0u) {
        sm8845_usbcon_printf("[lpm] key interrupt rc=%d count=%u idle=%u status=0x%x left=%u last=%llu rails=%u ufs=%d\r\n", gFreezeWake.rc,
                             gFreezeWake.irqs, gFreezeWake.idle, gFreezeWake.status,
                             (lpmRd32(gGicd, kGicdIspendr + 4u * (kIntidSpmi0 / 32u)) >> (kIntidSpmi0 % 32u)) & 1u,
                             (unsigned long long)out[4], gFreezeWake.railSent ? gDeepFreeze.rails : 0u, gFreezeWake.ufsRc);
    }
    clkPrint();
    *ddrRc = gFreezeDdr.rc;
    *mdpRc = gFreezeMdp.rc;
    return rc;
}

// ---- For Opd2515DeepSleep.cpp ----

// 1: the PCIe power state manager has given up its vote for CX, 0: it has not. The two words stay until the tablet restarts.
__attribute__((noinline))
static bool pcieSmRelease() {
    if (!mapGcc() || !pcieSmReachable(lpmRd32(gGcc, kPcie0Domain))) return false;
    IODeviceMemory *mem = IODeviceMemory::withRange(kPcieSmPhys, 0x2000);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!map) return false;
    volatile uint8_t *sm = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    lpmWr32(sm, kPcieSmPwrCtrl, 1u);
    lpmWr32(sm, kPcieSmPwrMask, 1u);
    const bool ok = lpmRd32(sm, kPcieSmPwrCtrl) == 1u && lpmRd32(sm, kPcieSmPwrMask) == 1u;
    map->release();
    return ok;
}

// The addresses, and the corner that both rails have while WPSS starts (0x180: cx-uV-uA and mx-uV-uA in live.dts).
__attribute__((noinline))
static bool deepResolve() {
    for (uint32_t i = 0; i < kDeepBuses; ++i) {
        uint32_t addr = 0u;
        if (opd2515_cmddb_lookup(kDeepBusNames[i], &addr) != 0 || (addr >> 16) != 5u) return false;
        gDeep.addr[i] = addr;
    }
    uint32_t cx = 0u, mx = 0u, mmcx = 0u;
    if (opd2515_cmddb_arc_level("cx.lvl", 0x180u, &cx, &gDeep.cx) != 0 || opd2515_cmddb_arc_level("mx.lvl", 0x180u, &mx, &gDeep.mx) != 0 ||
        opd2515_cmddb_lookup("mmcx.lvl", &mmcx) != 0) return false;
    return cx == kRpmhCx && mx == kRpmhMx && mmcx == kRpmhMmcx && gDeep.cx != 0u && gDeep.mx != 0u &&
           opd2515_rpmh_vote_zero(kDeepLeave, sizeof(kDeepLeave) / sizeof(kDeepLeave[0])) == 0;
}

// What lasts until the tablet restarts, each part once. Returns the ones of `parts` that are done. rails: whether the votes are ready;
// dump: what a bite of the watchdog finds (opd2515_sleep_dog::DumpOff).
extern "C" uint32_t opd2515_lpm_deep_prepare(uint32_t parts, bool *rails, uint32_t *dump) {
    using namespace opd2515_deep;
    static uint32_t done = 0u;
    const uint32_t dumpRc = dumpOffOnce();
    if ((parts & ~done & kPcieSm) != 0u && pcieSmRelease()) done |= kPcieSm;
    if ((parts & ~done & kAopCx) != 0u && opd2515_qmp_send("{class: cx_mol, res: cx, val: off}") == 0) done |= kAopCx;
    if (!gDeepReady) gDeepReady = deepResolve();
    *rails = gDeepReady;
    *dump = dumpRc;
    return done & parts;
}

// The votes of the sleep that begins now. mmcx only with the display switched off in order; every freeze checks that again.
extern "C" bool opd2515_lpm_deep_rails(uint32_t parts) {
    using namespace opd2515_deep;
    if (!gDeepReady) return false;
    gDeep.on = true;
    gDeep.buses = (parts & kBuses) != 0u;
    gDeep.nsp2 = (parts & kNsp2) != 0u;
    gDeep.mmcx = (parts & kMmcx) != 0u && opd2515_dpu_is_cold();
    gDeepWait = (parts & kWait) != 0u;
    gRailCount = railSystemSet(gRail, gDeep);
    return gDeep.mmcx == ((parts & kMmcx) != 0u);
}

extern "C" bool opd2515_lpm_deep_kept(void) { return gDeep.kept; }

// The watchdog for a deep sleep, from its first step to its last.
extern "C" bool opd2515_lpm_guard_hold(bool *canStop) {
    const WdtHold hold;
    return gTurns.hold(Watchdog(), canStop);
}

extern "C" void opd2515_lpm_guard_feed(void) {
    const WdtHold hold;
    if (gTurns.held) (void)dogSmc(dog::kPing, 0u, 0u);
}

extern "C" void opd2515_lpm_guard_release(void) {
    const WdtHold hold;
    if (gTurns.held) gTurns.release(Watchdog());
}

// Whether the timer stands during the next freeze.
extern "C" void opd2515_lpm_guard_stop_next(bool stop) { gDeepFreeze.stopDog = stop; }

// Of the last freeze: votes sent, whether mmcx was among them, and opd2515_deep::Votes.
extern "C" uint32_t opd2515_lpm_deep_last(bool *mmcx, uint32_t *votes) {
    *mmcx = gDeepFreeze.mmcx;
    *votes = gDeepFreeze.votes;
    return gDeepFreeze.rails;
}

extern "C" bool opd2515_lpm_clk_wants_usb(void) {
    return (gClkWanted & kGccUsb) != 0u;
}

extern "C" void opd2515_lpm_clk_usb_halted(bool halted) {
    gClkUsbHalted = halted;
}

extern "C" void opd2515_lpm_init(void) {
    if (gLpm.inited) return;
    gLpm.inited   = true;
    gWdtLock      = IOLockAlloc();
    gDumpLock     = IOLockAlloc();
    gLpm.workCall = thread_call_allocate(onWork, nullptr);
    if (!gLpm.workCall) return;
    sm8845_usbcon_register_cmd(cmdLpm);
    uint32_t want = dog::kAwakeDefault;
    (void)PE_parse_boot_argn("opd-dog", &want, sizeof(want));
    if (dog::awakeAutoDue(want, false) && (gWdtAutoCall = thread_call_allocate(wdtAuto, nullptr)) != nullptr) {
        uint64_t at = 0;
        nanoseconds_to_absolutetime(static_cast<uint64_t>(dog::kAwakeAfterS) * 1000000000ULL, &at);
        (void)thread_call_enter_delayed(gWdtAutoCall, at); // since the start: mach time counts from it
    }
}

// kern.opd2515.watchdog: -1 asks, 0 or 1 switches the watchdog for the time awake. Returns whether it is on, or -1 when 1 was refused.
extern "C" int opd2515_lpm_watchdog(int want) {
    if (want >= 0 && !wdtSwitch(want != 0, true)) return -1;
    return wdtWanted() ? 1 : 0;
}

// kern.opd2515.poll_grid: 0 = off, 1 = with a still picture, 2 = with the screen off as well.
extern "C" { volatile uint32_t opd2515_poll_grid = 0u, opd2515_poll_grid_enters = 0u; }

extern "C" uint32_t opd2515_quiet_delay_ms(uint32_t mult) {
    const uint32_t grid = __atomic_load_n(&gLpm.gridMs, __ATOMIC_ACQUIRE);
    if (grid == 0u) return 0u;
    const uint64_t now = lpmNowMs();
    if (static_cast<uint32_t>(now) - __atomic_load_n(&gLpm.gridAtMs, __ATOMIC_ACQUIRE) > kQuietStaleMs) return 0u;
    return gridDelayMs(now, grid * mult);
}

extern "C" void opd2515_quiet_tick(uint32_t busiestPm, int uiBusy, int off) {
    const uint64_t now = lpmNowMs();
    const uint32_t grid = quietStep(gLpm.quiet, now, __atomic_load_n(&opd2515_poll_grid, __ATOMIC_ACQUIRE), busiestPm, uiBusy != 0,
                                    off != 0);
    __atomic_store_n(&gLpm.gridAtMs, static_cast<uint32_t>(now), __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&gLpm.gridMs, grid, __ATOMIC_ACQ_REL) == grid) return;
    if (grid != 0u) __atomic_fetch_add(&opd2515_poll_grid_enters, 1u, __ATOMIC_RELAXED);
    sm8845_usbcon_set_grid(grid * 2u);
}

extern "C" void opd2515_lpm_set_sleeping(int sleeping) {
    __atomic_store_n(&gLpm.sleeping, sleeping ? 1u : 0u, __ATOMIC_RELEASE);
}

extern "C" int opd2515_lpm_is_sleeping(void) {
    return __atomic_load_n(&gLpm.sleeping, __ATOMIC_ACQUIRE) ? 1 : 0;
}
