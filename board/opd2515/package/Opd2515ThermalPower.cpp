// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P):
//   - Stage 7A.1/7A.3: TSENS-v2 49-sensor telemetry, 12 ms predictive thermal ceiling,
//     8.8" OPD2515 shell-temperature gears, IOPMrootDomain thermal pressure warning,
//     and hard emergency overtemp shutdown (Die >= 120 C x 8 ticks / 96 ms or Battery >= 70 C x 2).
//   - Stage 7B.1/7B.2: SCMI 0x13 Perf/Prime discovery, FastChannel writes (pdp0/pdp1 TX),
//     12 ms dynamic CPU governor with UI Floor Boost & 3.80 GHz Prime Boost (DEFAULT OFF at boot).
//   - Unified `sys snap` atomic telemetry line.
//
// Safety invariants:
//   - NEVER writes to RX block 0x17610000 or performs 64-bit RMW; strictly ISV=1 32-bit ldr/str.
//   - Governor & active thermal throttling default OFF at boot (hot-toggle first via `freq gov on` / `thermal gov on`).
//   - Gate A compliant: all functions strictly <= 512 B stack frame, zero weak imports.

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <string.h>

#include "Opd2515PowerProto.h"
#include "Opd2515HwMon.h"
#include "Opd2515Lpm.h"
#include "Opd2515LpmProto.h"
#include "Opd2515DeepSleepProto.h"
#include "Opd2515WakeSource.h"

using namespace opd2515_power;
extern "C" int opd2515_buttons_is_screen_off(void);
extern "C" int opd2515_buttons_is_sleep_paced(void);

typedef struct processor *processor_t;
#define OPD_PROCESSOR_NULL ((processor_t)0)

extern "C" {
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_write_atomic(const char *buf, uint32_t len);
void sm8845_usbcon_set_quiet(uint32_t sec);

uint64_t opd2515_cpu_idle_mach(int cpu);
uint32_t opd2515_cluster_qos_mask(int cluster_id);
void     opd2515_sched_get_amp_status(uint32_t *mode, uint32_t *ready, uint32_t *p_pset);
unsigned int ml_get_cpu_count(void);
processor_t cpu_to_processor(int cpu);
processor_t thread_bind(processor_t processor);

void opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *out);
void opd2515_battery_refresh_now(void);
void opd2515_battery_dump(void);
void opd2515_battery_probe_susp_ro(void);
void opd2515_battery_probe_out_susp_ro(void);
void opd2515_battery_set_charge_limit(int enable, uint32_t limitPct);
void opd2515_battery_dump_charge_limit(void);
void opd2515_rtc_dump(void);
int  opd2515_rtc_sync(uint64_t unixSec);
void opd2515_spmi_dump_thermal_ntc_ro(void);
void opd2515_spmi_dump_thermal_ntc_live(void);
int  opd2515_spmi_adc5_read_shell_ntc(int32_t *outBoardDeciC, int32_t *outOledDeciC, uint8_t *outValidMask);
void sm8845_ufs_dump_diag(void);
void sm8845_ufs_run_bench(void);
int  sm8845_ufs_inject_busy(uint32_t count);
int  sm8845_ufs_inject_reset(bool timeout);
extern volatile uint32_t native_data_write_latched;
extern volatile uint64_t native_data_persist_errors;
uint64_t sm8845_ufs_get_io_ops(void);
uint32_t sm8845_ufs_get_inflight(void);
void sm8845_ufs_set_io_boost_hook(void (*fn)(void));
int  opd2515_battery_chg_suspend(uint32_t sec);
void opd2515_battery_chg_resume(void);
void opd2515_dpu_get_telemetry(Opd2515DpuTelemetry *out);
void opd2515_dpu_set_panel_sleep(int sleep);
void opd2515_touch_set_sleep(int sleep);
void opd2515_sensors_set_sleep(int sleeping);
void opd2515_penchg_set_screen_on(int on);
uint32_t opd2515_sensors_get_cb_fsr(void);
void opd2515_gpu_get_telemetry(Opd2515GpuTelemetry *out);
void opd2515_gpu_set_dcvs(int on);
void opd2515_gpu_set_ifpc(int on);
uint32_t opd2515_adsp_get_cb7_fsr(void);
int opd2515_rpmh_bcm_info(const char *name, uint32_t *out_addr, uint32_t *out_unit, uint32_t *out_width);
int opd2515_rpmh_bcm_vote(const char *name, uint32_t cmd, int quiet);

int  opd2515_wifi_chip_sleep(void);
int  opd2515_wifi_chip_sleep_again(void);
void opd2515_lpm_rail_system(void);
void opd2515_lpm_soc_ms(uint64_t ms[3]);
int  opd2515_usb_system_sleep(void);
void opd2515_wifi_wake_on_magic(bool on);
bool opd2515_lpm_net_drain(void);
void opd2515_usb_system_wake(void);
bool opd2515_lpm_clk_wants_usb(void);
void opd2515_lpm_clk_usb_halted(bool halted);
void opd2515_sys_sleep_set(int (*sleep)(void));
bool opd2515_sys_sleep_enabled(void);
bool opd2515_sys_asleep(void);
void opd2515_sys_sleep_set_dark(bool dark);
void opd2515_buttons_note_system_wake(void);
bool opd2515_audio_system_sleep(int sleep);
bool opd2515_mic_system_sleep(void);
int  opd2515_sensors_lid_closed(void);
uint32_t opd2515_battery_notifs(void);
bool opd2515_battery_asking(void);
void opd2515_wakes_sleep(bool begin);
uint32_t opd2515_wakes_format_last(char *buf, uint32_t cap);
uint32_t opd2515_battery_online_answers(uint32_t *online);
void opd2515_battery_system_sleep(int on);
void opd2515_battery_reports_off(int off);
uint32_t opd2515_battery_reports_off_replies(void);
uint32_t opd2515_battery_reports_on_replies(void);
uint32_t opd2515_battery_online_asks(void);
void opd2515_battery_msgs(opd2515_wake::BatteryMsgs *out);
int  opd2515_usb_is_own_bus(void);
int opd2515_fastchg_sleep(int on);
void opd2515_mic_system_wake(void);
uint64_t opd2515_buttons_screen_on_since(void);
uint64_t opd2515_buttons_key_off_since(void);
void opd2515_fb_notify_blank_suppressed(void);
void native_legacy_draw_kept_blank(void);
void opd2515_buttons_set_screen_off(int off, const char *reason);
bool opd2515_buttons_system_sleep(void);
void opd2515_buttons_cancel_display_request(void);
bool opd2515_buttons_follow_mac_display(bool on);
void opd2515_wifi_chip_wake(void);
int  opd2515_deep_begin(bool chargeEnded, bool usbHalted, bool net, bool test, uint32_t sec);
bool opd2515_deep_running(void);
uint32_t opd2515_deep_piece(uint32_t sec);
void opd2515_deep_piece_done(int rc, uint64_t sleptNs);
void opd2515_deep_wake(int disp);
int  opd2515_lpm_freeze(uint32_t sec, uint64_t out[6], const uint32_t ddr[2][3], int *ddrRc, int stopMdp, int *mdpRc,
                        uint32_t wake);
void opd2515_psci_idle_probe(uint32_t *out_ver, int32_t *out_susp_feat, int32_t *out_set_mode, int32_t *out_res);
int  opd2515_psci_idle_set_mode(uint32_t mode);
uint32_t opd2515_psci_idle_get_mode(void);
void opd2515_psci_idle_set_ui_until(uint64_t until_abs);
void opd2515_psci_idle_get_stats(uint64_t *wfi_cnt, uint64_t *c4_cnt, uint64_t *cl5_cnt, uint64_t *ss3_cnt,
                                 uint64_t *wfi_ns, uint64_t *c4_ns, uint64_t *cl5_ns, uint64_t *ss3_ns,
                                 uint64_t *fails, uint64_t *ui_skips, int32_t *last_err, uint32_t *osi);

extern volatile uint64_t opd2515_ui_swap_abs;
extern volatile uint64_t opd2515_ui_fast_swap_abs;
extern volatile uint32_t opd2515_ui_swap_mask;
extern volatile uint32_t opd2515_ui_swap_boost;
extern volatile uint64_t opd2515_ui_touch_abs;
extern volatile uint64_t opd2515_ui_hid_abs;
uint64_t opd2515_ui_driver_input_abs(void);
extern volatile uint32_t native_legacy_swap_accepted_count;

// kern.opd2515.thermal_blind: see blindAction().
volatile uint32_t opd2515_thermal_blind = 0u;
}

namespace {

static volatile uint32_t gUserCpuCapKhz[2]    = { 0u, 0u };         // runtime `freq cap <perf_mhz> <prime_mhz>` (0=off)
static volatile uint32_t gMcHotCapKhz[2]      = { 2800000u, 2500000u }; // Wave 1 T1.1 Balanced default (0/0 in Perf, 2500/2400 in Legacy)
static volatile uint8_t  gMcHotCapUserOverride = 0u;
static volatile uint32_t gLowPowerMac   = 0u;            // macOS Low Power Mode, written by opd-unlockd (kern.opd2515.low_power)
static volatile uint32_t gLowPowerForce = kLowPowerAuto; // `freq lowpower on|off|auto`

static bool lowPowerNow() {
    return lowPowerActive(__atomic_load_n(&gLowPowerMac, __ATOMIC_ACQUIRE) != 0u,
                          __atomic_load_n(&gLowPowerForce, __ATOMIC_ACQUIRE));
}

// Strict Gunyah EL2 ISV=1 single-instruction 32-bit aligned MMIO accessors
static inline uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v;
    volatile uint8_t *p = base + off;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}

static inline void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    volatile uint8_t *p = base + off;
    __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(p) : "memory");
}

static uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static uint64_t absDeltaMs(uint64_t a, uint64_t b) {
    if (a <= b) return 0ULL;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(a - b, &ns);
    return ns / 1000000ULL;
}

static void psciSystemOff() {
    register uint64_t x0 __asm__("x0") = 0x84000008ULL; // PSCI SYSTEM_OFF
    register uint64_t x1 __asm__("x1") = 0ULL;
    register uint64_t x2 __asm__("x2") = 0ULL;
    register uint64_t x3 __asm__("x3") = 0ULL;
    __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
}

static IOMemoryMap *mapDevicePage(uint64_t phys, volatile uint8_t **outVa) {
    IODeviceMemory *dm = IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(phys), 0x1000u);
    if (!dm) return nullptr;
    IOMemoryMap *m = dm->map(kIOMapAnywhere | kIOMapInhibitCache);
    dm->release();
    if (!m) return nullptr;
    *outVa = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
    return m;
}

// ============================================================================
// 1. TSENS-v2 State (static .bss — keeps stack tiny)
// ============================================================================
struct TsensState {
    bool              mapped;
    IOMemoryMap      *maps[kTsensCtrlCount];
    volatile uint8_t *va[kTsensCtrlCount];
    int32_t           grid[kTsensCtrlCount][kTsensMaxSensors];
    TsensSummary      last;
    volatile int32_t  cachedGpuDeciC;
    volatile int32_t  cachedOverallDeciC;
    uint64_t          lastReadMs;
};

static TsensState gTsens = {};

static bool tsensEnsureMapped() {
    if (gTsens.mapped) return true;
    uint32_t ok = 0;
    for (uint32_t c = 0; c < kTsensCtrlCount; ++c) {
        if (!gTsens.va[c]) {
            gTsens.maps[c] = mapDevicePage(kTsensCtrls[c].tmPhys, &gTsens.va[c]);
        }
        if (gTsens.va[c]) ok++;
    }
    gTsens.mapped = (ok > 0u);
    return gTsens.mapped;
}

__attribute__((noinline))
static void tsensReadAll() {
    if (!tsensEnsureMapped()) {
        for (uint32_t c = 0; c < kTsensCtrlCount; ++c)
            for (uint32_t i = 0; i < kTsensMaxSensors; ++i) gTsens.grid[c][i] = kTsensInvalidDeciC;
        tsensSummarize(gTsens.grid, &gTsens.last);   // no temperature, instead of 0 C
        return;
    }
    for (uint32_t c = 0; c < kTsensCtrlCount; ++c) {
        volatile uint8_t *base = gTsens.va[c];
        const uint32_t n = kTsensCtrls[c].numSensors;
        for (uint32_t i = 0; i < kTsensMaxSensors; ++i) {
            if (!base || i >= n) {
                gTsens.grid[c][i] = kTsensInvalidDeciC;
                continue;
            }
            const uint32_t off = kTsensTmStatusOff + i * 4u;
            uint32_t r0 = mmioRd32(base, off);
            uint32_t r1 = (r0 & kTsensTrdyBit) ? r0 : mmioRd32(base, off);
            uint32_t r2 = ((r0 & kTsensTrdyBit) || (r1 & kTsensTrdyBit) || ((r0 & 0xfffu) == (r1 & 0xfffu)))
                              ? r1
                              : mmioRd32(base, off);
            gTsens.grid[c][i] = tsensResolveReads(r0, r1, r2, nullptr);
        }
    }
    tsensSummarize(gTsens.grid, &gTsens.last);
    gTsens.lastReadMs = nowMs();
    __atomic_store_n(&gTsens.cachedGpuDeciC, gpuTempDeciC(gTsens.last.gpuMaxDeciC, gTsens.last.overallMaxDeciC,
                                                          __atomic_load_n(&opd2515_thermal_blind, __ATOMIC_ACQUIRE)), __ATOMIC_RELEASE);
    __atomic_store_n(&gTsens.cachedOverallDeciC, gTsens.last.overallMaxDeciC, __ATOMIC_RELEASE);
}

static void fmtDeci(int32_t d, int32_t &whole, int32_t &frac) {
    if (d <= kTsensInvalidDeciC) { whole = 0; frac = 0; return; }
    whole = d / 10;
    frac = (d < 0 ? -d : d) % 10;
}

// ============================================================================
// 2. SCMI 0x13 State (PDP0 TX + PDP1 TX FastChannel; NEVER touches RX 0x17610000!)
// ============================================================================
constexpr uint64_t kKnownFcChan[kScmiMaxDomains] = { 0x19980118ULL, 0x1a980118ULL };
constexpr uint64_t kKnownFcDb[kScmiMaxDomains]   = { 0x1998011cULL, 0x1a98011cULL };

struct ScmiDomainState {
    bool                discovered;
    bool                attrRead;
    bool                levelsWhole;
    ScmiPerfDomainAttr  attr;
    uint32_t            numLevels;
    uint32_t            topSustainedIdx;
    ScmiPerfLevel       levels[kScmiMaxLevels];
    uint32_t            minLimit;
    uint32_t            maxLimit;
    uint32_t            curLevel;
    uint32_t            curKhz;
    bool                fcSetValid;
    ScmiFastChannelInfo fcSet;
    bool                fcGetValid;
    ScmiFastChannelInfo fcGet;
    bool                fcTrusted; // matches exact hardware-verified pdp0/pdp1 TX addresses
};

struct ScmiState {
    bool              mapped;
    bool              probed;
    bool              ok;
    IOMemoryMap      *pdp0Map;
    IOMemoryMap      *pdp1Map;
    IOMemoryMap      *shmemMap;
    volatile uint8_t *pdp0Va;
    volatile uint8_t *pdp1Va;
    volatile uint8_t *shmemVa;
    uint16_t          token;
    uint32_t          baseVer;
    uint32_t          perfVer;
    uint32_t          numDomains;
    ScmiDomainState   dom[kScmiMaxDomains];
    uint32_t          outBuf[kScmiMaxPayloadWords];
    IOLock           *lock;
};

static ScmiState gScmi = {};

static bool scmiEnsureMapped() {
    if (gScmi.mapped) return true;
    if (!gScmi.pdp0Va)   gScmi.pdp0Map  = mapDevicePage(kPdp0TxPhys, &gScmi.pdp0Va);
    if (!gScmi.pdp1Va)   gScmi.pdp1Map  = mapDevicePage(kPdp1TxPhys, &gScmi.pdp1Va);
    if (!gScmi.shmemVa)  gScmi.shmemMap = mapDevicePage(kPdpShmemPagePhys, &gScmi.shmemVa);
    gScmi.mapped = (gScmi.pdp0Va != nullptr && gScmi.shmemVa != nullptr);
    return gScmi.mapped;
}

__attribute__((noinline))
static int scmiXferOn(volatile uint8_t *sh, volatile uint8_t *bell, uint8_t protoId, uint8_t msgId,
                      const uint32_t *in, uint32_t nin,
                      uint32_t *outWords) {
    if (nin > kScmiMaxPayloadWords) return -1;

    uint32_t st = 0;
    for (uint32_t t = 0; t < 2000u; ++t) {
        st = mmioRd32(sh, 0x04u);
        if (st & 1u) break;
        IODelay(10);
    }
    if ((st & 1u) == 0u) return -2;

    gScmi.token = static_cast<uint16_t>((gScmi.token + 1u) & 0x3ffu);
    if (gScmi.token == 0u) gScmi.token = 1u;
    const uint16_t tok = gScmi.token;
    const uint32_t hdr = scmiBuildHeader(protoId, msgId, tok);

    mmioWr32(sh, 0x04u, 0u);
    mmioWr32(sh, 0x10u, 0u);
    mmioWr32(sh, 0x14u, 4u + nin * 4u);
    mmioWr32(sh, 0x18u, hdr);
    for (uint32_t i = 0; i < nin; ++i) {
        mmioWr32(sh, 0x1cu + i * 4u, in[i]);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    mmioWr32(bell, kPdpTxDoorbellOff, static_cast<uint32_t>(tok) | 1u);
    __asm__ volatile("dsb sy" ::: "memory");

    bool done = false;
    for (uint32_t t = 0; t < 4000u; ++t) {
        st = mmioRd32(sh, 0x04u);
        if (st & 3u) {
            uint32_t rh = mmioRd32(sh, 0x18u);
            if (scmiHeaderToken(rh) == tok) {
                done = true;
                break;
            }
        }
        IODelay(10);
    }
    if (!done) return -3;
    if (st & 2u) return -4;

    uint32_t lenBytes = mmioRd32(sh, 0x14u);
    uint32_t nw = scmiReplyWordCount(lenBytes);
    for (uint32_t i = 0; i < nw; ++i) {
        gScmi.outBuf[i] = mmioRd32(sh, 0x1cu + i * 4u);
    }
    if (outWords) *outWords = nw;
    if (nw == 0u) return -5;
    return static_cast<int32_t>(gScmi.outBuf[0]);
}

static int scmiXferLocked(uint8_t protoId, uint8_t msgId,
                          const uint32_t *in, uint32_t nin,
                          uint32_t *outWords) {
    if (!scmiEnsureMapped()) return -1;
    return scmiXferOn(gScmi.shmemVa + kPdpShmemTxOff, gScmi.pdp0Va, protoId, msgId, in, nin, outWords);
}

// The processor's hardware thermal limit, see wallAskMsg(). kern.opd2515.cpu_wall: 0 = leave it alone, 1 = ask once,
// 2 = set 95 C, read it back and try again until both clusters report it. The firmware keeps the value until a restart or
// a sleep that takes its power.
struct CpuWall {
    IOMemoryMap      *map[2];
    volatile uint8_t *shmem;
    volatile uint8_t *bell;
    thread_call_t     call;
    volatile uint32_t mode;
    volatile uint32_t asked;                      // rounds since boot
    volatile uint32_t milliC[kScmiMaxDomains];    // the last answer, 0: none
    volatile int32_t  rc[kScmiMaxDomains];        // see wallRc(); of the write if that failed
    volatile uint32_t tries;
    volatile uint32_t asleep;                     // no new round until the wake
    volatile uint8_t  next;                       // WallNext of the last round of mode 2
};
static CpuWall gWall = {};

static int wallXfer(uint8_t msgId, const uint32_t *in, uint32_t nin, uint32_t *answered) {
    *answered = 0u;
    if (!gWall.shmem || !gWall.bell) return -1;
    return scmiXferOn(gWall.shmem, gWall.bell, kScmiProtoVendor, msgId, in, nin, answered);
}

// Asks for both clusters; `set`: writes 95 C to one whose threshold is higher and asks it again. A message without an answer
// takes 60 ms at most.
__attribute__((noinline))
static void wallRound(bool set) {
    if (!gScmi.lock) return;
    IOLockLock(gScmi.lock);
    if (!gWall.shmem) gWall.map[0] = mapDevicePage(kCpucpShmemPhys, &gWall.shmem);
    if (!gWall.bell)  gWall.map[1] = mapDevicePage(kCpucpTxPhys, &gWall.bell);
    for (uint32_t c = 0u; c < kScmiMaxDomains; ++c) {
        uint32_t in[6], nw = 0u;
        const auto ask = [&]() -> uint32_t {
            const int rc = wallXfer(kScmiVendorGet, in, wallAskMsg(in, c), &nw);
            gWall.rc[c] = wallRc(rc, nw);
            return rc == 0 && nw >= 2u ? gScmi.outBuf[1] : 0u;
        };
        uint32_t milliC = ask();
        if (set && wallTooHigh(milliC)) {
            const int rc = wallXfer(kScmiVendorSet, in, wallSetMsg(in, c), &nw);
            const int32_t wrote = wallRc(rc, nw);
            milliC = ask();
            if (wrote != 0) gWall.rc[c] = wrote;
        }
        gWall.milliC[c] = milliC;
    }
    __atomic_add_fetch(&gWall.asked, 1u, __ATOMIC_RELEASE);
    IOLockUnlock(gScmi.lock);
}

static void wallAfter(uint32_t ms) {
    uint64_t at = 0u;
    clock_interval_to_deadline(ms, kMillisecondScale, &at);
    (void)thread_call_enter_delayed(gWall.call, at);
}

static void wallRun(thread_call_param_t, thread_call_param_t) {
    const uint32_t mode = __atomic_load_n(&gWall.mode, __ATOMIC_ACQUIRE);
    if (mode == 0u || __atomic_load_n(&gWall.asleep, __ATOMIC_ACQUIRE) != 0u) return;
    wallRound(mode == 2u);
    if (mode != 2u) return;
    const uint32_t milliC[kScmiMaxDomains] = { gWall.milliC[0], gWall.milliC[1] };
    const WallNext next = wallNext(milliC, __atomic_add_fetch(&gWall.tries, 1u, __ATOMIC_ACQ_REL));
    __atomic_store_n(&gWall.next, static_cast<uint8_t>(next), __ATOMIC_RELEASE);
    if (next == kWallGiveUp) IOLog("opd2515 thermal: CPU limiter NOT SET, %u/%u mC\n", milliC[0], milliC[1]);
    if (next == kWallAgain) wallAfter(kWallAgainMs);
}

// A sleep can take the control processor's power and with it the value.
static void wallSleep(bool asleep) {
    __atomic_store_n(&gWall.asleep, asleep ? 1u : 0u, __ATOMIC_RELEASE);
    const uint32_t mode = __atomic_load_n(&gWall.mode, __ATOMIC_ACQUIRE);
    if (!gWall.call || mode == 0u) return;
    if (asleep) {
        (void)thread_call_cancel_wait(gWall.call);
    } else if (mode == 2u) {
        __atomic_store_n(&gWall.tries, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gWall.next, static_cast<uint8_t>(kWallAgain), __ATOMIC_RELEASE);
        wallAfter(kWallAgainMs);
    }
}

extern "C" uint32_t opd2515_cpu_wall_get(void) { return __atomic_load_n(&gWall.mode, __ATOMIC_ACQUIRE); }

extern "C" int opd2515_cpu_wall_set(uint32_t mode) {
    if (!gWall.call || mode > 2u) return -1;
    __atomic_store_n(&gWall.tries, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWall.next, static_cast<uint8_t>(kWallAgain), __ATOMIC_RELEASE);
    __atomic_store_n(&gWall.mode, mode, __ATOMIC_RELEASE);
    if (mode != 0u) (void)thread_call_enter(gWall.call);
    return 0;
}

extern "C" void opd2515_cpu_wall_format(char *buf, uint32_t cap) {
    static const char *const kNext[] = { "set", "trying", "NOT SET" };
    const uint32_t next = __atomic_load_n(&gWall.next, __ATOMIC_ACQUIRE);
    snprintf(buf, cap, "%s tries=%u asked=%u c0=%u mC rc=%d c1=%u mC rc=%d",
             opd2515_cpu_wall_get() != 2u ? "ask only" : kNext[next <= kWallGiveUp ? next : kWallAgain],
             __atomic_load_n(&gWall.tries, __ATOMIC_ACQUIRE), __atomic_load_n(&gWall.asked, __ATOMIC_ACQUIRE),
             gWall.milliC[0], gWall.rc[0], gWall.milliC[1], gWall.rc[1]);
}

__attribute__((noinline))
static void scmiProbeDomainLocked(uint32_t d) {
    if (d >= kScmiMaxDomains) return;
    ScmiDomainState &ds = gScmi.dom[d];
    uint32_t nw = 0;
    uint32_t in[2] = { d, 0u };

    if (scmiXferLocked(kScmiProtoPerf, kScmiMsgDomAttr, in, 1u, &nw) == 0) {
        ds.attrRead = scmiParseDomainAttr(gScmi.outBuf, nw, &ds.attr);
    }

    ds.levelsWhole = scmiReadLevels(gScmi.outBuf, [&](uint32_t first) {
        in[0] = d;
        in[1] = first;
        return scmiXferLocked(kScmiProtoPerf, kScmiMsgDescLevels, in, 2u, &nw) == 0 ? nw : 0u;
    }, gScmi.perfVer, ds.attr.indexingMode, ds.levels, &ds.numLevels, kScmiMaxLevels);

    // Identify highest sustained (non-boost) level index
    ds.topSustainedIdx = (ds.numLevels > 0u) ? (ds.numLevels - 1u) : 0u;
    if (ds.attr.sustainedKhz > 0u && ds.numLevels > 0u) {
        ds.topSustainedIdx = scmiLevelAtMostKhz(ds.levels, ds.numLevels, ds.attr.sustainedKhz);
    }

    in[0] = d;
    if (scmiXferLocked(kScmiProtoPerf, kScmiMsgLimitsGet, in, 1u, &nw) == 0 && nw >= 3u) {
        ds.maxLimit = gScmi.outBuf[1];
        ds.minLimit = gScmi.outBuf[2];
    }

    in[0] = d;
    in[1] = kScmiMsgLevelSet;
    if (scmiXferLocked(kScmiProtoPerf, kScmiMsgDescFastCh, in, 2u, &nw) == 0) {
        ds.fcSetValid = scmiParseFastChannel(gScmi.outBuf, nw, &ds.fcSet);
        ds.fcTrusted  = ds.fcSetValid &&
                        ds.fcSet.chanAddr == kKnownFcChan[d] &&
                        ds.fcSet.dbAddr   == kKnownFcDb[d] &&
                        ds.fcSet.dbSet    == 0xfULL &&
                        ds.fcSet.chanSize == 4u;
    }

    in[0] = d;
    in[1] = kScmiMsgLevelGet;
    if (scmiXferLocked(kScmiProtoPerf, kScmiMsgDescFastCh, in, 2u, &nw) == 0) {
        ds.fcGetValid = scmiParseFastChannel(gScmi.outBuf, nw, &ds.fcGet);
    }

    ds.discovered = (ds.numLevels > 0u);
}

__attribute__((noinline))
static void scmiRefreshCurLocked() {
    for (uint32_t d = 0; d < gScmi.numDomains && d < kScmiMaxDomains; ++d) {
        uint32_t in[1] = { d };
        uint32_t nw = 0;
        if (scmiXferLocked(kScmiProtoPerf, kScmiMsgLevelGet, in, 1u, &nw) == 0 && nw >= 2u) {
            gScmi.dom[d].curLevel = gScmi.outBuf[1];
            uint32_t khz = scmiLookupLevelKhz(gScmi.dom[d].levels, gScmi.dom[d].numLevels, gScmi.outBuf[1]);
            gScmi.dom[d].curKhz = khz ? khz : gScmi.outBuf[1];
        }
    }
}

__attribute__((noinline))
static bool scmiProbeReadOnly() {
    if (!gScmi.lock) return false;
    IOLockLock(gScmi.lock);
    if (!gScmi.probed) {
        gScmi.probed = true;
        uint32_t nw = 0;
        int rcBase = scmiXferLocked(kScmiProtoBase, kScmiMsgProtoVer, nullptr, 0u, &nw);
        if (rcBase == 0 && nw >= 2u) gScmi.baseVer = gScmi.outBuf[1];

        int rcPerf = scmiXferLocked(kScmiProtoPerf, kScmiMsgProtoVer, nullptr, 0u, &nw);
        if (rcPerf == 0 && nw >= 2u) {
            gScmi.perfVer = gScmi.outBuf[1];
            int rcAttr = scmiXferLocked(kScmiProtoPerf, kScmiMsgProtoAttr, nullptr, 0u, &nw);
            if (rcAttr == 0 && nw >= 2u) {
                gScmi.numDomains = gScmi.outBuf[1] & 0xffffu;
                uint32_t cap = (gScmi.numDomains > kScmiMaxDomains) ? kScmiMaxDomains : gScmi.numDomains;
                for (uint32_t d = 0; d < cap; ++d) scmiProbeDomainLocked(d);
                gScmi.ok = (cap > 0u && gScmi.dom[0].discovered);
            }
        }
        sm8845_usbcon_printf("[freq] SCMI 0x13 RO probe: ok=%u baseVer=0x%x perfVer=0x%x domains=%u (perf=%u/%u prime=%u/%u fc=%u/%u)\r\n",
                             gScmi.ok ? 1u : 0u, gScmi.baseVer, gScmi.perfVer, gScmi.numDomains,
                             gScmi.dom[0].numLevels, gScmi.dom[0].topSustainedIdx,
                             gScmi.dom[1].numLevels, gScmi.dom[1].topSustainedIdx,
                             gScmi.dom[0].fcTrusted ? 1u : 0u, gScmi.dom[1].fcTrusted ? 1u : 0u);
    }
    if (gScmi.ok) scmiRefreshCurLocked();
    bool ok = gScmi.ok;
    IOLockUnlock(gScmi.lock);
    return ok;
}

// Forgets a probe that a lost reply left incomplete, so that the next caller probes again. Returns whether it did.
__attribute__((noinline))
static bool scmiForgetIncomplete() {
    if (!gScmi.lock) return true;
    IOLockLock(gScmi.lock);
    ScmiDomainParts parts[kScmiMaxDomains];
    for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
        const ScmiDomainState &ds = gScmi.dom[d];
        parts[d] = { ds.attrRead, ds.levelsWhole, ds.fcTrusted };
    }
    const bool again = scmiNeedsReprobe(gScmi.ok, parts);
    if (again) {
        gScmi.ok = false;
        bzero(gScmi.dom, sizeof(gScmi.dom));
        gScmi.probed = false;
    }
    IOLockUnlock(gScmi.lock);
    return again;
}

// FastChannel 32-bit ISV=1 level write (strictly verified pdp0/pdp1 TX addresses only; NEVER touches RX!)
__attribute__((noinline))
static bool scmiFastSet(uint32_t d, uint32_t idx) {
    if (d >= kScmiMaxDomains || !gScmi.ok) return false;
    ScmiDomainState &ds = gScmi.dom[d];
    if (!ds.fcTrusted || idx >= ds.numLevels) return false;
    volatile uint8_t *base = (d == 0u) ? gScmi.pdp0Va : gScmi.pdp1Va;
    if (!base) return false;
    const uint32_t chanOff = static_cast<uint32_t>(ds.fcSet.chanAddr & 0xfffULL);
    const uint32_t dbOff   = static_cast<uint32_t>(ds.fcSet.dbAddr & 0xfffULL);
    const uint32_t lvlVal  = ds.levels[idx].level;
    mmioWr32(base, chanOff, lvlVal);
    __asm__ volatile("dsb sy" ::: "memory");
    mmioWr32(base, dbOff, static_cast<uint32_t>(ds.fcSet.dbSet));
    __asm__ volatile("dsb sy" ::: "memory");
    ds.curLevel = lvlVal;
    ds.curKhz   = ds.levels[idx].khz;
    return true;
}

// ============================================================================
// 3. Stage 7A.3 Thermal Protection + Stage 7B.2 CPU Governor (DEFAULT OFF!)
// ============================================================================
struct Stage7GovState {
    volatile uint32_t runRequested;  // 1 = governor thread should run
    volatile uint32_t running;       // 1 = governor thread currently alive
    volatile uint32_t freqGovOn;     // 1 = dynamic CPU frequency scaling active
    volatile uint32_t thermGovOn;    // 1 = thermal ceiling + shell gears + shutdown guard active
    volatile uint32_t turboOn;       // 1 = Prime 3.53-3.80 GHz boost allowed
    volatile uint8_t  profile;       // 0=balanced, 1=perf, 2=legacy (Wave 1 T1.1)
    volatile uint32_t profileGen;    // incremented atomically on profile switch; consumed by govTickOnce & gpuDcvsTick
    uint32_t          appliedProfileGen;
    volatile uint8_t  pressure;      // 0..3 fused max(die, shell)
    volatile uint8_t  diePressure;
    volatile uint8_t  shellPressure;
    volatile int8_t   shellGear;
    volatile int32_t  peakDieDeciC;
    volatile int32_t  lastShellDeciC;
    volatile uint32_t ntcShellOn;       // Wave 3B T3.1: 1 = use physical board/oled NTC for Stage 2 shell (auto fallback to bat+2C)
    volatile uint32_t ntcRefreshReq;    // 1 = force immediate shell-temp re-evaluation on next base tick
    volatile uint8_t  lastShellUsedNtc; // 1 = last shell temp came from physical NTC, 0 = bat+2C fallback
    volatile uint32_t ntcConsecErrs;
    volatile int32_t  lastBoardNtcDeciC;
    volatile int32_t  lastOledNtcDeciC;
    volatile uint32_t lastBusyPm[kScmiMaxDomains];
    volatile uint32_t curMhz[kScmiMaxDomains];
    volatile uint32_t bgCapOn;          // Wave 4B T4.3: 1 = cap Perf (d0) during pure BG QoS work
    volatile uint32_t bgCapKhz;         // target cap in kHz (default 1805000 = ~1.80 GHz)
    volatile uint32_t bgCapIncludeUt;   // 0 = pure BG only (default), 1 = BG + UTILITY
    volatile uint32_t bgCapActive;      // atomic snapshot of bgCapSt.active for serial status
    volatile uint32_t bgCapTicks;       // atomic snapshot of bgCapSt.capTicks
    volatile uint32_t lastQosMask[kScmiMaxDomains];
    int32_t           lastIopmWarn;
    ThermalReport     report;           // gov thread only
    volatile uint32_t reportedLevel;    // 0..3, kern.opd2515.thermal_level

    ThermalDomainCap       tcap[kScmiMaxDomains];
    ThermalShutdownTracker shutdown;
    CpuGovConfig           cfg[kScmiMaxDomains];
    CpuGovDomainState      dom[kScmiMaxDomains];
    BgCapState             bgCapSt;     // mutated solely by govTickBgCap on gov thread
    DarkBusy               darkBusy[kScmiMaxDomains]; // gov thread only
    DiskFloor              disk;                      // gov thread only
    ThermalBlind           blind;                     // gov thread only
    uint8_t                blindWas;
    volatile uint8_t       blindNow;                  // what blindAction() says, for the GPU's governor
    uint64_t               lastIdle[8];
    uint64_t               lastAbs;
    GovTicks               ticks;
    bool                   onGrid;     // the last wait was one of the pollers' grid
};

static Stage7GovState gGov = {};

// kern.opd2515.cpu_disk: 1 (the default) = the CPU stays ready while the storage works, see DiskFloor.
extern "C" { volatile uint32_t opd2515_cpu_disk = 1u; }
// kern.opd2515.dark_busy_boost: 1 = higher clocks for work that goes on with the screen off.
extern "C" { volatile uint32_t opd2515_dark_busy_boost = 0u; }
extern "C" { volatile uint32_t opd2515_thermal_blind_seen = 0u; }

// ============================================================================
// 3b. Stage 7B.4 DDR / LLCC BCM Voting (MC0 + SH0 via apps_rsc DRV2, DEFAULT OFF!)
// ============================================================================
struct DdrBcmState {
    IOLock           *voteLock;
    volatile uint32_t probed;
    uint32_t          mcAddr, mcUnit, mcWidth;
    uint32_t          shAddr, shUnit, shWidth;
    uint32_t          acvAddr;
    uint32_t          mc4Addr, mc4Unit, mc4Width;
    uint32_t          sh5Addr, sh5Unit, sh5Width;
    volatile uint32_t autoOn;
    volatile uint32_t pendingOffDownshift; // set on auto=0 so govTickOnce releases 16.5G -> 4.8G race-free
    volatile uint32_t downshifting;        // Dekker SEQ_CST guard against concurrent UFS pre-read boost
    volatile uint32_t acvAutoMask;         // optional ACV one-hot bitmask paired with 16.5G (0=off, 0x4=BIT2, 0x8=APPS)
    volatile uint32_t acvCurMask;          // currently active APPS DRV2 ACV mask (0=released)
    volatile uint32_t curKbps;
    volatile uint32_t changes;
    volatile uint32_t ufsBoosts;           // synchronous UFS pre-read DDR/ACV raises
    uint64_t          lastUfsOps;          // mutated solely by govTickDdrAuto
    volatile int      state;      // -1=unvoted, 0=low(4.8G), 1=high(16.5G); mutated solely by govTickOnce
    DdrAutoState      autoSt;     // mutated solely by govTickOnce
    volatile uint32_t autoChoice; // DdrAutoChoice
};

static DdrBcmState gDdr = {
    nullptr, 0u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0ULL, -1, { -1, 0u, 0u }, kDdrAutoUnset
};

static void ufsPreReadDdrBoost(void);

__attribute__((noinline))
static bool ddrEnsureProbed() {
    if (__atomic_load_n(&gDdr.probed, __ATOMIC_ACQUIRE) != 0u) {
        return (gDdr.mcAddr != 0u && gDdr.shAddr != 0u);
    }
    uint32_t mcA = 0u, mcU = 0u, mcW = 0u, shA = 0u, shU = 0u, shW = 0u;
    uint32_t acvA = 0u, mc4A = 0u, mc4U = 0u, mc4W = 0u, sh5A = 0u, sh5U = 0u, sh5W = 0u;
    (void)opd2515_rpmh_bcm_info("MC0", &mcA, &mcU, &mcW);
    (void)opd2515_rpmh_bcm_info("SH0", &shA, &shU, &shW);
    (void)opd2515_rpmh_bcm_info("ACV", &acvA, nullptr, nullptr);
    (void)opd2515_rpmh_bcm_info("MC4", &mc4A, &mc4U, &mc4W);
    (void)opd2515_rpmh_bcm_info("SH5", &sh5A, &sh5U, &sh5W);
    gDdr.mcAddr = mcA; gDdr.mcUnit = mcU; gDdr.mcWidth = mcW;
    gDdr.shAddr = shA; gDdr.shUnit = shU; gDdr.shWidth = shW;
    gDdr.acvAddr = acvA;
    gDdr.mc4Addr = mc4A; gDdr.mc4Unit = mc4U; gDdr.mc4Width = mc4W;
    gDdr.sh5Addr = sh5A; gDdr.sh5Unit = sh5U; gDdr.sh5Width = sh5W;
    __atomic_store_n(&gDdr.probed, 1u, __ATOMIC_RELEASE);
    if (mcA != 0u && shA != 0u) {
        sm8845_ufs_set_io_boost_hook(ufsPreReadDdrBoost);
    }
    return (mcA != 0u && shA != 0u);
}

static volatile uint32_t gDdrSleepMcKbps = 0u;

__attribute__((noinline))
static int ddrVotePairKbpsLocked(uint32_t mcKbps, uint32_t shKbps, bool abEqIb, bool quiet) {
    const uint32_t mcCmd = rpmhBcmVoteWord(mcKbps, gDdr.mcUnit, gDdr.mcWidth, 4u, abEqIb);
    const uint32_t shCmd = rpmhBcmVoteWord(shKbps, gDdr.shUnit, gDdr.shWidth, 16u, abEqIb);
    int r0 = opd2515_rpmh_bcm_vote("SH0", shCmd, quiet ? 1 : 0);
    int r1 = opd2515_rpmh_bcm_vote("MC0", mcCmd, quiet ? 1 : 0);
    if (r0 == 0 && r1 == 0) {
        __atomic_store_n(&gDdr.curKbps, mcKbps, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gDdr.changes, 1u, __ATOMIC_RELAXED);
    }
    return (r0 != 0) ? r0 : r1;
}

__attribute__((noinline))
static int ddrVotePairKbps(uint32_t mcKbps, uint32_t shKbps, bool abEqIb, bool quiet) {
    if (!ddrEnsureProbed()) return -2;
    if (gDdr.voteLock) IOLockLock(gDdr.voteLock);
    int rc = ddrVotePairKbpsLocked(mcKbps, shKbps, abEqIb, quiet);
    if (gDdr.voteLock) IOLockUnlock(gDdr.voteLock);
    return rc;
}

static int ddrVoteKbps(uint32_t kbps, bool abEqIb, bool quiet) {
    return ddrVotePairKbps(kbps, kbps, abEqIb, quiet);
}

__attribute__((noinline))
static int ddrVoteAcvLocked(uint32_t mask, bool quiet) {
    if (gDdr.acvAddr == 0u) return -2;
    const uint32_t m = mask & 0xfu;
    const uint32_t cmd = rpmhBcmMaskVoteWord(m, m != 0u);
    const int rc = opd2515_rpmh_bcm_vote("ACV", cmd, quiet ? 1 : 0);
    if (rc == 0) {
        __atomic_store_n(&gDdr.acvCurMask, m, __ATOMIC_RELEASE);
    }
    return rc;
}

__attribute__((noinline))
static int ddrVoteAcv(uint32_t mask, bool quiet) {
    if (!ddrEnsureProbed() || gDdr.acvAddr == 0u) return -2;
    if (gDdr.voteLock) IOLockLock(gDdr.voteLock);
    const int rc = ddrVoteAcvLocked(mask, quiet);
    if (gDdr.voteLock) IOLockUnlock(gDdr.voteLock);
    return rc;
}

// Synchronous UFS 4.0 Gear 5 pre-read interconnect guard (Wave 4B P0 data integrity fix):
// Called from sm8845_ufs.c run_cmd_slot() AFTER incrementing g_ufs_read_active (SEQ_CST).
// Zero-lock fast path when DDR >= 9.6 GB/s and not mid-downshift; slow path raises
// MC0/SH0=16.5G (+ ACV if configured) under gDdr.voteLock before UFS DMA submission.
__attribute__((noinline))
static void ufsPreReadDdrBoost(void) {
    if (__atomic_load_n(&gDdr.autoOn, __ATOMIC_ACQUIRE) == 0u) return;
    if (__atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE) == 0u) return;
    if (opd2515_lpm_is_sleeping()) return;
    const uint32_t wantAcv = __atomic_load_n(&gDdr.acvAutoMask, __ATOMIC_ACQUIRE) & 0xfu;
    if (__atomic_load_n(&gDdr.downshifting, __ATOMIC_SEQ_CST) == 0u &&
        __atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE) >= 9600000u &&
        (wantAcv == 0u || __atomic_load_n(&gDdr.acvCurMask, __ATOMIC_ACQUIRE) != 0u)) {
        return;
    }
    if (!gDdr.voteLock) return;
    IOLockLock(gDdr.voteLock);
    if (__atomic_load_n(&gDdr.autoOn, __ATOMIC_ACQUIRE) != 0u &&
        !opd2515_lpm_is_sleeping() &&
        gDdr.mcAddr != 0u && gDdr.shAddr != 0u) {
        bool raised = false;
        if (__atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE) < 9600000u) {
            if (ddrVotePairKbpsLocked(16500000u, 16500000u, true, true) == 0) {
                raised = true;
            }
        }
        const uint32_t m = __atomic_load_n(&gDdr.acvAutoMask, __ATOMIC_ACQUIRE) & 0xfu;
        if (m != 0u && __atomic_load_n(&gDdr.acvCurMask, __ATOMIC_ACQUIRE) == 0u) {
            if (ddrVoteAcvLocked(m, true) == 0) {
                raised = true;
            }
        }
        if (raised) {
            __atomic_fetch_add(&gDdr.ufsBoosts, 1u, __ATOMIC_RELAXED);
        }
    }
    IOLockUnlock(gDdr.voteLock);
}

__attribute__((noinline))
static int ddrVoteFastPathKbps(uint32_t kbps, bool quiet) {
    if (!ddrEnsureProbed() || gDdr.mc4Addr == 0u || gDdr.sh5Addr == 0u) return -2;
    const uint32_t mcCmd = (kbps == 0u) ? (1u << 30)
                                        : rpmhBcmVoteWord(kbps, gDdr.mc4Unit, gDdr.mc4Width, 4u, true);
    const uint32_t shCmd = (kbps == 0u) ? (1u << 30)
                                        : rpmhBcmVoteWord(kbps, gDdr.sh5Unit, gDdr.sh5Width, 16u, true);
    const int r0 = opd2515_rpmh_bcm_vote("SH5", shCmd, quiet ? 1 : 0);
    const int r1 = opd2515_rpmh_bcm_vote("MC4", mcCmd, quiet ? 1 : 0);
    return (r0 != 0) ? r0 : r1;
}

__attribute__((noinline))
static void dumpDdrStatus() {
    (void)ddrEnsureProbed();
    sm8845_usbcon_printf(
        "\r\n[ddr] auto=%u cur_kbps=%u state=%d changes=%u ufs_boost=%u mode=cpu_only acv=0x%x(acv_auto=0x%x,@0x%x) MC0@0x%x(u=%u,w=%u) SH0@0x%x(u=%u,w=%u) MC4@0x%x SH5@0x%x\r\n",
        __atomic_load_n(&gDdr.autoOn, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gDdr.state, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gDdr.changes, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gDdr.ufsBoosts, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gDdr.acvCurMask, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gDdr.acvAutoMask, __ATOMIC_ACQUIRE),
        gDdr.acvAddr,
        gDdr.mcAddr, gDdr.mcUnit, gDdr.mcWidth,
        gDdr.shAddr, gDdr.shUnit, gDdr.shWidth,
        gDdr.mc4Addr, gDdr.sh5Addr);
}

static const char *thermalProfileName(uint8_t p) {
    if (p == kThermalProfilePerf)   return "perf";
    if (p == kThermalProfileLegacy) return "legacy";
    return "bal";
}

__attribute__((noinline))
static void applyThermalProfile(uint8_t p) {
    if (p > kThermalProfileLegacy) p = kThermalProfileBalanced;
    const ThermalPolicyParams &pol = thermalPolicyParams(p);
    if (__atomic_load_n(&gMcHotCapUserOverride, __ATOMIC_ACQUIRE) == 0u) {
        __atomic_store_n(&gMcHotCapKhz[0], pol.mcHotCapKhz[0], __ATOMIC_RELEASE);
        __atomic_store_n(&gMcHotCapKhz[1], pol.mcHotCapKhz[1], __ATOMIC_RELEASE);
    }
    // Atomic publication only: govTickOnce() and gpuDcvsTick() observe profileGen and reset
    // their own thread-local thermal caps / shell gear race-free on the next tick.
    __atomic_store_n(&gGov.profile, p, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gGov.profileGen, 1u, __ATOMIC_ACQ_REL);
}

__attribute__((noinline))
static void govTickDdrAuto(uint32_t busiestPerf, uint32_t busiestPrime, uint32_t sumBusyPm, bool uiActive, bool inputActive) {
    static constexpr DdrCpuAutoConfig kDdrCpuCfg = {};
    if (opd2515_lpm_is_sleeping()) return;
    const uint32_t swaps = __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE);
    if (swaps == 0u) return;

    if (__atomic_load_n(&gDdr.autoOn, __ATOMIC_ACQUIRE) == 0u) {
        if (__atomic_exchange_n(&gDdr.pendingOffDownshift, 0u, __ATOMIC_ACQ_REL) != 0u) {
            if (__atomic_load_n(&gDdr.acvCurMask, __ATOMIC_ACQUIRE) != 0u) {
                (void)ddrVoteAcv(0u, true);
            }
            const uint32_t curK = __atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE);
            if (gDdr.autoSt.state == 1 || curK >= kDdrCpuCfg.highKbps) {
                if (ddrVoteKbps(kDdrCpuCfg.lowKbps, true, true) == 0) {
                    gDdr.autoSt = { 0, 0u, 0u };
                    __atomic_store_n(&gDdr.state, 0, __ATOMIC_RELEASE);
                }
            } else {
                ddrAutoSyncState(kDdrCpuCfg, gDdr.autoSt, curK);
                gDdr.autoSt.upStreak = 0u;
                gDdr.autoSt.downStreak = 0u;
                __atomic_store_n(&gDdr.state, gDdr.autoSt.state, __ATOMIC_RELEASE);
            }
        }
        return;
    }

    // Keep state synchronized with actual hardware curKbps so redundant auto=1, manual 16.5G,
    // or synchronous UFS pre-read boosts can never leave MC0/SH0 permanently pinned high.
    ddrAutoSyncState(kDdrCpuCfg, gDdr.autoSt, __atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE));
    const uint64_t ufsOps = sm8845_ufs_get_io_ops();
    const bool ufsActive  = (ufsOps != gDdr.lastUfsOps) || (sm8845_ufs_get_inflight() != 0u);
    gDdr.lastUfsOps = ufsOps;
    Opd2515GpuTelemetry gt = {};
    opd2515_gpu_get_telemetry(&gt);
    const uint32_t targetKbps = ddrAutoStepCpuOnly(kDdrCpuCfg, gDdr.autoSt,
                                                   busiestPerf, busiestPrime, sumBusyPm, gt.busyPct,
                                                   uiActive, ufsActive, inputActive);
    if (targetKbps != 0u) {
        if (targetKbps >= kDdrCpuCfg.highKbps) {
            if (ddrVoteKbps(targetKbps, true, true) == 0) {
                gDdr.autoSt.state = 1;
                __atomic_store_n(&gDdr.state, 1, __ATOMIC_RELEASE);
            }
        } else if (ddrEnsureProbed() && gDdr.voteLock) {
            // Dekker SEQ_CST downshift guard: never drop DDR below 9.6 GB/s while a UFS read is active.
            IOLockLock(gDdr.voteLock);
            __atomic_store_n(&gDdr.downshifting, 1u, __ATOMIC_SEQ_CST);
            const bool ufsBusyNow = (sm8845_ufs_get_inflight() != 0u) ||
                                    (sm8845_ufs_get_io_ops() != gDdr.lastUfsOps);
            if (!ufsBusyNow) {
                if (ddrVotePairKbpsLocked(targetKbps, targetKbps, true, true) == 0) {
                    gDdr.autoSt.state = 0;
                    __atomic_store_n(&gDdr.state, 0, __ATOMIC_RELEASE);
                }
                const uint32_t curAcv = __atomic_load_n(&gDdr.acvCurMask, __ATOMIC_ACQUIRE);
                if (gDdr.autoSt.state == 0 && curAcv != 0u) {
                    (void)ddrVoteAcvLocked(0u, true);
                }
            } else {
                gDdr.autoSt.downStreak = 0u;
            }
            __atomic_store_n(&gDdr.downshifting, 0u, __ATOMIC_SEQ_CST);
            IOLockUnlock(gDdr.voteLock);
        }
    }
    // Continuously reconcile ACV with current ddrAuto state + acvAutoMask so hot-disable
    // (`ddr acv auto 0`) or live mask changes take effect within 12 ms even during sustained load.
    const uint32_t wantAcv = ddrAcvDesiredMask(gDdr.autoSt.state,
                                               __atomic_load_n(&gDdr.acvAutoMask, __ATOMIC_ACQUIRE));
    if (wantAcv != __atomic_load_n(&gDdr.acvCurMask, __ATOMIC_ACQUIRE)) {
        if (wantAcv != 0u || sm8845_ufs_get_inflight() == 0u) {
            (void)ddrVoteAcv(wantAcv, true);
        }
    }
}

__attribute__((noinline))
static uint32_t govTickBgCap(bool uiActive) {
    const uint32_t q0 = opd2515_cluster_qos_mask(0);
    const uint32_t q1 = opd2515_cluster_qos_mask(1);
    __atomic_store_n(&gGov.lastQosMask[0], q0, __ATOMIC_RELEASE);
    __atomic_store_n(&gGov.lastQosMask[1], q1, __ATOMIC_RELEASE);
    BgCapConfig cfg = {};
    cfg.capKhz         = __atomic_load_n(&gGov.bgCapKhz, __ATOMIC_ACQUIRE);
    cfg.includeUtility = (__atomic_load_n(&gGov.bgCapIncludeUt, __ATOMIC_ACQUIRE) != 0u);
    const bool enabled = (__atomic_load_n(&gGov.bgCapOn, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t capKhz = bgCapStep(cfg, gGov.bgCapSt, q0, enabled, uiActive);
    __atomic_store_n(&gGov.bgCapActive, gGov.bgCapSt.active ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGov.bgCapTicks, gGov.bgCapSt.capTicks, __ATOMIC_RELEASE);
    return capKhz;
}

// ============================================================================
// 3c. P2 `sys trace` 200 ms Silent Multi-Metric Ring (256 samples, 0 serial spam)
// ============================================================================
constexpr uint32_t kSysTraceCap = 256u;
struct SysTraceRing {
    volatile uint32_t active;
    uint32_t          intervalMs;
    uint32_t          count;
    uint32_t          head;
    uint64_t          lastSampleMs;
    uint32_t          lastFlips;
    SysTraceSample    buf[kSysTraceCap];
};

static SysTraceRing gTrace = {};

__attribute__((noinline))
static void sysTraceSampleNow(uint64_t ms) {
    Opd2515BatteryTelemetry bt = {};
    Opd2515GpuTelemetry gt = {};
    opd2515_battery_get_telemetry(&bt);
    opd2515_gpu_get_telemetry(&gt);
    const uint32_t curFlips = __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED);
    SysTraceSample &s = gTrace.buf[gTrace.head];
    s.uptimeMs      = static_cast<uint32_t>(ms);
    s.cpuPerfMhz    = static_cast<uint16_t>(gGov.freqGovOn ? __atomic_load_n(&gGov.curMhz[0], __ATOMIC_ACQUIRE)
                                                           : (gScmi.ok ? (gScmi.dom[0].curKhz + 500u) / 1000u : 0u));
    s.cpuPrimeMhz   = static_cast<uint16_t>(gGov.freqGovOn ? __atomic_load_n(&gGov.curMhz[1], __ATOMIC_ACQUIRE)
                                                           : (gScmi.ok ? (gScmi.dom[1].curKhz + 500u) / 1000u : 0u));
    s.gpuMhz        = static_cast<uint16_t>(gt.gpuMhz);
    s.gpuBusyPct    = gt.busyPct;
    s.pressure      = __atomic_load_n(&gGov.pressure, __ATOMIC_ACQUIRE);
    s.tsensMaxDeciC = static_cast<int16_t>(gTsens.last.overallMaxDeciC);
    s.batMa         = static_cast<int16_t>(bt.ibatMa);
    s.ddrKbps       = __atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE);
    s.flipsDelta    = curFlips - gTrace.lastFlips;
    gTrace.lastFlips = curFlips;
    gTrace.head = (gTrace.head + 1u) % kSysTraceCap;
    if (gTrace.count < kSysTraceCap) gTrace.count++;
    gTrace.lastSampleMs = ms;
}

static void sysTraceThread(void *, wait_result_t) {
    while (__atomic_load_n(&gTrace.active, __ATOMIC_ACQUIRE) != 0u) {
        const uint32_t iv = (gTrace.intervalMs >= 50u && gTrace.intervalMs <= 2000u) ? gTrace.intervalMs : 200u;
        IOSleep(iv);
        if (__atomic_load_n(&gTrace.active, __ATOMIC_ACQUIRE) == 0u) break;
        if (!__atomic_load_n(&gGov.running, __ATOMIC_ACQUIRE)) tsensReadAll();
        sysTraceSampleNow(nowMs());
    }
    thread_terminate(current_thread());
}

__attribute__((noinline))
static void dumpSysTrace() {
    __atomic_store_n(&gTrace.active, 0u, __ATOMIC_RELEASE);
    IOSleep(20);
    const uint32_t n = gTrace.count;
    const uint32_t start = (n < kSysTraceCap) ? 0u : gTrace.head;
    sm8845_usbcon_printf("\r\n[sys] trace: samples=%u interval=%ums (ms perf prime gpu gbusy%% tsens_c ma ddrK flips)\r\n",
                         n, gTrace.intervalMs);
    for (uint32_t i = 0; i < n; ++i) {
        const SysTraceSample &s = gTrace.buf[(start + i) % kSysTraceCap];
        int32_t tw = 0, tf = 0;
        fmtDeci(s.tsensMaxDeciC, tw, tf);
        sm8845_usbcon_printf("[sys] T %u %u %u %u %u %d.%d %d %u %u\r\n",
                             s.uptimeMs, s.cpuPerfMhz, s.cpuPrimeMhz, s.gpuMhz, s.gpuBusyPct,
                             tw, tf, static_cast<int>(s.batMa), s.ddrKbps / 1000u, s.flipsDelta);
        if ((i & 7u) == 7u) IOSleep(4); // gentle USB-C ring pacing
    }
    sm8845_usbcon_printf("[sys] trace: END (%u samples)\r\n", n);
}

__attribute__((noinline))
static void notifyIopmThermal(uint8_t pressure) {
    // Map pressure 0..3 -> IOPM thermal level warning (0=nominal, 10=moderate, 30=heavy, 100=danger)
    static constexpr uint32_t kIopmLvl[4] = { 0u, 10u, 30u, kIOPMThermalLevelWarning };
    const uint32_t lvl = pressure > 3u ? 3u : pressure;
    // opd-unlockd reads the level when powerd passes the warning below on, so the level comes first.
    __atomic_store_n(&gGov.reportedLevel, lvl, __ATOMIC_RELEASE);
    const int32_t want = static_cast<int32_t>(kIopmLvl[lvl]);
    if (want == gGov.lastIopmWarn) return;
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (!root) return;
    const OSSymbol *sym = OSSymbol::withCString(kIOPMThermalLevelWarningKey);
    if (!sym) return;
    root->systemPowerEventOccurred(sym, static_cast<uint32_t>(want));
    sym->release();
    gGov.lastIopmWarn = want;
}

__attribute__((noinline))
static void govInitDomains() {
    const uint8_t curProfile = __atomic_load_n(&gGov.profile, __ATOMIC_ACQUIRE);
    const ThermalPolicyParams &pol = thermalPolicyParams(curProfile);
    for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
        const ScmiDomainState &ds = gScmi.dom[d];
        uint32_t topS = ds.topSustainedIdx;
        uint32_t ceilFloor = scmiLevelAtLeastKhz(ds.levels, ds.numLevels, kThermalCeilFloorKhz);
        gGov.tcap[d].init(topS, ceilFloor);

        gGov.cfg[d].headroomPct         = 145u;
        gGov.cfg[d].uiFloorIdx          = scmiLevelAtLeastKhz(ds.levels, ds.numLevels, 1651200u);
        gGov.cfg[d].yieldFloorIdx       = scmiLevelAtLeastKhz(ds.levels, ds.numLevels, 1267200u);
        gGov.cfg[d].topSustainedIdx     = topS;
        gGov.cfg[d].maxBoostIdx         = (ds.numLevels > 0u) ? (ds.numLevels - 1u) : 0u;
        gGov.cfg[d].allowBoost          = (d == 1u); // Prime 3.53-3.80 GHz boost
        gGov.cfg[d].boostMaxTempDeciC   = pol.boostMaxTempDeciC;
        gGov.cfg[d].nonTouchSmooth      = false;     // T-4.3 hot-toggle (`freq smooth on|off`), default OFF
        gGov.cfg[d].nonTouchHeadroomPct = 125u;
        gGov.cfg[d].nonTouchMaxUpStep   = 2u;

        uint32_t curIdx = 0u;
        for (uint32_t i = 0; i < ds.numLevels; ++i) {
            if (ds.levels[i].level == ds.curLevel) { curIdx = i; break; }
        }
        memset(&gGov.dom[d], 0, sizeof(gGov.dom[d]));
        gGov.dom[d].curIdx     = curIdx;
        gGov.dom[d].lastLimIdx = topS;
        __atomic_store_n(&gGov.curMhz[d], (ds.curKhz + 500u) / 1000u, __ATOMIC_RELEASE);
    }
    gGov.shutdown.init();
    gGov.appliedProfileGen = __atomic_load_n(&gGov.profileGen, __ATOMIC_ACQUIRE);
    gGov.shellGear      = -1;
    gGov.diePressure    = 0u;
    gGov.shellPressure  = 0u;
    gGov.pressure       = 0u;
    gGov.peakDieDeciC      = kTsensInvalidDeciC;
    gGov.lastShellDeciC    = kTsensInvalidDeciC;
    __atomic_store_n(&gGov.lastShellUsedNtc, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGov.ntcConsecErrs, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGov.lastBoardNtcDeciC, kTsensInvalidDeciC, __ATOMIC_RELEASE);
    __atomic_store_n(&gGov.lastOledNtcDeciC, kTsensInvalidDeciC, __ATOMIC_RELEASE);
    gGov.lastIopmWarn      = -1;
    gGov.report            = {};
    gGov.ticks          = {};
    gGov.onGrid         = false;

    const unsigned ncpu = ml_get_cpu_count();
    for (unsigned c = 0; c < ncpu && c < 8u; ++c) {
        gGov.lastIdle[c] = opd2515_cpu_idle_mach(static_cast<int>(c));
    }
    gGov.lastAbs = mach_absolute_time();
}

__attribute__((noinline))
static void govHandleEmergencyShutdown(uint8_t reason, int32_t dieDeciC, int32_t batCentiC) {
    for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
        (void)scmiFastSet(d, 0u);
        gGov.dom[d].curIdx = 0u;
        __atomic_store_n(&gGov.curMhz[d], gScmi.dom[d].levels[0].khz / 1000u, __ATOMIC_RELEASE);
    }
    int32_t dw = 0, df = 0;
    fmtDeci(dieDeciC, dw, df);
    sm8845_usbcon_printf(
        "\r\n[thermal] EMERGENCY OVERTEMP SHUTDOWN (reason=%u die=%d.%dC bat=%d.%02dC): clocks dropped to 384 MHz, PSCI SYSTEM_OFF in 300ms!\r\n",
        reason, dw, df, batCentiC / 100, (batCentiC < 0 ? -batCentiC : batCentiC) % 100);
    IOSleep(300);
    psciSystemOff();
}

// The battery driver's own power-off at 70 C, for when the governor does not run (Opd2515BatteryWatch.h hotOffStep).
extern "C" void opd2515_thermal_battery_off(int32_t batCentiC) {
    govHandleEmergencyShutdown(2u, 0, batCentiC);
}

// The battery is asked only when the die says that it is freezing.
__attribute__((noinline))
static bool dieUnseenNow(int32_t hottestDieDeciC) {
    if (hottestDieDeciC > 0) return false;
    Opd2515BatteryTelemetry bt = {};
    opd2515_battery_get_telemetry(&bt);
    return dieUnseen(hottestDieDeciC, bt.valid && bt.tempValid, bt.batCentiC);
}

// What to do when the die has no temperature, as a ThermalBlind level.
__attribute__((noinline))
static uint8_t govTickBlind(int32_t hottestDieDeciC, uint32_t tickMs) {
    const bool asleep = opd2515_lpm_is_sleeping() || opd2515_sys_asleep();
    const uint32_t mode = __atomic_load_n(&opd2515_thermal_blind, __ATOMIC_ACQUIRE);
    const uint8_t level = gGov.blind.step(dieUnseenNow(hottestDieDeciC), asleep, tickMs, mode >= 2u);
    if (level != gGov.blindWas) {
        gGov.blindWas = level;
        __atomic_store_n(&opd2515_thermal_blind_seen, gGov.blind.episodes, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[thermal] die temperature %s (%u ms, #%u, mode %u)\r\n",
                             level == ThermalBlind::kSees ? "is back" : "MISSING", gGov.blind.ms, gGov.blind.episodes, mode);
    }
    return blindAction(level, mode);
}

// The lowest clock in kHz because the storage works, 0 for none. `lowest`: the clocks have to be at their lowest.
__attribute__((noinline))
static uint32_t govTickDisk(uint32_t tickMs, bool lowest) {
    if (__atomic_load_n(&opd2515_cpu_disk, __ATOMIC_ACQUIRE) == 0u || __atomic_load_n(&gGov.freqGovOn, __ATOMIC_ACQUIRE) == 0u) {
        gGov.disk = {};
        return 0u;
    }
    const uint32_t khz = gGov.disk.step(static_cast<uint32_t>(sm8845_ufs_get_io_ops()), tickMs);
    return diskFloorAllowed(lowPowerNow(), __atomic_load_n(&gGov.pressure, __ATOMIC_ACQUIRE), lowest) ? khz : 0u;
}

// Whole ms since the last tick, rounded.
static uint32_t tickSpanMs(uint64_t spanAbs) {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(spanAbs, &ns);
    const uint64_t ms = (ns + 500000ULL) / 1000000ULL;
    return ms < 60000ULL ? static_cast<uint32_t>(ms) : 60000u;
}

__attribute__((noinline))
static void govTickOnce() {
    const uint64_t nowAbs = mach_absolute_time();
    const uint64_t spanAbs = (nowAbs > gGov.lastAbs) ? (nowAbs - gGov.lastAbs) : 1ULL;
    const uint32_t tickMs = tickSpanMs(spanAbs);
    gGov.lastAbs = nowAbs;
    const uint64_t ms = nowMs();
    gGov.ticks.step(gGov.onGrid, tickMs);

    // 1. Sample per-CPU busy (per-mille) via recount_processor_usage helper: cpu0..5 -> dom0, cpu6..7 -> dom1
    uint32_t busiest[kScmiMaxDomains] = { 0u, 0u };
    uint32_t sumBusyPm = 0u;
    const unsigned ncpu = ml_get_cpu_count();
    for (unsigned c = 0; c < ncpu && c < 8u; ++c) {
        const uint64_t idl = opd2515_cpu_idle_mach(static_cast<int>(c));
        const uint64_t di  = (idl >= gGov.lastIdle[c]) ? (idl - gGov.lastIdle[c]) : 0ULL;
        gGov.lastIdle[c] = idl;
        const uint32_t bpm = (spanAbs > di) ? static_cast<uint32_t>(((spanAbs - di) * 1000ULL) / spanAbs) : 0u;
        sumBusyPm += bpm;
        const uint32_t cl  = (c < 6u) ? 0u : 1u;
        if (bpm > busiest[cl]) busiest[cl] = bpm;
    }
    __atomic_store_n(&gGov.lastBusyPm[0], busiest[0], __ATOMIC_RELEASE);
    __atomic_store_n(&gGov.lastBusyPm[1], busiest[1], __ATOMIC_RELEASE);

    // 2. Read TSENS-v2 (49 sensors) every 12 ms
    tsensReadAll();
    const TsensSummary &ts = gTsens.last;
    if (ts.overallMaxDeciC > gGov.peakDieDeciC) {
        __atomic_store_n(&gGov.peakDieDeciC, ts.overallMaxDeciC, __ATOMIC_RELEASE);
    }

    const uint32_t pgen = __atomic_load_n(&gGov.profileGen, __ATOMIC_ACQUIRE);
    const uint8_t curProfile = __atomic_load_n(&gGov.profile, __ATOMIC_ACQUIRE);
    const ThermalPolicyParams &pol = thermalPolicyParams(curProfile);
    bool profileSwitched = false;
    if (pgen != gGov.appliedProfileGen) {
        gGov.appliedProfileGen = pgen;
        profileSwitched = true;
        for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
            gGov.cfg[d].boostMaxTempDeciC = pol.boostMaxTempDeciC;
            gGov.tcap[d].capIdx   = gGov.tcap[d].topSustainedIdx;
            gGov.tcap[d].pceilIdx = gGov.tcap[d].topSustainedIdx;
        }
        __atomic_store_n(&gGov.diePressure, 0u, __ATOMIC_RELEASE);
    }
    const bool thermOn = (__atomic_load_n(&gGov.thermGovOn, __ATOMIC_ACQUIRE) != 0u);
    const bool isBase100ms = gGov.ticks.base;
    const int32_t domTemp[kScmiMaxDomains] = { ts.perfMaxDeciC, ts.primeMaxDeciC };
    uint8_t blindNow = ThermalBlind::kSees;
    uint32_t shellCapIdx[kScmiMaxDomains]  = { gScmi.dom[0].topSustainedIdx, gScmi.dom[1].topSustainedIdx };

    if (thermOn) {
        blindNow = govTickBlind(ts.overallMaxDeciC, tickMs);
        if (blindNow == ThermalBlind::kOff) {
            govHandleEmergencyShutdown(3u, ts.overallMaxDeciC, 0);
            return;
        }
        __atomic_store_n(&gGov.blindNow, blindNow, __ATOMIC_RELEASE);
        for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
            if (blindNow != ThermalBlind::kSees) gGov.tcap[d].capIdx = 0u; // rises again by one step a second
            gGov.tcap[d].step20ms(groupTempDeciC(domTemp[d], ts.overallMaxDeciC), isBase100ms || profileSwitched, ms,
                                  pol.dieSoftDeciC, pol.dieCoolDeciC, pol.dieHotDeciC);
        }
        if (isBase100ms || profileSwitched) {
            const uint8_t dp = blindNow != ThermalBlind::kSees ? 3u : diePressureStepProfile(ts.overallMaxDeciC, gGov.diePressure, pol);
            __atomic_store_n(&gGov.diePressure, dp, __ATOMIC_RELEASE);
            // Update 8.8" chassis shell gear every ~5 seconds (400 x 12 ms), on first base tick, or on profile switch.
            // Wave 3B T3.1: prefers physical board/OLED NTCs via APPS-exclusive adc-sdam0 (PPID=0x090) with
            // automatic fallback to battery + 2.0 C proxy after 3 consecutive errors or under legacy profile.
            const bool ntcRef = (__atomic_exchange_n(&gGov.ntcRefreshReq, 0u, __ATOMIC_ACQ_REL) != 0u);
            if (profileSwitched || ntcRef || gGov.ticks.first || gGov.ticks.shell) {
                Opd2515BatteryTelemetry bt = {};
                opd2515_battery_get_telemetry(&bt);
                const bool batOk = bt.valid && bt.tempValid;

                const bool ntcOn = (__atomic_load_n(&gGov.ntcShellOn, __ATOMIC_ACQUIRE) != 0u);
                if (ntcRef && ntcOn) {
                    __atomic_store_n(&gGov.ntcConsecErrs, 0u, __ATOMIC_RELEASE);
                }
                const uint32_t consecErrs = __atomic_load_n(&gGov.ntcConsecErrs, __ATOMIC_ACQUIRE);
                bool ntcWanted = ntcOn &&
                                 (curProfile != kThermalProfileLegacy) &&
                                 (consecErrs < 3u);
                int32_t bDeci = kTsensInvalidDeciC, oDeci = kTsensInvalidDeciC;
                uint8_t ntcMask = 0u;
                if (ntcWanted) {
                    (void)opd2515_spmi_adc5_read_shell_ntc(&bDeci, &oDeci, &ntcMask);
                    if (ntcMask != 0u) {
                        __atomic_store_n(&gGov.ntcConsecErrs, 0u, __ATOMIC_RELEASE);
                        if (ntcMask & 1u) __atomic_store_n(&gGov.lastBoardNtcDeciC, bDeci, __ATOMIC_RELEASE);
                        if (ntcMask & 2u) __atomic_store_n(&gGov.lastOledNtcDeciC,  oDeci, __ATOMIC_RELEASE);
                    } else if (consecErrs < 3u) {
                        __atomic_store_n(&gGov.ntcConsecErrs, consecErrs + 1u, __ATOMIC_RELEASE);
                    }
                }
                bool usedNtc = false;
                const int32_t shellDeci = selectChassisShellTempDeciC(
                    ntcWanted, (ntcMask & 1u) != 0u, bDeci, (ntcMask & 2u) != 0u, oDeci,
                    batOk, bt.batCentiC, &usedNtc);
                if (shellDeci > kTsensInvalidDeciC) {
                    gGov.lastShellDeciC = shellDeci;
                    __atomic_store_n(&gGov.lastShellUsedNtc, usedNtc ? 1u : 0u, __ATOMIC_RELEASE);
                    const int32_t effShellDeci = shellDeci + pol.shellOffsetDeciC;
                    const int8_t sg = static_cast<int8_t>(shellGearStep(gGov.shellGear, effShellDeci));
                    gGov.shellGear = sg;
                    __atomic_store_n(&gGov.shellPressure, shellGearPressure(sg), __ATOMIC_RELEASE);
                }
                if (batOk) {
                    const uint8_t batSd = gGov.shutdown.stepBattery(bt.batCentiC, true);
                    if (batSd != 0u) {
                        govHandleEmergencyShutdown(batSd, ts.overallMaxDeciC, bt.batCentiC);
                        return;
                    }
                }
            }
            const uint8_t sp = __atomic_load_n(&gGov.shellPressure, __ATOMIC_ACQUIRE);
            const uint8_t p = (dp > sp) ? dp : sp;
            __atomic_store_n(&gGov.pressure, p, __ATOMIC_RELEASE);
            notifyIopmThermal(gGov.report.step(p, ms));
        }

        // Check hard die shutdown every 12 ms (8 consecutive ticks = 96 ms >= 120.0 C)
        const uint8_t dieSd = gGov.shutdown.stepDie(ts.overallMaxDeciC);
        if (dieSd != 0u) {
            govHandleEmergencyShutdown(dieSd, ts.overallMaxDeciC, 0);
            return;
        }

        if (gGov.shellGear >= 3 && gGov.shellGear < static_cast<int8_t>(kShellGearCount)) {
            for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
                uint16_t cap100 = kShellCpuCap100Khz[d][gGov.shellGear];
                if (cap100 > 0u) {
                    shellCapIdx[d] = scmiLevelAtMostKhz(gScmi.dom[d].levels, gScmi.dom[d].numLevels,
                                                        static_cast<uint32_t>(cap100) * 100u);
                }
            }
        }
        for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
            const uint32_t ucap = __atomic_load_n(&gUserCpuCapKhz[d], __ATOMIC_ACQUIRE);
            if (ucap > 0u) {
                const uint32_t uidx = scmiLevelAtMostKhz(gScmi.dom[d].levels, gScmi.dom[d].numLevels, ucap);
                if (uidx < shellCapIdx[d]) shellCapIdx[d] = uidx;
            }
        }
    } else {
        __atomic_store_n(&gGov.blindNow, static_cast<uint8_t>(ThermalBlind::kSees), __ATOMIC_RELEASE);
    }

    // 3. Shared UI/Input Activity + CPU Dynamic Governor (7B.2)
    const uint64_t fastSwapAbs = __atomic_load_n(&opd2515_ui_fast_swap_abs, __ATOMIC_ACQUIRE);
    const uint64_t touchAbs    = __atomic_load_n(&opd2515_ui_touch_abs, __ATOMIC_ACQUIRE);
    const uint64_t hidAbs      = __atomic_load_n(&opd2515_ui_hid_abs, __ATOMIC_ACQUIRE);
    const bool inputActive     = (touchAbs != 0ULL && absDeltaMs(nowAbs, touchAbs) < 400ULL) ||
                                 (hidAbs   != 0ULL && absDeltaMs(nowAbs, hidAbs)   < 400ULL);
    const bool fastSwapActive  = (fastSwapAbs != 0ULL && absDeltaMs(nowAbs, fastSwapAbs) < 60ULL);
    const bool off             = opd2515_buttons_is_screen_off() != 0;
    const bool pacedOff        = opd2515_buttons_is_sleep_paced() != 0;
    const bool swapBoostOn     = (__atomic_load_n(&opd2515_ui_swap_boost, __ATOMIC_ACQUIRE) != 0u);
    const bool uiActive        = !off && (inputActive || (fastSwapActive && swapBoostOn));
    const bool lowest          = gGov.shutdown.latchedReason != 0u || blindNow != ThermalBlind::kSees;
    const uint32_t diskKhz     = govTickDisk(tickMs, lowest);
    // A screen that has just gone off or is dark for another reason belongs to neither grid. Storage at work keeps the
    // pollers off it too: its state above needs a look every 12 ms.
    opd2515_quiet_tick(busiest[0] > busiest[1] ? busiest[0] : busiest[1],
                       (inputActive || fastSwapActive || off != pacedOff || diskKhz != 0u) ? 1 : 0, pacedOff ? 1 : 0);

    if (__atomic_load_n(&gGov.freqGovOn, __ATOMIC_ACQUIRE) != 0u) {
        const bool swapMaskOn      = (__atomic_load_n(&opd2515_ui_swap_mask, __ATOMIC_ACQUIRE) != 0u);
        if (!off && (inputActive || (fastSwapActive && swapMaskOn))) {
            uint64_t uiHold = 0ULL;
            nanoseconds_to_absolutetime((inputActive ? 30ULL : 24ULL) * NSEC_PER_MSEC, &uiHold);
            opd2515_psci_idle_set_ui_until(nowAbs + uiHold);
        }
        const uint8_t p = __atomic_load_n(&gGov.pressure, __ATOMIC_ACQUIRE);
        const bool turbo = (__atomic_load_n(&gGov.turboOn, __ATOMIC_ACQUIRE) != 0u);

        const bool allCoreHot = (busiest[0] >= 750u && busiest[1] >= 750u && ts.overallMaxDeciC >= 650);
        const uint32_t bgCapPerfKhz = govTickBgCap(uiActive);
        const bool lowPower = lowPowerNow();
        if (const uint32_t awakeMs = diskAwakeMs(diskKhz, off); awakeMs != 0u) {   // no shorter than what a touch asks for above
            uint64_t hold = 0ULL;
            nanoseconds_to_absolutetime(static_cast<uint64_t>(awakeMs) * NSEC_PER_MSEC, &hold);
            opd2515_psci_idle_set_ui_until(nowAbs + hold);
        }
        for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
            uint32_t effShellCap = lowPowerCpuCapIdx(gScmi.dom[d].levels, gScmi.dom[d].numLevels, shellCapIdx[d], lowPower);
            if (d == 0u && bgCapPerfKhz > 0u) {
                const uint32_t bidx = scmiLevelAtMostKhz(gScmi.dom[0].levels, gScmi.dom[0].numLevels, bgCapPerfKhz);
                if (bidx < effShellCap) effShellCap = bidx;
            }
            if (allCoreHot) {
                const uint32_t mcap = __atomic_load_n(&gMcHotCapKhz[d], __ATOMIC_ACQUIRE);
                if (mcap > 0u) {
                    const uint32_t midx = scmiLevelAtMostKhz(gScmi.dom[d].levels, gScmi.dom[d].numLevels, mcap);
                    if (midx < effShellCap) effShellCap = midx;
                }
            }
            gGov.cfg[d].allowBoost = !pacedOff && (d == 1u) && turbo &&
                                     !(allCoreHot && __atomic_load_n(&gMcHotCapKhz[1], __ATOMIC_ACQUIRE) > 0u);
            const bool sustained = gGov.darkBusy[d].step(darkBoostAllowed(pacedOff, thermOn, domTemp[d],
                                                                          __atomic_load_n(&opd2515_dark_busy_boost, __ATOMIC_RELAXED)),
                                                         busiest[d], tickMs);
            const uint32_t tceil = screenOffCeiling(gScmi.dom[d].levels, gScmi.dom[d].numLevels,
                thermOn ? gGov.tcap[d].effectiveCeiling() : gScmi.dom[d].topSustainedIdx, pacedOff, d, sustained);
            const uint32_t prev  = gGov.dom[d].curIdx;
            uint32_t next        = cpuGovStep(gScmi.dom[d].levels, gScmi.dom[d].numLevels,
                                              gGov.cfg[d], gGov.dom[d],
                                              busiest[d], domTemp[d], tceil, effShellCap,
                                              p, uiActive, lowest);
            if (diskKhz != 0u) {
                next = diskFloorIdx(gScmi.dom[d].levels, gScmi.dom[d].numLevels, diskKhz, prev, next, gGov.dom[d].lastLimIdx, domTemp[d]);
                gGov.dom[d].curIdx = next;
            }
            if (next != prev) {
                if (scmiFastSet(d, next)) {
                    __atomic_store_n(&gGov.curMhz[d], (gScmi.dom[d].levels[next].khz + 500u) / 1000u, __ATOMIC_RELEASE);
                }
            }
        }
    }

    // 3b. Wave 1/4 (docs/34 T1.2 + T4.2) CPU-only decoupled DDR/LLCC bandwidth auto-scaling.
    // Decoupled from gGov.freqGovOn so `freq gov off` never silently freezes DDR at 4.8 GB/s.
    // K4.2: pass `inputActive` (real touch/HID only, never fastSwap) to hold 16.5 GB/s during active bursts.
    govTickDdrAuto(busiest[0], busiest[1], sumBusyPm, uiActive, inputActive);
}

static uint32_t gGovWakeEvt = 0u;
static volatile uint32_t gGovInShortSleep = 0u;
static volatile uint64_t gGovLastInputWakeAbs = 0ULL;

extern "C" void opd2515_gov_wake_on_input(uint64_t nowAbs) {
    if (__atomic_load_n(&gGov.running, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&gGov.freqGovOn, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&gGovInShortSleep, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }
    const uint64_t prev = __atomic_load_n(&gGovLastInputWakeAbs, __ATOMIC_RELAXED);
    if (prev != 0ULL && absDeltaMs(nowAbs, prev) < 150ULL) {
        return;
    }
    __atomic_store_n(&gGovLastInputWakeAbs, nowAbs, __ATOMIC_RELAXED);
    thread_wakeup(reinterpret_cast<event_t>(&gGovWakeEvt));
}

static void govThreadMain(void *, wait_result_t) {
    __atomic_store_n(&gGov.running, 1u, __ATOMIC_RELEASE);
    govInitDomains();
    sm8845_usbcon_printf("\r\n[s7] gov thread STARTED (freq=%u thermal=%u turbo=%u, 12ms tick)\r\n",
                         gGov.freqGovOn, gGov.thermGovOn, gGov.turboOn);
    while (__atomic_load_n(&gGov.runRequested, __ATOMIC_ACQUIRE) != 0u) {
        if (opd2515_lpm_is_sleeping()) {
            gGov.onGrid = false;
            IOSleep(250u);
        } else {
            __atomic_store_n(&gGovInShortSleep, 1u, __ATOMIC_RELEASE);
            const uint32_t gridMs = govMayUseGrid(gTsens.last.overallMaxDeciC, __atomic_load_n(&gGov.pressure, __ATOMIC_ACQUIRE))
                                        ? opd2515_quiet_delay_ms(1u) : 0u;
            gGov.onGrid = gridMs != 0u;
            assert_wait_timeout(reinterpret_cast<event_t>(&gGovWakeEvt), THREAD_UNINT, gridMs != 0u ? gridMs : GovTicks::kTickMs, NSEC_PER_MSEC);
            thread_block(THREAD_CONTINUE_NULL);
            __atomic_store_n(&gGovInShortSleep, 0u, __ATOMIC_RELEASE);
        }
        if (__atomic_load_n(&gGov.runRequested, __ATOMIC_ACQUIRE) == 0u) break;
        govTickOnce();
    }
    notifyIopmThermal(0u);
    __atomic_store_n(&gGov.blindNow, static_cast<uint8_t>(ThermalBlind::kSees), __ATOMIC_RELEASE);
    opd2515_quiet_tick(0u, 1, 0); // nobody would end the pollers' grid
    __atomic_store_n(&gGov.running, 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("\r\n[s7] gov thread STOPPED (d0 chg=%u ui=%u, d1 chg=%u boost=%u)\r\n",
                         gGov.dom[0].changes, gGov.dom[0].uiFloorTicks,
                         gGov.dom[1].changes, gGov.dom[1].boostTicks);
    thread_terminate(current_thread());
}

static bool ensureGovThreadStarted() {
    if (!scmiProbeReadOnly()) return false;
    if (!gScmi.dom[0].fcTrusted || !gScmi.dom[1].fcTrusted) {
        sm8845_usbcon_printf("\r\n[s7] REFUSED: FastChannel addresses not verified\r\n");
        return false;
    }
    if (__atomic_load_n(&gGov.running, __ATOMIC_ACQUIRE) != 0u) return true;
    __atomic_store_n(&gGov.runRequested, 1u, __ATOMIC_RELEASE);
    thread_t th = nullptr;
    if (kernel_thread_start(govThreadMain, nullptr, &th) != KERN_SUCCESS) {
        __atomic_store_n(&gGov.runRequested, 0u, __ATOMIC_RELEASE);
        return false;
    }
    thread_deallocate(th);
    for (int i = 0; i < 50 && __atomic_load_n(&gGov.running, __ATOMIC_ACQUIRE) == 0u; ++i) IOSleep(10);
    return __atomic_load_n(&gGov.running, __ATOMIC_ACQUIRE) != 0u;
}

static void maybeStopGovThread() {
    if (__atomic_load_n(&gGov.freqGovOn, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gGov.thermGovOn, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gDdr.autoOn, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    __atomic_store_n(&gGov.runRequested, 0u, __ATOMIC_RELEASE);
    for (int i = 0; i < 50 && __atomic_load_n(&gGov.running, __ATOMIC_ACQUIRE) != 0u; ++i) IOSleep(10);
}

// ============================================================================
// 4. Built-in Real Silicon Clock Measurement (`freq load <dom> <ms>`)
// ============================================================================
__attribute__((noinline))
static uint32_t measureClockHereMhz(uint32_t sampleMs) {
    uint64_t span = 0;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(sampleMs) * NSEC_PER_MSEC, &span);
    uint64_t x = 1ULL, mask = 0x55aa55aaULL, rounds = 0ULL;
    const uint64_t start = mach_absolute_time();
    uint64_t now = start;
    do {
        // Alternate register EOR/ADD (16 dependent 1-cycle ALU ops): consecutive
        // `add %0, %0, #1` is fused by Oryon (+33% vs register ALU on Perf, +14% on Prime).
        for (int i = 0; i < 1000; ++i) {
            __asm__ volatile(
                "eor %0, %0, %1\n add %0, %0, %1\n eor %0, %0, %1\n add %0, %0, %1\n"
                "eor %0, %0, %1\n add %0, %0, %1\n eor %0, %0, %1\n add %0, %0, %1\n"
                "eor %0, %0, %1\n add %0, %0, %1\n eor %0, %0, %1\n add %0, %0, %1\n"
                "eor %0, %0, %1\n add %0, %0, %1\n eor %0, %0, %1\n add %0, %0, %1\n"
                : "+&r"(x) : "r"(mask));
        }
        rounds += 1000ULL;
        now = mach_absolute_time();
    } while (now - start < span);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now - start, &ns);
    return ns ? static_cast<uint32_t>((rounds * 16ULL * 1000ULL) / ns) : 0u;
}

__attribute__((noinline))
static void runCpuLoadBench(uint32_t dom, uint32_t durMs) {
    if (dom >= kScmiMaxDomains) dom = 0u;
    if (durMs < 100u) durMs = 100u;
    if (durMs > 10000u) durMs = 10000u;
    const int cpu = (dom == 1u) ? 6 : 1;
    processor_t p = cpu_to_processor(cpu);
    if (p == OPD_PROCESSOR_NULL) {
        sm8845_usbcon_printf("\r\n[freq] load: cpu%d unavailable\r\n", cpu);
        return;
    }
    thread_bind(p);
    thread_block(THREAD_CONTINUE_NULL);

    uint32_t minMhz = 0xffffffffu, maxMhz = 0u, lastMhz = 0u, samples = 0u;
    uint64_t sumMhz = 0ULL;
    const uint64_t t0 = nowMs();
    while (nowMs() - t0 < durMs) {
        const uint32_t mhz = measureClockHereMhz(50u);
        lastMhz = mhz;
        sumMhz += mhz;
        samples++;
        if (mhz < minMhz) minMhz = mhz;
        if (mhz > maxMhz) maxMhz = mhz;
    }

    thread_bind(OPD_PROCESSOR_NULL);
    thread_block(THREAD_CONTINUE_NULL);

    tsensReadAll();
    int32_t tw = 0, tf = 0;
    fmtDeci(gTsens.last.overallMaxDeciC, tw, tf);
    const uint32_t avgMhz = samples ? static_cast<uint32_t>(sumMhz / samples) : 0u;
    const uint32_t govMhz = __atomic_load_n(&gGov.curMhz[dom], __ATOMIC_ACQUIRE);
    sm8845_usbcon_printf(
        "\r\n[freq] load: dom=%u cpu=%d dur=%ums measured_avg=%uMHz min=%uMHz max=%uMHz last=%uMHz gov_mhz=%uMHz tsens_max_c=%d.%d\r\n",
        dom, cpu, durMs, avgMhz, (samples ? minMhz : 0u), maxMhz, lastMhz, govMhz, tw, tf);
}

// ============================================================================
// 5. Console Dump Helpers
// ============================================================================
__attribute__((noinline))
static void dumpThermal(bool allSensors) {
    tsensReadAll();
    const TsensSummary &s = gTsens.last;
    int32_t ow, of, pw, pf, rw, rf, gw, gf, dw, df, nw, nf, mw, mf;
    fmtDeci(s.overallMaxDeciC, ow, of);
    fmtDeci(s.perfMaxDeciC,    pw, pf);
    fmtDeci(s.primeMaxDeciC,   rw, rf);
    fmtDeci(s.gpuMaxDeciC,     gw, gf);
    fmtDeci(s.ddrDeciC,        dw, df);
    fmtDeci(s.nspMaxDeciC,     nw, nf);
    fmtDeci(s.mdmMaxDeciC,     mw, mf);
    sm8845_usbcon_printf(
        "\r\n[thermal] valid=%u/49 tsens_max_c=%d.%d (tsens%u[%u]) perf=%d.%d prime=%d.%d gpu=%d.%d ddr=%d.%d nsp=%d.%d mdm=%d.%d\r\n",
        s.validCount, ow, of, s.hotCtrl, s.hotSensor,
        pw, pf, rw, rf, gw, gf, dw, df, nw, nf, mw, mf);
    if (!allSensors) return;
    for (uint32_t c = 0; c < kTsensCtrlCount; ++c) {
        sm8845_usbcon_printf("[thermal]  %s:", kTsensCtrls[c].name);
        for (uint32_t i = 0; i < kTsensCtrls[c].numSensors; ++i) {
            int32_t d = gTsens.grid[c][i];
            if (d <= kTsensInvalidDeciC) {
                sm8845_usbcon_printf(" [%u]=na", i);
            } else {
                int32_t w = d / 10, f = (d < 0 ? -d : d) % 10;
                sm8845_usbcon_printf(" [%u]=%d.%d", i, w, f);
            }
        }
        sm8845_usbcon_printf("\r\n");
    }
}

__attribute__((noinline))
static void dumpThermalGovStatus() {
    tsensReadAll();
    int32_t pw = 0, pf = 0, sw = 0, sf = 0, bw = 0, bf = 0, ow = 0, of = 0;
    fmtDeci(gGov.peakDieDeciC, pw, pf);
    fmtDeci(gGov.lastShellDeciC, sw, sf);
    fmtDeci(__atomic_load_n(&gGov.lastBoardNtcDeciC, __ATOMIC_ACQUIRE), bw, bf);
    fmtDeci(__atomic_load_n(&gGov.lastOledNtcDeciC, __ATOMIC_ACQUIRE), ow, of);
    sm8845_usbcon_printf(
        "\r\n[thermal] gov=%u running=%u pressure=%u(die=%u,shell=%u) shell_gear=%d shell=%d.%dC peak_die=%d.%dC "
        "ceil=d0:%u/%u d1:%u/%u sd_latch=%u profile=%s ntc=%u(src=%s,b=%d.%d,o=%d.%d,err=%u) macos_level=%u\r\n",
        gGov.thermGovOn, gGov.running, gGov.pressure, gGov.diePressure, gGov.shellPressure,
        static_cast<int>(gGov.shellGear), sw, sf,
        pw, pf,
        gGov.tcap[0].pceilIdx, gGov.tcap[0].capIdx,
        gGov.tcap[1].pceilIdx, gGov.tcap[1].capIdx,
        gGov.shutdown.latchedReason,
        thermalProfileName(__atomic_load_n(&gGov.profile, __ATOMIC_ACQUIRE)),
        __atomic_load_n(&gGov.ntcShellOn, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gGov.lastShellUsedNtc, __ATOMIC_ACQUIRE) ? "ntc" : "bat",
        bw, bf, ow, of,
        __atomic_load_n(&gGov.ntcConsecErrs, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gGov.reportedLevel, __ATOMIC_ACQUIRE));
    sm8845_usbcon_printf("[thermal] blind mode=%u now=%u ms seen=%u\r\n", opd2515_thermal_blind, gGov.blind.ms, gGov.blind.episodes);
}

__attribute__((noinline))
static void dumpFreq(bool showTable, bool showFc) {
    bool ok = scmiProbeReadOnly();
    if (!ok) {
        sm8845_usbcon_printf("\r\n[freq] SCMI 0x13 probe unavailable (base=0x%x perf=0x%x doms=%u)\r\n",
                             gScmi.baseVer, gScmi.perfVer, gScmi.numDomains);
        return;
    }
    const uint32_t perfMhz  = (gScmi.dom[0].curKhz + 500u) / 1000u;
    const uint32_t primeMhz = (gScmi.dom[1].curKhz + 500u) / 1000u;
    sm8845_usbcon_printf(
        "\r\n[freq] cpu_perf_mhz=%u (lvl=%u lim=%u..%u sust=%uMHz) cpu_prime_mhz=%u (lvl=%u lim=%u..%u sust=%uMHz) "
        "gov=%u turbo=%u busy=%u%%/%u%%\r\n",
        perfMhz,  gScmi.dom[0].curLevel, gScmi.dom[0].minLimit, gScmi.dom[0].maxLimit, gScmi.dom[0].attr.sustainedKhz / 1000u,
        primeMhz, gScmi.dom[1].curLevel, gScmi.dom[1].minLimit, gScmi.dom[1].maxLimit, gScmi.dom[1].attr.sustainedKhz / 1000u,
        gGov.freqGovOn, gGov.turboOn, gGov.lastBusyPm[0] / 10u, gGov.lastBusyPm[1] / 10u);

    if (showTable) {
        for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
            const ScmiDomainState &ds = gScmi.dom[d];
            sm8845_usbcon_printf("[freq] dom%u (%s, idx=%u, n=%u, topSust=%u):", d, ds.attr.name, ds.attr.indexingMode, ds.numLevels, ds.topSustainedIdx);
            for (uint32_t i = 0; i < ds.numLevels; ++i) {
                sm8845_usbcon_printf(" %u:%u", ds.levels[i].level, ds.levels[i].khz / 1000u);
            }
            sm8845_usbcon_printf("\r\n");
        }
    }
    if (showFc) {
        for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
            const ScmiDomainState &ds = gScmi.dom[d];
            sm8845_usbcon_printf("[freq] dom%u FC trusted=%u set(ok=%u chan=0x%llx/%u db=0x%llx set=0x%llx) get(ok=%u chan=0x%llx/%u)\r\n",
                                 d, ds.fcTrusted ? 1u : 0u, ds.fcSetValid ? 1u : 0u,
                                 (unsigned long long)ds.fcSet.chanAddr, ds.fcSet.chanSize,
                                 (unsigned long long)ds.fcSet.dbAddr, (unsigned long long)ds.fcSet.dbSet,
                                 ds.fcGetValid ? 1u : 0u,
                                 (unsigned long long)ds.fcGet.chanAddr, ds.fcGet.chanSize);
        }
    }
}

__attribute__((noinline))
static void doFreqSetSingle(uint32_t d, uint32_t idx) {
    if (!scmiProbeReadOnly()) {
        sm8845_usbcon_printf("\r\n[freq] set failed: SCMI unavailable\r\n");
        return;
    }
    if (d >= kScmiMaxDomains || idx >= gScmi.dom[d].numLevels) {
        sm8845_usbcon_printf("\r\n[freq] set invalid: dom=%u idx=%u (max=%u)\r\n",
                             d, idx, (d < kScmiMaxDomains) ? gScmi.dom[d].numLevels : 0u);
        return;
    }
    const uint32_t targetMhz = (gScmi.dom[d].levels[idx].khz + 500u) / 1000u;
    const bool ok = scmiFastSet(d, idx);
    IOSleep(2);
    IOLockLock(gScmi.lock);
    scmiRefreshCurLocked();
    IOLockUnlock(gScmi.lock);
    const uint32_t rbMhz = (gScmi.dom[d].curKhz + 500u) / 1000u;
    __atomic_store_n(&gGov.curMhz[d], rbMhz, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("\r\n[freq] set dom=%u idx=%u target=%uMHz ok=%u readback_lvl=%u readback=%uMHz\r\n",
                         d, idx, targetMhz, ok ? 1u : 0u, gScmi.dom[d].curLevel, rbMhz);
}

// ============================================================================
// 6. Unified `sys snap`
// ============================================================================
__attribute__((noinline))
static void dumpSysSnap(bool pollScmi) {
    if (pollScmi && !__atomic_load_n(&gGov.freqGovOn, __ATOMIC_ACQUIRE)) {
        (void)scmiProbeReadOnly();
    }

    static Opd2515CoreTelemetryV1 sCore = {};
    opd2515_hwmon_sample_core(&sCore, 1);

    int32_t tmaxW = 0, tmaxF = 0;
    fmtDeci(sCore.tsensMaxDeciC, tmaxW, tmaxF);
    int32_t bcAbs = (sCore.batCentiC < 0) ? -sCore.batCentiC : sCore.batCentiC;
    const uint32_t gpuBusy = (sCore.gpuBusyPct > 0u) ? 1u : 0u;

    sm8845_usbcon_printf(
        "\r\n[sys] snap: uptime_ms=%llu battery_mv=%d battery_ma=%d dischg=%u chg_susp=%u power_mw=%d soc=%u%% bat_c=%d.%02d "
        "tsens_max_c=%d.%d cpu_perf_mhz=%u cpu_prime_mhz=%u gpu_mhz=%u gpu_busy=%u gpu_busy_pct=%u gpu_gx=%u gpu_dcvs=%u gpu_ifpc=%u/%u%% "
        "cstate=%u(%u/%u/%u%%) ddr_kbps=%u gov=%u press=%u bl_pct=%u intf=%u cb3_fsr=0x%x cb0_fsr=0x%x smmu_err=%u\r\n",
        (unsigned long long)sCore.uptimeMs,
        sCore.vbatMv, sCore.ibatMa, sCore.dischg, sCore.chgSusp, sCore.powerMw, sCore.socPct,
        sCore.batCentiC / 100, bcAbs % 100,
        tmaxW, tmaxF, sCore.cpuPerfMhz, sCore.cpuPrimeMhz,
        sCore.gpuMhz, gpuBusy, sCore.gpuBusyPct, sCore.gpuGxOn, sCore.gpuDcvsOn, sCore.gpuIfpcOn, sCore.gpuIfpcPct,
        sCore.idleMode, sCore.c4Pct, sCore.cl5Pct, sCore.ss3Pct,
        __atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE),
        sCore.freqGovOn, sCore.thermalPressure,
        sCore.blPct, sCore.intfFrame, sCore.dpuCb3Fsr, sCore.gpuCb0Fsr, sCore.smmuErrCount);
}

__attribute__((noinline))
static void dumpPmIdle(bool doProbe) {
    if (doProbe) {
        uint32_t ver = 0u;
        int32_t susp = 0, smod = 0, res = 0;
        opd2515_psci_idle_probe(&ver, &susp, &smod, &res);
        sm8845_usbcon_printf(
            "\r\n[pm] PSCI %u.%u: CPU_SUSPEND feat=0x%x (OSI=%u extID=%u) SET_SUSPEND_MODE=%d STAT_RES=%d\r\n",
            ver >> 16, ver & 0xffffu, static_cast<uint32_t>(susp),
            (susp >= 0 && (susp & 1)) ? 1u : 0u, (susp >= 0 && (susp & 2)) ? 1u : 0u, smod, res);
    }
    uint64_t wfiC = 0, c4C = 0, cl5C = 0, ss3C = 0, wfiNs = 0, c4Ns = 0, cl5Ns = 0, ss3Ns = 0, fails = 0, uiSk = 0;
    int32_t lastErr = 0;
    uint32_t osi = 0u;
    opd2515_psci_idle_get_stats(&wfiC, &c4C, &cl5C, &ss3C, &wfiNs, &c4Ns, &cl5Ns, &ss3Ns,
                                &fails, &uiSk, &lastErr, &osi);
    const uint64_t tot = wfiNs + c4Ns + cl5Ns + ss3Ns;
    sm8845_usbcon_printf(
        "\r\n[pm] idle mode=%u (0=wfi,1=c4,2=cl5,3=ss3) osi=%u wfi=%llu(%u%%) c4=%llu(%u%%) cl5=%llu(%u%%) ss3=%llu(%u%%) ui_skip=%llu fail=%llu err=%d\r\n",
        opd2515_psci_idle_get_mode(), osi,
        (unsigned long long)wfiC, tot ? static_cast<uint32_t>((wfiNs * 100ULL) / tot) : 0u,
        (unsigned long long)c4C,  tot ? static_cast<uint32_t>((c4Ns  * 100ULL) / tot) : 0u,
        (unsigned long long)cl5C, tot ? static_cast<uint32_t>((cl5Ns * 100ULL) / tot) : 0u,
        (unsigned long long)ss3C, tot ? static_cast<uint32_t>((ss3Ns * 100ULL) / tot) : 0u,
        (unsigned long long)uiSk, (unsigned long long)fails, lastErr);
}

// The one `pm freeze` run in progress (the console worker is the only user).
struct FreezeRun {
    int32_t  rc;
    int32_t  ddrRc;
    int32_t  mdpRc;
    int32_t  wifiRc;
    uint32_t mode;
    bool     chgSusp;
    uint64_t out[6];
    uint64_t ns[2];
    Opd2515BatteryTelemetry bat[2];
    uint64_t cl5Cnt[2], cl5Ns[2], ss3Cnt[2], ss3Ns[2], cl5Den[2], ss3Den[2];
};
static FreezeRun gFreezeRun;
static uint32_t  gFreezeWakeMode; // 1: woken by interrupt and RSC timer only, 2: also send the `lpm rail` votes, 4: UFS link in HIBERN8
static FreezeRun gFreezeFirst; // the first of the two runs of `pm freeze … unplug`, mode 0 = none

__attribute__((noinline))
static void freezeSample(unsigned i) {
    FreezeRun &r = gFreezeRun;
    opd2515_battery_refresh_now();
    IOSleep(600);
    opd2515_battery_get_telemetry(&r.bat[i]);
    absolutetime_to_nanoseconds(mach_continuous_time(), &r.ns[i]);
    opd2515_psci_idle_get_stats(nullptr, nullptr, &r.cl5Cnt[i], &r.ss3Cnt[i], nullptr, nullptr, &r.cl5Ns[i], &r.ss3Ns[i],
                                nullptr, nullptr, nullptr, nullptr);
    opd2515_psci_idle_get_ext(&r.cl5Den[i], &r.ss3Den[i], nullptr, nullptr, nullptr, nullptr);
}

__attribute__((noinline))
static void freezeRun(uint32_t sec, bool lowDdr, bool stopMdp, bool wifiSleep) {
    gFreezeRun = {};
    IOSleep(2000);
    freezeSample(0);
    int ddrRc = 1, mdpRc = 1, wifiRc = 1;
    if (wifiSleep) wifiRc = opd2515_wifi_chip_sleep();
    if (lowDdr && ddrEnsureProbed() && gDdr.voteLock) {
        IOLockLock(gDdr.voteLock);
        const uint32_t cur = __atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE);
        const uint32_t high = cur > opd2515_lpm::kDdrRestoreKbps ? cur : opd2515_lpm::kDdrRestoreKbps;
        const auto low = opd2515_lpm::clampDdrSleepPair(1u);
        const uint32_t ddr[2][3] = {
            { gDdr.shAddr, rpmhBcmVoteWord(low.shKbps, gDdr.shUnit, gDdr.shWidth, 16u, true),
              rpmhBcmVoteWord(high, gDdr.shUnit, gDdr.shWidth, 16u, true) },
            { gDdr.mcAddr, rpmhBcmVoteWord(low.mcKbps, gDdr.mcUnit, gDdr.mcWidth, 4u, true),
              rpmhBcmVoteWord(high, gDdr.mcUnit, gDdr.mcWidth, 4u, true) },
        };
        gFreezeRun.rc = opd2515_lpm_freeze(sec, gFreezeRun.out, ddr, &ddrRc, stopMdp, &mdpRc, gFreezeWakeMode);
        if (ddrRc <= 0) __atomic_store_n(&gDdr.curKbps, high, __ATOMIC_RELEASE);
        IOLockUnlock(gDdr.voteLock);
    } else {
        gFreezeRun.rc = opd2515_lpm_freeze(sec, gFreezeRun.out, nullptr, &ddrRc, stopMdp, &mdpRc, gFreezeWakeMode);
    }
    if (wifiRc == 0) opd2515_wifi_chip_wake();
    gFreezeRun.wifiRc = wifiRc;
    gFreezeRun.ddrRc = ddrRc;
    gFreezeRun.mdpRc = mdpRc;
    freezeSample(1);
}

__attribute__((noinline))
static void freezePrint(const FreezeRun &r) {
    const uint32_t mode = r.mode;
    const bool chgSusp = r.chgSusp;
    const uint64_t winMs = (r.ns[1] - r.ns[0]) / 1000000ULL;
    sm8845_usbcon_printf(
        "\r\n[pm] freeze WAKE rc=%d mode=%u slept=%llums polls=%llu ipi=%llu other=%llu irq=%llu missing=0x%llx\r\n",
        r.rc, mode, (unsigned long long)(r.out[0] / 1000000ULL), (unsigned long long)r.out[1],
        (unsigned long long)r.out[2], (unsigned long long)r.out[3], (unsigned long long)r.out[4],
        (unsigned long long)r.out[5]);
    sm8845_usbcon_printf(
        "[pm] freeze avg_mw=%u uah=%d->%d mv=%d window=%llums chg_susp=%u usb=%u ddr_low=%d mdp_off=%d wifi=%d\r\n",
        opd2515_lpm::avgPowerMw(r.bat[0].chargeUah, r.bat[1].chargeUah, r.bat[1].vbatMv, winMs),
        r.bat[0].chargeUah, r.bat[1].chargeUah, r.bat[1].vbatMv, (unsigned long long)winMs,
        chgSusp ? 1u : 0u, r.bat[1].usbOnline, r.ddrRc, r.mdpRc, r.wifiRc);
    sm8845_usbcon_printf(
        "[pm] freeze cl5=%llu/%llums ss3=%llu/%llums den=%llu/%llu\r\n",
        (unsigned long long)(r.cl5Cnt[1] - r.cl5Cnt[0]), (unsigned long long)((r.cl5Ns[1] - r.cl5Ns[0]) / 1000000ULL),
        (unsigned long long)(r.ss3Cnt[1] - r.ss3Cnt[0]), (unsigned long long)((r.ss3Ns[1] - r.ss3Ns[0]) / 1000000ULL),
        (unsigned long long)(r.cl5Den[1] - r.cl5Den[0]), (unsigned long long)(r.ss3Den[1] - r.ss3Den[0]));
}

// kern.opd2515.sleep_charge_retry: 1 = a short sleep when the charging session does not end, see opd2515_lpm::ChargeRetry.
// 2 is for tests: every sleep counts as one whose session did not end.
extern "C" { volatile uint32_t opd2515_sleep_charge_retry = 0u; }

// kern.opd2515.sleep_battery_settle: 1 = the CPUs stop again only when our questions to the charging firmware are answered, for at
// most opd2515_wake::kSettleMaxMs. An answer that comes after they have stopped wakes them once more. The firmware's own reports
// are not touched.
extern "C" { volatile uint32_t opd2515_sleep_battery_settle = 0u; }

// kern.opd2515.sleep_battery_mute: 1 = a system sleep without a charger stops the battery service's reports, see opd2515_wake::Mute.
// 0 until it is proven on the tablet that the firmware takes the request and that a charger plugged in during the sleep is found.
extern "C" { volatile uint32_t opd2515_sleep_battery_mute = 0u; }

// macOS system sleep (`pm sys on`): IOCPUSleepKernel() calls sysSleep() after the drivers went down.
struct SysSleep {
    uint32_t maxSec; // 0: until the power key
    uint32_t wifi;
    uint32_t count;
    uint32_t chunks;
    int32_t  rc;
    int32_t  wifiRc;      // 0: the Wi-Fi chip is suspended, 1: not asked for
    int32_t  wifiFirstRc; // when the sleep began
    opd2515_lpm::NetRetry wifiRetry;
    uint64_t wifiRetryNs; // awake for the retries
    uint32_t audio;  // bit 0: microphone stopped, bit 1: playback stopped
    uint64_t sleptNs;
    uint64_t ss3Ns;
    Opd2515BatteryTelemetry bat; // when the last sleep began
    uint64_t batNs;
    uint64_t retries; // attempts at the deepest state that came too early
    uint64_t soc[3]; // ms in aosd, cxsd, ddr during the last sleep
    thread_call_t screenOn;
    uint64_t alarm[opd2515_lpm::kAlarmCount]; // UTC seconds, 0: not set
    uint32_t wake;                            // the WakeAlarm that ended the last sleep, or kAlarmNone
    uint32_t darkWakes;
    opd2515_lpm::ChargeRetry chargeRetry;
    uint32_t lit;         // the system had its graphics capability since the last sleep
    uint32_t remote;      // why a message from another processor ended the last sleep
    uint32_t remoteIrqs;  // messages that arrived during the last sleep
    uint32_t settleMs;    // of the last sleep: awake for answers of the charging firmware
    opd2515_wake::Mute mute; // of the sleep under way, or of the last one
    uint32_t muteReplies; // replies to "reports off" when the sleep began, and how many came during it
    uint32_t onReplies;   // replies to "reports on" when the sleep began
    uint32_t onlineKnown; // in this sleep the firmware has said whether a charger is there
    uint32_t onlineSeq;   // answers about the charger already seen
    uint32_t asleep;
    uint32_t lidOpened;
    uint32_t lidTold;     // 0 nothing, 1 open, 2 closed
    OSObject *alarmHandle;
    uint32_t noGraphics;  // the system is without its graphics capability: asleep, in a dark wake, or on its way there
    uint64_t announcedAbs; // macOS has told its programs that it is going to sleep, 0 = no
    uint32_t blankHeld;    // meanwhile the display was blanked and not woken for it
    uint32_t wakeDue;      // the driver's sleep has ended and sysScreenOn has yet to run
};
static SysSleep gSys;

static uint64_t sysSinceAnnouncedMs(void) {
    const uint64_t at = __atomic_load_n(&gSys.announcedAbs, __ATOMIC_ACQUIRE), now = mach_absolute_time();
    uint64_t ns = 0;
    if (at == 0u) return ~0ULL;
    if (now > at) absolutetime_to_nanoseconds(now - at, &ns);
    return ns / 1000000ULL;
}

static void idleMacOff(void);
static void idleMacMayBeOn(void);

// For the announcement, and for the sleep called off or come to an end.
static IOReturn sysAnnounced(void *, void *, natural_t message, IOService *, void *, vm_size_t) {
    if (message == kIOMessageSystemWillSleep) {
        __atomic_store_n(&gSys.blankHeld, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSys.announcedAbs, mach_absolute_time() | 1u, __ATOMIC_RELEASE);
    } else if (message == kIOMessageSystemWillNotSleep || message == kIOMessageSystemHasPoweredOn) {
        __atomic_store_n(&gSys.announcedAbs, 0ULL, __ATOMIC_RELEASE);
        // A blank held back for a sleep that was called off gets its wake now.
        if (__atomic_exchange_n(&gSys.blankHeld, 0u, __ATOMIC_ACQ_REL) != 0u && message == kIOMessageSystemWillNotSleep)
            opd2515_fb_notify_blank_suppressed();
        idleMacMayBeOn();
    }
    return kIOReturnSuccess;
}

static void idleSetDefault(void);

static void sysAnnouncedListen(void *, wait_result_t) {
    IONotifier *n = nullptr;
    for (uint32_t i = 0; i < 600u && !n; ++i) {
        if (IOService::getPMRootDomain()) n = registerSleepWakeInterest(sysAnnounced, nullptr, nullptr);
        if (!n) IOSleep(200);
    }
    if (!n) sm8845_usbcon_printf("\r\n[pm] no sleep announcement: a sleep chosen with the screen on may be called off\r\n");
    if (IOService::getPMRootDomain()) idleSetDefault(); // system sleep registers with the root domain
    thread_terminate(current_thread());
}

// macOS is on its way to sleep: nothing but a person may tell it now that somebody is there.
extern "C" bool opd2515_sys_sleep_on_its_way(void) {
    return opd2515_lpm::sleepOnItsWay(sysSinceAnnouncedMs());
}

// The display driver keeps the picture against a blank: may it wake the display for that?
extern "C" bool opd2515_sys_blank_wakes_screen(bool wanted) {
    const uint64_t ms = sysSinceAnnouncedMs();
    const bool wakes = opd2515_lpm::blankWakesScreen(wanted, opd2515_buttons_is_screen_off() != 0, ms);
    if (!wakes && wanted && opd2515_lpm::sleepOnItsWay(ms)) __atomic_store_n(&gSys.blankHeld, 1u, __ATOMIC_RELEASE);
    return wakes;
}

static IOReturn sysCapability(void *, void *, UInt32 type, IOService *, void *arg, vm_size_t size) {
    if (type != kIOMessageSystemCapabilityChange || !arg || size < sizeof(IOPMSystemCapabilityChangeParameters)) {
        return kIOReturnUnsupported;
    }
    const auto *p = static_cast<const IOPMSystemCapabilityChangeParameters *>(arg);
    const bool graphics = (p->toCapabilities & kIOPMSystemCapabilityGraphics) != 0u;
    __atomic_store_n(&gSys.noGraphics, graphics ? 0u : 1u, __ATOMIC_RELEASE);
    if (!graphics) opd2515_buttons_cancel_display_request();
    if (graphics) {
        __atomic_store_n(&gSys.lit, 1u, __ATOMIC_RELEASE);
        idleMacMayBeOn();
    }
    return kIOReturnSuccess;
}

// powerd sets these on its way into sleep.
static IOReturn sysAlarmSet(OSObject *, const OSSymbol *type, OSObject *val, uintptr_t) {
    OSData *data = OSDynamicCast(OSData, val);
    if (!data || data->getLength() < sizeof(IOPMCalendarStruct)) return kIOReturnBadArgument;
    const IOPMCalendarStruct *c = static_cast<const IOPMCalendarStruct *>(data->getBytesNoCopy());
    const uint32_t kind = type->isEqualTo(kIOPMSettingAutoWakeCalendarKey) ? opd2515_lpm::kAlarmUser :
                          type->isEqualTo(kIOPMSettingSleepServiceWakeCalendarKey) ? opd2515_lpm::kAlarmService :
                          opd2515_lpm::kAlarmMaintenance;
    const uint64_t utc = opd2515_lpm::calendarToUtc(c->year, c->month, c->day, c->hour, c->minute, c->second);
    __atomic_store_n(&gSys.alarm[kind], utc, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[pm] wake alarm %s=%llu\r\n", type->getCStringNoCopy(), (unsigned long long)utc);
    return kIOReturnSuccess;
}

static void sysAlarmListen(void) {
    static const OSSymbol *keys[4] = {};
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (gSys.alarmHandle || !root) return;
    keys[0] = OSSymbol::withCString(kIOPMSettingAutoWakeCalendarKey);
    keys[1] = OSSymbol::withCString(kIOPMSettingMaintenanceWakeCalendarKey);
    keys[2] = OSSymbol::withCString(kIOPMSettingSleepServiceWakeCalendarKey);
    if (keys[0] && keys[1] && keys[2]) (void)root->registerPMSettingController(keys, sysAlarmSet, root, 0, &gSys.alarmHandle);
    static uint32_t netFeature = 0u;
    root->publishFeature("WakeOnMagicPacket", kIOPMSupportedOnAC, &netFeature);
    static IONotifier *capability = nullptr;
    if (!capability) capability = registerPrioritySleepWakeInterest(sysCapability, &gSys, nullptr);
}

static uint64_t sysBattery(Opd2515BatteryTelemetry *b);

static uint64_t utcNow(void) {
    clock_sec_t secs = 0;
    clock_usec_t usecs = 0;
    clock_get_calendar_microtime(&secs, &usecs);
    return static_cast<uint64_t>(secs);
}

// `kern.opd2515.sleep_alarm`: seconds until a screen-off wake, for tests. A sleep that begins before then ends there.
extern "C" uint32_t opd2515_sleep_alarm_get(void) {
    const uint64_t at = __atomic_load_n(&gSys.alarm[opd2515_lpm::kAlarmTest], __ATOMIC_ACQUIRE), now = utcNow();
    return at > now ? static_cast<uint32_t>(at - now) : 0u;
}

extern "C" void opd2515_sleep_alarm_set(uint32_t sec) {
    __atomic_store_n(&gSys.alarm[opd2515_lpm::kAlarmTest], sec ? utcNow() + sec : 0u, __ATOMIC_RELEASE);
}

// The system runs without its graphics capability: a dark wake, or on its way into a sleep.
extern "C" bool opd2515_sys_dark(void) {
    return __atomic_load_n(&gSys.noGraphics, __ATOMIC_ACQUIRE) != 0u;
}

// From the start of a system sleep until its end, including the time threads run before and after the CPUs stop.
extern "C" bool opd2515_sys_asleep(void) {
    return __atomic_load_n(&gSys.asleep, __ATOMIC_ACQUIRE) != 0u;
}

// The cover closed or opened. macOS sleeps on a closed cover unless an external display and power are connected.
// True: the system is asleep and wakes by itself if it has to.
extern "C" bool opd2515_pm_lid(bool closed) {
    if (!opd2515_sys_sleep_enabled()) return false;
    if (!closed) __atomic_store_n(&gSys.lidOpened, 1u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gSys.asleep, __ATOMIC_ACQUIRE) != 0u) return true;
    // Told again after every wake, macOS would take an open cover for the user's doing and light the screen in a dark wake.
    if (__atomic_exchange_n(&gSys.lidTold, closed ? 2u : 1u, __ATOMIC_ACQ_REL) == (closed ? 2u : 1u)) return false;
    if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
        (void)root->receivePowerNotification(closed ? uint32_t(kIOPMClamshellClosed) : uint32_t(kIOPMClamshellOpened) | uint32_t(kIOPMSetValue));
    }
    return false;
}

// seen: the answers about the charger known before this event. A charger may be plugged in or pulled out during the wait.
static void sysBatterySettle(uint32_t seen, bool *online) {
    if (__atomic_load_n(&opd2515_sleep_battery_settle, __ATOMIC_ACQUIRE) == 0u) return;
    opd2515_wake::Settle s = {};
    while (s.wait(opd2515_battery_asking())) IOSleep(opd2515_wake::kSettleStepMs);
    gSys.settleMs += s.ms;
    uint32_t now = 0u;
    const uint32_t seq = opd2515_battery_online_answers(&now);
    *online = opd2515_wake::onlineAfter(*online, seen, seq, now != 0u);
}

static uint32_t sysGoneSec(void);

// Messages of the other services on the firmware's channel (USB-C) since boot.
static uint32_t sysOtherMessages(void) {
    opd2515_wake::BatteryMsgs m = {};
    opd2515_battery_msgs(&m);
    return m.others;
}

// Whether the battery service's reports stay off: asks the firmware when that changes.
static void sysMuteFor(bool known, bool online) {
    const bool want = opd2515_wake::reportsOff(__atomic_load_n(&opd2515_sleep_battery_mute, __ATOMIC_ACQUIRE), known, online,
                                               opd2515_usb_is_own_bus() != 0);
    if (gSys.mute.step(want, sysOtherMessages())) opd2515_battery_reports_off(want ? 1 : 0);
}

// What opd2515_wake::remoteLook() reads and asks of the battery driver.
struct SysLookEnv {
    static void sleep(uint32_t ms) { IOSleep(ms); }
    static uint32_t notifs() { return opd2515_battery_notifs(); }
    static uint32_t answers(uint32_t *online) { return opd2515_battery_online_answers(online); }
    static uint32_t others() { return sysOtherMessages(); }
    static void ask() { opd2515_battery_refresh_now(); }
    static uint32_t asks() { return opd2515_battery_online_asks(); }
    static void settle(uint32_t seen, bool *online) { sysBatterySettle(seen, online); }
};

// Another processor sent something while the system slept, or a freeze ran its time (timeUp). Messages are handled by the threads
// that run now. With the reports off, a charger is asked for, as no report would tell of it.
__attribute__((noinline))
static uint32_t sysRemoteEvent(uint32_t *notifs, bool *online, bool timeUp) {
    const bool was = *online;
    SysLookEnv env;
    bool known = false;
    gSys.onlineSeq = opd2515_wake::remoteLook(env, gSys.mute, timeUp, sysGoneSec(), notifs, gSys.onlineSeq, online, &known);
    if (known) gSys.onlineKnown = 1u;
    sysMuteFor(gSys.onlineKnown != 0u, *online);
    return opd2515_lpm::remoteWake(__atomic_exchange_n(&gSys.lidOpened, 0u, __ATOMIC_ACQ_REL) != 0u,
                                   opd2515_sensors_lid_closed() == 1, was, *online);
}

__attribute__((noinline))
static uint64_t sysBattery(Opd2515BatteryTelemetry *b) {
    opd2515_battery_refresh_now();
    IOSleep(600);
    opd2515_battery_get_telemetry(b);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns;
}

// Only sysScreenOn() calls it, and one of those runs at a time. A line of the console holds 383 characters.
__attribute__((noinline))
static void sysWakesPrint(void) {
    static char line[320];
    (void)opd2515_wakes_format_last(line, sizeof(line));
    sm8845_usbcon_printf("[pm] sys sleep #%u wakes: settle=%ums mute=%u/%u/%u/%u %s\r\n", gSys.count, gSys.settleMs, gSys.mute.turns,
                         gSys.muteReplies, gSys.mute.looks, opd2515_battery_reports_on_replies() - gSys.onReplies, line);
}

static void sysScreenOn(thread_call_param_t, thread_call_param_t) {
    if (!opd2515_lpm::wakeIsDark(gSys.wake, gSys.remote)) opd2515_buttons_set_screen_off(0, "wake");
    __atomic_store_n(&gSys.wakeDue, 0u, __ATOMIC_SEQ_CST);
    idleMacMayBeOn(); // after a dark wake: macOS may have woken fully meanwhile
    Opd2515BatteryTelemetry b = {};
    const uint64_t ms = (sysBattery(&b) - gSys.batNs) / 1000000ULL;
    sm8845_usbcon_printf("[pm] sys sleep #%u: slept=%llums avg_mw=%u uah=%d->%d mv=%d window=%llums usb=%u->%u"
                         " aosd=%llums cxsd=%llums ddr=%llums chunks=%u ss3=%llums retries=%llu alarm=%u remote=%u/%u"
                         " wifi=%d->%d/%u\r\n", gSys.count,
                         (unsigned long long)(gSys.sleptNs / 1000000ULL),
                         opd2515_lpm::avgPowerMw(gSys.bat.chargeUah, b.chargeUah, b.vbatMv, ms), gSys.bat.chargeUah,
                         b.chargeUah, b.vbatMv, (unsigned long long)ms, gSys.bat.usbOnline, b.usbOnline,
                         (unsigned long long)gSys.soc[0], (unsigned long long)gSys.soc[1], (unsigned long long)gSys.soc[2], gSys.chunks,
                         (unsigned long long)(gSys.ss3Ns / 1000000ULL), (unsigned long long)gSys.retries, gSys.wake, gSys.remote, gSys.remoteIrqs,
                         gSys.wifiFirstRc, gSys.wifiRc, gSys.wifiRetry.count);
    sysWakesPrint();
}

// "Wake for network access" in System Settings. It is offered and used with a charger only, as on a MacBook.
static bool sysNetWake(void) {
    unsigned long on = 0ul;
    IOPMrootDomain *root = IOService::getPMRootDomain();
    return gSys.bat.usbOnline != 0u && root && root->getAggressiveness(kPMEthernetWakeOnLANSettings, &on) == kIOReturnSuccess && on != 0ul;
}

static uint32_t sysGoneSec(void) {
    return static_cast<uint32_t>((gSys.sleptNs + gSys.wifiRetryNs) / 1000000000ULL);
}

// Between two freezes: asks the Wi-Fi chip to suspend once more. The threads run meanwhile, so the cover or a charger may
// report without an interrupt for the next freeze. Returns whether that ends the sleep. The power key needs no check: its
// thread turns the panel on, and the next freeze does not start with the panel on.
__attribute__((noinline))
static bool sysWifiAgain(bool net, uint32_t *notifs, bool *online) {
    const uint64_t from = mach_absolute_time();
    if (net) (void)opd2515_lpm_net_drain();
    gSys.wifiRc = opd2515_wifi_chip_sleep_again();
    gSys.remote = sysRemoteEvent(notifs, online, false);
    uint64_t ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
    gSys.wifiRetryNs += ns;
    opd2515_lpm::netRetryDone(gSys.wifiRetry, sysGoneSec());
    return gSys.remote != opd2515_lpm::kRemoteNone;
}

// A freeze ran its time. maxSec: the sleep's limit, 0 without one; the loop ends before a freeze shorter than kFreezeMinSec.
__attribute__((noinline))
static bool sysFreezeEndLook(uint32_t maxSec) {
    const uint32_t gone = sysGoneSec();
    return opd2515_wake::freezeEndLook(opd2515_deep_running(), gSys.mute.due(true, sysOtherMessages(), gone),
                                       maxSec != 0u && gone + opd2515_lpm::kFreezeMinSec > maxSec);
}

// The reply to "reports off" is awaited, so that it does not wake the first freeze.
__attribute__((noinline))
static void sysMuteBegin(bool online) {
    gSys.mute = {};
    gSys.muteReplies = opd2515_battery_reports_off_replies();
    gSys.onReplies = opd2515_battery_reports_on_replies();
    gSys.onlineKnown = gSys.bat.onlineValid;
    sysMuteFor(gSys.onlineKnown != 0u, online);
    for (uint32_t ms = 0u; gSys.mute.off && ms < opd2515_wake::kSettleMaxMs &&
                           opd2515_battery_reports_off_replies() == gSys.muteReplies; ms += opd2515_wake::kSettleStepMs) {
        IOSleep(opd2515_wake::kSettleStepMs);
    }
}

static void sysMuteEnd(void) {
    if (gSys.mute.step(false, 0u)) opd2515_battery_reports_off(0);
    gSys.muteReplies = opd2515_battery_reports_off_replies() - gSys.muteReplies;
}

static int sysSleep(void) {
    static uint64_t out[6];
    (void)thread_call_cancel_wait(gSys.screenOn); // the last wake's, still pending when the system sleeps again at once
    if (opd2515_buttons_system_sleep()) idleMacOff(); // a dark wake that becomes a full one lights it
    __atomic_store_n(&gSys.lidOpened, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSys.asleep, 1u, __ATOMIC_RELEASE);
    // The pumps stop within a second once the threads do, and the charger's input would stay off for the whole sleep.
    const uint32_t retryMode = __atomic_load_n(&opd2515_sleep_charge_retry, __ATOMIC_ACQUIRE);
    const bool chargeEnded = opd2515_fastchg_sleep(1) == 0;
    if (!chargeEnded) sm8845_usbcon_printf("[pm] the charging session did not end before the sleep\r\n");
    const uint32_t retrySec = gSys.chargeRetry.step(retryMode == 0u || (chargeEnded && retryMode == 1u),
                                                    opd2515_lpm::wakeIsDark(gSys.wake, gSys.remote),
                                                    __atomic_exchange_n(&gSys.lit, 0u, __ATOMIC_ACQ_REL) != 0u);
    wallSleep(true);
    gSys.batNs = sysBattery(&gSys.bat);
    opd2515_lpm_rail_system();
    uint64_t soc[3];
    opd2515_lpm_soc_ms(soc);
    const uint32_t mode = opd2515_psci_idle_get_mode();
    uint64_t ss3[2] = {};
    opd2515_psci_idle_get_stats(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &ss3[0], nullptr, nullptr, nullptr, nullptr);
    gSys.audio = opd2515_mic_system_sleep() ? 1u : 0u;
    if (opd2515_audio_system_sleep(1)) gSys.audio |= 2u;
    const bool net = sysNetWake();
    opd2515_wifi_wake_on_magic(net);
    if (net) (void)opd2515_lpm_net_drain();
    gSys.wifiRc = gSys.wifi ? opd2515_wifi_chip_sleep() : 1;
    gSys.wifiFirstRc = gSys.wifiRc;
    gSys.wifiRetry = {};
    gSys.wifiRetryNs = 0u;
    const bool usb = opd2515_lpm_clk_wants_usb() && opd2515_usb_system_sleep() != 0;
    opd2515_lpm_clk_usb_halted(usb);
    gSys.chunks = 0u;
    gSys.sleptNs = 0u;
    gSys.retries = 0u;
    uint64_t alarms[opd2515_lpm::kAlarmCount];
    for (uint32_t i = 0; i < opd2515_lpm::kAlarmCount; ++i) alarms[i] = __atomic_exchange_n(&gSys.alarm[i], 0u, __ATOMIC_ACQ_REL);
    if (retrySec != 0u) {
        alarms[opd2515_lpm::kAlarmCharge] = utcNow() + retrySec;
        sm8845_usbcon_printf("[pm] awake for the charger in %u s\r\n", retrySec);
    }
    uint32_t maxSec = gSys.maxSec, alarmSec = 0u;
    uint32_t alarm = opd2515_lpm::nextAlarm(alarms, utcNow(), &alarmSec);
    if (alarm != opd2515_lpm::kAlarmNone && (maxSec == 0u || alarmSec < maxSec)) maxSec = alarmSec;
    else alarm = opd2515_lpm::kAlarmNone;
    int rc = 0;
    gSys.remote = opd2515_lpm::kRemoteNone;
    gSys.remoteIrqs = 0u;
    gSys.settleMs = 0u;
    opd2515_wakes_sleep(true);
    uint32_t notifs = opd2515_battery_notifs();
    bool online = gSys.bat.usbOnline != 0u;
    opd2515_battery_system_sleep(1);
    uint32_t answered = 0u;
    gSys.onlineSeq = opd2515_battery_online_answers(&answered);
    sysMuteBegin(online);
    const int dispCold = opd2515_deep_begin(chargeEnded, usb, net, gSys.maxSec != 0u || alarm == opd2515_lpm::kAlarmTest, maxSec);
    do {
        int ddrRc = 1, mdpRc = 1;
        uint32_t sec = opd2515_lpm::kFreezeMaxSec;
        if (dispCold == -4 || dispCold == opd2515_deep::kStayAwake) { // half off: awake again at once, for the rebuild
            rc = -4;
            break;
        }
        if (gSys.wifiRc < 0 && opd2515_lpm::netRetryDue(gSys.wifiRetry, sysGoneSec()) && sysWifiAgain(net, &notifs, &online)) {
            rc = -1;
            break;
        }
        const uint32_t gone = sysGoneSec();
        if (maxSec != 0u) {
            if (gone + opd2515_lpm::kFreezeMinSec > maxSec) break;
            if (maxSec - gone < sec) sec = maxSec - gone;
        }
        if (gSys.wifiRc < 0) sec = opd2515_lpm::netRetryFreezeSec(gSys.wifiRetry, gone, sec);
        sec = opd2515_deep_piece(sec);
        bzero(out, sizeof(out));
        // SS3 stops the CPU timers that the threads running between two freezes wait on; the freeze sets one that runs on.
        (void)opd2515_psci_idle_set_mode(3u);
        rc = opd2515_lpm_freeze(sec, out, nullptr, &ddrRc, 1, &mdpRc, net && gSys.wifiRc == 0 ? 31u : 15u);
        (void)opd2515_psci_idle_set_mode(mode);
        gSys.sleptNs += out[0];
        gSys.retries += out[3];
        gSys.chunks++;
        opd2515_deep_piece_done(rc, out[0]);
        if (rc == 0 && sysFreezeEndLook(maxSec)) {
            // With CX off a message from another processor may not wake the cores; it is handled here at the latest. With the
            // battery service's reports off, a charger is asked for when a question is due.
            gSys.remote = sysRemoteEvent(&notifs, &online, true);
            if (gSys.remote != opd2515_lpm::kRemoteNone) rc = -1;
        } else if (rc == -1 && out[4] == opd2515_lpm::kIntidIpcc) {
            gSys.remoteIrqs++;
            gSys.remote = sysRemoteEvent(&notifs, &online, false);
            if (gSys.remote == opd2515_lpm::kRemoteNone) rc = 0;
        } else if (rc == -1 && out[4] == opd2515_lpm::kIntidWifiCe2) {
            gSys.remote = opd2515_lpm::kRemoteNet;
        }
    } while (rc == 0);
    opd2515_wakes_sleep(false);
    opd2515_deep_wake(dispCold);
    opd2515_battery_system_sleep(0);
    sysMuteEnd();
    (void)opd2515_fastchg_sleep(0);
    opd2515_lpm_clk_usb_halted(false);
    if (usb) opd2515_usb_system_wake();
    if (gSys.wifiRc == 0) opd2515_wifi_chip_wake();
    (void)opd2515_audio_system_sleep(0);
    if (gSys.audio & 1u) opd2515_mic_system_wake();
    opd2515_psci_idle_get_stats(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &ss3[1], nullptr, nullptr, nullptr, nullptr);
    gSys.ss3Ns = ss3[1] - ss3[0];
    opd2515_lpm_soc_ms(gSys.soc);
    for (uint32_t i = 0; i < 3u; ++i) gSys.soc[i] -= soc[i];
    gSys.rc = rc;
    gSys.count++;
    gSys.wake = rc == 0 ? alarm : static_cast<uint32_t>(opd2515_lpm::kAlarmNone);
    const bool dark = opd2515_lpm::wakeIsDark(gSys.wake, gSys.remote);
    opd2515_sys_sleep_set_dark(dark);
    if (dark) gSys.darkWakes++;
    // "rtc" makes the root domain tell powerd which alarm this was
    if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
        root->claimSystemWakeEvent(root, kIOPMWakeEventSource, rc == 0 ? "rtc" :
                                   gSys.remote == opd2515_lpm::kRemoteLid ? "lid" :
                                   gSys.remote == opd2515_lpm::kRemoteCharger ? "charger" :
                                   gSys.remote == opd2515_lpm::kRemoteNet ? "WiFi.MagicPacket" : "PowerButton");
    }
    wallSleep(false);
    __atomic_store_n(&gSys.asleep, 0u, __ATOMIC_RELEASE);
    const int lid = opd2515_sensors_lid_closed();
    if (lid >= 0) (void)opd2515_pm_lid(lid == 1);
    if (!dark) opd2515_buttons_note_system_wake();
    uint64_t at = 0;
    clock_interval_to_deadline(300, kMillisecondScale, &at);
    __atomic_store_n(&gSys.wakeDue, 1u, __ATOMIC_SEQ_CST);
    (void)thread_call_enter_delayed(gSys.screenOn, at);
    return rc;
}

static bool sysInstall(bool on, uint32_t maxSec, uint32_t wifi) {
    if (on && !gSys.screenOn) gSys.screenOn = thread_call_allocate(sysScreenOn, nullptr);
    if (on && !gSys.screenOn) return false;
    if (on) sysAlarmListen();
    if (on) { // a sleep that has begun already keeps its limit when `pm sys off` arrives
        gSys.maxSec = maxSec;
        gSys.wifi = wifi;
    }
    opd2515_sys_sleep_set(on ? sysSleep : nullptr);
    const int lid = on ? opd2515_sensors_lid_closed() : -1;
    if (lid >= 0) (void)opd2515_pm_lid(lid == 1);
    return true;
}

struct BlankRecord {
    uint64_t at;
    uint64_t onAt[2], offAt[2]; // WindowServer, powerd
    uint64_t sinceInputMs;
    uint32_t action;
    uint32_t why;
};

// `kern.opd2515.idle_sleep`
struct IdleSleep {
    uint32_t mode;
    uint32_t offs;
    uint32_t askedOffs; // of these, turned off because macOS reported its display off
    uint32_t relights;  // the panel went on again because macOS turned its display on
    uint32_t asked;     // the panel has gone off for macOS at least once: for a signal, or for the blank into sleep
    uint32_t chosen;    // the mode is set: by a write of the sysctl, or by the default
    thread_call_t screenOff;
    thread_call_t blank;
    thread_call_t askedOff;
    thread_call_t relight;
    opd2515_lpm::BlankSlot waiting; // the blank that waits for a decision
    opd2515_lpm::MacSignals mac;
    uint32_t blanks;       // decisions so far; the latest ones are in `log`
    BlankRecord log[8];
};
static IdleSleep gIdle = {}; // constant-initialized: no static constructor runs in this object

static void idleBlankDecide(thread_call_param_t, thread_call_param_t);

static void idleRelight(thread_call_param_t, thread_call_param_t) {
    if (opd2515_lpm::macRelights(gIdle.mac, __atomic_load_n(&gSys.noGraphics, __ATOMIC_ACQUIRE) != 0u,
                                 opd2515_sensors_lid_closed() == 1) &&
        opd2515_buttons_follow_mac_display(true)) __atomic_fetch_add(&gIdle.relights, 1u, __ATOMIC_RELAXED);
}

static void idleAskedOff(thread_call_param_t, thread_call_param_t) {
    if (__atomic_load_n(&gIdle.mode, __ATOMIC_ACQUIRE) == opd2515_lpm::kIdleAwake) return;
    if (!opd2515_buttons_follow_mac_display(false)) return;
    gIdle.offs++;
    gIdle.askedOffs++;
    idleRelight(nullptr, nullptr); // macOS may have turned its display on while the panel went off
}

// The blank on the way into sleep. No lock request: macOS locks as set in System Settings, and the lock keys would count
// as user activity and cancel the sleep. The panel goes on with the driver's wake (sysScreenOn) or, like after macOS's
// display off, when macOS turns its display on again (idleMacMayBeOn): the sleep may be called off, or end in a way the
// driver's sleep does not see.
static void idleScreenOff(thread_call_param_t, thread_call_param_t) {
    if (__atomic_load_n(&gIdle.mode, __ATOMIC_ACQUIRE) == opd2515_lpm::kIdleAwake) return;
    if (!opd2515_buttons_system_sleep()) return;
    gIdle.offs++;
    idleMacOff();
    idleMacMayBeOn(); // the capability may have come back while the panel went off
}

// The panel went off for macOS without a signal: macOS's display on lights it like after a signal's off.
static void idleMacOff(void) {
    __atomic_store_n(&gIdle.asked, 1u, __ATOMIC_SEQ_CST);
}

// macOS may have turned its display on (opd2515_lpm::macRelights decides). The driver's own wake lights the panel with a
// wake key for macOS and looks again after that (sysScreenOn); until then this waits.
static void idleMacMayBeOn(void) {
    if (!gIdle.relight) return;
    if (!__atomic_load_n(&gIdle.asked, __ATOMIC_SEQ_CST) && !opd2515_buttons_key_off_since()) return;
    if (__atomic_load_n(&gSys.wakeDue, __ATOMIC_SEQ_CST) != 0u) return;
    (void)thread_call_enter(gIdle.relight);
}

static bool idleCall(thread_call_t &call, thread_call_func_t func) {
    if (!call) call = thread_call_allocate(func, nullptr);
    return call != nullptr;
}

extern "C" uint32_t opd2515_idle_sleep_get_mode(void) {
    return __atomic_load_n(&gIdle.mode, __ATOMIC_ACQUIRE);
}

static bool idleSetMode(uint32_t mode) {
    if (mode >= opd2515_lpm::kIdleModes) return false;
    if (mode != opd2515_lpm::kIdleAwake &&
        (!idleCall(gIdle.screenOff, idleScreenOff) || !idleCall(gIdle.blank, idleBlankDecide) ||
         !idleCall(gIdle.askedOff, idleAskedOff) || !idleCall(gIdle.relight, idleRelight))) return false;
    if (!sysInstall(mode == opd2515_lpm::kIdleSystem, 0u, 1u)) return false;
    __atomic_store_n(&gIdle.mode, mode, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("\r\n[pm] idle_sleep=%u\r\n", mode);
    return true;
}

// A write of the sysctl. One with a valid value keeps the default from replacing it.
extern "C" bool opd2515_idle_sleep_set_mode(uint32_t mode) {
    if (mode >= opd2515_lpm::kIdleModes) return false;
    __atomic_store_n(&gIdle.chosen, 1u, __ATOMIC_RELEASE);
    return idleSetMode(mode);
}

// Once at boot, unless a write came first.
static void idleSetDefault(void) {
    uint32_t none = 0u;
    if (!__atomic_compare_exchange_n(&gIdle.chosen, &none, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    if (!idleSetMode(opd2515_lpm::kIdleDefault)) {
        sm8845_usbcon_printf("\r\n[pm] idle_sleep=%u at boot failed\r\n", opd2515_lpm::kIdleDefault);
    }
}

static uint64_t msSince(uint64_t then, uint64_t now) {
    uint64_t ns = 0;
    if (now > then) absolutetime_to_nanoseconds(now - then, &ns);
    return ns / 1000000ULL;
}

// A button blank has no macOS owner until both signals have gone off and on.
// This check also runs under the screen lock immediately before a quiet relight.
extern "C" bool opd2515_idle_sleep_button_display(uint64_t buttonAt, bool relight) {
    const uint32_t mode = opd2515_idle_sleep_get_mode();
    if (!buttonAt || mode == opd2515_lpm::kIdleAwake || mode >= opd2515_lpm::kIdleModes ||
        __atomic_load_n(&gSys.noGraphics, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gSys.wakeDue, __ATOMIC_SEQ_CST) || opd2515_sys_asleep() ||
        opd2515_lpm_is_sleeping() || opd2515_sys_sleep_on_its_way() || opd2515_sensors_lid_closed() != 0) return false;
    using Action = opd2515_lpm::ButtonDisplay;
    uint64_t ticksPerMs = 0;
    nanoseconds_to_absolutetime(1000000ULL, &ticksPerMs);
    const auto action = opd2515_lpm::buttonDisplay(gIdle.mac, buttonAt, msSince(buttonAt, mach_absolute_time()), ticksPerMs);
    return action == (relight ? Action::Relight : Action::RequestSleep);
}

static uint64_t absToMs(uint64_t abs) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / 1000000ULL;
}

static opd2515_lpm::MacSignal macSignal(const opd2515_lpm::MacSignalLog &s) {
    return { absToMs(__atomic_load_n(&s.onAt, __ATOMIC_ACQUIRE)), absToMs(__atomic_load_n(&s.offAt, __ATOMIC_ACQUIRE)) };
}

static opd2515_lpm::BlankAction idleBlankAction(uint64_t blankAt, uint64_t now) {
    const opd2515_lpm::BlankInput in = {
        .mode = __atomic_load_n(&gIdle.mode, __ATOMIC_ACQUIRE),
        .screenOff = opd2515_buttons_is_screen_off() != 0,
        .noGraphics = __atomic_load_n(&gSys.noGraphics, __ATOMIC_ACQUIRE) != 0u,
        .sinceInputMs = msSince(opd2515_ui_driver_input_abs(), blankAt),
        .sinceOnMs = msSince(opd2515_buttons_screen_on_since(), blankAt),
        .nowMs = absToMs(now),
        .blankMs = absToMs(blankAt),
        .power = macSignal(gIdle.mac.power),
        .display = macSignal(gIdle.mac.display),
    };
    const opd2515_lpm::BlankDecision d = opd2515_lpm::blankDecide(in);
    if (d.action == opd2515_lpm::kBlankWait) return d.action;
    // For `pm sys status` only: a decision made at the same time on the other thread may mix into the record.
    BlankRecord &r = gIdle.log[__atomic_fetch_add(&gIdle.blanks, 1u, __ATOMIC_ACQ_REL) % 8u];
    r.at = blankAt;
    r.onAt[0] = __atomic_load_n(&gIdle.mac.power.onAt, __ATOMIC_ACQUIRE);
    r.offAt[0] = __atomic_load_n(&gIdle.mac.power.offAt, __ATOMIC_ACQUIRE);
    r.onAt[1] = __atomic_load_n(&gIdle.mac.display.onAt, __ATOMIC_ACQUIRE);
    r.offAt[1] = __atomic_load_n(&gIdle.mac.display.offAt, __ATOMIC_ACQUIRE);
    r.sinceInputMs = in.sinceInputMs;
    r.action = d.action;
    r.why = d.why;
    return d.action;
}

// The next look comes kBlankOffWaitMs from now, which is kBlankOffWaitMs after the blank when the display's work loop
// asks for it.
static void idleBlankLater(void) {
    uint64_t wait = 0u;
    nanoseconds_to_absolutetime(opd2515_lpm::kBlankOffWaitMs * 1000000ULL, &wait);
    (void)thread_call_enter_delayed(gIdle.blank, mach_absolute_time() + wait);
}

// One blank waits at a time (opd2515_lpm::BlankSlot).
static void idleBlankWait(uint64_t blankAt) {
    if (opd2515_lpm::blankSlotArm(gIdle.waiting, blankAt)) idleBlankLater();
}

static void idleBlankDecide(thread_call_param_t, thread_call_param_t) {
    uint32_t arms = 0u;
    const uint64_t blankAt = opd2515_lpm::blankSlotPeek(gIdle.waiting, &arms);
    if (blankAt == 0u) return;
    const opd2515_lpm::BlankAction action = idleBlankAction(blankAt, mach_absolute_time());
    const uint64_t next = opd2515_lpm::blankSlotSettle(gIdle.waiting, blankAt, arms, action);
    switch (action) {
    case opd2515_lpm::kBlankOff:
        native_legacy_draw_kept_blank(); // the panel must not show the old picture when it goes on again
        __atomic_store_n(&gIdle.asked, 1u, __ATOMIC_SEQ_CST);
        (void)thread_call_enter(gIdle.askedOff);
        break;
    case opd2515_lpm::kBlankWait:
        idleBlankLater(); // the same blank keeps the slot
        break;
    case opd2515_lpm::kBlankWake:
        opd2515_fb_notify_blank_suppressed();
        break;
    case opd2515_lpm::kBlankKeep:
        break;
    }
    if (next != 0u) idleBlankWait(next);
}

// macOS blanked the display; returns a BlankAction. Runs on the display's work loop, so it must not block.
extern "C" uint32_t opd2515_idle_sleep_on_blank(void) {
    const uint64_t now = mach_absolute_time();
    const opd2515_lpm::BlankAction action = idleBlankAction(now, now);
    if (action == opd2515_lpm::kBlankOff) (void)thread_call_enter(gIdle.screenOff);
    else if (action == opd2515_lpm::kBlankWait) idleBlankWait(now);
    return action;
}

static void idleOnSignal(bool on) {
    if (on) idleMacMayBeOn();
}

// WindowServer asks the built-in display for power, on its own thread, which may hold the user client's lock.
extern "C" void opd2515_idle_sleep_on_power(bool on) {
    if (!opd2515_lpm::beginMacSignal(gIdle.mac.power)) opd2515_buttons_cancel_display_request();
    opd2515_lpm::macPowerNote(gIdle.mac, on, mach_absolute_time());
    opd2515_lpm::endMacSignal(gIdle.mac.power);
    idleOnSignal(on);
}

// powerd's display state
extern "C" void opd2515_idle_sleep_on_display(bool on) {
    if (!opd2515_lpm::beginMacSignal(gIdle.mac.display)) opd2515_buttons_cancel_display_request();
    opd2515_lpm::macDisplayNote(gIdle.mac, on, mach_absolute_time());
    opd2515_lpm::endMacSignal(gIdle.mac.display);
    idleOnSignal(on);
}

extern "C" int32_t opd2515_idle_sleep_display_state(void) {
    return __atomic_load_n(&gIdle.mac.displayState, __ATOMIC_ACQUIRE);
}

// Milliseconds from `ref` to the event, negative when the event came first; "never" when there was none.
static const char *relMs(char (&buf)[24], uint64_t at, uint64_t ref) {
    if (at == 0u) return "never";
    const bool before = at < ref;
    snprintf(buf, sizeof(buf), "%c%llums", before ? '-' : '+',
             (unsigned long long)(before ? msSince(at, ref) : msSince(ref, at)));
    return buf;
}

__attribute__((noinline))
static void idleBlankPrint(void) {
    const uint64_t now = mach_absolute_time();
    const char *const names[2] = { "windowserver", "powerd" };
    const opd2515_lpm::MacSignalLog *const signals[2] = { &gIdle.mac.power, &gIdle.mac.display };
    // The ages also show an off that came after the decision about its blank.
    for (uint32_t i = 0; i < 2u; ++i) {
        char off[24], on[24];
        sm8845_usbcon_printf("\r\n[pm] mac %s off=%u last=%s on=%u last=%s\r\n", names[i], signals[i]->offs,
                             relMs(off, signals[i]->offAt, now), signals[i]->ons, relMs(on, signals[i]->onAt, now));
    }
    sm8845_usbcon_printf("\r\n[pm] mac powerd state=%d blanks=%u\r\n", gIdle.mac.displayState, gIdle.blanks);
    const uint32_t count = __atomic_load_n(&gIdle.blanks, __ATOMIC_ACQUIRE);
    for (uint32_t i = count > 8u ? count - 8u : 0u; i != count; ++i) {
        const BlankRecord r = gIdle.log[i % 8u];
        char a[24], b[24], c[24], d[24];
        sm8845_usbcon_printf("\r\n[pm] blank #%u %llums ago %s why=%s input=-%llums ws_off=%s ws_on=%s pd_off=%s pd_on=%s\r\n",
                             i + 1u, (unsigned long long)msSince(r.at, now), opd2515_lpm::blankActionName(r.action),
                             opd2515_lpm::blankWhyName(r.why), (unsigned long long)r.sinceInputMs, relMs(a, r.offAt[0], r.at),
                             relMs(b, r.onAt[0], r.at), relMs(c, r.offAt[1], r.at), relMs(d, r.onAt[1], r.at));
    }
}

static void sysPrint(bool on) {
    sm8845_usbcon_printf("\r\n[pm] idle_sleep=%u screen_offs=%u asked_offs=%u relights=%u dark_wakes=%u\r\n", gIdle.mode,
                         gIdle.offs, gIdle.askedOffs, gIdle.relights, gSys.darkWakes);
    idleBlankPrint();
    sm8845_usbcon_printf(
        "\r\n[pm] sys on=%u max=%us wifi=%u count=%u last rc=%d wifi=%d audio=%u chunks=%u slept=%llums ss3=%llums\r\n",
        on ? 1u : 0u, gSys.maxSec, gSys.wifi, gSys.count, gSys.rc, gSys.wifiRc, gSys.audio, gSys.chunks,
        (unsigned long long)(gSys.sleptNs / 1000000ULL), (unsigned long long)(gSys.ss3Ns / 1000000ULL));
}

static uint32_t parseU32(const char *&p);

// `pm sys on [<max s>] [wifi]`, `pm sys alarm <s>` (one screen-off wake), `pm sys off|now|status`
static void cmdPmSys(const char *p) {
    if (strncmp(p, "on", 2) == 0) {
        p += 2;
        const uint32_t maxSec = parseU32(p);
        while (*p == ' ') p++;
        (void)sysInstall(true, maxSec, strncmp(p, "wifi", 4) == 0 ? 1u : 0u);
    } else if (strcmp(p, "off") == 0) {
        (void)sysInstall(false, 0u, 0u);
    } else if (strncmp(p, "alarm ", 6) == 0) {
        p += 6;
        opd2515_sleep_alarm_set(parseU32(p));
    }
    sysPrint(opd2515_sys_sleep_enabled());
}

// Waits until USB power is gone, then 10 s for the fuel gauge to follow the battery current.
__attribute__((noinline))
static bool waitUnplugged(uint32_t limitSec) {
    sm8845_usbcon_printf("\r\n[pm] waiting up to %us for the cable to be unplugged\r\n", limitSec);
    for (uint32_t s = 0u; s < limitSec; ++s) {
        Opd2515BatteryTelemetry b = {};
        opd2515_battery_refresh_now();
        IOSleep(1000);
        opd2515_battery_get_telemetry(&b);
        if (b.usbOnline == 0u) {
            IOSleep(10000);
            return true;
        }
    }
    sm8845_usbcon_printf("[pm] still plugged in, nothing measured\r\n");
    return false;
}

// freezeMode 0: the system keeps running with the panel off. 1..3: every CPU is stopped in that PSCI idle mode
// (`pm freeze`) until `sec` passed or the power key is pressed.
__attribute__((noinline))
static void runPmSleep(uint32_t sec, bool useChgSusp, uint32_t freezeMode, bool lowDdr, bool stopMdp,
                       bool wifiSleep) {
    if (freezeMode != 0u) {
        sec = opd2515_lpm::clampFreezeSec(sec);
    } else {
        if (sec < 3u) sec = 3u;
        if (sec > 60u) sec = 60u;
    }
    sm8845_usbcon_printf("\r\n[pm] sleep ENTER dur=%us chg_susp=%u (OLED 0x28/0x10 + Touch pause + CPU 384MHz + GPU IFPC + PSCI C4 + usbcon quiet)\r\n",
                         sec, useChgSusp ? 1u : 0u);
    const uint32_t prevFreqGov = __atomic_load_n(&gGov.freqGovOn, __ATOMIC_ACQUIRE);
    const uint32_t prevIdleMode = opd2515_psci_idle_get_mode();
    Opd2515GpuTelemetry gt0 = {};
    opd2515_gpu_get_telemetry(&gt0);

    // 1. Pause Goodix GT9966 touch scan, ADSP SSC IMU stream, pen charger fast scan & put OLED into Sleep In + ULPS
    opd2515_lpm_set_sleeping(1);
    opd2515_penchg_set_screen_on(0);
    opd2515_touch_set_sleep(1);
    opd2515_sensors_set_sleep(1);
    opd2515_dpu_set_panel_sleep(1);

    // 2. Lock CPU Perf+Prime to 384 MHz (pause dynamic gov & wait 20ms so any in-flight govTickOnce exits)
    if (prevFreqGov) {
        __atomic_store_n(&gGov.freqGovOn, 0u, __ATOMIC_RELEASE);
        IOSleep(20);
    }
    if (scmiProbeReadOnly()) {
        (void)scmiFastSet(0u, 0u);
        (void)scmiFastSet(1u, 0u);
        __atomic_store_n(&gGov.curMhz[0], (gScmi.dom[0].levels[0].khz + 500u) / 1000u, __ATOMIC_RELEASE);
        __atomic_store_n(&gGov.curMhz[1], (gScmi.dom[1].levels[0].khz + 500u) / 1000u, __ATOMIC_RELEASE);
    }
    opd2515_gpu_set_dcvs(1);
    opd2515_gpu_set_ifpc(1);
    (void)opd2515_psci_idle_set_mode(freezeMode != 0u ? freezeMode : (prevIdleMode >= 1u ? prevIdleMode : 1u));
    opd2515_psci_idle_set_ui_until(0ULL);

    // 2b. Explicitly release APPS ACV perfmode before dark sleep, plus optional DDR/LLCC paired sleep floor
    if (__atomic_load_n(&gDdr.acvCurMask, __ATOMIC_ACQUIRE) != 0u &&
        __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE) > 0u) {
        (void)ddrVoteAcv(0u, true);
    }
    const uint32_t sleepMc = __atomic_load_n(&gDdrSleepMcKbps, __ATOMIC_ACQUIRE);
    uint32_t restoreDdr = 0u;
    if (sleepMc != 0u && __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE) > 0u) {
        const auto pair = opd2515_lpm::clampDdrSleepPair(sleepMc);
        restoreDdr = __atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE);
        if (restoreDdr < opd2515_lpm::kDdrRestoreKbps) restoreDdr = opd2515_lpm::kDdrRestoreKbps;
        const int drc = ddrVotePairKbps(pair.mcKbps, pair.shKbps, true, false);
        sm8845_usbcon_printf("\r\n[pm] sleep ddr floor MC0=%u SH0=%u (AB=IB) rc=%d\r\n",
                             pair.mcKbps, pair.shKbps, drc);
    }

    uint64_t w0 = 0, c0 = 0, l0 = 0, s0 = 0, wn0 = 0, cn0 = 0, ln0 = 0, sn0 = 0;
    uint64_t ld0 = 0, sd0 = 0, fb0 = 0;
    opd2515_psci_idle_get_stats(&w0, &c0, &l0, &s0, &wn0, &cn0, &ln0, &sn0, nullptr, nullptr, nullptr, nullptr);
    opd2515_psci_idle_get_ext(&ld0, &sd0, &fb0, nullptr, nullptr, nullptr);

    // 3. Optional plugged-in INPUT_SUSPEND for true battery-only sleep_mw measurement
    bool didSusp = false;
    if (useChgSusp && sec >= 15u) {
        didSusp = (opd2515_battery_chg_suspend(sec + (freezeMode != 0u ? 15u : 4u)) == 0);
    }

    // 4. Relax USB-C console polling during sleep window (auto-restores on timeout or RX)
    sm8845_usbcon_set_quiet(sec);

    if (freezeMode != 0u) freezeRun(sec, lowDdr, stopMdp, wifiSleep);

    // Sleep in 2s slices, refreshing battery near the end of the window (after 10s gauge settle!)
    for (uint32_t e = 0; freezeMode == 0u && e < sec; e += 2u) {
        IOSleep(2000);
        if (e + 4u >= sec) {
            opd2515_battery_refresh_now();
        }
    }
    IOSleep(300);
    Opd2515BatteryTelemetry btSleep = {};
    opd2515_battery_get_telemetry(&btSleep);
    Opd2515GpuTelemetry gtSleep = {};
    opd2515_gpu_get_telemetry(&gtSleep);

    // 5. Clean Wake: restore DDR floor, usbcon, USB charging, PSCI/CPU/GPU, touch, and BOE XN254 OLED (0x11 + 0x29 + BL)
    uint64_t w1 = 0, c1 = 0, l1 = 0, s1 = 0, wn1 = 0, cn1 = 0, ln1 = 0, sn1 = 0;
    uint64_t ld1 = 0, sd1 = 0, fb1 = 0;
    opd2515_psci_idle_get_stats(&w1, &c1, &l1, &s1, &wn1, &cn1, &ln1, &sn1, nullptr, nullptr, nullptr, nullptr);
    opd2515_psci_idle_get_ext(&ld1, &sd1, &fb1, nullptr, nullptr, nullptr);

    if (restoreDdr != 0u) {
        (void)ddrVoteKbps(restoreDdr, true, true);
    }
    sm8845_usbcon_set_quiet(0u);
    if (didSusp) opd2515_battery_chg_resume();
    (void)opd2515_psci_idle_set_mode(prevIdleMode);
    if (!gt0.ifpcOn) opd2515_gpu_set_ifpc(0);
    if (!gt0.dcvsOn) opd2515_gpu_set_dcvs(0);
    if (prevFreqGov) {
        __atomic_store_n(&gGov.freqGovOn, 1u, __ATOMIC_RELEASE);
    } else if (gScmi.ok) {
        const uint32_t safe0 = scmiLevelAtLeastKhz(gScmi.dom[0].levels, gScmi.dom[0].numLevels, 1651200u);
        const uint32_t safe1 = scmiLevelAtLeastKhz(gScmi.dom[1].levels, gScmi.dom[1].numLevels, 1651200u);
        (void)scmiFastSet(0u, safe0);
        (void)scmiFastSet(1u, safe1);
    }
    opd2515_dpu_set_panel_sleep(0);
    opd2515_touch_set_sleep(0);
    opd2515_sensors_set_sleep(0);
    opd2515_penchg_set_screen_on(1);
    opd2515_lpm_set_sleeping(0);

    if (freezeMode != 0u) {
        gFreezeRun.mode = freezeMode;
        gFreezeRun.chgSusp = didSusp;
        freezePrint(gFreezeRun);
        return;
    }

    const uint64_t dTot = (wn1 - wn0) + (cn1 - cn0) + (ln1 - ln0) + (sn1 - sn0);
    sm8845_usbcon_printf(
        "\r\n[pm] sleep WAKE OK dur=%us sleep_mw=%d battery_mv=%d battery_ma=%d dischg=%u chg_susp=%u gpu_gx=%u ifpc=%u%% "
        "idle(wfi=%u%% c4=%u%% cl5=%llu/%u%% ss3=%llu/%u%% den=%llu/%llu fb=%llu)\r\n",
        sec, btSleep.powerMw, btSleep.vbatMv, btSleep.ibatMa, btSleep.dischg,
        didSusp ? 1u : 0u, gtSleep.gxOn, gtSleep.ifpcPct,
        dTot ? static_cast<uint32_t>(((wn1 - wn0) * 100ULL) / dTot) : 0u,
        dTot ? static_cast<uint32_t>(((cn1 - cn0) * 100ULL) / dTot) : 0u,
        (unsigned long long)(l1 - l0), dTot ? static_cast<uint32_t>(((ln1 - ln0) * 100ULL) / dTot) : 0u,
        (unsigned long long)(s1 - s0), dTot ? static_cast<uint32_t>(((sn1 - sn0) * 100ULL) / dTot) : 0u,
        (unsigned long long)(ld1 - ld0), (unsigned long long)(sd1 - sd0), (unsigned long long)(fb1 - fb0));
}

// ============================================================================
// 7. Async Worker for Console Commands (usbcon thread never blocks)
// ============================================================================
enum Stage7Cmd : uint32_t {
    kCmdNone           = 0,
    kCmdThermal        = 1,
    kCmdThermalAll     = 2,
    kCmdThermalGovOn   = 3,
    kCmdThermalGovOff  = 4,
    kCmdThermalGovStat = 5,
    kCmdFreq           = 6,
    kCmdFreqTable      = 7,
    kCmdFreqFc         = 8,
    kCmdFreqSet        = 9,
    kCmdFreqGovOn      = 10,
    kCmdFreqGovOff     = 11,
    kCmdFreqLoad       = 12,
    kCmdSysSnap        = 13,
    kCmdBatt           = 14,
    kCmdBattProbe      = 15,
    kCmdDdrStatus      = 16,
    kCmdDdrVote        = 17,
    kCmdDdrAutoOn      = 18,
    kCmdDdrAutoOff     = 19,
    kCmdSysTraceStart  = 20,
    kCmdSysTraceStop   = 21,
    kCmdSysTraceDump   = 22,
    kCmdBattSuspend    = 23,
    kCmdBattResume     = 24,
    kCmdPmIdleProbe    = 25,
    kCmdPmIdleSet      = 26,
    kCmdPmIdleStatus   = 27,
    kCmdPmSleep        = 28,
    kCmdUfsBench       = 29,
    kCmdRtcDump        = 30,
    kCmdRtcSync        = 31,
    kCmdSysHealth      = 32,
    kCmdDdrAcv         = 33,
    kCmdDdrFpVote      = 34,
    kCmdThermalNtc     = 35,
    kCmdThermalNtcLive = 36,
    kCmdSysId          = 37,
    kCmdPmSysNow       = 38,
    kCmdUfsReset       = 39,
    kCmdWall           = 40,
};

static volatile uint32_t gPendingCmd = kCmdNone;
static volatile uint32_t gCmdArg0    = 0u;
static volatile uint32_t gCmdArg1    = 0u;
static volatile uint64_t gCmdArg64   = 0ULL;
static volatile uint32_t gBusy       = 0u;

static uint64_t parseU64(const char *&p) {
    while (*p == ' ') p++;
    uint64_t v = 0ULL;
    while (*p >= '0' && *p <= '9') {
        v = v * 10ULL + static_cast<uint64_t>(*p - '0');
        p++;
    }
    return v;
}

static uint32_t parseU32(const char *&p) {
    while (*p == ' ') p++;
    uint32_t v = 0u;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + static_cast<uint32_t>(*p - '0');
        p++;
    }
    return v;
}

static void stage7Worker(void *, wait_result_t) {
    const uint32_t cmd = __atomic_exchange_n(&gPendingCmd, kCmdNone, __ATOMIC_ACQ_REL);
    const uint32_t a0  = gCmdArg0;
    const uint32_t a1  = gCmdArg1;
    switch (cmd) {
    case kCmdThermal:        dumpThermal(false); break;
    case kCmdThermalAll:     dumpThermal(true); break;
    case kCmdThermalNtc:     opd2515_spmi_dump_thermal_ntc_ro(); break;
    case kCmdThermalNtcLive: opd2515_spmi_dump_thermal_ntc_live(); break;
    case kCmdThermalGovOn:
        __atomic_store_n(&gGov.thermGovOn, 1u, __ATOMIC_RELEASE);
        (void)ensureGovThreadStarted();
        dumpThermalGovStatus();
        break;
    case kCmdThermalGovOff:
        __atomic_store_n(&gGov.thermGovOn, 0u, __ATOMIC_RELEASE);
        maybeStopGovThread();
        dumpThermalGovStatus();
        break;
    case kCmdThermalGovStat: dumpThermalGovStatus(); break;
    case kCmdFreq:           dumpFreq(false, false); break;
    case kCmdFreqTable:      dumpFreq(true, false); break;
    case kCmdFreqFc:         dumpFreq(false, true); break;
    case kCmdFreqSet:        doFreqSetSingle(a0, a1); break;
    case kCmdFreqGovOn:
        // Safety rule: enabling CPU governor always enables thermal protection too!
        __atomic_store_n(&gGov.thermGovOn, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gGov.freqGovOn, 1u, __ATOMIC_RELEASE);
        if (!ensureGovThreadStarted()) {
            __atomic_store_n(&gGov.freqGovOn, 0u, __ATOMIC_RELEASE);
        }
        dumpFreq(false, false);
        break;
    case kCmdFreqGovOff:
        __atomic_store_n(&gGov.freqGovOn, 0u, __ATOMIC_RELEASE);
        maybeStopGovThread();
        IOSleep(20); // fence any in-flight govTickOnce before restoring safe clocks
        // Only downshift DDR/ACV here if ddr_auto is NOT active (ddr_auto stays independently alive!)
        if (__atomic_load_n(&gDdr.autoOn, __ATOMIC_ACQUIRE) == 0u &&
            __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE) > 0u) {
            if (__atomic_load_n(&gDdr.acvCurMask, __ATOMIC_ACQUIRE) != 0u) {
                (void)ddrVoteAcv(0u, true);
            }
        }
        // Restore safe UEFI-equivalent 1651 MHz on both domains when stopping governor
        if (gScmi.ok) {
            const uint32_t safe0 = scmiLevelAtLeastKhz(gScmi.dom[0].levels, gScmi.dom[0].numLevels, 1651200u);
            const uint32_t safe1 = scmiLevelAtLeastKhz(gScmi.dom[1].levels, gScmi.dom[1].numLevels, 1651200u);
            (void)scmiFastSet(0u, safe0);
            (void)scmiFastSet(1u, safe1);
            __atomic_store_n(&gGov.curMhz[0], (gScmi.dom[0].levels[safe0].khz + 500u) / 1000u, __ATOMIC_RELEASE);
            __atomic_store_n(&gGov.curMhz[1], (gScmi.dom[1].levels[safe1].khz + 500u) / 1000u, __ATOMIC_RELEASE);
        }
        dumpFreq(false, false);
        break;
    case kCmdFreqLoad:       runCpuLoadBench(a0, a1); break;
    case kCmdSysSnap:        dumpSysSnap(true); break;
    case kCmdSysHealth:
        opd2515_hwmon_dump_health();
        break;
    case kCmdPmSysNow:
        opd2515_buttons_set_screen_off(1, "sleep");
        IOSleep(3000);
        if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
            const IOReturn r = root->receivePowerNotification(kIOPMSleepNow);
            sm8845_usbcon_printf("\r\n[pm] sys sleep requested rc=0x%x\r\n", r);
        }
        break;
    case kCmdSysId:
        opd2515_hwmon_dump_build_id();
        break;
    case kCmdBatt:
        opd2515_battery_refresh_now();
        IOSleep(150);
        opd2515_battery_dump();
        break;
    case kCmdBattProbe:
        opd2515_battery_probe_susp_ro();
        break;
    case kCmdBattSuspend:
        (void)opd2515_battery_chg_suspend(a0 ? a0 : 35u);
        break;
    case kCmdBattResume:
        opd2515_battery_chg_resume();
        break;
    case kCmdPmIdleProbe:
        dumpPmIdle(true);
        break;
    case kCmdPmIdleSet:
        (void)opd2515_psci_idle_set_mode(a0);
        dumpPmIdle(false);
        break;
    case kCmdPmIdleStatus:
        dumpPmIdle(false);
        break;
    case kCmdPmSleep:
        gFreezeFirst.mode = 0u;
        gFreezeWakeMode = (a1 >> 7) & 7u;
        if (((a1 >> 1) & 3u) != 0u && (a1 & 64u) != 0u) {
            if (!waitUnplugged(180u)) break;
            // Same battery, same boot: Wi-Fi suspended first, then the same freeze without it.
            runPmSleep(a0, false, (a1 >> 1) & 3u, (a1 & 8u) != 0u, (a1 & 16u) != 0u, true);
            gFreezeFirst = gFreezeRun;
            IOSleep(5000);
            runPmSleep(a0, false, (a1 >> 1) & 3u, (a1 & 8u) != 0u, (a1 & 16u) != 0u, false);
            break;
        }
        runPmSleep(a0 ? a0 : 18u, (a1 & 1u) != 0u, (a1 >> 1) & 3u, (a1 & 8u) != 0u, (a1 & 16u) != 0u,
                   (a1 & 32u) != 0u);
        break;
    case kCmdUfsBench:
        sm8845_ufs_run_bench();
        break;
    case kCmdWall:
        wallRound(false);
        sm8845_usbcon_printf("\r\n[wall] c0=%u mC rc=%d c1=%u mC rc=%d\r\n", gWall.milliC[0], gWall.rc[0], gWall.milliC[1], gWall.rc[1]);
        break;
    case kCmdUfsReset: {
        const int rc = sm8845_ufs_inject_reset(a0 != 0u);
        sm8845_usbcon_printf("\r\n[ufs] inject %s: %s (%d)\r\n", a0 != 0u ? "timeout" : "reset",
                             rc == 0 ? (a0 != 0u ? "armed" : "done") : rc == -45 ? "refused, needs ufs-reset=1" : "failed", rc);
        break;
    }
    case kCmdRtcDump:
        opd2515_rtc_dump();
        break;
    case kCmdRtcSync:
        (void)opd2515_rtc_sync(gCmdArg64);
        break;
    case kCmdDdrStatus:
        dumpDdrStatus();
        break;
    case kCmdDdrVote: {
        const uint32_t swaps = __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE);
        if (!opd2515_lpm::isLitDdrVoteAllowed(a0, swaps)) {
            sm8845_usbcon_printf(
                "\r\n[ddr] REFUSED kbps=%u (need SwapEnd>0 cur=%u, range %u..%u kB/s; use `ddr sleep <mcKbps>` for panel-dark 547MHz)\r\n",
                a0, swaps, opd2515_lpm::kDdrMinLitKbps, opd2515_lpm::kDdrMaxKbps);
            break;
        }
        int rc = ddrVoteKbps(a0, true, false);
        sm8845_usbcon_printf("\r\n[ddr] vote kbps=%u (AB=IB) rc=%d\r\n", a0, rc);
        break;
    }
    case kCmdDdrAcv: {
        const uint32_t swaps = __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE);
        if (swaps == 0u || a0 > 0xfu) {
            sm8845_usbcon_printf("\r\n[ddr] acv REFUSED mask=0x%x (need SwapEnd>0 cur=%u, mask<=0xf)\r\n", a0, swaps);
            break;
        }
        const int rc = ddrVoteAcv(a0, false);
        sm8845_usbcon_printf("\r\n[ddr] acv mask=0x%x cmd=0x%08x rc=%d\r\n",
                             a0, rpmhBcmMaskVoteWord(a0, a0 != 0u), rc);
        break;
    }
    case kCmdDdrFpVote: {
        const uint32_t swaps = __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE);
        if (swaps == 0u || (a0 != 0u && !opd2515_lpm::isLitDdrVoteAllowed(a0, swaps))) {
            sm8845_usbcon_printf("\r\n[ddr] fp REFUSED kbps=%u (need SwapEnd>0 cur=%u, 0 or %u..%u)\r\n",
                                 a0, swaps, opd2515_lpm::kDdrMinLitKbps, opd2515_lpm::kDdrMaxKbps);
            break;
        }
        const int rc = ddrVoteFastPathKbps(a0, false);
        sm8845_usbcon_printf("\r\n[ddr] fp(MC4+SH5) kbps=%u rc=%d\r\n", a0, rc);
        break;
    }
    case kCmdDdrAutoOn: {
        const uint32_t swaps = __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE);
        if (swaps == 0u || !ddrEnsureProbed()) {
            sm8845_usbcon_printf("\r\n[ddr] auto REFUSED (need SwapEnd>0 cur=%u and MC0/SH0 probed)\r\n", swaps);
            dumpDdrStatus();
            break;
        }
        __atomic_store_n(&gDdr.autoChoice, static_cast<uint32_t>(kDdrAutoOn), __ATOMIC_SEQ_CST);
        __atomic_store_n(&gDdr.pendingOffDownshift, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gDdr.autoOn, 1u, __ATOMIC_RELEASE);
        (void)ensureGovThreadStarted();
        sm8845_usbcon_printf("\r\n[ddr] auto ON (cpu_only: lazy idle -> 16.5G >=85%% CPU / 60ms, defers to GMU when GPU>=25%%, safe floor 4.8G)\r\n");
        dumpDdrStatus();
        break;
    }
    case kCmdDdrAutoOff:
        __atomic_store_n(&gDdr.autoChoice, static_cast<uint32_t>(kDdrAutoOff), __ATOMIC_SEQ_CST);
        __atomic_store_n(&gDdr.autoOn, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&gDdr.pendingOffDownshift, 1u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gGov.running, __ATOMIC_ACQUIRE) != 0u) {
            IOSleep(20); // allow govTickOnce() to cleanly release 16.5G -> 4.8G race-free
        } else if (__atomic_exchange_n(&gDdr.pendingOffDownshift, 0u, __ATOMIC_ACQ_REL) != 0u &&
                   __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE) > 0u) {
            if (__atomic_load_n(&gDdr.acvCurMask, __ATOMIC_ACQUIRE) != 0u) {
                (void)ddrVoteAcv(0u, true);
            }
            if (__atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE) >= 16500000u &&
                ddrVoteKbps(4800000u, true, true) == 0) {
                gDdr.autoSt = { 0, 0u, 0u };
                __atomic_store_n(&gDdr.state, 0, __ATOMIC_RELEASE);
            }
        }
        maybeStopGovThread();
        dumpDdrStatus();
        break;
    case kCmdSysTraceStart: {
        __atomic_store_n(&gTrace.active, 0u, __ATOMIC_RELEASE);
        IOSleep(20);
        gTrace.count = 0u;
        gTrace.head  = 0u;
        gTrace.intervalMs = (a0 >= 50u && a0 <= 2000u) ? a0 : 200u;
        gTrace.lastFlips = __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED);
        __atomic_store_n(&gTrace.active, 1u, __ATOMIC_RELEASE);
        thread_t th = nullptr;
        if (kernel_thread_start(sysTraceThread, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
        sm8845_usbcon_printf("\r\n[sys] trace: STARTED interval=%ums cap=%u\r\n", gTrace.intervalMs, kSysTraceCap);
        break;
    }
    case kCmdSysTraceStop:
        __atomic_store_n(&gTrace.active, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[sys] trace: STOPPED samples=%u\r\n", gTrace.count);
        break;
    case kCmdSysTraceDump:
        dumpSysTrace();
        break;
    default: break;
    }
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

static void dispatchStage7(uint32_t cmd, uint32_t a0 = 0u, uint32_t a1 = 0u) {
    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        sm8845_usbcon_printf("\r\n[s7] busy\r\n");
        return;
    }
    gCmdArg0 = a0;
    gCmdArg1 = a1;
    __atomic_store_n(&gPendingCmd, cmd, __ATOMIC_RELEASE);
    thread_t th = nullptr;
    if (kernel_thread_start(stage7Worker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    }
}

static int parseStage7Cmd(const char *line) {
    if (strcmp(line, "thermal") == 0)            { dispatchStage7(kCmdThermal); return 1; }
    if (strcmp(line, "thermal all") == 0)        { dispatchStage7(kCmdThermalAll); return 1; }
    if (strcmp(line, "thermal ntc") == 0)        { dispatchStage7(kCmdThermalNtc); return 1; }
    if (strcmp(line, "thermal ntc live") == 0)   { dispatchStage7(kCmdThermalNtcLive); return 1; }
    if (strcmp(line, "thermal ntc on") == 0) {
        __atomic_store_n(&gGov.ntcShellOn, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gGov.ntcRefreshReq, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[thermal] ntc shell source ON (auto-fallback to bat+2C on >=3 errs or legacy profile)\r\n");
        return 1;
    }
    if (strcmp(line, "thermal ntc off") == 0) {
        __atomic_store_n(&gGov.ntcShellOn, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gGov.ntcRefreshReq, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[thermal] ntc shell source OFF (using bat+2C proxy)\r\n");
        return 1;
    }
    if (strcmp(line, "thermal ntc status") == 0) { dispatchStage7(kCmdThermalGovStat); return 1; }
    if (strcmp(line, "thermal gov on") == 0)     { dispatchStage7(kCmdThermalGovOn); return 1; }
    if (strcmp(line, "thermal gov off") == 0)    { dispatchStage7(kCmdThermalGovOff); return 1; }
    if (strcmp(line, "thermal gov status") == 0 || strcmp(line, "thermal gov") == 0) {
        dispatchStage7(kCmdThermalGovStat); return 1;
    }
    if (strncmp(line, "thermal profile", 15) == 0 && (line[15] == '\0' || line[15] == ' ')) {
        const char *p = line + 15;
        while (*p == ' ') p++;
        if (strcmp(p, "bal") == 0 || strcmp(p, "balanced") == 0 || strcmp(p, "0") == 0) {
            __atomic_store_n(&gMcHotCapUserOverride, 0u, __ATOMIC_RELEASE);
            applyThermalProfile(kThermalProfileBalanced);
        } else if (strcmp(p, "perf") == 0 || strcmp(p, "performance") == 0 || strcmp(p, "1") == 0) {
            __atomic_store_n(&gMcHotCapUserOverride, 0u, __ATOMIC_RELEASE);
            applyThermalProfile(kThermalProfilePerf);
        } else if (strcmp(p, "legacy") == 0 || strcmp(p, "2") == 0) {
            __atomic_store_n(&gMcHotCapUserOverride, 0u, __ATOMIC_RELEASE);
            applyThermalProfile(kThermalProfileLegacy);
        }
        const uint8_t cur = __atomic_load_n(&gGov.profile, __ATOMIC_ACQUIRE);
        const ThermalPolicyParams &pol = thermalPolicyParams(cur);
        sm8845_usbcon_printf(
            "\r\n[thermal] profile=%u(%s) die_soft=%d.%dC die_hot=%d.%dC gpu_decouple=%u gpu_passive=%d.%dC mcap=%u/%uMHz\r\n",
            cur, thermalProfileName(cur),
            pol.dieSoftDeciC / 10, pol.dieSoftDeciC % 10,
            pol.dieHotDeciC / 10, pol.dieHotDeciC % 10,
            pol.gpuDecoupleDie ? 1u : 0u,
            pol.gpuPassiveDeciC / 10, pol.gpuPassiveDeciC % 10,
            __atomic_load_n(&gMcHotCapKhz[0], __ATOMIC_ACQUIRE) / 1000u,
            __atomic_load_n(&gMcHotCapKhz[1], __ATOMIC_ACQUIRE) / 1000u);
        return 1;
    }
    if (strcmp(line, "freq") == 0)               { dispatchStage7(kCmdFreq); return 1; }
    if (strcmp(line, "freq table") == 0)         { dispatchStage7(kCmdFreqTable); return 1; }
    if (strcmp(line, "freq fc") == 0)            { dispatchStage7(kCmdFreqFc); return 1; }
    if (strcmp(line, "freq gov on") == 0)        { dispatchStage7(kCmdFreqGovOn); return 1; }
    if (strcmp(line, "freq gov off") == 0)       { dispatchStage7(kCmdFreqGovOff); return 1; }
    if (strcmp(line, "freq gov status") == 0 || strcmp(line, "freq gov") == 0) {
        dispatchStage7(kCmdFreq); return 1;
    }
    if (strcmp(line, "freq turbo on") == 0) {
        __atomic_store_n(&gGov.turboOn, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[freq] turbo=1 (Prime boost up to 3801 MHz enabled)\r\n");
        return 1;
    }
    if (strcmp(line, "freq turbo off") == 0) {
        __atomic_store_n(&gGov.turboOn, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[freq] turbo=0 (Prime capped at sustained 3436 MHz)\r\n");
        return 1;
    }
    if (strncmp(line, "freq set ", 9) == 0) {
        const char *p = line + 9;
        uint32_t d = parseU32(p);
        uint32_t idx = parseU32(p);
        dispatchStage7(kCmdFreqSet, d, idx);
        return 1;
    }
    if (strncmp(line, "freq load ", 10) == 0) {
        const char *p = line + 10;
        uint32_t d = parseU32(p);
        uint32_t ms = parseU32(p);
        if (ms == 0u) ms = 2000u;
        dispatchStage7(kCmdFreqLoad, d, ms);
        return 1;
    }
    if (strcmp(line, "batt") == 0)               { dispatchStage7(kCmdBatt); return 1; }
    if (strcmp(line, "batt probe_susp") == 0)    { dispatchStage7(kCmdBattProbe); return 1; }
    if (strcmp(line, "batt prop70") == 0)        { opd2515_battery_probe_out_susp_ro(); return 1; }
    if (strcmp(line, "ufs diag") == 0 || strcmp(line, "ufs status") == 0) {
        sm8845_ufs_dump_diag();
        sm8845_usbcon_printf("[ufs] data disk: latched=%u persist_errors=%llu\r\n",
                             __atomic_load_n(&native_data_write_latched, __ATOMIC_ACQUIRE),
                             (unsigned long long)__atomic_load_n(&native_data_persist_errors, __ATOMIC_RELAXED));
        return 1;
    }
    if (strcmp(line, "ufs bench") == 0) {
        dispatchStage7(kCmdUfsBench);
        return 1;
    }
    // Test only: the next 1 or 2 Data writes or SYNCs meet a BUSY device and are then sent again. 0 cancels.
    if (strcmp(line, "ufs inject busy 0") == 0 || strcmp(line, "ufs inject busy 1") == 0 ||
        strcmp(line, "ufs inject busy 2") == 0) {
        const uint32_t n = static_cast<uint32_t>(line[16] - '0');
        const int rc = sm8845_ufs_inject_busy(n);
        sm8845_usbcon_printf("\r\n[ufs] inject busy %u: %s\r\n", n, rc == 0 ? "armed" : "refused, the Data window is not writable");
        return 1;
    }
    // Test only, with ufs-reset=1: resets the controller now, or lets the next command end like one without an answer. Writes
    // that are only in the device's cache may be lost, which stops all writes until a restart.
    if (strcmp(line, "ufs inject reset") == 0)   { dispatchStage7(kCmdUfsReset, 0u); return 1; }
    if (strcmp(line, "ufs inject timeout") == 0) { dispatchStage7(kCmdUfsReset, 1u); return 1; }
    if (strcmp(line, "ufs") == 0 || strncmp(line, "ufs ", 4) == 0) {
        sm8845_usbcon_printf("\r\n[ufs] usage: ufs <diag|status|bench|inject <busy 0..2|reset|timeout>>\r\n");
        return 1;
    }
    if (strcmp(line, "isa") == 0 || strcmp(line, "isa status") == 0) {
        uint64_t isar0 = 0;
        __asm__ volatile("mrs %0, ID_AA64ISAR0_EL1" : "=r"(isar0));
        sm8845_usbcon_printf(
            "\r\n[isa] ID_AA64ISAR0_EL1=0x%016llx aes=%u sha1=%u sha2=%u crc32=%u atomic=%u rdm=%u sha3=%u dp=%u fhm=%u ts=%u\r\n",
            (unsigned long long)isar0,
            (unsigned)((isar0 >> 4) & 0xfu), (unsigned)((isar0 >> 8) & 0xfu),
            (unsigned)((isar0 >> 12) & 0xfu), (unsigned)((isar0 >> 16) & 0xfu),
            (unsigned)((isar0 >> 20) & 0xfu), (unsigned)((isar0 >> 28) & 0xfu),
            (unsigned)((isar0 >> 32) & 0xfu), (unsigned)((isar0 >> 44) & 0xfu),
            (unsigned)((isar0 >> 48) & 0xfu), (unsigned)((isar0 >> 52) & 0xfu));
        return 1;
    }
    if (strcmp(line, "batt resume") == 0)        { dispatchStage7(kCmdBattResume); return 1; }
    if (strcmp(line, "batt limit") == 0 || strcmp(line, "batt limit status") == 0) {
        opd2515_battery_dump_charge_limit();
        return 1;
    }
    if (strcmp(line, "batt limit off") == 0) {
        opd2515_battery_set_charge_limit(0, 80u);
        return 1;
    }
    if (strcmp(line, "batt limit on") == 0 || strncmp(line, "batt limit on ", 14) == 0) {
        uint32_t cap = 80u;
        if (line[13] == ' ') {
            const char *p = line + 14;
            uint32_t v = parseU32(p);
            if (v >= 60u && v <= 100u) cap = v;
        }
        opd2515_battery_set_charge_limit(1, cap);
        return 1;
    }
    if (strcmp(line, "rtc") == 0 || strcmp(line, "rtc status") == 0) {
        dispatchStage7(kCmdRtcDump);
        return 1;
    }
    if (strncmp(line, "rtc sync ", 9) == 0) {
        const char *p = line + 9;
        gCmdArg64 = parseU64(p);
        dispatchStage7(kCmdRtcSync);
        return 1;
    }
    if (strncmp(line, "batt suspend", 12) == 0 && (line[12] == '\0' || line[12] == ' ')) {
        const char *p = line + 12;
        uint32_t sec = parseU32(p);
        dispatchStage7(kCmdBattSuspend, sec ? sec : 35u);
        return 1;
    }
    if (strcmp(line, "usbcon quiet off") == 0) {
        sm8845_usbcon_set_quiet(0u);
        return 1;
    }
    if (strncmp(line, "usbcon quiet ", 13) == 0) {
        const char *p = line + 13;
        sm8845_usbcon_set_quiet(parseU32(p));
        return 1;
    }
    if (strcmp(line, "sys snap") == 0 || strcmp(line, "sys") == 0) {
        dispatchStage7(kCmdSysSnap); return 1;
    }
    if (strcmp(line, "sys health") == 0) {
        dispatchStage7(kCmdSysHealth); return 1;
    }
    if (strcmp(line, "sys id") == 0) {
        dispatchStage7(kCmdSysId); return 1;
    }
    if (strcmp(line, "sys trace start") == 0) { dispatchStage7(kCmdSysTraceStart, 200u); return 1; }
    if (strncmp(line, "sys trace start ", 16) == 0) {
        const char *p = line + 16;
        dispatchStage7(kCmdSysTraceStart, parseU32(p)); return 1;
    }
    if (strcmp(line, "sys trace stop") == 0)  { dispatchStage7(kCmdSysTraceStop); return 1; }
    if (strcmp(line, "sys trace dump") == 0)  { dispatchStage7(kCmdSysTraceDump); return 1; }
    if (strcmp(line, "ddr") == 0 || strcmp(line, "ddr status") == 0) { dispatchStage7(kCmdDdrStatus); return 1; }
    if (strcmp(line, "ddr auto on") == 0)     { dispatchStage7(kCmdDdrAutoOn); return 1; }
    if (strcmp(line, "ddr auto off") == 0)    { dispatchStage7(kCmdDdrAutoOff); return 1; }
    if (strncmp(line, "ddr vote ", 9) == 0) {
        const char *p = line + 9;
        dispatchStage7(kCmdDdrVote, parseU32(p)); return 1;
    }
    if (strncmp(line, "ddr acv auto ", 13) == 0) {
        const char *p = line + 13;
        const uint32_t m = parseU32(p) & 0xfu;
        __atomic_store_n(&gDdr.acvAutoMask, m, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[ddr] acv auto mask=0x%x (0=off, 8=APPS BIT3, 4=GPU BIT2)\r\n", m);
        return 1;
    }
    if (strncmp(line, "ddr acv ", 8) == 0) {
        const char *p = line + 8;
        dispatchStage7(kCmdDdrAcv, parseU32(p)); return 1;
    }
    if (strncmp(line, "ddr fp ", 7) == 0) {
        const char *p = line + 7;
        dispatchStage7(kCmdDdrFpVote, parseU32(p)); return 1;
    }
    if (strncmp(line, "ddr sleep ", 10) == 0) {
        const char *p = line + 10;
        const uint32_t req = parseU32(p);
        const auto pair = opd2515_lpm::clampDdrSleepPair(req);
        __atomic_store_n(&gDdrSleepMcKbps, pair.mcKbps, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[ddr] sleep floor MC0=%u SH0=%u kB/s (0=disabled; active during `pm sleep`)\r\n",
                             pair.mcKbps, pair.shKbps);
        return 1;
    }
    if (strcmp(line, "pm idle probe") == 0)  { dispatchStage7(kCmdPmIdleProbe); return 1; }
    if (strcmp(line, "pm idle status") == 0 || strcmp(line, "pm idle") == 0) {
        dispatchStage7(kCmdPmIdleStatus); return 1;
    }
    if (strcmp(line, "pm idle wfi") == 0)    { dispatchStage7(kCmdPmIdleSet, 0u); return 1; }
    if (strcmp(line, "pm idle c4") == 0)     { dispatchStage7(kCmdPmIdleSet, 1u); return 1; }
    if (strcmp(line, "pm idle cl5") == 0)    { dispatchStage7(kCmdPmIdleSet, 2u); return 1; }
    if (strcmp(line, "pm idle ss3") == 0)    { dispatchStage7(kCmdPmIdleSet, 3u); return 1; }
    if (strncmp(line, "pm sleep", 8) == 0 && (line[8] == '\0' || line[8] == ' ')) {
        const char *p = line + 8;
        uint32_t sec = parseU32(p);
        while (*p == ' ') p++;
        uint32_t useChg = (strncmp(p, "chg", 3) == 0) ? 1u : 0u;
        dispatchStage7(kCmdPmSleep, sec ? sec : 18u, useChg);
        return 1;
    }
    if (strcmp(line, "pm sys now") == 0) {
        dispatchStage7(kCmdPmSysNow);
        return 1;
    }
    if (strncmp(line, "pm sys ", 7) == 0) {
        cmdPmSys(line + 7);
        return 1;
    }
    if (strcmp(line, "pm freeze last") == 0) {
        if (gFreezeFirst.mode != 0u) freezePrint(gFreezeFirst);
        freezePrint(gFreezeRun);
        return 1;
    }
    if (strncmp(line, "pm freeze", 9) == 0 && (line[9] == '\0' || line[9] == ' ')) {
        const char *p = line + 9;
        const uint32_t sec = parseU32(p);
        uint32_t mode = 1u, useChg = 0u;
        while (*p == ' ') p++;
        if (strncmp(p, "c4", 2) == 0)       { mode = 1u; p += 2; }
        else if (strncmp(p, "cl5", 3) == 0) { mode = 2u; p += 3; }
        else if (strncmp(p, "ss3", 3) == 0) { mode = 3u; p += 3; }
        while (*p == ' ') p++;
        if (strncmp(p, "chg", 3) == 0) { useChg = 1u; p += 3; }
        while (*p == ' ') p++;
        uint32_t lowDdr = 0u;
        if (strncmp(p, "ddr", 3) == 0) { lowDdr = 8u; p += 3; }
        while (*p == ' ') p++;
        if (strncmp(p, "mdp", 3) == 0) { lowDdr |= 16u; p += 3; }
        while (*p == ' ') p++;
        if (strncmp(p, "wifi", 4) == 0) { lowDdr |= 32u; p += 4; }
        while (*p == ' ') p++;
        if (strncmp(p, "irq", 3) == 0) { lowDdr |= 128u; p += 3; }
        while (*p == ' ') p++;
        if (strncmp(p, "rail", 4) == 0) { lowDdr |= 256u; p += 4; }
        while (*p == ' ') p++;
        if (strncmp(p, "ufs", 3) == 0) { lowDdr |= 512u; p += 3; }
        while (*p == ' ') p++;
        if (strncmp(p, "unplug", 6) == 0) { lowDdr |= 64u; p += 6; }
        if (sec == 0u || *p != '\0') {
            sm8845_usbcon_printf("\r\n[pm] usage: pm freeze <%u-%u s> [c4|cl5|ss3] [chg] [ddr] [mdp] [wifi] [irq] [rail] [ufs] [unplug] | pm freeze last\r\n",
                                 opd2515_lpm::kFreezeMinSec, opd2515_lpm::kFreezeMaxSec);
            return 1;
        }
        dispatchStage7(kCmdPmSleep, sec, lowDdr | (mode << 1) | useChg);
        return 1;
    }
    if (strncmp(line, "pm ui_swap_mask", 15) == 0 && (line[15] == '\0' || line[15] == ' ')) {
        const char *p = line + 15;
        while (*p == ' ') p++;
        if (strcmp(p, "on") == 0 || strcmp(p, "1") == 0) {
            __atomic_store_n(&opd2515_ui_swap_mask, 1u, __ATOMIC_RELEASE);
        } else if (strcmp(p, "off") == 0 || strcmp(p, "0") == 0) {
            __atomic_store_n(&opd2515_ui_swap_mask, 0u, __ATOMIC_RELEASE);
        }
        sm8845_usbcon_printf("\r\n[pm] ui_swap_mask=%u\r\n",
                             __atomic_load_n(&opd2515_ui_swap_mask, __ATOMIC_ACQUIRE));
        return 1;
    }
    if (strncmp(line, "pm ui_swap_boost", 16) == 0 && (line[16] == '\0' || line[16] == ' ')) {
        const char *p = line + 16;
        while (*p == ' ') p++;
        if (strcmp(p, "on") == 0 || strcmp(p, "1") == 0) {
            __atomic_store_n(&opd2515_ui_swap_boost, 1u, __ATOMIC_RELEASE);
        } else if (strcmp(p, "off") == 0 || strcmp(p, "0") == 0) {
            __atomic_store_n(&opd2515_ui_swap_boost, 0u, __ATOMIC_RELEASE);
        }
        sm8845_usbcon_printf("\r\n[pm] ui_swap_boost=%u\r\n",
                             __atomic_load_n(&opd2515_ui_swap_boost, __ATOMIC_ACQUIRE));
        return 1;
    }
    if (strncmp(line, "freq cap", 8) == 0 && (line[8] == '\0' || line[8] == ' ')) {
        const char *p = line + 8;
        while (*p == ' ') p++;
        if (*p != '\0') {
            uint32_t p0 = parseU32(p);
            uint32_t p1 = parseU32(p);
            __atomic_store_n(&gUserCpuCapKhz[0], (p0 > 0u && p0 < 4000u) ? p0 * 1000u : 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gUserCpuCapKhz[1], (p1 > 0u && p1 < 4000u) ? p1 * 1000u : 0u, __ATOMIC_RELEASE);
        }
        sm8845_usbcon_printf("\r\n[freq] cap perf=%u MHz prime=%u MHz (0=off)\r\n",
                             __atomic_load_n(&gUserCpuCapKhz[0], __ATOMIC_ACQUIRE) / 1000u,
                             __atomic_load_n(&gUserCpuCapKhz[1], __ATOMIC_ACQUIRE) / 1000u);
        return 1;
    }
    if (strncmp(line, "freq mcap", 9) == 0 && (line[9] == '\0' || line[9] == ' ')) {
        const char *p = line + 9;
        while (*p == ' ') p++;
        if (*p != '\0') {
            uint32_t p0 = parseU32(p);
            uint32_t p1 = parseU32(p);
            __atomic_store_n(&gMcHotCapUserOverride, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&gMcHotCapKhz[0], (p0 > 0u && p0 < 4000u) ? p0 * 1000u : 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gMcHotCapKhz[1], (p1 > 0u && p1 < 4000u) ? p1 * 1000u : 0u, __ATOMIC_RELEASE);
        }
        sm8845_usbcon_printf("\r\n[freq] mcap perf=%u MHz prime=%u MHz (both>=75%% & die>=65C, 0=off)\r\n",
                             __atomic_load_n(&gMcHotCapKhz[0], __ATOMIC_ACQUIRE) / 1000u,
                             __atomic_load_n(&gMcHotCapKhz[1], __ATOMIC_ACQUIRE) / 1000u);
        return 1;
    }
    if (strncmp(line, "freq lowpower", 13) == 0 && (line[13] == '\0' || line[13] == ' ')) {
        const char *p = line + 13;
        while (*p == ' ') p++;
        if (strcmp(p, "on") == 0)        __atomic_store_n(&gLowPowerForce, kLowPowerForceOn, __ATOMIC_RELEASE);
        else if (strcmp(p, "off") == 0)  __atomic_store_n(&gLowPowerForce, kLowPowerForceOff, __ATOMIC_RELEASE);
        else if (strcmp(p, "auto") == 0) __atomic_store_n(&gLowPowerForce, kLowPowerAuto, __ATOMIC_RELEASE);
        const uint32_t force = __atomic_load_n(&gLowPowerForce, __ATOMIC_ACQUIRE);
        sm8845_usbcon_printf("\r\n[freq] lowpower=%u (macos=%u force=%s) cap cpu=%u MHz gpu=%u MHz\r\n",
                             lowPowerNow() ? 1u : 0u, __atomic_load_n(&gLowPowerMac, __ATOMIC_ACQUIRE),
                             force == kLowPowerForceOn ? "on" : force == kLowPowerForceOff ? "off" : "auto",
                             kLowPowerCpuCapKhz / 1000u, kLowPowerGpuCapMhz);
        return 1;
    }
    if (strncmp(line, "freq headroom", 13) == 0 && (line[13] == '\0' || line[13] == ' ')) {
        const char *p = line + 13;
        while (*p == ' ') p++;
        if (*p != '\0') {
            uint32_t v = parseU32(p);
            if (v >= 105u && v <= 160u) {
                for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
                    __atomic_store_n(&gGov.cfg[d].headroomPct, v, __ATOMIC_RELEASE);
                }
            }
        }
        sm8845_usbcon_printf("\r\n[freq] headroom=%u%% (105..160%%)\r\n",
                             __atomic_load_n(&gGov.cfg[0].headroomPct, __ATOMIC_ACQUIRE));
        return 1;
    }
    if (strncmp(line, "freq smooth", 11) == 0 && (line[11] == '\0' || line[11] == ' ')) {
        const char *p = line + 11;
        while (*p == ' ') p++;
        if (strcmp(p, "on") == 0 || strcmp(p, "1") == 0) {
            for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
                gGov.cfg[d].nonTouchSmooth = true;
            }
        } else if (strcmp(p, "off") == 0 || strcmp(p, "0") == 0) {
            for (uint32_t d = 0; d < kScmiMaxDomains; ++d) {
                gGov.cfg[d].nonTouchSmooth = false;
            }
        }
        sm8845_usbcon_printf("\r\n[freq] smooth=%u (nt_headroom=%u%% nt_max_step=%u; touch uiActive unchanged)\r\n",
                             gGov.cfg[0].nonTouchSmooth ? 1u : 0u,
                             gGov.cfg[0].nonTouchHeadroomPct,
                             gGov.cfg[0].nonTouchMaxUpStep);
        return 1;
    }
    if (strncmp(line, "freq bgcap", 10) == 0 && (line[10] == '\0' || line[10] == ' ')) {
        const char *p = line + 10;
        while (*p == ' ') p++;
        if (strncmp(p, "on", 2) == 0 && (p[2] == '\0' || p[2] == ' ')) {
            p += 2;
            while (*p == ' ') p++;
            if (*p != '\0') {
                uint32_t mhz = parseU32(p);
                if (mhz >= 600u && mhz <= 3322u) {
                    __atomic_store_n(&gGov.bgCapKhz, mhz * 1000u, __ATOMIC_RELEASE);
                }
            }
            __atomic_store_n(&gGov.bgCapOn, 1u, __ATOMIC_RELEASE);
        } else if (strcmp(p, "off") == 0 || strcmp(p, "0") == 0) {
            __atomic_store_n(&gGov.bgCapOn, 0u, __ATOMIC_RELEASE);
        } else if (strcmp(p, "1") == 0) {
            __atomic_store_n(&gGov.bgCapOn, 1u, __ATOMIC_RELEASE);
        } else if (strcmp(p, "ut on") == 0 || strcmp(p, "ut 1") == 0) {
            __atomic_store_n(&gGov.bgCapIncludeUt, 1u, __ATOMIC_RELEASE);
        } else if (strcmp(p, "ut off") == 0 || strcmp(p, "ut 0") == 0) {
            __atomic_store_n(&gGov.bgCapIncludeUt, 0u, __ATOMIC_RELEASE);
        }
        uint32_t ampMode = 0u, ampReady = 0u, ampP = 0xffu;
        opd2515_sched_get_amp_status(&ampMode, &ampReady, &ampP);
        sm8845_usbcon_printf(
            "\r\n[freq] bgcap=%u(active=%u,cap=%uMHz,ut=%u,ticks=%u) qmask=0x%x/0x%x amp=%u(ready=%u,p=%u)\r\n",
            __atomic_load_n(&gGov.bgCapOn, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gGov.bgCapActive, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gGov.bgCapKhz, __ATOMIC_ACQUIRE) / 1000u,
            __atomic_load_n(&gGov.bgCapIncludeUt, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gGov.bgCapTicks, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gGov.lastQosMask[0], __ATOMIC_ACQUIRE),
            __atomic_load_n(&gGov.lastQosMask[1], __ATOMIC_ACQUIRE),
            ampMode, ampReady, ampP);
        return 1;
    }
    if (strncmp(line, "bench ", 6) == 0) {
        const char *arg = line + 6;
        if (strncmp(arg, "begin ", 6) == 0) {
            sm8845_usbcon_printf("\r\n[bench] BEGIN %s\r\n", arg + 6);
            return 1;
        }
        if (strncmp(arg, "end ", 4) == 0) {
            sm8845_usbcon_printf("\r\n[bench] END %s\r\n", arg + 4);
            return 1;
        }
    }
    return 0;
}

} // namespace

extern "C" uint8_t opd2515_thermal_get_pressure(void) {
    return __atomic_load_n(&gGov.pressure, __ATOMIC_ACQUIRE);
}

// The pressure as above and what it is made of, for the charging limits. kTsensInvalidDeciC: not known, or the thermal control is off.
extern "C" uint8_t opd2515_thermal_get_heat(int32_t *dieDeciC, int32_t *caseDeciC, uint8_t *profile) {
    const bool on = __atomic_load_n(&gGov.thermGovOn, __ATOMIC_ACQUIRE) != 0u;
    *dieDeciC = on ? __atomic_load_n(&gTsens.last.overallMaxDeciC, __ATOMIC_RELAXED) : kTsensInvalidDeciC;
    *caseDeciC = on ? gGov.lastShellDeciC : kTsensInvalidDeciC;
    *profile = __atomic_load_n(&gGov.profile, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&gGov.pressure, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t opd2515_thermal_get_reported_level(void) {
    return __atomic_load_n(&gGov.reportedLevel, __ATOMIC_ACQUIRE);
}

extern "C" bool opd2515_low_power_active(void) {
    return lowPowerNow();
}

extern "C" void opd2515_low_power_set(bool on) {
    if (__atomic_exchange_n(&gLowPowerMac, on ? 1u : 0u, __ATOMIC_ACQ_REL) != (on ? 1u : 0u)) {
        sm8845_usbcon_printf("\r\n[freq] Low Power Mode %s\r\n", on ? "on" : "off");
    }
}

extern "C" void opd2515_thermal_get_gpu_policy(uint8_t *outPressure,
                                               int32_t *outPassiveDeciC,
                                               int32_t *outCoolDeciC,
                                               const uint32_t **outCapTable) {
    const uint8_t prof = __atomic_load_n(&gGov.profile, __ATOMIC_ACQUIRE);
    const ThermalPolicyParams &pol = thermalPolicyParams(prof);
    const GpuPressure now = gpuPressureNow(pol, __atomic_load_n(&gGov.shellPressure, __ATOMIC_ACQUIRE),
                                           __atomic_load_n(&gGov.pressure, __ATOMIC_ACQUIRE),
                                           __atomic_load_n(&gGov.blindNow, __ATOMIC_ACQUIRE));
    if (outPressure)     *outPressure     = now.pressure;
    if (outPassiveDeciC) *outPassiveDeciC = pol.gpuPassiveDeciC;
    if (outCoolDeciC)    *outCoolDeciC    = pol.gpuCoolDeciC;
    if (outCapTable)     *outCapTable     = now.capMhz;
}

extern "C" uint32_t opd2515_thermal_get_profile(void) {
    return __atomic_load_n(&gGov.profile, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t opd2515_thermal_get_profile_gen(void) {
    return __atomic_load_n(&gGov.profileGen, __ATOMIC_ACQUIRE);
}

extern "C" int opd2515_thermal_set_profile(uint32_t p) {
    if (p > kThermalProfileLegacy) return -1;
    __atomic_store_n(&gMcHotCapUserOverride, 0u, __ATOMIC_RELEASE);
    applyThermalProfile(static_cast<uint8_t>(p));
    return 0;
}

extern "C" uint32_t opd2515_ddr_get_auto(void) {
    return __atomic_load_n(&gDdr.autoOn, __ATOMIC_ACQUIRE);
}

extern "C" int opd2515_ddr_set_auto(uint32_t on) {
    if (on > 1u) return -1;
    if (on == 0u) {
        __atomic_store_n(&gDdr.autoChoice, static_cast<uint32_t>(kDdrAutoOff), __ATOMIC_SEQ_CST);
        __atomic_store_n(&gDdr.autoOn, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&gDdr.pendingOffDownshift, 1u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gGov.running, __ATOMIC_ACQUIRE) == 0u) {
            if (__atomic_exchange_n(&gDdr.pendingOffDownshift, 0u, __ATOMIC_ACQ_REL) != 0u &&
                __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_ACQUIRE) > 0u) {
                if (__atomic_load_n(&gDdr.acvCurMask, __ATOMIC_ACQUIRE) != 0u) {
                    (void)ddrVoteAcv(0u, true);
                }
                if (__atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE) >= 16500000u &&
                    ddrVoteKbps(4800000u, true, true) == 0) {
                    gDdr.autoSt = { 0, 0u, 0u };
                    __atomic_store_n(&gDdr.state, 0, __ATOMIC_RELEASE);
                }
            }
        } else {
            IOSleep(20);
        }
        maybeStopGovThread();
        return 0;
    }
    if (!ddrEnsureProbed()) return -2;
    __atomic_store_n(&gDdr.autoChoice, static_cast<uint32_t>(kDdrAutoOn), __ATOMIC_SEQ_CST);
    __atomic_store_n(&gDdr.pendingOffDownshift, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDdr.autoOn, 1u, __ATOMIC_RELEASE);
    (void)ensureGovThreadStarted();
    return 0;
}

extern "C" int32_t opd2515_thermal_get_gpu_deci(void) {
    int32_t v = __atomic_load_n(&gTsens.cachedGpuDeciC, __ATOMIC_ACQUIRE);
    return (v == 0 && !gTsens.mapped) ? kTsensInvalidDeciC : v;
}

extern "C" uint32_t opd2515_thermal_get_tsens_flat(int16_t out[49], uint32_t maxAgeMs) {
    const uint64_t now = nowMs();
    if (!gTsens.mapped || maxAgeMs == 0u || (now - gTsens.lastReadMs) >= maxAgeMs) {
        tsensReadAll();
    }
    if (!gTsens.mapped) {
        for (uint32_t i = 0u; i < 49u; ++i) out[i] = static_cast<int16_t>(kTsensInvalidDeciC);
        return 0u;
    }
    uint32_t idx = 0u, valid = 0u;
    for (uint32_t c = 0u; c < kTsensCtrlCount; ++c) {
        const uint32_t n = kTsensCtrls[c].numSensors;
        for (uint32_t i = 0u; i < n && idx < 49u; ++i, ++idx) {
            int32_t v = gTsens.grid[c][i];
            if (v > kTsensInvalidDeciC && v >= -400 && v <= 1600) {
                out[idx] = static_cast<int16_t>(v);
                valid++;
            } else {
                out[idx] = static_cast<int16_t>(kTsensInvalidDeciC);
            }
        }
    }
    while (idx < 49u) out[idx++] = static_cast<int16_t>(kTsensInvalidDeciC);
    return valid;
}

extern "C" void opd2515_thermal_get_cpu_state(uint32_t *outPerfMhz,
                                              uint32_t *outPrimeMhz,
                                              uint8_t *outGovOn,
                                              uint8_t *outPressure,
                                              uint32_t *outDdrKbps) {
    const uint32_t gov = __atomic_load_n(&gGov.freqGovOn, __ATOMIC_ACQUIRE);
    const uint32_t perf = gov ? __atomic_load_n(&gGov.curMhz[0], __ATOMIC_ACQUIRE)
                              : (gScmi.ok ? ((gScmi.dom[0].curKhz + 500u) / 1000u) : 0u);
    const uint32_t prime = gov ? __atomic_load_n(&gGov.curMhz[1], __ATOMIC_ACQUIRE)
                               : (gScmi.ok ? ((gScmi.dom[1].curKhz + 500u) / 1000u) : 0u);
    if (outPerfMhz)  *outPerfMhz  = perf;
    if (outPrimeMhz) *outPrimeMhz = prime;
    if (outGovOn)    *outGovOn    = gov ? 1u : 0u;
    if (outPressure) *outPressure = __atomic_load_n(&gGov.pressure, __ATOMIC_ACQUIRE);
    if (outDdrKbps)  *outDdrKbps  = __atomic_load_n(&gDdr.curKbps, __ATOMIC_ACQUIRE);
}

extern "C" int opd2515_stage7_handle_s6_cmd(const char *arg) {
    if (!arg) return 0;
    if (strcmp(arg, "pm status") == 0 || strcmp(arg, "pm") == 0) {
        dispatchStage7(kCmdSysSnap);
        return 1;
    }
    if (strncmp(arg, "pm chg_suspend", 14) == 0 && (arg[14] == '\0' || arg[14] == ' ')) {
        const char *p = arg + 14;
        uint32_t sec = parseU32(p);
        dispatchStage7(kCmdBattSuspend, sec ? sec : 35u);
        return 1;
    }
    if (strcmp(arg, "wall") == 0) { dispatchStage7(kCmdWall); return 1; }
    if (strcmp(arg, "pm chg_resume") == 0) {
        dispatchStage7(kCmdBattResume);
        return 1;
    }
    return parseStage7Cmd(arg);
}

// Stage 7D.4: Optional Release/Auto boot-arg (`opd-stage7=1|2` or `opd-release=1`).
// Strictly OFF when boot-arg is absent (preserves Hot-Toggle Default OFF bring-up invariant!).
static uint32_t gStage7BootLevel = 0u;
// The clock that a core of this cluster runs at, counted with its own instructions.
__attribute__((noinline))
static uint32_t bootClockMhz(uint32_t dom) {
    processor_t p = cpu_to_processor(dom == 1u ? 6 : 1);
    if (p == OPD_PROCESSOR_NULL) return 0u;
    thread_bind(p);
    thread_block(THREAD_CONTINUE_NULL);
    const uint32_t mhz = measureClockHereMhz(10u);
    thread_bind(OPD_PROCESSOR_NULL);
    thread_block(THREAD_CONTINUE_NULL);
    return mhz;
}

// Clock scaling and the thermal limits run in one thread, so neither can start without the other.
__attribute__((noinline))
static void govStartEarly(uint32_t afterMs) {
    const uint32_t before[kScmiMaxDomains] = { bootClockMhz(0u), bootClockMhz(1u) };
    bool ok = __atomic_load_n(&gGov.running, __ATOMIC_ACQUIRE) != 0u;
    if (!ok) {
        // With a reply missing, nothing starts here and the start with the rest asks the firmware for everything again.
        (void)scmiProbeReadOnly();
        ok = !scmiForgetIncomplete();
    }
    if (ok) {
        __atomic_store_n(&gGov.thermGovOn, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gGov.freqGovOn, 1u, __ATOMIC_RELEASE);
        ok = ensureGovThreadStarted();
        if (!ok) {
            __atomic_store_n(&gGov.freqGovOn, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gGov.thermGovOn, 0u, __ATOMIC_RELEASE);
        }
    }
    sm8845_usbcon_printf("\r\n[s7] early gov %s at %u ms, clocks before %u/%u MHz\r\n", ok ? "on" : "FAILED", afterMs, before[0],
                         before[1]);
}

static void stage7AutoEnableThread(void *, wait_result_t) {
    uint32_t early = kGovEarlyDefault;
    (void)PE_parse_boot_argn("opd-gov-early", &early, sizeof(early));
    early = govEarlyMs(early);
    if (early != 0u) {
        IOSleep(early);
        govStartEarly(early);
    }
    // The rest waits so boot, desktop login, Wi-Fi/BT, and USB-C serial settle cleanly first
    IOSleep(kGovStartMs - early);
    const uint32_t lvl = __atomic_load_n(&gStage7BootLevel, __ATOMIC_ACQUIRE);
    sm8845_usbcon_printf("\r\n[s7] opd-stage7=%u auto-activating verified Stage 7 policy...\r\n", lvl);
    __atomic_store_n(&gGov.thermGovOn, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGov.freqGovOn, 1u, __ATOMIC_RELEASE);
    (void)ensureGovThreadStarted();
    opd2515_gpu_set_dcvs(1);
    if (lvl >= 2u) {
        opd2515_gpu_set_ifpc(1);
        (void)opd2515_psci_idle_set_mode(1u); // C4 core retention
        // Wave 1 T1.2 + Wave 2 T2.1: enable CPU-only decoupled DDR auto + ACV BIT(2) perfmode
        if (ddrEnsureProbed()) {
            __atomic_store_n(&gDdr.acvAutoMask, DdrCpuAutoConfig{}.acvPerfMask, __ATOMIC_RELEASE);
            if (ddrAutoAtStart(__atomic_load_n(&gDdr.autoChoice, __ATOMIC_SEQ_CST))) {
                __atomic_store_n(&gDdr.pendingOffDownshift, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gDdr.autoOn, 1u, __ATOMIC_SEQ_CST);
                // Turned off between the look and the store: the choice is stored before autoOn, so it shows here.
                if (!ddrAutoAtStart(__atomic_load_n(&gDdr.autoChoice, __ATOMIC_SEQ_CST))) (void)opd2515_ddr_set_auto(0u);
            }
        }
    }
    thread_terminate(current_thread());
}

extern "C" void opd2515_thermal_power_init(void) {
    static bool sInit = false;
    if (sInit) return;
    sInit = true;
    gScmi.lock = IOLockAlloc();
    gWall.call = thread_call_allocate(wallRun, nullptr);
    gDdr.voteLock = IOLockAlloc();
    gGov.turboOn = 1u; // Ready when user hot-toggles `freq gov on` (governor itself defaults OFF at boot!)
    gGov.ntcShellOn = 1u; // Wave 3B T3.1: prefer physical board/OLED NTCs by default (never clobbered by govInitDomains)
    gGov.bgCapOn = 1u;    // Wave 4B T4.3: cap Perf (d0) during pure BG QoS work (hot-toggle `freq bgcap off|on`)
    gGov.bgCapKhz = BgCapConfig{}.capKhz;
    gGov.bgCapIncludeUt = 0u;
    gGov.bgCapSt.init();
    gGov.shellGear = -1;
    gGov.peakDieDeciC = kTsensInvalidDeciC;
    gGov.lastShellDeciC = kTsensInvalidDeciC;
    gGov.lastIopmWarn = -1;
    gTsens.cachedGpuDeciC = kTsensInvalidDeciC;
    gTsens.cachedOverallDeciC = kTsensInvalidDeciC;
    sm8845_usbcon_register_cmd(parseStage7Cmd);
    {
        thread_t th = nullptr;
        if (kernel_thread_start(sysAnnouncedListen, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
    }

    uint32_t s7 = 0u, rel = 0u;
    (void)PE_parse_boot_argn("opd-stage7", &s7, sizeof(s7));
    (void)PE_parse_boot_argn("opd-release", &rel, sizeof(rel));
    if (rel != 0u && s7 == 0u) s7 = 2u;
    if (s7 != 0u) {
        __atomic_store_n(&gStage7BootLevel, s7, __ATOMIC_RELEASE);
        thread_t th = nullptr;
        if (kernel_thread_start(stage7AutoEnableThread, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
    }
}
