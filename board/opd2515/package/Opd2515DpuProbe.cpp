// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P) Stage 5C:
//   1. Strictly Read-Only DPU 13.0 / DSI0 / Display-SMMU Survey (`dpu probe|pipes|intf|dsi|smmu`)
//   2. DPU 13.0 120 Hz Zero-Copy Direct Scanout (`dpu-scanout=2`, CB3 + VIG0/VIG1 + CTL0_FLUSH)
//      with UFS CB0 census, 100 ms fault/frame verification, auto-rollback on fault, and clean reset undo
//   3. On-demand BOE XN254 DSI0 DCS `0x0a` read (`dpu dcs_read`) & DCS `0x51` OLED brightness (`dpu bl <N>`)
//
// Hardware truth verified live in Boot #44 (`dpu probe`):
//   - MDSS / DPU 13.0: 0x09800000 (0x1c9000), HW_REV=0xd0010000
//   - CTL0: +0x20000 (ACT_INTF=0x2, FLUSH=+0x20018, mask=0x20003 = VIG0|VIG1|CTL)
//   - VIG0 REC0: +0x2d000, VIG1 REC0: +0x36000 (addr=0xfc800000, stride=6720, 840x2520 each)
//   - INTF1 (DSI0): +0x18f000 (FRAME_COUNT=+0x18f0ac, 120 Hz command-mode auto-refresh)
//   - DSI0: 0x09ac0000 (0x1000), v2.10 (0x200a0000), CTRL=0x1f5, CMD_DMA_CTRL(+0x3c)=0x14000000
//   - apps-smmu: 0x15000000 (0x0d0000), SMR[3]=0x80020800 -> S2CR[3]=0x3 -> CB3 (CBAR=0x1f000, VA64=1, SCTLR=0xe0)
//   - cont_splash_region: 0xfc800000..0xff300000 (43 MiB); last page 0xff2ff000 used for DSI DMA packets.
//
// Gunyah EL2 ISV=1 guarantee: ALL MMIO accesses go through noinline non-writeback ldr/str asm.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "Opd2515PowerProto.h"
#include "Opd2515DisplayProto.h"
#include "Opd2515DpuFault.h"
#include "Opd2515DispGate.h"
#include "Opd2515DispColdProto.h"
#include "Opd2515PanelMask.h"
#include "Opd2515RefreshPolicy.h"
#include "Opd2515IdleDisplay.h"
#include "Opd2515Backlight.h"
#include "Opd2515Dp.h"
#include "Opd2515DpProto.h"

extern "C" void opd2515_backlight_publish(uint32_t level);
extern "C" int opd2515_buttons_is_screen_off(void);
extern "C" uint32_t opd2515_quiet_delay_ms(uint32_t mult);
extern "C" int opd2515_buttons_is_sleep_paced(void);
extern "C" int opd2515_dispcold_save(void);      // Opd2515DispCold.cpp
extern "C" int opd2515_dispcold_restore(void);
extern "C" void opd2515_dispcold_no_picture(void);
extern "C" int opd2515_dispcold_test(uint32_t cycles, uint32_t holdMs);
extern "C" void opd2515_dispcold_format(char *buf, uint32_t cap);

extern "C" {
boolean_t ml_set_interrupts_enabled(boolean_t enable);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *out_rb, uint64_t *out_router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);

volatile uint32_t native_ufs_dpu_state = 0;
bool     opd2515_dpu_direct_start(void);
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);
bool     opd2515_dpu_flip(uint32_t iova, uint32_t stride);
bool     opd2515_dpu_flushed(void);
bool     opd2515_dpu_direct_ok(void);
void     opd2515_dpu_direct_undo(void);
bool     opd2515_dpu_fault_keep_get(void);
void     opd2515_dpu_fault_keep_set(bool on);
bool     opd2515_dpu_fault_inject(uint32_t flips, bool external);
void     opd2515_dpu_fault_format(char *buf, uint32_t cap);
bool     opd2515_dpu_panel_mask_get(void);
int      opd2515_dpu_panel_mask_set(bool on);
void     opd2515_dpu_panel_mask_format(char *buf, uint32_t cap);
bool     opd2515_dpu_set_fps(uint32_t hz);
void     opd2515_dpu_variable_attach(bool allowed, void (*publish)(void *), void *display);
void     opd2515_dpu_promotion_report(bool on);
bool     opd2515_dpu_promotion_reported(void);
bool     opd2515_dpu_get_variable(void);
uint32_t opd2515_dpu_get_fps(void);
uint32_t opd2515_dpu_get_panel_fps(void);
uint32_t opd2515_dpu_fps_epoch(void);
void     opd2515_dpu_refresh_activity(void);
void     opd2515_dpu_refresh_note_frame(uint64_t nowAbs);
uint32_t opd2515_dpu_auto_refresh_get(void);
bool     opd2515_dpu_auto_refresh_set(uint32_t mode);
uint32_t opd2515_dpu_auto_refresh_get_idle_ms(void);
bool     opd2515_dpu_auto_refresh_set_idle_ms(uint32_t ms);
void     opd2515_dpu_auto_refresh_format(char *buf, uint32_t cap);
bool     opd2515_dpu_fps_check_run(void);
uint32_t opd2515_dpu_fps_check_get(void);
void     opd2515_dpu_fps_check_format(char *buf, uint32_t cap);
extern volatile uint64_t opd2515_ui_touch_abs;
extern volatile uint64_t opd2515_ui_hid_abs;
extern volatile uint32_t opd2515_ui_vrr_en;
int      opd2515_dpu_vblank_register(void (*cb)(void *), void *ctx);
void     opd2515_dpu_vblank_arm(bool enable);
bool     opd2515_dpu_vblank_teardown(void);
uint64_t opd2515_dpu_vblank_last_abs(void);
void     opd2515_dpu_probe_init(void);
void     dpoPrintStatus(void);
int      opd2515_dpu_power_save(void);
int      opd2515_dpu_power_back(void);
bool     opd2515_dpu_is_cold(void);
uint32_t opd2515_dpu_frames(uint32_t ms);
uint32_t opd2515_dpu_cold_fault(void);
uint32_t opd2515_dpu_wake_miss(void);
}

static int powerBackLocked(void);   // both further down
static bool externalIdle(void);

namespace {

constexpr uint64_t kMdssPhys     = 0x09800000ULL;
constexpr uint64_t kMdssSize     = 0x001c9000ULL;
constexpr uint64_t kDsi0Phys     = 0x09ac0000ULL;
constexpr uint64_t kDsi0Size     = 0x00001000ULL;
constexpr uint64_t kAppsSmmuPhys = 0x15000000ULL;
constexpr uint64_t kAppsSmmuSize = 0x000d0000ULL;

constexpr uint64_t kSplashPhys   = 0xfc800000ULL;
constexpr uint64_t kSplashSize   = 0x02b00000ULL; // 43 MiB
constexpr uint64_t kDsiPktPhys   = kSplashPhys + kSplashSize - 0x1000ULL; // 0xff2ff000

constexpr uint32_t kPanelWidth   = 1680u;
constexpr uint32_t kPanelHeight  = 2520u;
constexpr uint32_t kPanelStride  = 6720u;
constexpr uint32_t kCtl0FlushOff = 0x20018u;
constexpr uint32_t kFlushMask    = (1u << 0) | (1u << 1); // VIG0 | VIG1
constexpr uint32_t kVigRec0[2]   = { 0x2d000u, 0x36000u };
constexpr uint32_t kRecSize      = 0x14u;
constexpr uint32_t kRecXy        = 0x18u;
constexpr uint32_t kRecAddr      = 0x4cu;
constexpr uint32_t kRecStride    = 0x5cu;
constexpr uint32_t kIntf1Frame   = 0x18f0acu;

constexpr uint32_t kDisplaySid   = 0x800u;
constexpr uint32_t kFsrFault     = opd2515_dpufault::kFsrFaults;
constexpr uint32_t kSctlrOn      = opd2515_dpufault::kSctlrOn;
constexpr uint32_t kTcr32Bit     = (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u;     // EPD1, IS WB, 4KB, T0SZ=32
constexpr uint32_t kTcrLpae      = (1u << 31) | (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8);
constexpr uint32_t kTcr2_40Bit   = 2u | (7u << 15);
constexpr uint32_t kMair0        = 0x44u | (0xffu << 8) | (0x04u << 16) | (0xf4u << 24);
constexpr uint32_t kDispAsid     = 0x2du;

constexpr uint32_t kSlotBase       = 0x80000000u;
constexpr uint32_t kSlotBytes      = 32u << 20; // 32 MiB per slot
constexpr uint32_t kSlots          = 4u;
constexpr uint32_t kSlotL3Count    = kSlots * (kSlotBytes >> 21); // 64 L3 tables (0x80000000..0x87ffffff)
constexpr uint32_t kDpoDirBase     = kSlotBase + kSlots * kSlotBytes; // 0x88000000 (4 x 32 MiB dpout direct slots)
constexpr uint32_t kDpoDirSlots    = 4u;
constexpr uint32_t kDpoDirL3Count  = kDpoDirSlots * (kSlotBytes >> 21); // 64 L3 tables (0x88000000..0x8fffffff)
constexpr uint32_t kDpoIova        = kDpoDirBase + kDpoDirSlots * kSlotBytes; // 0x90000000 (2 x 32 MiB static/boot/colorbar halves)
constexpr uint32_t kDpoHalfBytes   = 32u << 20;
constexpr uint32_t kDpoL3Count     = (2u * kDpoHalfBytes) >> 21; // 32 L3 tables (0x90000000..0x93ffffff)
constexpr uint32_t kDpoPagesMax    = kDpoHalfBytes / 4096u;      // 8192 x 4 KiB pages per slot/half
constexpr uint32_t kDpoMaxWidth    = 2560u;                      // SM8845P single LM width (live.dts 0xa00)
constexpr uint32_t kSplashL3Count  = 22u; // 0xfc800000..0xff3fffff = 22 x 2 MiB
constexpr uint32_t kTotalTables    = 3u + kSlotL3Count + kDpoDirL3Count + kDpoL3Count + kSplashL3Count; // 185 x 4 KiB pages

// DPU 13.0 DP-out block offsets (verified against capture/live.dts)
constexpr uint32_t kDpoTopStatus = 0x001014u;
constexpr uint32_t kDpoTopClear  = 0x001018u;
constexpr uint32_t kDpoUnderBit  = 1u << 24;
constexpr uint32_t kDpoCtl1Off   = 0x021000u;
constexpr uint32_t kDpoVig0Off   = 0x02c000u;
constexpr uint32_t kDpoDma0Off   = 0x098000u; // REC0 at +0x1000 = 0x099000
constexpr uint32_t kDpoLm4Off    = 0x124000u;
constexpr uint32_t kDpoIntf0Off  = 0x18e000u;
constexpr uint32_t kDpoPipeIdx   = 0u;        // DMA_0 -> flush bit 11
constexpr uint32_t kDpoLmIdx     = 4u;        // LM_4  -> flush bit 10, PP_4
constexpr uint32_t kDpoFlushMask = (1u << 11) | (1u << 10) | (1u << 17) | (1u << 31);
constexpr uint32_t kDpoJournalCap = 96u;

// DSI 6G v2.10 register offsets
constexpr uint32_t kDsiCtrl      = 0x004u;
constexpr uint32_t kDsiStatus0   = 0x008u;
constexpr uint32_t kDsiFifo      = 0x00cu;
constexpr uint32_t kDsiCmdDmaCtl = 0x03cu;
constexpr uint32_t kDsiDmaBase   = 0x048u;
constexpr uint32_t kDsiDmaLen    = 0x04cu;
constexpr uint32_t kDsiDmaFifo   = 0x050u;
constexpr uint32_t kDsiDmaFifoFetch = 0x00110000u; // no FIFO watermarks: msm_drm.ko sets both bits before each fetch from memory
constexpr uint32_t kDsiAckErr    = 0x068u;
constexpr uint32_t kDsiRdbk0     = 0x06cu;
constexpr uint32_t kDsiTrigCtl   = 0x084u;
constexpr uint32_t kDsiTrigDma   = 0x090u;
constexpr uint32_t kDsiIntrCtl   = 0x110u;
constexpr uint32_t kDsiRdbkCtl   = 0x1d4u;
constexpr uint32_t kDsiIrqDmaDone = 1u << 0;
constexpr uint32_t kDsiIrqMdpDone = 1u << 8; // a frame transfer finished; stays set until 1 is written
constexpr uint32_t kDsiIrqStatus  = 0x01110101u;

constexpr uint32_t kMaskPipes   = 1u << 0;
constexpr uint32_t kMaskIntf    = 1u << 1;
constexpr uint32_t kMaskDsi     = 1u << 2;
constexpr uint32_t kMaskSmmu    = 1u << 3;
constexpr uint32_t kMaskAll     = kMaskPipes | kMaskIntf | kMaskDsi | kMaskSmmu;
constexpr uint32_t kMaskDcsRead = 1u << 4;
constexpr uint32_t kMaskBlSet   = 1u << 5;
constexpr uint32_t kMaskFpsSet  = 1u << 6;
constexpr uint32_t kMaskUlpsTest = 1u << 7;
constexpr uint32_t kMaskHbmSet  = 1u << 8;
constexpr uint32_t kMaskBlPublish = 1u << 9;

static inline uint64_t pteLeafRo(uint64_t pa) {
    // 4 KiB page leaf: valid|page, AF=1, OSH=2, AP=RO(3), AttrIndx=0(NC), nG=1, UXN|PXN
    return (pa & 0xfffffffff000ULL) | 3ULL | (1ULL << 10) | (2ULL << 8) | (3ULL << 6) | (1ULL << 11) | (3ULL << 53);
}

// Gunyah EL2 requires ISV=1 (no pre/post-index writeback) on any trapped MMIO access.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0;
    volatile uint8_t *addr = base + off;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    volatile uint8_t *addr = base + off;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(addr) : "memory");
}

void cleanDcacheRange(void *va, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~uintptr_t(63);
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + len;
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" : : : "memory");
}

IOMemoryMap *mapMmio(uint64_t phys, uint64_t size, volatile uint8_t **outVa) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return nullptr;
    IOMemoryMap *map = mem->map(kIOMapInhibitCache);
    mem->release();
    if (!map) return nullptr;
    *outVa = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    return map;
}

// Persistent DPU 13.0 direct-scanout state
struct DirectState {
    IOMemoryMap *mdssMap = nullptr;
    IOMemoryMap *smmuMap = nullptr;
    IOBufferMemoryDescriptor *ptBuf = nullptr;
    volatile uint8_t *mdss = nullptr;
    volatile uint8_t *smmu = nullptr;
    uint8_t *tablesVa = nullptr;
    uint64_t tablesPa = 0;
    uint32_t bank = 0;
    uint32_t pgSz = 0x1000u;
    uint32_t cbBaseOff = 0x80000u;
    uint32_t cbOff = 0;
    uint32_t cb0Off = 0;
    bool     va64 = false;
    bool     live = false;
    bool     tried = false;
    uint32_t found[7] = {}; // TCR2, TTBR0_L, TTBR0_H, TCR, MAIR0, MAIR1, SCTLR
    uint32_t ufsBefore[4] = {};
    uint32_t flipCount = 0;
    uint32_t faultCount = 0;
    uint32_t lastIova = 0;
    uint32_t lastStride = 0;
};
static DirectState gDir;
static opd2515_dispgate::Gate gMdss = {};     // shut while the display's power domains are off
static opd2515_dispgate::Picture gPicture = {};
struct MdssUse : opd2515_dispgate::Use {
    MdssUse() : Use(gMdss) {}
};

// Black corners and camera ring in the display controller. Changed under gDsiLock, except by the end of direct scan-out.
struct MaskIo {
    uint32_t rd(uint32_t off) { return mmioRd32(gDir.mdss, off); }
    void wr(uint32_t off, uint32_t v) { mmioWr32(gDir.mdss, off, v); }
    void sleepMs(uint32_t ms) { IOSleep(ms); }
    uint32_t us() {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return static_cast<uint32_t>(ns / 1000u);
    }
};
static opd2515_mask::Mask<MaskIo> gMask = {};

static inline uint64_t *ptPage(uint32_t idx) {
    return reinterpret_cast<uint64_t *>(gDir.tablesVa + static_cast<size_t>(idx) * 4096u);
}

// Without power the display's translation unit cannot answer, and holds nothing: powerBackLocked() clears it before anything is fetched.
void cbTlbAll(bool always = false) {
    const MdssUse use;
    if (!use.ok && !always) return;
    mmioWr32(gDir.smmu, gDir.cbOff + 0x618u, 0u); // TLBIALL
    mmioWr32(gDir.smmu, gDir.cbOff + 0x7f0u, 0u); // TLBSYNC
    for (uint32_t i = 0; i < 1000u; ++i) {
        if ((mmioRd32(gDir.smmu, gDir.cbOff + 0x7f4u) & 1u) == 0u) break;
        IODelay(10);
    }
}

void showPicture(uint32_t iova, uint32_t stride) {
    for (uint32_t p = 0; p < 2u; ++p) {
        mmioWr32(gDir.mdss, kVigRec0[p] + kRecAddr, iova);
        mmioWr32(gDir.mdss, kVigRec0[p] + kRecStride, stride);
    }
    mmioWr32(gDir.mdss, kCtl0FlushOff, kFlushMask);
}

// True once the pipes have left the picture they showed. The panel mask's flush is not waited for: its units fetch nothing through the SMMU.
bool pipesToPanel(bool waitFlush) {
    showPicture(static_cast<uint32_t>(kSplashPhys), kPanelStride);
    if (waitFlush) {
        for (uint32_t i = 0; i < 60u; ++i) {
            if ((mmioRd32(gDir.mdss, kCtl0FlushOff) & kFlushMask) == 0u) return true;
            IODelay(500);
        }
    }
    return false;
}

void restoreBank() {
    mmioWr32(gDir.smmu, gDir.cbOff + 0x00u, gDir.found[6]); // SCTLR as found
    cbTlbAll();
    uint32_t fsr = mmioRd32(gDir.smmu, gDir.cbOff + 0x58u);
    if (fsr) mmioWr32(gDir.smmu, gDir.cbOff + 0x58u, fsr);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x20u, gDir.found[1]);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x24u, gDir.found[2]);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x30u, gDir.found[3]);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x38u, gDir.found[4]);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x3cu, gDir.found[5]);
    if (gDir.va64) {
        mmioWr32(gDir.smmu, gDir.cbOff + 0x10u, gDir.found[0]);
    }
}

// Whether the display's bank still translates (SCTLR.M).
bool bankTranslates() {
    return gDir.smmu && gDir.cbOff && (mmioRd32(gDir.smmu, gDir.cbOff + 0x00u) & 1u) != 0u;
}

static volatile uint32_t gProbeBusy = 0;
static volatile uint32_t gProbeMask = 0;
static opd2515_bl::BacklightState gBacklightState;
// The level the last wake sent, until the display counts as on (opd2515_dpu_screen_on_done); 0 otherwise.
static volatile uint32_t gBlWakeSent = 0u;
// Only a completed wake may update IODisplayParameters without another DSI write.
static volatile uint32_t gBlRestored = 0u;
// Last successful DCS brightness command for under-panel light compensation. Zero means no known SDR level.
static uint32_t gBlSentDbv;
// One retry per failed level, driven only by another matching macOS request.
// The low bits identify the worker action. A consumed ticket stays spent
// until a successful write, another target, or a panel transition.
static uint32_t gBlRetry;

void offerBlRetry(uint32_t level, uint32_t action) {
    if (!level || level > opd2515_bl::kMaxDbv || gBacklightState.read().target != level) return;
    uint32_t empty = 0u;
    (void)__atomic_compare_exchange_n(&gBlRetry, &empty, (level << 16) | action, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

uint32_t takeBlRetry(uint32_t level) {
    uint32_t ticket = __atomic_load_n(&gBlRetry, __ATOMIC_ACQUIRE);
    if ((ticket >> 16) != level || !__atomic_compare_exchange_n(&gBlRetry, &ticket, ~0u, false,
                                                                 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0u;
    return ticket & (kMaskBlSet | kMaskBlPublish);
}

static volatile uint32_t gFpsTarget = 120u;
static volatile uint32_t gFpsSelected = 120u; // the macOS display mode
static volatile uint32_t gFpsVariable = 0u;   // ProMotion in effect (opd2515_disp::variableActive): automatic refresh may lower the panel
static volatile uint32_t gPromotionReport = 0u; // kern.opd2515.promotion as accepted (opd2515_disp::acceptVariableReport)
static bool gVariableAllowed = false;           // guarded by gDsiLock: the built-in panel offers ProMotion (boot-arg dpu-vrr)
// Set by opd2515_dpu_variable_attach each time the built-in panel's vsync timer starts, always to the same NativeLegacyDisplay
// and its publish function, and never cleared. LegacyDisplayProbe.cpp keeps that display referenced in activeLegacyDisplay for
// the life of the kernel, so the pointer stays valid; publishing goes through the display's work loop.
static void (*volatile gVariablePublish)(void *) = nullptr; // publishes IOMFBDisplayRefresh of the built-in panel
static void *volatile gVariableDisplay = nullptr;
static volatile uint32_t gFpsCur    = 120u;   // what the panel runs at; lower than selected only through automatic refresh
static volatile uint32_t gFpsEpoch  = 0u;     // counts command batches: the phase of the frame pulse changes with each
static volatile uint32_t gUlpsEnable = 1u;
static volatile uint32_t gUlpsActive = 0u;
static volatile uint32_t gUlpsEnterCnt = 0u;
static volatile uint32_t gUlpsExitCnt  = 0u;
static volatile uint32_t gSavedAutoref = 0x80000001u;
static volatile uint32_t gSavedPhyClkLn = 0u;
static IOLock *gDsiLock = nullptr;
static IOLock *gCb3Lock = nullptr;
static volatile uint32_t gFaultKeep = 1u;  // kern.opd2515.dpu_fault_keep; 0: the first fault ends direct scan-out until the next restart
static volatile uint32_t gFaultTest = 0u;  // so many flips see a fault that is none
static bool gFaultTestExternal = false;    // ... of the external display
static opd2515_dpufault::State gPanelFaults = {}, gDpoFaults = {};  // written under gCb3Lock
static IOSimpleLock *gVblankSpinLock = nullptr;
// Under gDsiLock. DMA completion is controller feedback, not a panel ACK.
// Preserve the attempted entry mask even if recovery immediately exits ULPS.
static OpdPanelResult gPanelResult = {0, 0, 0, 0, 0, false, false, "none", 0};
static bool gPanelAsleep = false; // guarded by gDsiLock
static bool gWakeOwed = false;    // guarded by gDsiLock: the panel should be on, but the display had no power for its wake
static bool gRebuilt = false;     // guarded by gDsiLock: the display was built up again, and the panel has not woken since
static volatile uint32_t gWakeMiss = 0u;   // opd2515_dispcold::Miss of the panel's first wake after that
static uint32_t gColdFaults = 0u; // guarded by gDsiLock: faults of the display's bank counted when the display last came back
static volatile uint32_t gCold = 0u;   // the display is off in order, nothing of it needs its rail
static opd2515_disp::DsiCmdBatch gFpsBatch;
static opd2515_disp::DsiMergedBatch gFpsMerged;
static opd2515_disp::DpuVblankState gVblank;
static volatile uint32_t gVblankOptIn = 0u; // Hot-Toggle First: default OFF unless dpu-hw-vblank=1

uint32_t vblankRdMdss(void *, uint32_t off) {
    const MdssUse use;
    return gDir.mdss && use.ok ? mmioRd32(gDir.mdss, off) : 0u;
}
void vblankWrMdss(void *, uint32_t off, uint32_t val) {
    const MdssUse use;   // macOS arms and disarms when it likes; vblankResume sets the mask once the panel is awake
    if (gDir.mdss && use.ok) mmioWr32(gDir.mdss, off, val);
}
void vblankMaskGic(void *, bool masked) {
    (void)armcpu_spi_mask(opd2515_disp::kMdssGicIntId, masked);
}
uint64_t vblankNowAbs(void *) {
    return mach_absolute_time();
}
void vblankBarrier(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
}
// L-09: thread context uses ml_set_interrupts_enabled(FALSE) + IOSimpleLockLock (lck_spin_lock,
// never _nopreempt); hard-IRQ context uses IOSimpleLockLock directly on the same spinlock.
uintptr_t vblankLockIrqSave(void *) {
    const boolean_t prev = ml_set_interrupts_enabled(FALSE);
    if (gVblankSpinLock) IOSimpleLockLock(gVblankSpinLock);
    return static_cast<uintptr_t>(prev);
}
void vblankUnlockIrqRestore(void *, uintptr_t flags) {
    if (gVblankSpinLock) IOSimpleLockUnlock(gVblankSpinLock);
    (void)ml_set_interrupts_enabled(static_cast<boolean_t>(flags));
}
void vblankLockIsr(void *) {
    if (gVblankSpinLock) IOSimpleLockLock(gVblankSpinLock);
}
void vblankUnlockIsr(void *) {
    if (gVblankSpinLock) IOSimpleLockUnlock(gVblankSpinLock);
}
void vblankPause(void *) {
    IODelay(1);
}
void dpuVblankIsr(void *) {
    opd2515_disp::vblankHandleIrq(&gVblank);
}

__attribute__((noinline))
void initDpuHwVblankLocked() {
    if (__atomic_load_n(&gVblank.attached, __ATOMIC_ACQUIRE) != 0u || !gDir.mdss) return;
    unsigned optIn = 0u;
    (void)PE_parse_boot_argn("dpu-hw-vblank", &optIn, sizeof(optIn));
    __atomic_store_n(&gVblankOptIn, optIn ? 1u : 0u, __ATOMIC_RELEASE);
    if (optIn == 0u) return;

    if (!gVblankSpinLock) gVblankSpinLock = IOSimpleLockAlloc();
    if (!gVblankSpinLock) {
        sm8845_usbcon_printf("[dpu] vblank: spinlock alloc failed, staying on software PLL\r\n");
        return;
    }

    const opd2515_disp::DpuVblankIo io = {
        nullptr,
        vblankRdMdss, vblankWrMdss, vblankMaskGic, vblankNowAbs, vblankBarrier,
        vblankLockIrqSave, vblankUnlockIrqRestore, vblankLockIsr, vblankUnlockIsr, vblankPause
    };
    opd2515_disp::vblankInit(&gVblank, io);
    opd2515_disp::vblankWriteRdPtrMask(&gVblank, false, true);

    uint32_t rb = 0u;
    uint64_t rt = 0ULL;
    const IOReturn kr = armcpu_spi_attach(opd2515_disp::kMdssGicIntId, false, dpuVblankIsr, nullptr, &rb, &rt);
    if (kr != kIOReturnSuccess) {
        sm8845_usbcon_printf("[dpu] vblank: GIC SPI %u (INTID %u) attach failed (kr=0x%x), staying on software PLL\r\n",
                             opd2515_disp::kMdssGicSpi, opd2515_disp::kMdssGicIntId,
                             static_cast<unsigned>(kr));
        return;
    }
    (void)armcpu_spi_mask(opd2515_disp::kMdssGicIntId, true);
    __atomic_store_n(&gVblank.attached, 1u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[dpu] vblank: INTF_1 RD_PTR IRQ armed on GIC SPI %u (INTID %u, rb=0x%x rt=0x%llx)\r\n",
                         opd2515_disp::kMdssGicSpi, opd2515_disp::kMdssGicIntId,
                         rb, static_cast<unsigned long long>(rt));
}

__attribute__((noinline))
void printVblankStatus() {
    const MdssUse use;
    volatile uint8_t *mdss = use.ok ? gDir.mdss : nullptr;
    IOMemoryMap *tmpMdss = nullptr;
    if (!mdss && use.ok) tmpMdss = mapMmio(kMdssPhys, kMdssSize, &mdss);
    const uint32_t hwIntr = mdss ? mmioRd32(mdss, opd2515_disp::kMdssHwIntrStatusOff) : 0u;
    const uint32_t tearEn = mdss ? mmioRd32(mdss, opd2515_disp::kIntf1TearIntrEnOff) : 0u;
    const uint32_t tearSt = mdss ? mmioRd32(mdss, opd2515_disp::kIntf1TearIntrStatOff) : 0u;
    if (tmpMdss) tmpMdss->release();

    sm8845_usbcon_printf(
        "\r\n[dpu] vblank: optin=%u attached=%u armed=%u soft_off=%u susp=%u fault=%u storm=%u irqs=%llu last=%llu\r\n",
        __atomic_load_n(&gVblankOptIn, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.attached, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.armed, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.softDisabled, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.suspended, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.faulted, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.nonMdpStorm, __ATOMIC_ACQUIRE),
        static_cast<unsigned long long>(__atomic_load_n(&gVblank.irqCount, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(opd2515_disp::vblankLastAbs(&gVblank)));
    sm8845_usbcon_printf(
        "[dpu]   empty=%u spur=%u(s=%u) non_mdp=%u(mask=0x%x) disarmed=%u drain=%u | HW=0x%08x EN=0x%08x ST=0x%08x\r\n",
        __atomic_load_n(&gVblank.emptyIrqs, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.spuriousTotal, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.spuriousStreak, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.nonMdpIrqs, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.nonMdpSeenMask, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.disarmedIrqs, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.drainLoops, __ATOMIC_RELAXED),
        hwIntr, tearEn, tearSt);
}

void dumpMdssAndPipes(volatile uint8_t *mdss) {
    uint32_t hwVer   = mmioRd32(mdss, 0x00000u);
    uint32_t hwIntr  = mmioRd32(mdss, 0x00010u);
    uint32_t mdpVer  = mmioRd32(mdss, 0x01000u);
    uint32_t intfSel = mmioRd32(mdss, 0x01004u);
    uint32_t mdpIntr = mmioRd32(mdss, 0x01014u);
    sm8845_usbcon_printf(
        "\r\n[dpu] MDSS@0x09800000: HW_REV=0x%08x HW_INTR=0x%08x | MDP_VER=0x%08x INTF_SEL=0x%08x MDP_INTR=0x%08x\r\n",
        hwVer, hwIntr, mdpVer, intfSel, mdpIntr);

    for (uint32_t c = 0; c < 3; ++c) {
        uint32_t base = 0x20000u + c * 0x1000u;
        uint32_t top  = mmioRd32(mdss, base + 0x00u);
        uint32_t flsh = mmioRd32(mdss, base + 0x18u);
        uint32_t act  = mmioRd32(mdss, base + 0xf4u);
        uint32_t fpa  = mmioRd32(mdss, base + 0xfcu);
        if (top || flsh || act || fpa || c == 0) {
            sm8845_usbcon_printf("[dpu]   CTL%u(+0x%x): TOP=0x%08x FLUSH=0x%08x ACT_INTF=0x%08x FETCH_ACTIVE=0x%08x\r\n",
                                 c, base, top, flsh, act, fpa);
        }
    }

    static const uint32_t kAllVig[4] = { 0x2d000u, 0x36000u, 0x3f000u, 0x48000u };
    for (uint32_t i = 0; i < 4; ++i) {
        uint32_t b = kAllVig[i];
        uint32_t ssz = mmioRd32(mdss, b + 0x14u);
        uint32_t sxy = mmioRd32(mdss, b + 0x18u);
        uint32_t osz = mmioRd32(mdss, b + 0x1cu);
        uint32_t oxy = mmioRd32(mdss, b + 0x20u);
        uint32_t fmt = mmioRd32(mdss, b + 0x30u);
        uint32_t adr = mmioRd32(mdss, b + 0x4cu);
        uint32_t str = mmioRd32(mdss, b + 0x5cu);
        uint32_t cur = mmioRd32(mdss, b + 0x64u);
        sm8845_usbcon_printf(
            "[dpu]   VIG%u(+0x%x): addr=0x%08x cur=0x%08x stride=%u fmt=0x%08x src=%ux%u@(%u,%u) out=%ux%u@(%u,%u)\r\n",
            i, b, adr, cur, str & 0xffffu, fmt,
            ssz & 0xffffu, ssz >> 16, sxy & 0xffffu, sxy >> 16,
            osz & 0xffffu, osz >> 16, oxy & 0xffffu, oxy >> 16);
    }
    // True SSPP_SRC_FORMAT / UNPACK_PATTERN live at VIG base (0x2c000 / 0x35000), not REC0 (+0x1000)
    for (uint32_t p = 0; p < 2u; ++p) {
        uint32_t sb = opd2515_disp::kVigSsppBase[p];
        uint32_t sfmt = mmioRd32(mdss, sb + opd2515_disp::kSsppSrcFormatOff);
        uint32_t upat = mmioRd32(mdss, sb + opd2515_disp::kSsppUnpackPatOff);
        uint32_t opmd = mmioRd32(mdss, sb + 0x38u);
        sm8845_usbcon_printf("[dpu]   VIG%u_SSPP(+0x%x): SRC_FORMAT=0x%08x UNPACK_PAT=0x%08x OP_MODE=0x%08x\r\n",
                             p, sb, sfmt, upat, opmd);
    }
}

void dumpIntf(volatile uint8_t *mdss) {
    static const uint32_t kIntfOff[3] = { 0x18e000u, 0x18f000u, 0x190000u };
    uint32_t f0[3] = {}, r0[3] = {}, l0[3] = {};
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t b = kIntfOff[i];
        f0[i] = mmioRd32(mdss, b + 0x0acu);
        l0[i] = mmioRd32(mdss, b + 0x0b0u);
        r0[i] = mmioRd32(mdss, b + 0x298u);
    }
    IOSleep(100);
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t b    = kIntfOff[i];
        uint32_t en   = mmioRd32(mdss, b + 0x000u);
        uint32_t cen  = mmioRd32(mdss, b + 0x0a8u);
        uint32_t f1   = mmioRd32(mdss, b + 0x0acu);
        uint32_t l1   = mmioRd32(mdss, b + 0x0b0u);
        uint32_t ten  = mmioRd32(mdss, b + 0x284u);
        uint32_t tcfg = mmioRd32(mdss, b + 0x288u);
        uint32_t tini = mmioRd32(mdss, b + 0x294u);
        uint32_t r1   = mmioRd32(mdss, b + 0x298u);
        uint32_t aref = mmioRd32(mdss, b + 0x2b4u);
        if (en || cen || f1 || ten || aref || i == 1) {
            sm8845_usbcon_printf(
                "[dpu]   INTF%u(+0x%x): EN=%u CNT_EN=0x%x FR=%u->%u(+%u/100ms) LN=%u->%u | TEAR en=0x%x cfg=0x%x init=%u rdptr=%u->%u autoref=0x%x\r\n",
                i, b, en, cen, f0[i], f1, f1 - f0[i], l0[i], l1,
                ten, tcfg, tini, r0[i] & 0xffffu, r1 & 0xffffu, aref);
        }
    }
}

void dumpDsi0() {
    volatile uint8_t *dsi = nullptr;
    IOMemoryMap *map = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    if (!map) {
        sm8845_usbcon_printf("[dpu] DSI0 map failed\r\n");
        return;
    }
    uint32_t laneSt  = mmioRd32(dsi, opd2515_disp::kDsiLaneStatusOff);
    uint32_t laneCtl = mmioRd32(dsi, opd2515_disp::kDsiLaneCtrlOff);
    uint32_t clkCtl  = mmioRd32(dsi, opd2515_disp::kDsiClkCtrlOff);
    uint32_t clkSt   = mmioRd32(dsi, opd2515_disp::kDsiClkStatusOff);
    sm8845_usbcon_printf(
        "[dpu] DSI0@0x09ac0000: REV=0x%08x CTRL=0x%08x STAT=0x%08x FIFO=0x%08x\r\n"
        "[dpu]   CMD_DMA_CTRL=0x%08x DMA_BASE=0x%08x DMA_LEN=0x%08x ACK_ERR=0x%08x\r\n"
        "[dpu]   TRIG_CTRL=0x%08x INTR_CTRL=0x%08x RDBK_CTRL=0x%08x\r\n"
        "[dpu]   LANE_STATUS=0x%08x (ulps=0x%02x) LANE_CTRL=0x%08x CLK_CTRL=0x%08x CLK_STATUS=0x%08x\r\n",
        mmioRd32(dsi, 0x000u), mmioRd32(dsi, kDsiCtrl), mmioRd32(dsi, kDsiStatus0), mmioRd32(dsi, kDsiFifo),
        mmioRd32(dsi, kDsiCmdDmaCtl), mmioRd32(dsi, kDsiDmaBase), mmioRd32(dsi, kDsiDmaLen), mmioRd32(dsi, kDsiAckErr),
        mmioRd32(dsi, kDsiTrigCtl), mmioRd32(dsi, kDsiIntrCtl), mmioRd32(dsi, kDsiRdbkCtl),
        laneSt, opd2515_disp::dsiLanesInUlps(laneSt), laneCtl, clkCtl, clkSt);
    map->release();

    volatile uint8_t *phy = nullptr;
    IOMemoryMap *phyMap = mapMmio(opd2515_disp::kDsiPhy0Phys, opd2515_disp::kDsiPhy0Size, &phy);
    if (phyMap) {
        uint32_t ulpsSt = mmioRd32(phy, opd2515_disp::kDsiPhyUlpsStatOff);
        uint32_t idleSt = mmioRd32(phy, opd2515_disp::kDsiPhyIdleStatOff);
        sm8845_usbcon_printf(
            "[dpu] DSI_PHY0@0x09ac1000: REV=0x%08x REQ_A4=0x%08x EXIT_A8=0x%08x CLR_AC=0x%08x ULPS_148=0x%08x(in=0x%02x) IDLE_14C=0x%08x CLK_414=0x%08x\r\n",
            mmioRd32(phy, 0x000u), mmioRd32(phy, 0x0a4u), mmioRd32(phy, 0x0a8u), mmioRd32(phy, 0x0acu),
            ulpsSt, opd2515_disp::dsiPhyLanesInUlps(ulpsSt), idleSt, mmioRd32(phy, opd2515_disp::kDsiPhyClkLnCfgOff));
        phyMap->release();
    }
}

void dumpDisplaySmmu() {
    volatile uint8_t *smmu = nullptr;
    IOMemoryMap *map = mapMmio(kAppsSmmuPhys, kAppsSmmuSize, &smmu);
    if (!map) {
        sm8845_usbcon_printf("[dpu] apps-smmu map failed\r\n");
        return;
    }
    uint32_t idr0 = mmioRd32(smmu, 0x020u);
    uint32_t idr1 = mmioRd32(smmu, 0x024u);
    uint32_t nSmrg = idr0 & 0xffu;
    uint32_t nCb   = idr1 & 0xffu;
    uint32_t pgSz  = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
    uint32_t numPg = 1u << (((idr1 >> 28) & 7u) + 1u);
    uint32_t cbBaseOff = numPg * pgSz;
    sm8845_usbcon_printf("[dpu] apps-smmu@0x15000000: smrg=%u cb=%u pgSz=0x%x cbBase=+0x%x\r\n",
                         nSmrg, nCb, pgSz, cbBaseOff);

    for (uint32_t i = 0; i < nSmrg && i < 128u; ++i) {
        uint32_t smr  = mmioRd32(smmu, 0x800u + i * 4u);
        if (!(smr & (1u << 31))) continue;
        uint32_t s2cr = mmioRd32(smmu, 0xc00u + i * 4u);
        uint32_t sid  = smr & 0x7fffu;
        uint32_t mask = (smr >> 16) & 0x7fffu;
        bool isDisp = ((sid & ~mask) == (kDisplaySid & ~mask)) || ((sid & 0x0f00u) == 0x0800u);
        if (i == 0 || isDisp) {
            uint32_t type = (s2cr >> 16) & 3u;
            uint32_t cb   = s2cr & 0xffu;
            sm8845_usbcon_printf("[dpu]   SMR[%u]=0x%08x (sid=0x%04x mask=0x%04x) -> S2CR=0x%08x (type=%u cb=%u)%s\r\n",
                                 i, smr, sid, mask, s2cr, type, cb, isDisp ? " [DISP]" : " [UFS]");
            if (isDisp && type == 0 && cb < nCb) {
                uint32_t gr1  = pgSz;
                uint32_t cbar = mmioRd32(smmu, gr1 + 0x000u + cb * 4u);
                uint32_t cba2 = mmioRd32(smmu, gr1 + 0x800u + cb * 4u);
                uint32_t cbo  = cbBaseOff + cb * pgSz;
                if (cbo + 0x60u <= kAppsSmmuSize) {
                    sm8845_usbcon_printf(
                        "[dpu]     CB%u: CBAR=0x%08x CBA2R=0x%08x SCTLR=0x%08x TCR=0x%08x TCR2=0x%08x TTBR0=0x%08x_%08x MAIR0=0x%08x FSR=0x%08x\r\n",
                        cb, cbar, cba2,
                        mmioRd32(smmu, cbo + 0x00u), mmioRd32(smmu, cbo + 0x30u), mmioRd32(smmu, cbo + 0x10u),
                        mmioRd32(smmu, cbo + 0x24u), mmioRd32(smmu, cbo + 0x20u),
                        mmioRd32(smmu, cbo + 0x38u), mmioRd32(smmu, cbo + 0x58u));
                }
            }
        }
    }
    map->release();
}

uint64_t absToNs(uint64_t abs) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(abs, &ns);
    return ns;
}
uint64_t nowNs() { return absToNs(mach_absolute_time()); }

struct DsiStreamIo {
    volatile uint8_t *dsi;
    boolean_t irq = FALSE;
    uint64_t firedAbs = 0;
    uint64_t nowUs() { return nowNs() / 1000ULL; }
    bool busy() { return (mmioRd32(dsi, kDsiStatus0) & (1u << 2)) != 0u; } // CMD_MODE_MDP_BUSY
    void pause(uint32_t us) { IODelay(us); }
    void lock() { irq = ml_set_interrupts_enabled(FALSE); }
    void unlock() { (void)ml_set_interrupts_enabled(irq); }
    void fire() {
        const uint32_t intr = mmioRd32(dsi, kDsiIntrCtl);
        mmioWr32(dsi, kDsiIntrCtl, (intr & ~kDsiIrqStatus) | kDsiIrqDmaDone | kDsiIrqMdpDone);
        firedAbs = mach_absolute_time();
        mmioWr32(dsi, kDsiTrigDma, 1u);
    }
};

// How a transfer relates to the frames, for the refresh rate commands.
struct FrameShot {
    bool wait = false; // trigger at the end of a frame transfer
    bool must = false; // trigger nothing when no end is seen
    bool fired = false;
    opd2515_refresh::Gap gap = opd2515_refresh::Gap::Edge;
    uint32_t waitUs = 0;
    uint64_t firedUs = 0, doneUs = 0; // the first trigger, the last completion
    opd2515_refresh::FrameWatch watch;
};

// On-demand DSI0 6G v2.10 DMA packet helper (uses identity-mapped 0xff2ff000 page at end of splash_region).
bool dsi0SendDma(volatile uint8_t *dsi, volatile uint8_t *pktVa, const uint32_t *words, uint32_t nWords, uint32_t byteLen, const char *label, bool quiet = false, FrameShot *shot = nullptr) {
    uint32_t ctrl = mmioRd32(dsi, kDsiCtrl);
    if ((ctrl & 0x05u) != 0x05u) {
        sm8845_usbcon_printf("[dpu] dsi %s: refused (CTRL=0x%08x not CMD enabled)\r\n", label, ctrl);
        return false;
    }
    // Wait briefly if CMD DMA engine is busy
    for (uint32_t i = 0; i < 200u; ++i) {
        if ((mmioRd32(dsi, kDsiStatus0) & (1u << 3)) == 0u) break;
        IODelay(50);
    }
    if (mmioRd32(dsi, kDsiStatus0) & (1u << 3)) {
        sm8845_usbcon_printf("[dpu] dsi %s: CMD_DMA_BUSY timeout (STAT=0x%08x)\r\n", label, mmioRd32(dsi, kDsiStatus0));
        return false;
    }

    uint32_t savedDmaCtl  = mmioRd32(dsi, kDsiCmdDmaCtl);
    uint32_t savedTrigCtl = mmioRd32(dsi, kDsiTrigCtl);
    const bool merged = nWords > opd2515_disp::kDsiMaxPktWords;
    const uint32_t savedFifo = merged ? mmioRd32(dsi, kDsiDmaFifo) : 0u;

    for (uint32_t i = 0; i < nWords; ++i) {
        mmioWr32(pktVa, i * 4u, words[i]);
    }
    mmioWr32(pktVa, nWords * 4u, 0xffffffffu);
    cleanDcacheRange(const_cast<uint8_t *>(pktVa), (nWords + 1u) * 4u);

    // Preserve existing DMA_CTRL bits, ensure FROM_FB(28) | LOW_POWER(26)
    mmioWr32(dsi, kDsiCmdDmaCtl, (savedDmaCtl & ~0x00000000u) | (1u << 28) | (1u << 26));
    // Clear stale CMD_DMA_DONE status bit only
    uint32_t intr0 = mmioRd32(dsi, kDsiIntrCtl);
    mmioWr32(dsi, kDsiIntrCtl, (intr0 & ~kDsiIrqStatus) | kDsiIrqDmaDone);
    mmioWr32(dsi, kDsiDmaBase, static_cast<uint32_t>(kDsiPktPhys));
    mmioWr32(dsi, kDsiDmaLen, byteLen);
    if (merged) mmioWr32(dsi, kDsiDmaFifo, savedFifo | kDsiDmaFifoFetch);

    DsiStreamIo io{dsi};
    const auto restore = [&] {
        mmioWr32(dsi, kDsiCmdDmaCtl, savedDmaCtl);
        mmioWr32(dsi, kDsiTrigCtl, savedTrigCtl);
        if (merged) mmioWr32(dsi, kDsiDmaFifo, savedFifo);
    };
    const bool atGap = shot && shot->wait;
    if (atGap) {
        shot->gap = opd2515_refresh::fireAtGap(io, opd2515_refresh::kGapTimeoutUs, &shot->waitUs);
        if (shot->gap != opd2515_refresh::Gap::Edge && shot->must) {
            restore();
            return false;
        }
    } else if (shot) {
        shot->watch.sample(false, io.busy() || (mmioRd32(dsi, kDsiIntrCtl) & kDsiIrqMdpDone) != 0u);
    }
    if (atGap && shot->gap != opd2515_refresh::Gap::Edge) io.fire();
    const uint64_t t0 = atGap ? io.firedAbs : mach_absolute_time();
    if (!atGap) mmioWr32(dsi, kDsiTrigDma, 1u);
    if (shot && !shot->fired) {
        shot->fired = true;
        shot->firedUs = absToNs(t0) / 1000ULL;
    }

    bool ok = false;
    uint64_t ns = 0;
    for (;;) {
        const bool busy = shot && io.busy(); // read first: busy here and not done below means that the frame came first
        uint32_t intr = mmioRd32(dsi, kDsiIntrCtl);
        absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
        if (shot) {
            const bool done = (intr & kDsiIrqDmaDone) != 0u;
            shot->watch.sample(done, busy || (intr & kDsiIrqMdpDone) != 0u || (done && io.busy()));
            shot->doneUs = io.nowUs();
        }
        if (intr & kDsiIrqDmaDone) {
            mmioWr32(dsi, kDsiIntrCtl, (intr & ~kDsiIrqStatus) | kDsiIrqDmaDone);
            ok = true;
            break;
        }
        if (ns > 100ULL * NSEC_PER_MSEC) {
            sm8845_usbcon_printf("[dpu] dsi %s: DMA timeout (intr=0x%08x stat=0x%08x fifo=0x%08x)\r\n",
                                 label, intr, mmioRd32(dsi, kDsiStatus0), mmioRd32(dsi, kDsiFifo));
            break;
        }
        IODelay(20);
    }

    restore();
    if (ok && !quiet) {
        sm8845_usbcon_printf("[dpu] dsi %s: DMA OK in %llu us (stat=0x%08x ack=0x%08x)\r\n",
                             label, static_cast<unsigned long long>(ns / 1000ULL),
                             mmioRd32(dsi, kDsiStatus0), mmioRd32(dsi, kDsiAckErr));
    }
    return ok;
}

// Verified against msm_drm.ko dsi_phy_hw_v7_2_ulps_request / ulps_exit / wait_for_lane_idle / is_lanes_in_ulps:
// Caller holds gDsiLock. Drives DSI_PHY0@0x09ac1000 directly without wedging DSI0 CMD FIFO.
bool dsi0ExitUlpsLocked(volatile uint8_t *dsi, uint32_t lanes);

bool dsi0EnterUlpsLocked(volatile uint8_t *dsi, uint32_t lanes) {
    if (__atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE)) return false;
    volatile uint8_t *phy = nullptr;
    IOMemoryMap *phyMap = mapMmio(opd2515_disp::kDsiPhy0Phys, opd2515_disp::kDsiPhy0Size, &phy);
    if (!phyMap) {
        sm8845_usbcon_printf("[dpu] ulps ENTER: DSI_PHY0 map failed\r\n");
        return false;
    }
    volatile uint8_t *mdss = gDir.mdss;
    IOMemoryMap *tmpMdss = nullptr;
    if (!mdss) tmpMdss = mapMmio(kMdssPhys, kMdssSize, &mdss);
    (void)opd2515_disp::vblankSuspendAndDrain(&gVblank);
    if (mdss) {
        uint32_t aref = mmioRd32(mdss, opd2515_disp::kIntf1TearAutoref);
        if (aref) __atomic_store_n(&gSavedAutoref, aref, __ATOMIC_RELEASE);
        mmioWr32(mdss, opd2515_disp::kIntf1TearAutoref, 0u);
    }
    // 1. Wait for CMD_MODE_MDP_BUSY (DSI_STATUS bit 2) == 0 and PHY lanes idle (+0x14c)
    bool idle = false;
    uint32_t idleSt = 0;
    for (uint32_t ms = 0; ms < 25u; ++ms) {
        uint32_t st0 = mmioRd32(dsi, kDsiStatus0);
        idleSt = mmioRd32(phy, opd2515_disp::kDsiPhyIdleStatOff);
        if ((st0 & (1u << 2)) == 0u && opd2515_disp::dsiPhyLanesIdle(idleSt, lanes)) {
            idle = true;
            break;
        }
        IOSleep(1);
    }
    if (!idle) {
        if (mdss) mmioWr32(mdss, opd2515_disp::kIntf1TearAutoref, __atomic_load_n(&gSavedAutoref, __ATOMIC_ACQUIRE));
        if (!gPanelAsleep) opd2515_disp::vblankResume(&gVblank);
        if (tmpMdss) tmpMdss->release();
        phyMap->release();
        sm8845_usbcon_printf("[dpu] ulps ENTER skipped (not idle: DSI_STAT=0x%08x PHY_14C=0x%08x)\r\n",
                             mmioRd32(dsi, kDsiStatus0), idleSt);
        return false;
    }
    // 2. dsi_phy_hw_v7_2_ulps_request: REQ(+0xa4)=lanes, 150us, CLK_LN(+0x414)=0
    uint32_t savedClk = mmioRd32(phy, opd2515_disp::kDsiPhyClkLnCfgOff);
    __atomic_store_n(&gSavedPhyClkLn, savedClk, __ATOMIC_RELEASE);
    mmioWr32(phy, opd2515_disp::kDsiPhyUlpsReqOff, lanes & opd2515_disp::kDsiLanesAll5);
    IODelay(150);
    mmioWr32(phy, opd2515_disp::kDsiPhyClkLnCfgOff, 0u);
    IODelay(50);

    uint32_t ulpsSt = mmioRd32(phy, opd2515_disp::kDsiPhyUlpsStatOff);
    uint32_t inUlps = opd2515_disp::dsiPhyLanesInUlps(ulpsSt);
    gPanelResult.enterMask = inUlps;
    const bool ok = opd_idle::fiveLanes(inUlps);
    __atomic_store_n(&gUlpsActive, inUlps, __ATOMIC_RELEASE);
    if (tmpMdss) tmpMdss->release();
    phyMap->release();

    if (ok) {
        __atomic_fetch_add(&gUlpsEnterCnt, 1u, __ATOMIC_RELAXED);
        sm8845_usbcon_printf("[dpu] ulps ENTER lanes=0x%02x -> OK (PHY_148=0x%08x inUlps=0x%02x clk414=0x%x)\r\n",
                             lanes, ulpsSt, inUlps, savedClk);
        return true;
    }
    sm8845_usbcon_printf("[dpu] ulps ENTER lanes=0x%02x -> FAIL (PHY_148=0x%08x inUlps=0x%02x) -> clean exit\r\n",
                         lanes, ulpsSt, inUlps);
    (void)dsi0ExitUlpsLocked(dsi, lanes);
    return false;
}

bool dsi0ExitUlpsLocked(volatile uint8_t *dsi, uint32_t lanes) {
    (void)dsi;
    volatile uint8_t *phy = nullptr;
    IOMemoryMap *phyMap = mapMmio(opd2515_disp::kDsiPhy0Phys, opd2515_disp::kDsiPhy0Size, &phy);
    const uint32_t previous = __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE);
    uint32_t ulpsSt = 0, inUlps = previous;
    bool ok = false;
    if (phyMap) {
        // dsi_phy_hw_v7_2_ulps_exit: restore CLK_LN(+0x414), EXIT(+0xa8)=lanes, 1.1ms, REQ=0, EXIT=0, CLR=lanes, CLR=0, 150us
        mmioWr32(phy, opd2515_disp::kDsiPhyClkLnCfgOff, __atomic_load_n(&gSavedPhyClkLn, __ATOMIC_ACQUIRE));
        mmioWr32(phy, opd2515_disp::kDsiPhyUlpsExitOff, lanes & opd2515_disp::kDsiLanesAll5);
        IODelay(1100);
        mmioWr32(phy, opd2515_disp::kDsiPhyUlpsReqOff, 0u);
        mmioWr32(phy, opd2515_disp::kDsiPhyUlpsExitOff, 0u);
        mmioWr32(phy, opd2515_disp::kDsiPhyUlpsClrOff, lanes & opd2515_disp::kDsiLanesAll5);
        mmioWr32(phy, opd2515_disp::kDsiPhyUlpsClrOff, 0u);
        IODelay(150);
        ulpsSt = mmioRd32(phy, opd2515_disp::kDsiPhyUlpsStatOff);
        inUlps = opd2515_disp::dsiPhyLanesInUlps(ulpsSt);
        ok = ((inUlps & lanes) == 0u);
        phyMap->release();
    }
    __atomic_store_n(&gUlpsActive, inUlps, __ATOMIC_RELEASE);
    if (ok && opd_idle::fiveLanes(previous))
        __atomic_fetch_add(&gUlpsExitCnt, 1u, __ATOMIC_RELAXED);

    volatile uint8_t *mdss = gDir.mdss;
    IOMemoryMap *tmpMdss = nullptr;
    if (!mdss) tmpMdss = mapMmio(kMdssPhys, kMdssSize, &mdss);
    if (mdss) {
        uint32_t aref = __atomic_load_n(&gSavedAutoref, __ATOMIC_ACQUIRE);
        if (!aref) aref = 0x80000001u;
        mmioWr32(mdss, opd2515_disp::kIntf1TearAutoref, aref);
    }
    if (tmpMdss) tmpMdss->release();
    opd2515_disp::vblankResume(&gVblank);
    sm8845_usbcon_printf("[dpu] ulps EXIT  lanes=0x%02x -> %s (PHY_148=0x%08x inUlps=0x%02x)\r\n",
                         lanes, ok ? "OK" : "FAIL", ulpsSt, inUlps);
    return ok;
}

struct RefreshStats {
    uint32_t drops, raises, observed;
    uint32_t dropFails, raiseFails, verifyFails, dmaFails;
    uint32_t noGap;     // no end of a frame transfer was seen: a drop is skipped, any other switch is sent anyway
    uint32_t overruns;  // the next frame transfer had started before the last command finished
    uint32_t lateSeen;  // the end of the last command was noticed after that start, and may have been before it
    uint32_t merged, split; // batches sent by one trigger, and by one trigger per command
    uint32_t mergeFails;    // one trigger failed, or the panel did not take the rate from it
    uint32_t trigCtl;       // bit 12 set: the controller holds a command back until the frame transfer has ended
    uint32_t waitUs, batchUs, maxBatchUs;
    uint32_t gapUs, minGapUs;
    uint32_t raiseUs, maxRaiseUs; // from the input or frame to the last command
    uint32_t lastGap;   // opd2515_refresh::Gap
};

static opd2515_refresh::Policy gRefresh;             // guarded by gDsiLock
static RefreshStats gRefreshStats;                   // written under gDsiLock
static bool gMergeOff  = false;                      // guarded by gDsiLock: one trigger failed, send command by command
static bool gMergeBad  = false;                      // guarded by gDsiLock: the register check found a difference
static bool gMergeLast = false;                      // guarded by gDsiLock: the latest batch went out by one trigger
static thread_call_t gRefreshCall = nullptr;
static volatile uint32_t gRefreshMode = opd2515_refresh::kModeOn;  // copy of gRefresh.mode for the frame path
static volatile uint32_t gRefreshLow  = 0u;          // the panel is below the selected rate: activity must raise it
static volatile uint64_t gRefreshFramesNs = 0u;
static volatile uint64_t gRefreshHoldNs   = 0u;
static struct { uint32_t stage, frame; uint64_t atNs, startNs; } gRefreshVerify; // guarded by gDsiLock

enum class FpsSend : uint8_t {
    AtGap,     // wait for the end of a frame transfer; send even when none is seen
    OnlyAtGap, // the same, but send nothing when none is seen
    Now,       // the panel shows no picture
};

void setPanelHzLocked(uint32_t hz) {
    __atomic_store_n(&gFpsCur, hz, __ATOMIC_RELEASE);
    __atomic_store_n(&gRefreshLow, hz != __atomic_load_n(&gFpsSelected, __ATOMIC_ACQUIRE) ? 1u : 0u, __ATOMIC_SEQ_CST);
}

// Caller holds gDsiLock. gFpsCur changes only when the whole batch was sent. DMA completion is no answer from the panel;
// automatic refresh reads the rate back from the frame counter afterwards.
// While the panel shows a picture the batch goes out by one trigger; command by command is the fallback.
enum class FpsSent : uint8_t { Ok, Failed, NoGap };
__attribute__((noinline))
FpsSent sendFpsBatchLocked(uint32_t hz, FpsSend how) {
    using namespace opd2515_refresh;
    volatile uint8_t *dsi = nullptr, *pkt = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    IOMemoryMap *pktMap = mapMmio(kDsiPktPhys, 0x1000u, &pkt);
    FpsSent result = FpsSent::Failed;
    if (dsiMap && pktMap && opd2515_disp::buildFpsSwitchBatch(hz, &gFpsBatch)) {
        FrameShot shot;
        shot.wait = how != FpsSend::Now;
        shot.must = how == FpsSend::OnlyAtGap;
        const auto noGap = [&] { return shot.must && !shot.fired && shot.gap != Gap::Edge; };
        gRefreshStats.trigCtl = mmioRd32(dsi, kDsiTrigCtl);
        const bool merge = shot.wait && !gMergeOff && opd2515_disp::mergeDsiBatch(gFpsBatch, &gFpsMerged);
        bool ok = false, partial = false;
        if (merge) {
            ok = dsi0SendDma(dsi, pkt, gFpsMerged.words, gFpsMerged.nWords, gFpsMerged.byteLen, "FPS_DCS", true, &shot);
            if (!ok && shot.fired) {
                gRefreshStats.mergeFails++;
                gMergeOff = true;
                partial = true;
                shot.fired = false;
                shot.watch = FrameWatch{};
            }
        }
        gMergeLast = merge && ok;
        if (!ok && !noGap()) {
            ok = true;
            for (uint32_t i = 0; ok && i < gFpsBatch.count; ++i) {
                const auto &c = gFpsBatch.cmds[i];
                ok = dsi0SendDma(dsi, pkt, c.words, c.nWords, c.byteLen, "FPS_DCS", true, &shot);
                shot.wait = false;
            }
        }
        if (how != FpsSend::Now) {
            gRefreshStats.waitUs = shot.waitUs;
            gRefreshStats.lastGap = static_cast<uint32_t>(shot.gap);
            if (shot.gap != Gap::Edge) gRefreshStats.noGap++;
        }
        if (noGap() && !partial) {
            result = FpsSent::NoGap;
        } else {
            if (shot.fired) {
                const uint32_t us = static_cast<uint32_t>(shot.doneUs - shot.firedUs);
                gRefreshStats.batchUs = us;
                if (us > gRefreshStats.maxBatchUs) gRefreshStats.maxBatchUs = us;
                if (how != FpsSend::Now && shot.gap == Gap::Edge) {
                    if (shot.watch.late) gRefreshStats.overruns++;
                    else if (shot.watch.unsure) gRefreshStats.lateSeen++;
                }
            }
            __atomic_fetch_add(&gFpsEpoch, 1u, __ATOMIC_ACQ_REL);
            if (ok) {
                if (gMergeLast) gRefreshStats.merged++;
                else gRefreshStats.split++;
                setPanelHzLocked(hz);
            } else {
                gRefreshStats.dmaFails++;
            }
            result = ok ? FpsSent::Ok : FpsSent::Failed;
        }
    }
    if (pktMap) pktMap->release();
    if (dsiMap) dsiMap->release();
    return result;
}

void kickRefresh() {
    if (gRefreshCall) (void)thread_call_enter(gRefreshCall);
}

opd2515_refresh::Inputs refreshInputs() {
    opd2515_refresh::Inputs in = {};
    in.inputNs = absToNs(opd2515_refresh::latest(__atomic_load_n(&opd2515_ui_touch_abs, __ATOMIC_ACQUIRE),
                                                 __atomic_load_n(&opd2515_ui_hid_abs, __ATOMIC_ACQUIRE)));
    in.framesNs   = __atomic_load_n(&gRefreshFramesNs, __ATOMIC_ACQUIRE);
    in.holdNs     = __atomic_load_n(&gRefreshHoldNs, __ATOMIC_ACQUIRE);
    in.selectedHz = __atomic_load_n(&gFpsSelected, __ATOMIC_ACQUIRE);
    in.panelHz    = __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE);
    in.variable   = __atomic_load_n(&gFpsVariable, __ATOMIC_ACQUIRE) != 0u;
    in.screenOff  = opd2515_buttons_is_screen_off() != 0 || !gDir.live; // without direct scanout the frame counter is not mapped
    in.nowNs      = nowNs();
    return in;
}

void startRefreshVerifyLocked() {
    gRefreshVerify.stage = 1u;
    gRefreshVerify.atNs = nowNs() + opd2515_refresh::kVerifySettleNs;
}

// The frame counter follows the panel's own pulse, so it shows whether the panel took command 0x2F, which selects the rate.
// It says nothing about the commands behind it; runFpsCheckLocked reads those registers back.
void stepRefreshVerifyLocked() {
    using namespace opd2515_refresh;
    if (!gRefreshVerify.stage || nowNs() < gRefreshVerify.atNs) return;
    if (!gDir.live || !gDir.mdss) { gRefreshVerify.stage = 0u; return; }
    const uint32_t frame = mmioRd32(gDir.mdss, kIntf1Frame);
    const uint64_t now = nowNs();
    if (gRefreshVerify.stage == 1u) {
        gRefreshVerify = {2u, frame, now + kVerifyWindowNs, now};
        return;
    }
    gRefreshVerify.stage = 0u;
    const uint32_t panel = __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE);
    const uint32_t seen = measuredMode(frame - gRefreshVerify.frame, now - gRefreshVerify.startNs);
    if (seen == panel) {
        gRefresh.failures = 0u;
        return;
    }
    gRefreshStats.verifyFails++;
    if (gMergeLast && !gMergeOff) {
        gRefreshStats.mergeFails++;
        gMergeOff = true;
    }
    sm8845_usbcon_printf("[dpu] auto refresh: panel runs at %u Hz instead of %u Hz\r\n", seen, panel);
    if (panel < __atomic_load_n(&gFpsSelected, __ATOMIC_ACQUIRE)) noteDropFailure(gRefresh, now);
    else noteRaiseFailure(gRefresh, now);
    // An unknown rate counts as the low one, so the selected rate is sent again, until the failures have stopped the feature.
    setPanelHzLocked(seen ? seen : (gRefresh.halted && panel != kLowHz ? panel : kLowHz));
}

__attribute__((noinline))
void dropRefreshLocked() {
    using namespace opd2515_refresh;
    if (gRefresh.mode == kModeObserve) {
        volatile uint8_t *dsi = nullptr;
        if (IOMemoryMap *map = mapMmio(kDsi0Phys, kDsi0Size, &dsi)) {
            DsiStreamIo io{dsi};
            const Gap gap = waitFrameGap(io, kGapTimeoutUs, &gRefreshStats.waitUs);
            gRefreshStats.lastGap = static_cast<uint32_t>(gap);
            if (gap == Gap::Edge) {
                const uint32_t us = measureGapUs(io, kGapTimeoutUs);
                gRefreshStats.gapUs = us;
                if (us && (!gRefreshStats.minGapUs || us < gRefreshStats.minGapUs)) gRefreshStats.minGapUs = us;
            } else {
                gRefreshStats.noGap++;
            }
            map->release();
        }
        gRefreshStats.observed++;
        gRefresh.dropNotBeforeNs = nowNs() + kDropRetryNs;
        return;
    }
    const FpsSent sent = sendFpsBatchLocked(kLowHz, FpsSend::OnlyAtGap);
    if (sent == FpsSent::Ok) {
        gRefreshStats.drops++;
        startRefreshVerifyLocked();
        return;
    }
    gRefreshStats.dropFails++;
    noteDropFailure(gRefresh, nowNs());
    // Part of the batch may have reached the panel: treat it as switched, so the selected rate is sent again.
    if (sent == FpsSent::Failed) setPanelHzLocked(kLowHz);
}

__attribute__((noinline))
void raiseRefreshLocked(const opd2515_refresh::Inputs &in) {
    using namespace opd2515_refresh;
    if (sendFpsBatchLocked(in.selectedHz, FpsSend::AtGap) != FpsSent::Ok) {
        gRefreshStats.raiseFails++;
        noteRaiseFailure(gRefresh, nowNs());
        return;
    }
    gRefreshStats.raises++;
    const uint64_t event = latest(in.inputNs, in.framesNs), now = nowNs();
    if (within(event, now, gRefresh.idleNs) && now > event) {
        const uint32_t us = static_cast<uint32_t>((now - event) / 1000ULL);
        gRefreshStats.raiseUs = us;
        if (us > gRefreshStats.maxRaiseUs) gRefreshStats.maxRaiseUs = us;
    }
    startRefreshVerifyLocked();
}

void refreshWork(thread_call_param_t, thread_call_param_t) {
    using namespace opd2515_refresh;
    if (!gDsiLock) return;
    uint64_t wakeNs = 0;
    IOLockLock(gDsiLock);
    // While the panel sleeps nothing is sent; its wake sets the selected rate before the picture appears and calls back here.
    const bool awake = !gPanelAsleep;
    if (!awake) {
        gRefreshVerify.stage = 0u;
    } else {
        stepRefreshVerifyLocked();
        const Inputs in = refreshInputs();
        Decision d = decide(gRefresh, in);
        if (d.action == Action::Drop) dropRefreshLocked();
        else if (d.action == Action::Raise) raiseRefreshLocked(in);
        // Input that arrived before gRefreshLow was set could not call back; it is seen here.
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        d = decide(gRefresh, refreshInputs());
        wakeNs = d.action == Action::None ? d.wakeNs : nowNs();
        if (gRefreshVerify.stage && (!wakeNs || gRefreshVerify.atNs < wakeNs)) wakeNs = gRefreshVerify.atNs;
    }
    IOLockUnlock(gDsiLock);
    if (wakeNs) {
        uint64_t abs = 0;
        nanoseconds_to_absolutetime(wakeNs, &abs);
        (void)thread_call_enter_delayed(gRefreshCall, abs);
    }
    // Arming the timer replaces an immediate call that activity made meanwhile.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (awake && __atomic_load_n(&gRefreshLow, __ATOMIC_ACQUIRE)) {
        const Inputs in = refreshInputs();
        if (within(latest(in.inputNs, in.framesNs), in.nowNs, 20u * kMs) && in.nowNs >= gRefresh.raiseNotBeforeNs) kickRefresh();
    }
}

// Caller holds gDsiLock. Sets ProMotion in effect or not, with the IOMFBDisplayRefresh range that goes with it. True when it
// changed: the caller publishes IOMFBDisplayRefresh again (see opd2515_dpu_variable_attach).
bool setVariableLocked(bool on) {
    const uint32_t v = on ? 1u : 0u;
    if (__atomic_load_n(&gFpsVariable, __ATOMIC_ACQUIRE) == v) return false;
    __atomic_store_n(&opd2515_ui_vrr_en, on ? opd2515_disp::kRefreshRangeVariable : opd2515_disp::kRefreshRangeFixed,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&gFpsVariable, v, __ATOMIC_RELEASE);
    gRefresh.dropNotBeforeNs = 0u;
    sm8845_usbcon_printf("[dpu] refresh: %s\r\n", on ? "ProMotion" : "fixed");
    return true;
}

// Caller holds gDsiLock. The ProMotion state once macOS's rate went from beforeHz to hz, or stayed at beforeHz after a failed
// switch. Selected rate and state change under the same lock, so automatic refresh never sees a fixed rate as ProMotion.
void applyVariableSwitchLocked(uint32_t beforeHz, uint32_t hz, bool switched) {
    const opd2515_disp::VariableAfterSwitch v = opd2515_disp::variableAfterSwitch(
        __atomic_load_n(&gPromotionReport, __ATOMIC_ACQUIRE) != 0u, gVariableAllowed, beforeHz, hz, switched);
    __atomic_store_n(&gPromotionReport, v.reported ? 1u : 0u, __ATOMIC_RELEASE);
    (void)setVariableLocked(v.active);
}

void publishVariable() {
    void (*publish)(void *) = __atomic_load_n(&gVariablePublish, __ATOMIC_ACQUIRE);
    if (publish) publish(__atomic_load_n(&gVariableDisplay, __ATOMIC_ACQUIRE));
}

bool runDsiFpsSwitch(uint32_t hz, bool measureIntf) {
    if (!opd2515_disp::findModeByHz(hz)) {
        sm8845_usbcon_printf("[dpu] fps: unsupported %u Hz (valid: 60 90 120 144)\r\n", hz);
        return false;
    }
    if (gDsiLock) IOLockLock(gDsiLock);
    const uint32_t before = __atomic_load_n(&gFpsSelected, __ATOMIC_ACQUIRE);
    __atomic_store_n(&gFpsSelected, hz, __ATOMIC_RELEASE);
    gRefreshVerify.stage = 0u;
    if (gPanelAsleep) {
        // Waking the panel sends the selected rate.
        setPanelHzLocked(__atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE));
        applyVariableSwitchLocked(before, hz, true);
        if (gDsiLock) IOLockUnlock(gDsiLock);
        sm8845_usbcon_printf("[dpu] fps=%u Hz at the next panel wake\r\n", hz);
        return true;
    }
    bool ok = true;
    if (__atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE) != hz || measureIntf) {
        ok = sendFpsBatchLocked(hz, FpsSend::AtGap) == FpsSent::Ok;
        if (!ok) {
            // Part of the batch may have reached the panel: put the rate that macOS still uses back.
            __atomic_store_n(&gFpsSelected, before, __ATOMIC_RELEASE);
            (void)sendFpsBatchLocked(before, FpsSend::AtGap);
        }
        startRefreshVerifyLocked();
    }
    setPanelHzLocked(__atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE));
    applyVariableSwitchLocked(before, hz, ok);
    if (gDsiLock) IOLockUnlock(gDsiLock);
    kickRefresh();

    if (ok && measureIntf) {
        const MdssUse use;
        if (!use.ok) return ok;
        volatile uint8_t *mdss = gDir.mdss;
        IOMemoryMap *tmpMdss = nullptr;
        if (!mdss) tmpMdss = mapMmio(kMdssPhys, kMdssSize, &mdss);
        uint32_t df = 0, tcfg = 0;
        if (mdss) {
            IOSleep(30); // let new TE cadence settle
            uint32_t f0 = mmioRd32(mdss, kIntf1Frame);
            IOSleep(200);
            uint32_t f1 = mmioRd32(mdss, kIntf1Frame);
            df = f1 - f0;
            tcfg = mmioRd32(mdss, opd2515_disp::kIntf1TearSyncCfg);
        }
        if (tmpMdss) tmpMdss->release();
        sm8845_usbcon_printf("[dpu] fps=%u Hz OK (9 DCS pkts, INTF1 FR +%u/200ms ~= %u Hz, TEAR_CFG=0x%08x)\r\n",
                             hz, df, df * 5u, tcfg);
    } else {
        sm8845_usbcon_printf("[dpu] fps=%u Hz %s\r\n", hz, ok ? "OK" : "FAIL");
    }
    return ok;
}

void runDsiUlpsTest() {
    if (gDsiLock) IOLockLock(gDsiLock);
    if (opd2515_dispgate::isClosed(gMdss)) {
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return;
    }
    volatile uint8_t *dsi = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    if (dsiMap) {
        bool entered = dsi0EnterUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5);
        if (entered) {
            IOSleep(50);
            (void)dsi0ExitUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5);
        }
        dsiMap->release();
    } else {
        sm8845_usbcon_printf("[dpu] ulps test: DSI0 map failed\r\n");
    }
    if (gDsiLock) IOLockUnlock(gDsiLock);
}

// Reads one byte of a panel register. Caller holds gDsiLock. The commands stay within one gap between frames, because the
// offset set by 0x6F belongs to the next command and a frame transfer sends commands of its own. Page 0xff: no page and no offset.
__attribute__((noinline))
bool readPanelRegLocked(volatile uint8_t *dsi, volatile uint8_t *pkt, const opd2515_disp::PanelRegSpot &spot, uint8_t *out, uint32_t *raw) {
    const bool paged = spot.page != 0xffu;
    const uint8_t page[6] = {0xf0u, 0x55u, 0xaau, 0x52u, 0x08u, spot.page};
    const uint8_t offset[2] = {0x6fu, spot.offset}, offset0[2] = {0x6fu, 0u};
    opd2515_disp::DsiDmaPkt p;
    const uint32_t one = 0x80370001u;             // SET_MAXIMUM_RETURN_PACKET_SIZE = 1
    const uint32_t read = 0xa0060000u | spot.reg; // DCS read, LAST and bus turnaround
    for (uint32_t attempt = 0; attempt < 6u; ++attempt) {
        FrameShot shot;
        shot.wait = shot.must = true;
        const auto send = [&](const uint32_t *words, uint32_t n) {
            const bool ok = dsi0SendDma(dsi, pkt, words, n, n * 4u, "FPS_CHECK", true, &shot);
            shot.wait = false;
            return ok;
        };
        const auto sendPkt = [&](uint8_t dt, const uint8_t *bytes, uint8_t len) {
            return opd2515_disp::encodeDsiDmaPacket(dt, bytes, len, &p) && send(p.words, p.nWords);
        };
        bool ok = send(&one, 1u);
        if (!ok && !shot.fired) continue; // no gap seen
        if (paged) ok = ok && sendPkt(0x39u, page, sizeof(page)) && sendPkt(0x15u, offset, sizeof(offset));
        mmioWr32(dsi, kDsiRdbkCtl, 1u); // clear the previous answer
        mmioWr32(dsi, kDsiRdbkCtl, 0u);
        ok = ok && send(&read, 1u);
        if (!ok) return false;
        const bool clean = !shot.watch.late && !shot.watch.unsure;
        bool answered = false;
        for (uint32_t i = 0; i < 25u && !answered; ++i) {
            IODelay(20);
            answered = ((mmioRd32(dsi, kDsiRdbkCtl) >> 16) & 0xffu) != 0u; // received bytes
        }
        *raw = answered ? mmioRd32(dsi, kDsiRdbk0) : 0u;
        // A read that the panel ignored leaves the offset set for the next command.
        if (paged && !sendPkt(0x15u, offset0, sizeof(offset0))) return false;
        if (clean) return answered && opd2515_disp::decodeDcsRead1(*raw, out);
    }
    return false;
}

static struct {
    opd2515_disp::FpsCheck result;
    uint32_t step, raw; // batches sent and read back; the latest answer
    uint8_t power;
    opd2515_disp::FpsSpotValues split[2], merged[2];
} gFpsCheck; // written under gDsiLock

// Switches between 60 and 144 Hz command by command and then by one trigger, reads the registers after each switch and
// compares. Ends at the rate it started from. Caller holds gDsiLock and the panel is awake.
__attribute__((noinline))
void runFpsCheckLocked(volatile uint8_t *dsi, volatile uint8_t *pkt) {
    using namespace opd2515_disp;
    static constexpr uint32_t kHz[2] = {60u, 144u};
    gFpsCheck = {};
    // The vendor driver polls this register too: without its answer nothing is switched.
    const PanelRegSpot power = {0xffu, 0u, 0x0au};
    if (!readPanelRegLocked(dsi, pkt, power, &gFpsCheck.power, &gFpsCheck.raw) || gFpsCheck.power != 0x9cu) {
        gFpsCheck.result = FpsCheck::Unreadable;
        return;
    }
    const uint32_t panel = __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE);
    const RefreshStats stats = gRefreshStats; // the counters describe normal switches only
    const bool offBefore = gMergeOff;
    bool mergeFailed = false;
    FpsCheck result = FpsCheck::NotRun;
    if (panel == kHz[0]) {
        // Start from the other rate, so that every batch below changes all three registers.
        gMergeOff = true;
        if (sendFpsBatchLocked(kHz[1], FpsSend::AtGap) != FpsSent::Ok) result = FpsCheck::Failed;
    }
    for (uint32_t i = 0; i < 4u && result == FpsCheck::NotRun; ++i) {
        const bool merge = i >= 2u;
        gMergeOff = !merge;
        if (sendFpsBatchLocked(kHz[i & 1u], FpsSend::AtGap) != FpsSent::Ok || gMergeLast != merge) {
            mergeFailed = merge;
            result = FpsCheck::Failed;
            break;
        }
        FpsSpotValues &out = merge ? gFpsCheck.merged[i & 1u] : gFpsCheck.split[i & 1u];
        for (uint32_t s = 0; s < kNumFpsSpots && result == FpsCheck::NotRun; ++s) {
            if (!readPanelRegLocked(dsi, pkt, kFpsSpots[s], &out.v[s], &gFpsCheck.raw)) result = FpsCheck::Unreadable;
        }
        if (result == FpsCheck::NotRun) gFpsCheck.step = i + 1u;
    }
    if (result == FpsCheck::NotRun) result = judgeFpsCheck(gFpsCheck.split, gFpsCheck.merged);
    gMergeOff = true;
    if (sendFpsBatchLocked(panel, FpsSend::AtGap) != FpsSent::Ok && sendFpsBatchLocked(panel, FpsSend::AtGap) != FpsSent::Ok) {
        result = FpsCheck::Failed;
    }
    gRefreshStats = stats;
    if (result == FpsCheck::Mismatch) gMergeBad = true;
    else if (result == FpsCheck::Match) gMergeBad = false;
    if (result == FpsCheck::Mismatch || mergeFailed) gRefreshStats.mergeFails++;
    gMergeOff = offBefore || gMergeBad || mergeFailed;
    gFpsCheck.result = result;
}

void runDsiDcsRead() {
    volatile uint8_t *dsi = nullptr, *pkt = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    IOMemoryMap *pktMap = mapMmio(kDsiPktPhys, 0x1000u, &pkt);
    if (!dsiMap || !pktMap) {
        sm8845_usbcon_printf("[dpu] dcs_read: map failed\r\n");
        if (dsiMap) dsiMap->release();
        if (pktMap) pktMap->release();
        return;
    }
    // 1. SET_MAXIMUM_RETURN_PACKET_SIZE = 1 (dt=0x37, p0=1, p1=0, flags=0x80)
    uint32_t mrps[1] = { 0x80370001u };
    // Clear readback counter
    mmioWr32(dsi, kDsiRdbkCtl, 1u);
    mmioWr32(dsi, kDsiRdbkCtl, 0u);
    if (dsi0SendDma(dsi, pkt, mrps, 1u, 4u, "MRPS(1)")) {
        // 2. DCS_READ reg 0x0a (get_power_mode, expect 0x9c): dt=0x06, p0=0x0a, p1=0, flags=0xa0 (last|BTA)
        uint32_t rd0a[1] = { 0xa006000au };
        if (dsi0SendDma(dsi, pkt, rd0a, 1u, 4u, "DCS_RD(0x0a)")) {
            IODelay(200);
            uint32_t r0 = mmioRd32(dsi, kDsiRdbk0);
            uint32_t r1 = mmioRd32(dsi, kDsiRdbk0 + 4u);
            sm8845_usbcon_printf("[dpu] dcs_read 0x0a: RDBK0=0x%08x RDBK1=0x%08x (expect dt=0x21 val=0x9c)\r\n", r0, r1);
        }
    }
    pktMap->release();
    dsiMap->release();
}

void runDsiBacklight(uint32_t level, bool allowHbm = false) {
    const uint32_t cap = allowHbm ? opd2515_disp::kDsiBlHbmMax : opd2515_disp::kDsiBlNormalMax;
    // The power button uses zero to blank the OLED on the original driver.
    if ((level && opd2515_buttons_is_screen_off()) ||
        level != gBacklightState.read().target) return;
    if (gDsiLock) IOLockLock(gDsiLock);
    // A queued slider write can wait through a complete sleep and wake.
    if (gPanelAsleep || opd2515_dispgate::isClosed(gMdss) ||
        (level && opd2515_buttons_is_screen_off()) ||
        level != gBacklightState.read().target) {
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return;
    }
    if (level > cap) level = cap;
    volatile uint8_t *dsi = nullptr, *pkt = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    IOMemoryMap *pktMap = mapMmio(kDsiPktPhys, 0x1000u, &pkt);
    if (!dsiMap || !pktMap) {
        if (!allowHbm) offerBlRetry(level, kMaskBlSet);
        sm8845_usbcon_printf("[dpu] bl: map failed\r\n");
        if (dsiMap) dsiMap->release();
        if (pktMap) pktMap->release();
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return;
    }
    // BOE XN254 inverted DBV DCS Long Write (0x39), 3 bytes: [0x51, hi, lo]
    // 6G DMA long packet format: word0 = [wc_lo=3, wc_hi=0, dt=0x39, flags=0xc0(last|long)]
    //                            word1 = [0x51, hi, lo, 0x00]
    uint32_t hi = (level >> 8) & 0xffu;
    uint32_t lo = level & 0xffu;
    uint32_t pktWords[2] = {
        0xc0390003u,
        0x51u | (hi << 8) | (lo << 16),
    };
    sm8845_usbcon_printf("\r\n[dpu] %s: sending BOE XN254 DCS 0x51 level=%u (0x%02x %02x)\r\n",
                         allowHbm ? "hbm" : "bl", level, hi, lo);
    const bool sent = dsi0SendDma(dsi, pkt, pktWords, 2u, 8u, allowHbm ? "DCS_HBM(0x51)" : "DCS_BL(0x51)");
    if (sent) {
        __atomic_store_n(&gBlSentDbv, allowHbm ? 0u : level, __ATOMIC_RELEASE);
        __atomic_store_n(&gBlRestored, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gBlRetry, 0u, __ATOMIC_RELEASE);
    } else if (!allowHbm) offerBlRetry(level, kMaskBlSet);
    pktMap->release();
    dsiMap->release();
    if (gDsiLock) IOLockUnlock(gDsiLock);
    if (sent && level && !allowHbm && level == gBacklightState.read().target)
        opd2515_backlight_publish(level);
}

void recordDcs(bool sent, uint32_t bit, const char *stage) {
    if (sent) gPanelResult.dcsMask |= bit;
    else gPanelResult.lastFailure = stage;
}

// Offsets as in Opd2515DispColdProto.h. For a panel that has just woken, under gDsiLock.
struct PictureIo {
    volatile uint8_t *mdss, *dsi;
    uint32_t rd(uint32_t off) { return off >= opd2515_dispcold::kDsi ? mmioRd32(dsi, off - opd2515_dispcold::kDsi) : mmioRd32(mdss, off); }
    void wr(uint32_t off, uint32_t v) {
        if (off >= opd2515_dispcold::kDsi) mmioWr32(dsi, off - opd2515_dispcold::kDsi, v);
        else mmioWr32(mdss, off, v);
    }
    void sleepMs(uint32_t ms) { IOSleep(ms); }
};
static_assert(opd2515_dispcold::kFlushPicture == kFlushMask && opd2515_dispcold::kDsiFrameDone == kDsiIrqMdpDone &&
              opd2515_dispcold::kDsiIntrStatus == kDsiIrqStatus && opd2515_dispcold::kPhys + opd2515_dispcold::kDsi == kDsi0Phys);

// The first wake after a rebuild: do pictures arrive? True when they do not.
__attribute__((noinline))
bool wakeMissesLocked(volatile uint8_t *dsi, bool answered) {
    using namespace opd2515_dispcold;
    if (!gRebuilt) return false;
    gRebuilt = false;
    PictureIo io{gDir.mdss, dsi};
    const Miss miss = !answered || !io.mdss ? kNoAnswer : pictureMiss(io, 100u);
    __atomic_store_n(&gWakeMiss, miss, __ATOMIC_RELEASE);
    if (miss != kNoMiss) sm8845_usbcon_printf("\r\n[dpu] panel woke after a rebuild: %s\r\n", kMissNames[miss]);
    return miss != kNoMiss;
}

bool runDsiPanelSleep(bool sleepIn, uint64_t epoch, bool onlyIfOwed = false) {
    if (gDsiLock) IOLockLock(gDsiLock);
    // A newer panel transition cancels a wake waiting for the display's power.
    if (onlyIfOwed && !gWakeOwed) {
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return false;
    }
    gWakeOwed = false;
    __atomic_store_n(&gBlSentDbv, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gBlRetry, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gBlRestored, 0u, __ATOMIC_RELEASE);
    // The power key can wake the panel between two stages of a system sleep, before that sleep has given the display its power back.
    if (opd2515_dispgate::isClosed(gMdss) && (sleepIn || powerBackLocked() < 0)) {
        if (!sleepIn) {
            gPanelResult.lastFailure = "noPower";
            gWakeOwed = true;
        }
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return sleepIn;   // it sleeps already
    }
    // Preserve a failed entry across its recovery wake. Retire old diagnostics
    // only after a full five-lane sleep and a clean wake without retries.
    bool cleanCycle = !sleepIn && gPanelResult.valid && gPanelResult.sleepIn &&
        opd_idle::panelSleepComplete(gPanelResult.dcsMask, gPanelResult.enterMask,
                                     __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE));
    gPanelResult.epoch = epoch;
    gPanelResult.dcsMask = 0;
    gPanelResult.sleepIn = sleepIn;
    gPanelResult.valid = true;
    if (sleepIn) gPanelResult.enterMask = 0;
    volatile uint8_t *dsi = nullptr, *pkt = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    IOMemoryMap *pktMap = mapMmio(kDsiPktPhys, 0x1000u, &pkt);
    if (!dsiMap || !pktMap) {
        gPanelResult.lastFailure = "map";
        sm8845_usbcon_printf("[dpu] panel_sleep: map failed\r\n");
        if (dsiMap) dsiMap->release();
        if (pktMap) pktMap->release();
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return false;
    }
    uint32_t wakeDbv = 0u;
    if (sleepIn) {
        gPanelAsleep = true;
        (void)opd2515_disp::vblankSuspendAndDrain(&gVblank);
        uint32_t bl0[2]  = { 0xc0390003u, 0x00000051u };
        uint32_t dOff[1] = { 0x80050028u }; // DCS Display Off (0x28)
        uint32_t sIn[1]  = { 0x80050010u }; // DCS Sleep In (0x10)
        recordDcs(dsi0SendDma(dsi, pkt, bl0,  2u, 8u, "DCS_BL(0)"), 1u, "bl0");
        IOSleep(16);
        recordDcs(dsi0SendDma(dsi, pkt, dOff, 1u, 4u, "DCS_DISPOFF(0x28)"), 2u, "displayOff");
        IOSleep(20);
        recordDcs(dsi0SendDma(dsi, pkt, sIn,  1u, 4u, "DCS_SLPIN(0x10)"), 4u, "sleepIn");
        IOSleep(120);
        if (!__atomic_load_n(&gUlpsEnable, __ATOMIC_ACQUIRE))
            gPanelResult.lastFailure = "ulpsDisabled";
        else if (!dsi0EnterUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5))
            gPanelResult.lastFailure = "ulpsEnter";
        sm8845_usbcon_printf("\r\n[dpu] panel SLEEP IN dma=0x%x (bl=0, 0x28, 0x10, ulps=%u)\r\n",
                             gPanelResult.dcsMask, __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE));
    } else {
        if (__atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE)) {
            if (!dsi0ExitUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5)) {
                cleanCycle = false;
                IOSleep(5);
                if (!dsi0ExitUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5))
                    gPanelResult.lastFailure = "ulpsExit";
            }
        }
        uint32_t sOut[1] = { 0x80050011u }; // DCS Sleep Out (0x11)
        uint32_t dOn[1]  = { 0x80050029u }; // DCS Display On (0x29)
        recordDcs(dsi0SendDma(dsi, pkt, sOut, 1u, 4u, "DCS_SLPOUT(0x11)"), 1u, "sleepOut");
        IOSleep(120);
        // The picture is still off, so a panel that went to sleep at 60 Hz, or whose mode changed meanwhile, switches unseen.
        // On failure the automatic refresh worker sends the rate again.
        if (__atomic_load_n(&gRefreshLow, __ATOMIC_ACQUIRE))
            (void)sendFpsBatchLocked(__atomic_load_n(&gFpsSelected, __ATOMIC_ACQUIRE), FpsSend::Now);
        recordDcs(dsi0SendDma(dsi, pkt, dOn,  1u, 4u, "DCS_DISPON(0x29)"), 2u, "displayOn");
        IOSleep(20);
        const uint32_t lvl = gBacklightState.restore();
        const int32_t pct = static_cast<int32_t>(opd2515_bl::pctFromDbv(lvl));
        __atomic_store_n(&gBlWakeSent, lvl, __ATOMIC_RELEASE);
        uint32_t bl[2] = { 0xc0390003u, 0x51u | (((lvl >> 8) & 0xffu) << 8) | ((lvl & 0xffu) << 16) };
        bool restored = dsi0SendDma(dsi, pkt, bl, 2u, 8u, "DCS_BL(restore)");
        if (!restored) {
            cleanCycle = false;
            gPanelResult.lastFailure = "restore";
            IOSleep(16);
            restored = dsi0SendDma(dsi, pkt, bl, 2u, 8u, "DCS_BL(retry)");
        }
        if (restored) wakeDbv = lvl;
        recordDcs(restored, 4u, "restoreRetry");
        gPanelAsleep = false;
        opd2515_disp::vblankResume(&gVblank);
        sm8845_usbcon_printf("\r\n[dpu] panel WAKE OUT dma=0x%x (0x11, 0x29, bl=%d%%, ulps=%u)\r\n",
                             gPanelResult.dcsMask, pct, __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE));
    }
    const uint32_t active = __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE);
    const bool complete = sleepIn
        ? opd_idle::panelSleepComplete(gPanelResult.dcsMask, gPanelResult.enterMask, active)
        : gPanelResult.dcsMask == 7u && active == 0;
    if (complete && cleanCycle) gPanelResult.lastFailure = "none";
    const bool dark = !sleepIn && wakeMissesLocked(dsi, complete);
    if (!sleepIn && complete && !dark) {
        __atomic_store_n(&gBlSentDbv, wakeDbv, __ATOMIC_RELEASE);
        __atomic_store_n(&gBlRestored, __atomic_load_n(&gBlWakeSent, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    }
    pktMap->release();
    dsiMap->release();
    if (gDsiLock) IOLockUnlock(gDsiLock);
    if (dark) opd2515_dispcold_no_picture();
    if (!sleepIn) kickRefresh();
    return complete;
}

__attribute__((noinline))
void runSurvey(uint32_t mask) {
    const MdssUse use;
    if (!use.ok) {
        sm8845_usbcon_printf("\r\n[dpu] the display has no power\r\n");
    } else {
        sm8845_usbcon_printf("\r\n[dpu] === Read-Only DPU/DSI/SMMU Survey (mask=0x%x, ZERO writes) ===\r\n", mask);
        if (mask & (kMaskPipes | kMaskIntf)) {
            volatile uint8_t *mdss = nullptr;
            IOMemoryMap *map = mapMmio(kMdssPhys, kMdssSize, &mdss);
            if (!map) {
                sm8845_usbcon_printf("[dpu] MDSS map failed\r\n");
            } else {
                uint32_t hwVer = mmioRd32(mdss, 0x00000u);
                if (hwVer == 0 || hwVer == 0xffffffffu) {
                    sm8845_usbcon_printf("[dpu] MDSS HW_REV=0x%08x (unclocked? aborting read)\r\n", hwVer);
                } else {
                    if (mask & kMaskPipes) dumpMdssAndPipes(mdss);
                    if (mask & kMaskIntf)  dumpIntf(mdss);
                }
                map->release();
            }
        }
        if (mask & kMaskDsi)  dumpDsi0();
        if (mask & kMaskSmmu) dumpDisplaySmmu();
        sm8845_usbcon_printf("[dpu] === Survey DONE ===\r\n");
    }
}

__attribute__((noinline))
void runProbeMask(uint32_t mask) {
    if (mask & kMaskAll) runSurvey(mask);
    if (mask & kMaskDcsRead) {
        if (gDsiLock) IOLockLock(gDsiLock);
        if (!gPanelAsleep) runDsiDcsRead();
        if (gDsiLock) IOLockUnlock(gDsiLock);
    }
    if (mask & kMaskBlPublish) {
        const uint32_t restored = __atomic_load_n(&gBlRestored, __ATOMIC_ACQUIRE);
        if (opd2515_bl::publishesRestore(restored, gBacklightState.read().target,
                                         opd2515_buttons_is_screen_off() != 0)) {
            opd2515_backlight_publish(restored);
            mask &= ~kMaskBlSet;   // the panel already has this level
        }
    }
    if (mask & kMaskBlSet) {
        runDsiBacklight(gBacklightState.read().target, false);
    }
    if (mask & kMaskHbmSet) {
        runDsiBacklight(gBacklightState.read().target, true);
    }
    if (mask & kMaskFpsSet) {
        (void)runDsiFpsSwitch(__atomic_load_n(&gFpsTarget, __ATOMIC_ACQUIRE), true);
    }
    if (mask & kMaskUlpsTest) {
        runDsiUlpsTest();
    }
}

// Coalesce a native slider drag without dropping its final update when the
// worker is already sending a DSI packet or changing refresh rate.
void dpuProbeWorker(void *, wait_result_t) {
    for (;;) {
        const uint32_t mask = __atomic_exchange_n(&gProbeMask, 0u, __ATOMIC_ACQ_REL);
        if (mask) runProbeMask(mask);
        __atomic_store_n(&gProbeBusy, 0u, __ATOMIC_RELEASE);
        if (!__atomic_load_n(&gProbeMask, __ATOMIC_ACQUIRE) ||
            __atomic_exchange_n(&gProbeBusy, 1u, __ATOMIC_ACQ_REL)) break;
    }
    thread_terminate(current_thread());
}

void launchWorker(uint32_t mask) {
    __atomic_fetch_or(&gProbeMask, mask, __ATOMIC_ACQ_REL);
    if (__atomic_exchange_n(&gProbeBusy, 1u, __ATOMIC_ACQ_REL)) return;
    thread_t th = nullptr;
    if (kernel_thread_start(dpuProbeWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        const uint32_t pending = __atomic_load_n(&gProbeMask, __ATOMIC_ACQUIRE) & (kMaskBlSet | kMaskBlPublish);
        if (pending) offerBlRetry(gBacklightState.read().target, pending);
        __atomic_store_n(&gProbeBusy, 0u, __ATOMIC_RELEASE);
    }
}

bool parseU32DecOrHex(const char *s, uint32_t &out) {
    while (*s == ' ') ++s;
    if (!*s) return false;
    uint32_t base = 10u;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16u; s += 2; }
    uint32_t v = 0;
    bool any = false;
    while (*s && *s != ' ' && *s != '%') {
        char c = *s++;
        uint32_t d;
        if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
        else if (base == 16u && c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + c - 'a');
        else if (base == 16u && c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + c - 'A');
        else return false;
        v = v * base + d;
        any = true;
    }
    if (!any) return false;
    if (*s == '%' && v <= 100u) {
        v = (v == 0u) ? 1u : (v * 0x0dbbu) / 100u;
    }
    out = v;
    return true;
}

__attribute__((noinline))
void printRefreshStatus() {
    char text[320];
    opd2515_dpu_auto_refresh_format(text, sizeof(text));
    sm8845_usbcon_printf("\r\n[dpu] auto refresh: ");
    sm8845_usbcon_printf("%s", text);
    sm8845_usbcon_printf("\r\n");
}

__attribute__((noinline))
void printColdStatus() {
    static char text[640];   // the console's thread only
    opd2515_dispcold_format(text, sizeof(text));
    sm8845_usbcon_printf("\r\n[dpu] cold: %.300s", text);
    if (strlen(text) > 300u) sm8845_usbcon_printf("%s", text + 300);
    sm8845_usbcon_printf("\r\n");
}

int opd2515DpuUsbconCmd(const char *line) {
    if (strncmp(line, "dpu", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return 0;
    const char *arg = line + 3;
    while (*arg == ' ') ++arg;

    if (*arg == '\0' || strcmp(arg, "help") == 0) {
        // Split across <=310 B calls to stay below sm8845_usbcon_printf's 384 B stack buffer.
        sm8845_usbcon_printf(
            "\r\n[dpu] commands:\r\n"
            "  dpu probe         - read-only dump (MDSS/CTL/VIG + INTF/TEAR + DSI0 + Display SMMU)\r\n"
            "  dpu pipes|intf|dsi|smmu - individual read-only dumps\r\n"
            "  dpu direct        - show DPU 13.0 direct-scanout status\r\n");
        sm8845_usbcon_printf(
            "  dpu direct off    - safely roll back DPU direct scanout to GOP 0xfc800000 + CB3 bypass\r\n"
            "  dpu dcs_read      - read BOE XN254 panel power mode (DCS 0x0a, expect 0x9c)\r\n"
            "  dpu bl <1..3515|N%%> - set BOE XN254 OLED brightness via DSI0 DCS 0x51\r\n");
        sm8845_usbcon_printf(
            "  dpu hbm <3516..4094> - set BOE XN254 HBM brightness (0xdbe..0xffe)\r\n"
            "  dpu fps [60|90|120|144] - query or switch BOE XN254 hardware refresh rate\r\n"
            "  dpu autofps [off|on|observe] - 60 Hz while the picture is still; status\r\n"
            "  dpu ulps [on|off|test|status] - DSI0 sleep ULPS hot-switch & self-test\r\n"
            "  dpu vblank [on|off|status] - DPU 13.0 INTF_1 hardware VBlank IRQ status & hot-toggle\r\n");
        sm8845_usbcon_printf(
            "  dpu cold          - the display without power: switch, last results\r\n"
            "  dpu cold test [n] [ms] - n times panel off, display off for ms and on, panel on; no system sleep\r\n");
        return 1;
    }
    if (strcmp(arg, "probe") == 0)    { launchWorker(kMaskAll);     return 1; }
    if (strcmp(arg, "pipes") == 0)    { launchWorker(kMaskPipes);   return 1; }
    if (strcmp(arg, "intf") == 0)     { launchWorker(kMaskIntf);    return 1; }
    if (strcmp(arg, "dsi") == 0)      { launchWorker(kMaskDsi);     return 1; }
    if (strcmp(arg, "smmu") == 0)     { launchWorker(kMaskSmmu);    return 1; }
    if (strcmp(arg, "dcs_read") == 0) { launchWorker(kMaskDcsRead); return 1; }
    if (strcmp(arg, "direct") == 0) {
        uint32_t fsr = (gDir.smmu && gDir.cbOff) ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
        const MdssUse use;
        uint32_t fl  = gDir.mdss && use.ok ? mmioRd32(gDir.mdss, kCtl0FlushOff) : 0u;
        sm8845_usbcon_printf(
            "\r\n[dpu] direct: live=%u state=0x%08x bank=CB%u flips=%u faults=%u lastIova=0x%08x stride=%u CTL_FLUSH=0x%08x CB_FSR=0x%08x\r\n",
            gDir.live ? 1u : 0u, native_ufs_dpu_state, gDir.bank,
            gDir.flipCount, gDir.faultCount + gPanelFaults.seen, gDir.lastIova, gDir.lastStride, fl, fsr);
        return 1;
    }
    if (strcmp(arg, "direct off") == 0) {
        opd2515_dpu_direct_undo();
        sm8845_usbcon_printf("\r\n[dpu] direct scanout rolled back to the boot framebuffer, CB%u %s\r\n", gDir.bank,
                             bankTranslates() ? "translation left on" : "SCTLR as found");
        return 1;
    }
    if (strncmp(arg, "bl ", 3) == 0) {
        uint32_t lvl = 0;
        if (!parseU32DecOrHex(arg + 3, lvl)) {
            sm8845_usbcon_printf("\r\n[dpu] usage: dpu bl <1..3515 | 0x001..0xdbb | 1%%..100%%>\r\n");
            return 1;
        }
        gBacklightState.diagnostic(lvl, false);
        launchWorker(kMaskBlSet);
        return 1;
    }
    if (strncmp(arg, "hbm ", 4) == 0) {
        uint32_t lvl = 0;
        if (!parseU32DecOrHex(arg + 4, lvl) || lvl < 1u || lvl > opd2515_disp::kDsiBlHbmMax) {
            sm8845_usbcon_printf("\r\n[dpu] usage: dpu hbm <1..4094 | 0x001..0xffe>\r\n");
            return 1;
        }
        gBacklightState.diagnostic(lvl, true);
        launchWorker(kMaskHbmSet);
        return 1;
    }
    if (strcmp(arg, "fps") == 0) {
        sm8845_usbcon_printf("\r\n[dpu] fps=%u Hz selected=%u Hz (valid: 60 90 120 144)\r\n",
                             __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gFpsSelected, __ATOMIC_ACQUIRE));
        return 1;
    }
    if (strncmp(arg, "autofps", 7) == 0 && (arg[7] == '\0' || arg[7] == ' ')) {
        const char *v = arg + 7;
        while (*v == ' ') ++v;
        if (strcmp(v, "off") == 0) (void)opd2515_dpu_auto_refresh_set(opd2515_refresh::kModeOff);
        else if (strcmp(v, "on") == 0) (void)opd2515_dpu_auto_refresh_set(opd2515_refresh::kModeOn);
        else if (strcmp(v, "observe") == 0) (void)opd2515_dpu_auto_refresh_set(opd2515_refresh::kModeObserve);
        printRefreshStatus();
        return 1;
    }
    if (strncmp(arg, "fps ", 4) == 0) {
        uint32_t hz = 0;
        if (!parseU32DecOrHex(arg + 4, hz) || !opd2515_disp::findModeByHz(hz)) {
            sm8845_usbcon_printf("\r\n[dpu] usage: dpu fps <60|90|120|144>\r\n");
            return 1;
        }
        __atomic_store_n(&gFpsTarget, hz, __ATOMIC_RELEASE);
        launchWorker(kMaskFpsSet);
        return 1;
    }
    if (strcmp(arg, "ulps") == 0 || strcmp(arg, "ulps status") == 0) {
        sm8845_usbcon_printf("\r\n[dpu] ulps: enable=%u active_mask=0x%02x enters=%u exits=%u\r\n",
                             __atomic_load_n(&gUlpsEnable, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gUlpsEnterCnt, __ATOMIC_RELAXED),
                             __atomic_load_n(&gUlpsExitCnt, __ATOMIC_RELAXED));
        return 1;
    }
    if (strcmp(arg, "ulps on") == 0) {
        __atomic_store_n(&gUlpsEnable, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[dpu] ulps: sleep ULPS enabled\r\n");
        return 1;
    }
    if (strcmp(arg, "ulps off") == 0) {
        __atomic_store_n(&gUlpsEnable, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[dpu] ulps: sleep ULPS disabled\r\n");
        return 1;
    }
    if (strcmp(arg, "ulps test") == 0) {
        launchWorker(kMaskUlpsTest);
        return 1;
    }
    if (strcmp(arg, "vblank") == 0 || strcmp(arg, "vblank status") == 0) {
        printVblankStatus();
        return 1;
    }
    if (strcmp(arg, "vblank on") == 0) {
        opd2515_disp::vblankSetSoftEnable(&gVblank, true);
        printVblankStatus();
        return 1;
    }
    if (strcmp(arg, "vblank off") == 0) {
        opd2515_disp::vblankSetSoftEnable(&gVblank, false);
        printVblankStatus();
        return 1;
    }
    if (strcmp(arg, "cold") == 0) {
        printColdStatus();
        return 1;
    }
    if (strncmp(arg, "cold test", 9) == 0 && (arg[9] == '\0' || arg[9] == ' ')) {
        uint32_t n = 1u, ms = 1000u;
        const char *v = arg + 9;
        while (*v == ' ') ++v;
        bool ok = *v == '\0' || parseU32DecOrHex(v, n);
        while (*v != '\0' && *v != ' ') ++v;
        while (*v == ' ') ++v;
        ok = ok && (*v == '\0' || parseU32DecOrHex(v, ms));
        const int rc = ok ? opd2515_dispcold_test(n, ms) : -1;
        sm8845_usbcon_printf("\r\n[dpu] cold test: %s\r\n", rc == 0 ? "started" : rc == -1 ? "usage: dpu cold test [1..100] [1..10000 ms]" :
                             "a test runs already, or the system sleeps");
        return 1;
    }
    if (strcmp(arg, "dpout") == 0) {
        dpoPrintStatus();
        return 1;
    }
    sm8845_usbcon_printf("\r\n[dpu] unknown subcommand; try 'dpu help'\r\n");
    return 1;
}

} // namespace

extern "C" {

bool opd2515_dpu_direct_start(void) {
    if (gDir.live) return true;
    if (gDir.tried) return false;
    gDir.tried = true;

    unsigned mode = 0;
    if (!PE_parse_boot_argn("dpu-scanout", &mode, sizeof(mode)) || mode < 2u) {
        return false;
    }

    gDir.mdssMap = mapMmio(kMdssPhys, kMdssSize, &gDir.mdss);
    gDir.smmuMap = mapMmio(kAppsSmmuPhys, kAppsSmmuSize, &gDir.smmu);
    if (!gDir.mdssMap || !gDir.smmuMap) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: MMIO map failed\r\n");
        return false;
    }

    // 1. Verify DPU 13.0 VIG0 & VIG1 match UEFI continuous-splash handoff exactly
    uint32_t hwVer = mmioRd32(gDir.mdss, 0x00000u);
    if (hwVer != 0xd0010000u) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: unexpected HW_REV=0x%08x\r\n", hwVer);
        return false;
    }
    const uint32_t wantSz = (kPanelHeight << 16) | (kPanelWidth / 2u);
    for (uint32_t p = 0; p < 2u; ++p) {
        uint32_t b = kVigRec0[p];
        uint32_t adr = mmioRd32(gDir.mdss, b + kRecAddr);
        uint32_t str = mmioRd32(gDir.mdss, b + kRecStride) & 0xffffu;
        uint32_t sz  = mmioRd32(gDir.mdss, b + kRecSize);
        uint32_t xy  = mmioRd32(gDir.mdss, b + kRecXy);
        if (adr != static_cast<uint32_t>(kSplashPhys) || str != kPanelStride ||
            sz != wantSz || xy != p * (kPanelWidth / 2u)) {
            sm8845_usbcon_printf("[dpu] direct REFUSED: VIG%u mismatch (addr=0x%08x stride=%u sz=0x%08x xy=0x%08x)\r\n",
                                 p, adr, str, sz, xy);
            return false;
        }
    }

    // 2. Discover Display SMR -> CB read-only (never assume CB index, never write SMR/S2CR/CBAR)
    uint32_t idr0 = mmioRd32(gDir.smmu, 0x020u);
    uint32_t idr1 = mmioRd32(gDir.smmu, 0x024u);
    uint32_t nSmrg = idr0 & 0xffu;
    uint32_t nCb   = idr1 & 0xffu;
    gDir.pgSz      = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
    uint32_t numPg = 1u << (((idr1 >> 28) & 7u) + 1u);
    gDir.cbBaseOff = numPg * gDir.pgSz;

    uint32_t smrIdx = ~0u, s2cr = 0;
    for (uint32_t i = 0; i < nSmrg && i < 128u; ++i) {
        uint32_t smr = mmioRd32(gDir.smmu, 0x800u + i * 4u);
        if ((smr >> 31) && (((kDisplaySid ^ smr) & ~(smr >> 16) & 0x7fffu) == 0u)) {
            if (smrIdx != ~0u) {
                sm8845_usbcon_printf("[dpu] direct REFUSED: multiple SMRs match SID 0x800 (%u, %u)\r\n", smrIdx, i);
                return false;
            }
            smrIdx = i;
            s2cr = mmioRd32(gDir.smmu, 0xc00u + i * 4u);
        }
    }
    if (smrIdx == ~0u || ((s2cr >> 16) & 3u) != 0u || (s2cr & 0xffu) >= nCb) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: no translating SMR for SID 0x800 (smr=%d s2cr=0x%08x)\r\n",
                             static_cast<int>(smrIdx), s2cr);
        return false;
    }
    gDir.bank  = s2cr & 0xffu;
    gDir.cbOff = gDir.cbBaseOff + gDir.bank * gDir.pgSz;
    if (gDir.cbOff + 0x1000u > kAppsSmmuSize) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: CB%u out of mapped SMMU range\r\n", gDir.bank);
        return false;
    }

    // UFS CB0 census (must remain completely untouched!)
    uint32_t ufsS2cr = mmioRd32(gDir.smmu, 0xc00u);
    uint32_t ufsCb   = ufsS2cr & 0xffu;
    gDir.cb0Off      = (ufsCb < nCb && ufsCb != gDir.bank) ? (gDir.cbBaseOff + ufsCb * gDir.pgSz) : 0u;
    gDir.ufsBefore[0] = mmioRd32(gDir.smmu, 0x800u);
    gDir.ufsBefore[1] = ufsS2cr;
    gDir.ufsBefore[2] = gDir.cb0Off ? mmioRd32(gDir.smmu, gDir.cb0Off + 0x00u) : 0u;
    gDir.ufsBefore[3] = gDir.cb0Off ? mmioRd32(gDir.smmu, gDir.cb0Off + 0x20u) : 0u;
    if (gDir.ufsBefore[0] == 0xffffffffu || gDir.ufsBefore[1] == 0xffffffffu) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: UFS SMR0/S2CR0 reads all-ones\r\n");
        return false;
    }

    uint32_t cbar  = mmioRd32(gDir.smmu, gDir.pgSz + gDir.bank * 4u);
    uint32_t cba2r = mmioRd32(gDir.smmu, gDir.pgSz + 0x800u + gDir.bank * 4u);
    gDir.va64      = (cba2r & 1u) != 0u;
    gDir.found[0]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x10u);
    gDir.found[1]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x20u);
    gDir.found[2]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x24u);
    gDir.found[3]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x30u);
    gDir.found[4]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x38u);
    gDir.found[5]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x3cu);
    gDir.found[6]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x00u);
    if (((cbar >> 16) & 3u) != 1u || (gDir.found[6] & 1u) != 0u) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: CB%u CBAR=0x%08x SCTLR=0x%08x (want Stage-1 off)\r\n",
                             gDir.bank, cbar, gDir.found[6]);
        return false;
    }

    // 3. Allocate kTotalTables (185) contiguous 4 KiB page-table pages below 40-bit PA
    if (!gCb3Lock) gCb3Lock = IOLockAlloc();
    gDir.ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        static_cast<mach_vm_size_t>(kTotalTables) * 4096u, 0x000000ffffffffffULL);
    if (!gDir.ptBuf || gDir.ptBuf->prepare() != kIOReturnSuccess) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: page-table alloc failed\r\n");
        return false;
    }
    gDir.tablesVa = static_cast<uint8_t *>(gDir.ptBuf->getBytesNoCopy());
    IOByteCount segLen = 0;
    gDir.tablesPa = gDir.ptBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!gDir.tablesVa || !gDir.tablesPa || segLen < static_cast<IOByteCount>(kTotalTables) * 4096u) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: page-table not contiguous (seg=%llu)\r\n",
                             static_cast<unsigned long long>(segLen));
        return false;
    }
    memset(gDir.tablesVa, 0, static_cast<size_t>(kTotalTables) * 4096u);

    // L1: index 2 (0x80000000..0xbfffffff) -> L2_slots(1); index 3 (0xc0000000..0xffffffff) -> L2_panel(2)
    ptPage(0)[kSlotBase >> 30]   = (gDir.tablesPa + 1ULL * 4096u) | 3ULL;
    ptPage(0)[kSplashPhys >> 30] = (gDir.tablesPa + 2ULL * 4096u) | 3ULL;
    for (uint32_t k = 0; k < kSlotL3Count; ++k) {
        ptPage(1)[((kSlotBase >> 21) & 0x1ffu) + k] = (gDir.tablesPa + static_cast<uint64_t>(3u + k) * 4096u) | 3ULL;
    }
    for (uint32_t k = 0; k < kDpoDirL3Count; ++k) {
        ptPage(1)[((kDpoDirBase >> 21) & 0x1ffu) + k] =
            (gDir.tablesPa + static_cast<uint64_t>(3u + kSlotL3Count + k) * 4096u) | 3ULL;
    }
    for (uint32_t k = 0; k < kDpoL3Count; ++k) {
        ptPage(1)[((kDpoIova >> 21) & 0x1ffu) + k] =
            (gDir.tablesPa + static_cast<uint64_t>(3u + kSlotL3Count + kDpoDirL3Count + k) * 4096u) | 3ULL;
    }
    const uint32_t splashL3First = 3u + kSlotL3Count + kDpoDirL3Count + kDpoL3Count;
    const uint32_t splashL2Base = (static_cast<uint32_t>(kSplashPhys) >> 21) & 0x1ffu;
    for (uint32_t k = 0; k < kSplashL3Count; ++k) {
        ptPage(2)[splashL2Base + k] = (gDir.tablesPa + static_cast<uint64_t>(splashL3First + k) * 4096u) | 3ULL;
    }
    // Identity-map entire 43 MiB cont_splash_region (0xfc800000..0xff2fffff, incl. GOP FB & DSI pkt 0xff2ff000)
    uint64_t *splashL3 = ptPage(splashL3First);
    const uint32_t splashFirst = (static_cast<uint32_t>(kSplashPhys) >> 12) & 0x1ffu;
    for (uint64_t off = 0; off < kSplashSize; off += 4096ULL) {
        splashL3[splashFirst + (off >> 12)] = pteLeafRo(kSplashPhys + off);
    }
    cleanDcacheRange(gDir.tablesVa, static_cast<size_t>(kTotalTables) * 4096u);

    // 4. Program CB3's own context registers ONLY and enable translation
    if (gDir.va64) {
        mmioWr32(gDir.smmu, gDir.cbOff + 0x10u, kTcr2_40Bit);
    }
    mmioWr32(gDir.smmu, gDir.cbOff + 0x20u, static_cast<uint32_t>(gDir.tablesPa));
    mmioWr32(gDir.smmu, gDir.cbOff + 0x24u, static_cast<uint32_t>(gDir.tablesPa >> 32) | (kDispAsid << 16));
    mmioWr32(gDir.smmu, gDir.cbOff + 0x30u, gDir.va64 ? kTcr32Bit : kTcrLpae);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x38u, kMair0);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x3cu, 0u);
    cbTlbAll();
    uint32_t staleFsr = mmioRd32(gDir.smmu, gDir.cbOff + 0x58u);
    if (staleFsr) mmioWr32(gDir.smmu, gDir.cbOff + 0x58u, staleFsr);

    uint32_t fr0 = mmioRd32(gDir.mdss, kIntf1Frame);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x00u, kSctlrOn);
    gDir.live = true;

    // 5. Watch for 100 ms: zero faults AND panel 120 Hz frame counter must advance
    uint32_t fsr = 0;
    for (uint32_t ms = 0; ms < 100u; ++ms) {
        IOSleep(1);
        fsr = mmioRd32(gDir.smmu, gDir.cbOff + 0x58u);
        if (fsr & kFsrFault) break;
    }
    uint32_t fr1 = mmioRd32(gDir.mdss, kIntf1Frame);
    if ((fsr & kFsrFault) || fr1 == fr0) {
        sm8845_usbcon_printf(
            "\r\n[dpu] direct FAULT/STALL after CB%u switch: FSR=0x%08x FAR=0x%08x%08x fr=%u->%u -> ROLLBACK\r\n",
            gDir.bank, fsr, mmioRd32(gDir.smmu, gDir.cbOff + 0x64u), mmioRd32(gDir.smmu, gDir.cbOff + 0x60u), fr0, fr1);
        gDir.live = false;
        restoreBank();
        return false;
    }

    // Verify UFS CB0 untouched
    bool ufsOk = (mmioRd32(gDir.smmu, 0x800u) == gDir.ufsBefore[0]) &&
                 (mmioRd32(gDir.smmu, 0xc00u) == gDir.ufsBefore[1]) &&
                 (!gDir.cb0Off || (mmioRd32(gDir.smmu, gDir.cb0Off + 0x00u) == gDir.ufsBefore[2] &&
                                   mmioRd32(gDir.smmu, gDir.cb0Off + 0x20u) == gDir.ufsBefore[3]));
    __atomic_store_n(&native_ufs_dpu_state, (1u << 31) | gDir.bank, __ATOMIC_RELEASE);
    unsigned mask = 1u;
    if (!PE_parse_boot_argn("dpu-panel-mask", &mask, sizeof(mask)) || mask != 0u) {
        (void)opd2515_dpu_panel_mask_set(true);
        sm8845_usbcon_printf("\r\n[dpu] panel mask: %s (0x%05x=0x%08x)\r\n", opd2515_mask::kResults[gMask.last], gMask.oddAt, gMask.oddValue);
    }
    initDpuHwVblankLocked();
    sm8845_usbcon_printf(
        "\r\n[dpu] DIRECT SCANOUT LIVE! CB%u (SMR%u, VA64=%u) 4x32MiB@0x%08x fr=%u->%u(+%u/100ms) UFS_CB0=%s\r\n",
        gDir.bank, smrIdx, gDir.va64 ? 1u : 0u, kSlotBase, fr0, fr1, fr1 - fr0, ufsOk ? "INTACT" : "CHANGED!");
    kickRefresh();  // the automatic refresh rate is on from boot and needs the frame counter mapped here: its timer starts now
    return true;
}

uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) {
    if (!gDir.live || slot >= kSlots || count == 0u || count > (kSlotBytes / 4096u)) {
        return 0u;
    }
    if (gCb3Lock) IOLockLock(gCb3Lock);
    uint64_t *l3 = ptPage(3u + slot * (kSlotBytes >> 21));
    const uint32_t nEntries = kSlotBytes / 4096u;
    for (uint32_t i = 0; i < nEntries; ++i) {
        l3[i] = (i < count) ? pteLeafRo(pages[i]) : 0ULL;
    }
    cleanDcacheRange(l3, static_cast<size_t>(nEntries) * sizeof(uint64_t));
    cbTlbAll();
    if (gCb3Lock) IOLockUnlock(gCb3Lock);
    return kSlotBase + slot * kSlotBytes;
}

// ---- SMMU faults while dpu_fault_keep is 1 (Opd2515DpuFault.h) ----
static uint32_t faultMs(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return static_cast<uint32_t>(ns / 1000000ULL);
}

struct DisplayBank {
    uint32_t rd(uint32_t off) { return mmioRd32(gDir.smmu, gDir.cbOff + off); }
    void wr(uint32_t off, uint32_t v) { mmioWr32(gDir.smmu, gDir.cbOff + off, v); }
};

static bool faultKeep(void) { return gCb3Lock && __atomic_load_n(&gFaultKeep, __ATOMIC_ACQUIRE) != 0u; }

// Before each flip of either display: both fetch through the same bank, the address says whose fault it was. Thread context.
__attribute__((noinline))
static void noteFault(void) {
    using namespace opd2515_dpufault;
    DisplayBank bank;
    if (__atomic_load_n(&gFaultTest, __ATOMIC_ACQUIRE) == 0u && (bank.rd(kFsr) & kFsrFaults) == 0u) return;
    IOLockLock(gCb3Lock);
    Fault f = take(bank);
    const bool pretended = f.fsr == 0u && gFaultTest != 0u;
    if (pretended) {
        __atomic_store_n(&gFaultTest, gFaultTest - 1u, __ATOMIC_RELEASE);
        f = {1u << 1, gFaultTestExternal ? kDpoDirBase : gDir.lastIova};
    }
    const bool external = within(f, kDpoDirBase, kDpoIova + 2ULL * kDpoHalfBytes);
    State &s = external ? gDpoFaults : gPanelFaults;
    const bool ended = f.fsr != 0u && note(s, faultMs());
    const uint32_t seen = s.seen, mode = s.mode;
    IOLockUnlock(gCb3Lock);
    if (f.fsr == 0u) return;  // the other display's flip took it
    if (tell(seen))
        sm8845_usbcon_printf("\r\n[dpu] SMMU fault #%u (%s%s): FSR=0x%08x at 0x%llx, cleared\r\n", seen, external ? "dpout" : "panel",
                             pretended ? ", test" : "", f.fsr, static_cast<unsigned long long>(f.address));
    if (ended)
        sm8845_usbcon_printf("\r\n[dpu] run of SMMU faults: %s to CPU copy, %s\r\n", external ? "dpout" : "panel",
                             mode != kOff ? "for 5 s" : external ? "until replug" : "until restart");
}

// Asked by NativeLegacyDisplay before each picture. false = copy it into the framebuffer that is always mapped. While copies are shown nothing
// flips, so the fault that the last direct picture may still cause is cleared here.
static bool directOk(opd2515_dpufault::State &s) {
    if (!faultKeep() || __atomic_load_n(&s.mode, __ATOMIC_ACQUIRE) == opd2515_dpufault::kDirect) return true;
    {
        const MdssUse use;
        if (use.ok) noteFault();
    }
    IOLockLock(gCb3Lock);
    const bool ok = opd2515_dpufault::mayShow(s, faultMs());
    IOLockUnlock(gCb3Lock);
    return ok;
}

bool opd2515_dpu_direct_ok(void) { return directOk(gPanelFaults); }
bool opd2515_dpout_direct_ok(void) { return directOk(gDpoFaults); }

// The external display starts to show the desktop: what an earlier one did does not count.
static void dpoForgetFaults(void) {
    if (!gCb3Lock) return;
    IOLockLock(gCb3Lock);
    gDpoFaults = {opd2515_dpufault::kDirect, gDpoFaults.seen, gDpoFaults.pauses, 0u, 0u, 0u, 0u};
    IOLockUnlock(gCb3Lock);
}

bool opd2515_dpu_fault_keep_get(void) { return __atomic_load_n(&gFaultKeep, __ATOMIC_ACQUIRE) != 0u; }

// Every write forgets the pauses and the spent tries. The counts stay.
void opd2515_dpu_fault_keep_set(bool on) {
    using namespace opd2515_dpufault;
    if (!gCb3Lock) return;
    IOLockLock(gCb3Lock);
    __atomic_store_n(&gFaultTest, 0u, __ATOMIC_RELEASE);
    gPanelFaults = {kDirect, gPanelFaults.seen, gPanelFaults.pauses, 0u, 0u, 0u, 0u};
    gDpoFaults = {kDirect, gDpoFaults.seen, gDpoFaults.pauses, 0u, 0u, 0u, 0u};
    __atomic_store_n(&gFaultKeep, on ? 1u : 0u, __ATOMIC_RELEASE);
    DisplayBank bank;
    if (gDir.live && (bank.rd(kSctlr) & kSctlrM) != 0u) bank.wr(kSctlr, sctlrOn(on));
    IOLockUnlock(gCb3Lock);
}

// Lets the next flips, of either display, count a fault of this one each although there is none. No register is written for it.
bool opd2515_dpu_fault_inject(uint32_t flips, bool external) {
    if (flips != 0u && (!faultKeep() || (external && !opd2515_dpout_is_hw_on()))) return false;
    if (!gCb3Lock) return true;
    IOLockLock(gCb3Lock);
    gFaultTestExternal = external;
    __atomic_store_n(&gFaultTest, flips, __ATOMIC_RELEASE);
    IOLockUnlock(gCb3Lock);
    return true;
}

void opd2515_dpu_fault_format(char *buf, uint32_t cap) {
    static const char *const kModes[] = {"direct", "paused", "off"};
    const auto &p = gPanelFaults;
    const bool bank = gDir.smmu && gDir.cbOff;
    (void)snprintf(buf, cap, "keep=%u live=%u mode=%s faults=%u pauses=%u tries=%u/%u ended=%u dpout_mode=%s dpout_faults=%u dpout_ended=%u test=%u sctlr=0x%x fsr=0x%x",
                   opd2515_dpu_fault_keep_get() ? 1u : 0u, gDir.live ? 1u : 0u, kModes[p.mode % 3u], p.seen, p.pauses, p.tries,
                   opd2515_dpufault::kTries, gDir.faultCount, kModes[gDpoFaults.mode % 3u], gDpoFaults.seen, gDpoFaults.pauses, gFaultTest,
                   bank ? mmioRd32(gDir.smmu, gDir.cbOff) : 0u, bank ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u);
}

// While the display has no power the picture is only remembered.
bool opd2515_dpu_flip(uint32_t iova, uint32_t stride) {
    if (!gDir.live) return false;
    const uint32_t useStride = (stride >= kPanelStride && stride <= 16384u) ? (stride & 0xffffu) : kPanelStride;
    uint32_t fsr = 0u;
    const auto faulted = [&fsr] {
        const bool keep = faultKeep();
        if (keep) noteFault();  // the picture goes on; a run of faults shows in opd2515_dpu_direct_ok
        fsr = keep ? 0u : mmioRd32(gDir.smmu, gDir.cbOff + 0x58u);
        return (fsr & kFsrFault) != 0u;
    };
    if (gPicture.flip(gMdss, iova, useStride, faulted, showPicture) == opd2515_dispgate::kFaulted) {
        gDir.faultCount++;
        sm8845_usbcon_printf(
            "\r\n[dpu] DIRECT FAULT on flip #%u: CB%u FSR=0x%08x FAR=0x%08x%08x -> rolling back to CPU copy\r\n",
            gDir.flipCount, gDir.bank, fsr,
            mmioRd32(gDir.smmu, gDir.cbOff + 0x64u), mmioRd32(gDir.smmu, gDir.cbOff + 0x60u));
        opd2515_dpu_direct_undo();
        if (bankTranslates())
            sm8845_usbcon_printf("\r\n[dpu] CB%u translation left on: the pipes may still read the scan-out addresses\r\n", gDir.bank);
        return false;
    }
    gDir.flipCount++;
    gDir.lastIova = iova;
    gDir.lastStride = useStride;
    return true;
}

bool opd2515_dpu_flushed(void) {
    const MdssUse use;
    if (!gDir.live || !gDir.mdss || !use.ok) return true;
    // While panel is in DSI ULPS during the initial 3 s lock-transition grace window,
    // DPU scanout is halted (no TE to clear CTL_FLUSH), so retire immediately to let
    // SACSwitchToLoginWindow() + OPDUnlockPlugin render the lock UI before wake.
    if (__atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE) != 0u && !opd2515_buttons_is_sleep_paced()) {
        return true;
    }
    return (mmioRd32(gDir.mdss, kCtl0FlushOff) & kFlushMask) == 0u;
}

void dpoEmergencyKill(bool quiet);

void opd2515_dpu_direct_undo(void) {
    (void)opd2515_disp::vblankSuspendAndDrain(&gVblank);
    dpoEmergencyKill(true);
    if (!gDir.live) return;
    gDir.live = false;
    __atomic_store_n(&native_ufs_dpu_state, 0u, __ATOMIC_RELEASE);
    // Also called just before every restart. Without power the pipes fetch nothing, and a store to them would never end.
    const MdssUse use;
    if (gDir.mdss && use.ok) gMask.leave();
    const uint32_t frame = gDir.mdss && use.ok ? mmioRd32(gDir.mdss, kIntf1Frame) : 0u;
    const bool left = gDir.mdss && use.ok && pipesToPanel(true);
    if (!gDir.smmu || !gDir.cbOff) return;
    // Without translation the scan-out addresses are the firmware's memory, so it goes off only once nothing reads them: the pipes left them, or
    // no frame went out during the wait (ULPS, the panel asleep, a restart with the screen off) and the next one takes the flush at its start.
    // Otherwise, and without power, it stays on: its tables map the boot loader's framebuffer, and a fault outstanding is cleared so that
    // the framebuffer can be fetched.
    if (left || (gDir.mdss && use.ok && mmioRd32(gDir.mdss, kIntf1Frame) == frame)) restoreBank();
    else mmioWr32(gDir.smmu, gDir.cbOff + 0x58u, mmioRd32(gDir.smmu, gDir.cbOff + 0x58u));
}

int opd2515_dpu_vblank_register(void (*cb)(void *), void *ctx) {
    return opd2515_disp::vblankRegister(&gVblank, cb, ctx);
}

void opd2515_dpu_vblank_arm(bool enable) {
    opd2515_disp::vblankArm(&gVblank, enable);
}

bool opd2515_dpu_vblank_teardown(void) {
    return opd2515_disp::vblankUnregisterAndDrain(&gVblank);
}

uint64_t opd2515_dpu_vblank_last_abs(void) {
    return opd2515_disp::vblankLastAbs(&gVblank);
}

void opd2515_dpu_get_telemetry(Opd2515DpuTelemetry *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->directLive = gDir.live ? 1u : 0u;
    const auto levels = gBacklightState.read();
    out->blPct     = static_cast<uint8_t>(levels.percent);
    out->blLevel   = static_cast<uint16_t>(levels.target);
    const MdssUse use;
    out->intfFrame = gDir.mdss && use.ok ? mmioRd32(gDir.mdss, kIntf1Frame) : 0u;
    out->cb3Fsr    = (gDir.smmu && gDir.cbOff) ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
    out->flips     = gDir.flipCount;
    out->faults    = gDir.faultCount + gPanelFaults.seen;
}

// The level macOS asked for (Opd2515Backlight). While the display is off it is only kept: the wake sends it. blank:
// macOS's zero, which the panel shows but the wake does not restore.
void opd2515_dpu_set_backlight_dbv(uint32_t requested, bool blank) {
    const uint32_t level = opd2515_bl::clampDbv(requested);
    const bool changed = gBacklightState.request(level, blank);
    if (changed) __atomic_store_n(&gBlRetry, 0u, __ATOMIC_RELEASE);
    // Pairs with the fence in opd2515_dpu_screen_on_done: either this request sees the display on and sends,
    // or the screen-on path sees this level and sends it.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const bool off = opd2515_buttons_is_screen_off() != 0;
    if (off) return;
    const uint32_t action = opd2515_bl::sendsLevel(changed, off) ? kMaskBlSet : takeBlRetry(level);
    if (action & kMaskBlSet) __atomic_store_n(&gRefreshHoldNs, nowNs(), __ATOMIC_RELEASE);
    if (action) launchWorker(action);
}

// The display counts as on (Opd2515Buttons cleared gScreenOff). A request kept while the panel was coming on goes out now.
void opd2515_dpu_screen_on_done(void) {
    const uint32_t sent = __atomic_exchange_n(&gBlWakeSent, 0u, __ATOMIC_ACQ_REL);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!opd2515_bl::resendsAfterWake(sent, gBacklightState.read().target)) {
        // Use the same worker as slider changes so registry writes run in order and outside the screen lock.
        if (sent && sent == __atomic_load_n(&gBlRestored, __ATOMIC_ACQUIRE)) launchWorker(kMaskBlPublish);
        return;
    }
    __atomic_store_n(&gRefreshHoldNs, nowNs(), __ATOMIC_RELEASE);
    launchWorker(kMaskBlSet);
}

uint32_t opd2515_dpu_get_backlight_dbv(void) {
    return opd2515_bl::clampDbv(gBacklightState.read().target);
}

uint32_t opd2515_dpu_get_sent_backlight_dbv(void) {
    return __atomic_load_n(&gBlSentDbv, __ATOMIC_ACQUIRE);
}

int opd2515_dpu_get_backlight_pct(void) {
    int32_t pct = gBacklightState.read().percent;
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    return pct;
}

bool opd2515_dpu_panel_transition(bool sleep, uint64_t epoch) {
    return runDsiPanelSleep(sleep, epoch);
}

void opd2515_dpu_set_panel_sleep(int sleep) {
    runDsiPanelSleep(sleep != 0, 0); // LPM stress test and `dpu cold test`, outside the button state machine
}

// ---- The display without power (Opd2515DispCold.cpp) ----

static void bankBack(void);
static void reopenLocked(void);
static void builtLocked(void);

// Switches it off, only while the panel sleeps and its lanes rest. 0 = off, opd2515_dpu_power_back() is owed. -1..-3: as the store answered,
// the display is on; -3 also: the panel does not rest. -4: half off, nobody may touch it, power_back is owed. -5: an external display is on.
// -6: somebody was still inside.
int opd2515_dpu_power_save(void) {
    // "Screen off" only asks the external display's threads to stop, and a sleep from the menu follows at once.
    if (!gDsiLock) return -1;
    int rc = externalIdle() ? 0 : -5;
    for (uint32_t ms = 0u; rc != 0 && ms < 2000u; ms += 10u) {
        IOSleep(10);
        if (externalIdle()) rc = 0;
    }
    if (rc != 0) return rc;
    IOLockLock(gDsiLock);
    if (opd2515_dispgate::isClosed(gMdss)) {
        IOLockUnlock(gDsiLock);
        return -4;   // still off: the last rebuild failed
    }
    rc = -3;
    if (gPanelAsleep && gDir.live && opd_idle::fiveLanes(__atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE))) {
        opd2515_dispgate::close(gMdss);
        for (uint32_t ms = 0u; ms < 100u && !opd2515_dispgate::isEmpty(gMdss); ++ms) IOSleep(1);   // a flip under way ends
        IODelay(200);
        if (!opd2515_dispgate::isEmpty(gMdss)) rc = -6;
        else rc = opd2515_dpout_is_hw_on() ? -5 : opd2515_dispcold_save();   // a stream could start until the gate was shut
        __atomic_store_n(&gCold, rc == 0 ? 1u : 0u, __ATOMIC_RELEASE);
        if (rc == -3) {   // off for a moment and built up again
            bankBack();
            builtLocked();
        }
        if (rc != 0 && rc != -4) reopenLocked();
    }
    IOLockUnlock(gDsiLock);
    if (rc != 0 && rc != -4) opd2515_dp_rest_end();
    return rc;
}

// True while the display is off in order: neither its clocks nor its power rail are needed. Holds until the panel is woken or
// opd2515_dpu_power_back() is called; opd2515_buttons_screen_hold_off() keeps the former away.
bool opd2515_dpu_is_cold(void) { return __atomic_load_n(&gCold, __ATOMIC_ACQUIRE) != 0u; }

// The translation setup of the display's own bank. With translation off, the next fetch would go to the firmware's memory and restart the tablet.
static void bankBack(void) {
    if (!gDir.live || !gDir.smmu || !gDir.cbOff || !gCb3Lock) return;
    const uint32_t want[6][2] = {{0x10u, kTcr2_40Bit}, {0x20u, static_cast<uint32_t>(gDir.tablesPa)},
                                 {0x24u, static_cast<uint32_t>(gDir.tablesPa >> 32) | (kDispAsid << 16)},
                                 {0x30u, gDir.va64 ? kTcr32Bit : kTcrLpae}, {0x38u, kMair0}, {0x3cu, 0u}};
    IOLockLock(gCb3Lock);
    uint32_t n = 0u;
    for (uint32_t i = gDir.va64 ? 0u : 1u; i < 6u; ++i) {
        const uint32_t known = i == 0u ? 0x38007u : ~0u;   // TCR2 reads back with bits of its own
        if ((mmioRd32(gDir.smmu, gDir.cbOff + want[i][0]) & known) == (want[i][1] & known)) continue;
        mmioWr32(gDir.smmu, gDir.cbOff + want[i][0], want[i][1]);
        ++n;
    }
    cbTlbAll(true);
    const uint32_t fsr = mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) & kFsrFault;   // of the switching itself, not of a picture
    if (fsr) mmioWr32(gDir.smmu, gDir.cbOff + 0x58u, fsr);
    const uint32_t on = opd2515_dpufault::sctlrOn(faultKeep()), known = ~(1u << 12);   // ASIDPNE does not read back
    if ((mmioRd32(gDir.smmu, gDir.cbOff + 0x00u) & known) != (on & known)) {
        mmioWr32(gDir.smmu, gDir.cbOff + 0x00u, on);
        ++n;
    }
    IOLockUnlock(gCb3Lock);
    if (n || fsr) sm8845_usbcon_printf("\r\n[dpu] display bank: %u words written again, FSR=0x%08x cleared\r\n", n, fsr);
}

// A picture and a change of the mappings that came in while the gate was shut were kept out.
static void reopenLocked(void) {
    opd2515_dispgate::reopen(gMdss, [] { cbTlbAll(); }, [] {
        if (gDir.live) gPicture.again(showPicture);   // the newest one, not the stored one
        else if (gDir.mdss) {   // direct scan-out ended meanwhile, and could not put these two back itself
            gMask.leave();
            (void)pipesToPanel(false);
        }
    });
}

static void builtLocked(void) {
    if (gDir.live) gMask.back();   // its units lost it with the power; the flush waits for the first picture after the panel's wake
    gColdFaults = gPanelFaults.seen + gDir.faultCount;
    gRebuilt = true;
    __atomic_store_n(&gWakeMiss, 0u, __ATOMIC_RELEASE);
}

// Everything as before opd2515_dpu_power_save(), with the lanes at rest; the panel's wake goes on from there as always. Under gDsiLock.
static int powerBackLocked(void) {
    if (!opd2515_dispgate::isClosed(gMdss)) return 0;
    __atomic_store_n(&gCold, 0u, __ATOMIC_RELEASE);
    bankBack();
    int rc = opd2515_dispcold_restore();
    for (uint32_t again = 0u; rc < 0 && again < 3u; ++again) {
        IOSleep(20);
        rc = opd2515_dispcold_restore();
    }
    if (rc < 0) return rc;
    builtLocked();
    reopenLocked();
    opd2515_dp_rest_end();
    return rc;
}

// 1 = rebuilt, 0 = it was on, negative = still off.
int opd2515_dpu_power_back(void) {
    if (!gDsiLock) return 0;
    IOLockLock(gDsiLock);
    const int rc = powerBackLocked();
    const bool wake = rc >= 0 && gWakeOwed;
    IOLockUnlock(gDsiLock);
    if (rc != 0) sm8845_usbcon_printf("\r\n[dpu] display power back: rc=%d\r\n", rc);
    // The button path can finish before power returns. Complete the deferred
    // restore here if the button path has already marked the display on.
    if (wake && runDsiPanelSleep(false, 0, true) && !opd2515_buttons_is_screen_off())
        opd2515_dpu_screen_on_done();
    return rc;
}

bool opd2515_dpu_panel_mask_get(void) { return __atomic_load_n(&gMask.on, __ATOMIC_ACQUIRE); }

// 0 = as asked. -1: no direct scan-out. -2: the display has no power just now. -3: refused or not taken, the format function tells why.
int opd2515_dpu_panel_mask_set(bool on) {
    using namespace opd2515_mask;
    int rc = -1;
    if (gDsiLock) IOLockLock(gDsiLock);   // the power goes and comes back under it
    if (gDir.live && gDir.mdss) {
        const MdssUse use;
        const Result r = use.ok ? gMask.set(on, !gPanelAsleep) : kNever;
        rc = !use.ok ? -2 : r == (on ? kActive : kPutAway) ? 0 : -3;
    }
    if (gDsiLock) IOLockUnlock(gDsiLock);
    return rc;
}

__attribute__((noinline)) void opd2515_dpu_panel_mask_format(char *buf, uint32_t cap) {
    using namespace opd2515_mask;
    uint32_t live[4] = {};
    const MdssUse use;
    const bool read = gDir.live && gDir.mdss && use.ok;
    for (uint32_t i = 0; read && i < 4u; ++i) live[i] = mmioRd32(gDir.mdss, kRc[i / 2u] + (i % 2u ? kConfig : kIdle));
    (void)snprintf(buf, cap, "on=%u state=\"%s\" odd=0x%05x:0x%08x writes=%u write_us=%u live=%u rc0=0x%08x/0x%x rc1=0x%08x/0x%x", gMask.on ? 1u : 0u, kResults[gMask.last],
                   gMask.oddAt, gMask.oddValue, gMask.writes, gMask.writeUs, read ? 1u : 0u, live[0], live[1], live[2], live[3]);
}

// opd2515_dispcold::Miss of the panel's first wake after the last rebuild; 0 also before that wake.
uint32_t opd2515_dpu_wake_miss(void) { return __atomic_load_n(&gWakeMiss, __ATOMIC_ACQUIRE); }

// Pulses of the panel counted by the display in this time; 0 without a picture.
uint32_t opd2515_dpu_frames(uint32_t ms) {
    const uint32_t before = vblankRdMdss(nullptr, kIntf1Frame);
    IOSleep(ms);
    return vblankRdMdss(nullptr, kIntf1Frame) - before;
}

// Fault status of the display's bank; bit 0: a flip has counted and cleared a fault since the display came back.
uint32_t opd2515_dpu_cold_fault(void) {
    return (gPanelFaults.seen + gDir.faultCount != gColdFaults ? 1u : 0u) | (gDir.smmu && gDir.cbOff ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) & kFsrFault : 0u);
}

// Sets the rate macOS uses. True when the panel runs at it, or will after its wake; false leaves the previous rate in place.
bool opd2515_dpu_set_fps(uint32_t hz) {
    if (!opd2515_disp::findModeByHz(hz)) return false;
    if (__atomic_load_n(&gFpsSelected, __ATOMIC_ACQUIRE) == hz) return true;
    return runDsiFpsSwitch(hz, false);
}

// The built-in panel, once its vsync timer runs: whether it offers ProMotion, and how to publish its IOMFBDisplayRefresh when the
// ProMotion state changes outside setDigitalOutMode (which publishes it itself).
void opd2515_dpu_variable_attach(bool allowed, void (*publish)(void *), void *display) {
    if (gDsiLock) IOLockLock(gDsiLock);
    gVariableAllowed = allowed;
    const bool changed = setVariableLocked(opd2515_disp::variableActive(__atomic_load_n(&gPromotionReport, __ATOMIC_ACQUIRE) != 0u,
                                                                        allowed, __atomic_load_n(&gFpsSelected, __ATOMIC_ACQUIRE)));
    if (gDsiLock) IOLockUnlock(gDsiLock);
    __atomic_store_n(&gVariableDisplay, display, __ATOMIC_RELEASE);
    __atomic_store_n(&gVariablePublish, publish, __ATOMIC_RELEASE);
    if (changed) {
        publishVariable();
        kickRefresh();
    }
}

// kern.opd2515.promotion, written by opd-unlockd (root only): whether the current macOS mode of the built-in display is the
// variable-rate one. A report of ProMotion at another selected rate is dropped. Off brings a lowered panel back to the
// selected rate.
void opd2515_dpu_promotion_report(bool on) {
    if (gDsiLock) IOLockLock(gDsiLock);
    const uint32_t selected = __atomic_load_n(&gFpsSelected, __ATOMIC_ACQUIRE);
    const bool accepted = opd2515_disp::acceptVariableReport(on, selected);
    __atomic_store_n(&gPromotionReport, accepted ? 1u : 0u, __ATOMIC_RELEASE);
    const bool changed = setVariableLocked(opd2515_disp::variableActive(accepted, gVariableAllowed, selected));
    if (gDsiLock) IOLockUnlock(gDsiLock);
    if (changed) {
        publishVariable();
        kickRefresh();
    }
}

bool opd2515_dpu_promotion_reported(void) {
    return __atomic_load_n(&gPromotionReport, __ATOMIC_ACQUIRE) != 0u;
}

// Whether ProMotion is in effect: reported by opd-unlockd and the selected rate is the variable-rate mode's timing.
bool opd2515_dpu_get_variable(void) {
    return __atomic_load_n(&gFpsVariable, __ATOMIC_ACQUIRE) != 0u;
}

// The rate of the macOS display mode. The panel can be below it, see opd2515_dpu_get_panel_fps().
uint32_t opd2515_dpu_get_fps(void) {
    uint32_t hz = __atomic_load_n(&gFpsSelected, __ATOMIC_ACQUIRE);
    return hz ? hz : 120u;
}

uint32_t opd2515_dpu_get_panel_fps(void) {
    uint32_t hz = __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE);
    return hz ? hz : 120u;
}

uint32_t opd2515_dpu_fps_epoch(void) { return __atomic_load_n(&gFpsEpoch, __ATOMIC_ACQUIRE); }

// Input has stored its time before this call. Pairs with the fence in refreshWork().
void opd2515_dpu_refresh_activity(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gRefreshLow, __ATOMIC_ACQUIRE)) kickRefresh();
}

// Called on the display's work loop for each accepted frame of the built-in panel.
void opd2515_dpu_refresh_note_frame(uint64_t nowAbs) {
    static opd2515_refresh::FrameCadence cadence;
    if (!__atomic_load_n(&gRefreshMode, __ATOMIC_ACQUIRE)) return;
    const uint64_t now = absToNs(nowAbs);
    if (!cadence.note(now)) return;
    __atomic_store_n(&gRefreshFramesNs, now, __ATOMIC_RELEASE);
    opd2515_dpu_refresh_activity();
}

uint32_t opd2515_dpu_auto_refresh_get(void) { return __atomic_load_n(&gRefreshMode, __ATOMIC_ACQUIRE); }

bool opd2515_dpu_auto_refresh_set(uint32_t mode) {
    if (mode > opd2515_refresh::kModeObserve || !gDsiLock || !gRefreshCall) return false;
    IOLockLock(gDsiLock);
    gRefresh.mode = mode;
    gRefresh.failures = 0u;
    gRefresh.halted = false;
    gMergeOff = gMergeBad;
    gRefresh.dropNotBeforeNs = 0u;
    gRefresh.raiseNotBeforeNs = 0u;
    __atomic_store_n(&gRefreshMode, mode, __ATOMIC_RELEASE);
    IOLockUnlock(gDsiLock);
    kickRefresh();
    return true;
}

uint32_t opd2515_dpu_auto_refresh_get_idle_ms(void) {
    return static_cast<uint32_t>(gRefresh.idleNs / opd2515_refresh::kMs);
}

bool opd2515_dpu_auto_refresh_set_idle_ms(uint32_t ms) {
    if (!opd2515_refresh::validIdleMs(ms) || !gDsiLock) return false;
    IOLockLock(gDsiLock);
    gRefresh.idleNs = ms * opd2515_refresh::kMs;
    IOLockUnlock(gDsiLock);
    kickRefresh();
    return true;
}

// Read without gDsiLock: a panel transition holds it for hundreds of milliseconds.
__attribute__((noinline))
void opd2515_dpu_auto_refresh_format(char *buf, uint32_t cap) {
    static const char *const kGapNames[] = { "edge", "never_busy", "always_busy", "missed" };
    const RefreshStats &st = gRefreshStats;
    int n = snprintf(buf, cap, "mode=%u variable=%u reported=%u halted=%u selected=%u panel=%u drops=%u raises=%u drop_fail=%u "
                     "raise_fail=%u verify_fail=%u dma_fail=%u",
                     gRefresh.mode, __atomic_load_n(&gFpsVariable, __ATOMIC_ACQUIRE),
                     __atomic_load_n(&gPromotionReport, __ATOMIC_ACQUIRE), gRefresh.halted ? 1u : 0u,
                     opd2515_dpu_get_fps(), opd2515_dpu_get_panel_fps(),
                     st.drops, st.raises, st.dropFails, st.raiseFails, st.verifyFails, st.dmaFails);
    if (n < 0 || static_cast<uint32_t>(n) >= cap) return;
    const int m = snprintf(buf + n, cap - static_cast<uint32_t>(n),
                   " no_gap=%u overrun=%u observed=%u last_gap=%s gap_us=%u min_gap_us=%u batch_us=%u/%u raise_us=%u/%u",
                   st.noGap, st.overruns, st.observed, kGapNames[st.lastGap & 3u], st.gapUs, st.minGapUs,
                   st.batchUs, st.maxBatchUs, st.raiseUs, st.maxRaiseUs);
    if (m < 0 || static_cast<uint32_t>(n + m) >= cap) return;
    (void)snprintf(buf + n + m, cap - static_cast<uint32_t>(n + m), " merged=%u split=%u merge_fail=%u merge=%u late_seen=%u trig=0x%x",
                   st.merged, st.split, st.mergeFails, gMergeOff ? 0u : 1u, st.lateSeen, st.trigCtl);
}

bool opd2515_dpu_fps_check_run(void) {
    if (!gDsiLock || !gDir.live || opd2515_buttons_is_screen_off()) return false;
    IOLockLock(gDsiLock);
    volatile uint8_t *dsi = nullptr, *pkt = nullptr;
    IOMemoryMap *dsiMap = gPanelAsleep ? nullptr : mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    IOMemoryMap *pktMap = dsiMap ? mapMmio(kDsiPktPhys, 0x1000u, &pkt) : nullptr;
    const bool run = pktMap != nullptr;
    if (run) {
        gRefreshVerify.stage = 0u;
        runFpsCheckLocked(dsi, pkt);
        startRefreshVerifyLocked();
        pktMap->release();
    }
    if (dsiMap) dsiMap->release();
    IOLockUnlock(gDsiLock);
    if (run) kickRefresh();
    return run;
}

uint32_t opd2515_dpu_fps_check_get(void) { return static_cast<uint32_t>(gFpsCheck.result); }

__attribute__((noinline))
void opd2515_dpu_fps_check_format(char *buf, uint32_t cap) {
    static const char *const kNames[] = { "not_run", "match", "mismatch", "unreadable", "failed" };
    const auto &c = gFpsCheck;
    const auto word = [](const opd2515_disp::FpsSpotValues &s) {
        return (static_cast<uint32_t>(s.v[0]) << 16) | (static_cast<uint32_t>(s.v[1]) << 8) | s.v[2];
    };
    (void)snprintf(buf, cap, "result=%s step=%u/4 power=0x%02x raw=0x%08x split60=%06x split144=%06x merged60=%06x merged144=%06x",
                   kNames[static_cast<uint32_t>(c.result) % 5u], c.step, c.power, c.raw,
                   word(c.split[0]), word(c.split[1]), word(c.merged[0]), word(c.merged[1]));
}

void opd2515_dpu_probe_init(void) {
    if (!gDsiLock) gDsiLock = IOLockAlloc();
    if (!gCb3Lock) gCb3Lock = IOLockAlloc();
    if (!gVblankSpinLock) gVblankSpinLock = IOSimpleLockAlloc();
    unsigned bootHz = 120u;
    if (PE_parse_boot_argn("vsync", &bootHz, sizeof(bootHz)) && opd2515_disp::findModeByHz(bootHz)) {
        __atomic_store_n(&gFpsSelected, bootHz, __ATOMIC_RELEASE);
        __atomic_store_n(&gFpsCur, bootHz, __ATOMIC_RELEASE);
    }
    if (!gRefreshCall) {
        gRefreshCall = thread_call_allocate_with_options(refreshWork, nullptr, THREAD_CALL_PRIORITY_KERNEL_HIGH,
                                                         THREAD_CALL_OPTIONS_ONCE);
    }
    sm8845_usbcon_register_cmd(opd2515DpuUsbconCmd);
    sm8845_usbcon_register_reset_hook(opd2515_dpu_direct_undo);
    uint32_t level = 0;
    if (PE_parse_boot_argn("dpuprobe", &level, sizeof(level)) && level >= 1) {
        launchWorker(kMaskAll);
    }
}

// ===========================================================================
// DPU 13.0 Second Display Pipeline for DP Alt-Mode (`CTL_1` / `DMA_0` / `LM_4` / `INTF_0`)
// Uses CB3 `kDpoIova = 0x88000000` (2 x 32 MiB halves, zero SMR/S2CR writes).
// ===========================================================================
namespace {

struct DpoState {
    bool                 inited;
    IOLock              *lock;
    IOLock              *flipLock;   // leaf lock: ONLY opd2515_dpout_flip & hwOn=0 transition (strict DAG)
    volatile uint32_t    wantMode;   // 0=off, 1=macOS desktop, 2=RAM 8-bar test pattern
    volatile uint32_t    hwOn;
    volatile uint32_t    killed;
    bool                 plugged;
    uint32_t             activeHalf;
    uint32_t             seq;
    uint32_t             failedSeq;
    uint32_t             failedWant;
    uint32_t             underCnt;
    uint32_t             lastFrame;
    uint32_t             directFlips;
    uint32_t             directFaults;
    uint32_t             lastIova;
    uint32_t             lastStride;
    uint32_t             lastDstX, lastDstY, lastDstW, lastDstH;
    uint32_t             jn;
    uint32_t             jo[kDpoJournalCap];
    uint32_t             jv[kDpoJournalCap];
    IOBufferMemoryDescriptor *testBuf;
    IOMemoryMap         *testMap;
    uint64_t            *pages;      // kDpoPagesMax entries (allocated lazily on start)
    Opd2515DpLink        curLink;
    Opd2515DpLink        newLink;
    void                *dispCtx;
    opd2515_dpo_prep_t   dispPrep;
    opd2515_dpo_plug_t   dispPlug;
};

static DpoState gDpo = {};

__attribute__((noinline))
uint32_t dpoMapHalf(uint32_t half, const uint64_t *pages, uint32_t count) {
    if (!gDir.live || half > 1u || count > kDpoPagesMax) return 0u;
    if (gCb3Lock) IOLockLock(gCb3Lock);
    uint64_t *l3 = ptPage(3u + kSlotL3Count + kDpoDirL3Count) + static_cast<size_t>(half) * kDpoPagesMax;
    for (uint32_t i = 0u; i < kDpoPagesMax; ++i) {
        l3[i] = (pages && i < count) ? pteLeafRo(pages[i]) : 0ULL;
    }
    cleanDcacheRange(l3, static_cast<size_t>(kDpoPagesMax) * sizeof(uint64_t));
    cbTlbAll();
    if (gCb3Lock) IOLockUnlock(gCb3Lock);
    return kDpoIova + half * kDpoHalfBytes;
}

__attribute__((noinline))
void dpoJournalWrite(uint32_t off, uint32_t val) {
    const uint32_t was = mmioRd32(gDir.mdss, off);
    uint32_t i = 0u;
    for (; i < gDpo.jn && gDpo.jo[i] != off; ++i) {}
    if (i == gDpo.jn) {
        if (gDpo.jn >= kDpoJournalCap) {
            sm8845_usbcon_printf("[dpout] journal full at +0x%05x\r\n", off);
            return;
        }
        gDpo.jo[i] = off;
        gDpo.jv[i] = was;
        gDpo.jn++;
    }
    mmioWr32(gDir.mdss, off, val);
}

__attribute__((noinline))
void dpoUndoJournal(bool quiet) {
    const uint32_t n = gDpo.jn;
    for (uint32_t i = gDpo.jn; i-- > 0u; ) {
        mmioWr32(gDir.mdss, gDpo.jo[i], gDpo.jv[i]);
    }
    gDpo.jn = 0u;
    mmioWr32(gDir.mdss, kDpoCtl1Off + 0x110u, 1u);
    mmioWr32(gDir.mdss, kDpoCtl1Off + 0x018u, kDpoFlushMask);
    if (!quiet) {
        sm8845_usbcon_printf("[dpout] undo: %u regs restored, CTL_1 flushed\r\n", n);
    }
}

__attribute__((noinline))
bool dpoCheckBusy() {
    for (uint32_t c = 0u; c < 6u; ++c) {
        const uint32_t b     = 0x20000u + c * 0x1000u;
        const uint32_t intf  = mmioRd32(gDir.mdss, b + 0xf4u);
        const uint32_t layer = mmioRd32(gDir.mdss, b + 0x130u);
        const uint32_t pipe  = mmioRd32(gDir.mdss, b + 0x12cu);
        const uint32_t fetch = mmioRd32(gDir.mdss, b + 0xfcu);
        if (intf == ~0u || (intf & 1u) || (layer & (1u << kDpoLmIdx)) ||
            ((pipe | fetch) & (1u << kDpoPipeIdx)) ||
            (c == 1u && (intf | layer | pipe | fetch) != 0u)) {
            sm8845_usbcon_printf("[dpout] REFUSED: CTL%u busy (intf=0x%x layer=0x%x pipe=0x%x fetch=0x%x)\r\n",
                                 c, intf, layer, pipe, fetch);
            return true;
        }
    }
    if (mmioRd32(gDir.mdss, kDpoIntf0Off) & 1u) {
        sm8845_usbcon_printf("[dpout] REFUSED: INTF_0 already enabled\r\n");
        return true;
    }
    return false;
}

__attribute__((noinline))
void dpoFreeTestBuf() {
    if (gDpo.testMap) { gDpo.testMap->release(); gDpo.testMap = nullptr; }
    if (gDpo.testBuf) { gDpo.testBuf->release(); gDpo.testBuf = nullptr; }
    if (gDir.live) (void)dpoMapHalf(0u, nullptr, 0u);
}

__attribute__((noinline))
uint32_t dpoBuildColorBars(uint32_t w, uint32_t h) {
    static constexpr uint32_t kBars[8] = {
        0xffffffffu, 0xffffff00u, 0xff00ffffu, 0xff00ff00u,
        0xffff00ffu, 0xffff0000u, 0xff0000ffu, 0xff000000u,
    };
    dpoFreeTestBuf();
    const uint64_t bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ULL;
    if (bytes == 0ULL || bytes > kDpoHalfBytes || !gDpo.pages) return 0u;
    gDpo.testBuf = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, static_cast<vm_size_t>(bytes), PAGE_SIZE);
    if (!gDpo.testBuf) return 0u;
    gDpo.testMap = gDpo.testBuf->map();
    if (!gDpo.testMap || !gDpo.testMap->getVirtualAddress() || gDpo.testMap->getLength() < bytes) {
        dpoFreeTestBuf();
        return 0u;
    }
    uint32_t *px = reinterpret_cast<uint32_t *>(gDpo.testMap->getVirtualAddress());
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            const uint32_t g = (w > 1u) ? (x * 255u / (w - 1u)) : 0u;
            px[static_cast<uint64_t>(y) * w + x] =
                (x < 8u || y < 8u || x >= w - 8u || y >= h - 8u) ? 0xffffffffu
                : (y < (h * 3u) / 4u) ? kBars[(x * 8u) / w]
                : (0xff000000u | (g << 16) | (g << 8) | g);
        }
    }
    cleanDcacheRange(px, static_cast<size_t>(bytes));
    uint32_t n = 0u;
    for (IOByteCount off = 0u; off < bytes; ) {
        IOByteCount segLen = 0u;
        const addr64_t pa = gDpo.testMap->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & 0xfffu) || !segLen) { dpoFreeTestBuf(); return 0u; }
        for (IOByteCount at = 0u; at < segLen && off + at < bytes; at += 4096u) {
            if (n >= kDpoPagesMax) { dpoFreeTestBuf(); return 0u; }
            gDpo.pages[n++] = pa + at;
        }
        off += segLen;
    }
    return n;
}

__attribute__((noinline))
bool dpoStartPipeLocked(uint32_t half, uint32_t pageCount) {
    const MdssUse use;
    if (!use.ok) return false;
    if (!gDir.live || !gDir.mdss || !gDpo.pages) {
        sm8845_usbcon_printf("[dpout] REFUSED: CB3 direct scanout not live\r\n");
        return false;
    }
    const Opd2515DpMode &m = gDpo.curLink.modes[gDpo.curLink.chosen];
    const uint32_t w = m.hdisplay, h = m.vdisplay;
    const uint32_t size = (h << 16) | w;
    if (w == 0u || h == 0u || w > kDpoMaxWidth || m.interlaced ||
        static_cast<uint64_t>(w) * h * 4ULL > kDpoHalfBytes ||
        pageCount < (static_cast<uint64_t>(w) * h * 4ULL) / 4096ULL) {
        sm8845_usbcon_printf("[dpout] REFUSED: invalid mode %ux%u pages=%u\r\n", w, h, pageCount);
        return false;
    }
    if (dpoCheckBusy()) return false;

    const uint32_t iova = dpoMapHalf(half, gDpo.pages, pageCount);
    if (iova == 0u) return false;

    const opd2515_dp::DpoIntfTiming t = opd2515_dp::computeDpoIntfTiming(
        m.hdisplay, m.hfp, m.hsync, m.hbp,
        m.vdisplay, m.vfp, m.vsync, m.vbp,
        m.hsyncNeg, m.vsyncNeg, gDpo.curLink.wideBus != 0u);

    const uint32_t sb = kDpoDma0Off, r0 = sb + 0x1000u, lm = kDpoLm4Off, c1 = kDpoCtl1Off, in = kDpoIntf0Off;

    // 1. SSPP DMA_0 + REC0 (copy QoS & CDP from live VIG_0)
    dpoJournalWrite(sb + 0x10u, 0u);
    for (uint32_t q = 0x28u; q <= 0x38u; q += 4u) {
        dpoJournalWrite(sb + q, mmioRd32(gDir.mdss, kDpoVig0Off + q));
    }
    dpoJournalWrite(r0 + 0x00u, 0x000236ffu); // XRGB8888
    dpoJournalWrite(r0 + 0x04u, 0x03020001u); // BGRA unpack
    dpoJournalWrite(r0 + 0x08u, 0x80000000u); // PE_OVERRIDE
    dpoJournalWrite(r0 + 0x14u, size);
    dpoJournalWrite(r0 + 0x18u, 0u);
    dpoJournalWrite(r0 + 0x1cu, size);
    dpoJournalWrite(r0 + 0x20u, 0u);
    dpoJournalWrite(r0 + 0x24u, 0u);
    dpoJournalWrite(r0 + 0x28u, 0u);
    dpoJournalWrite(r0 + 0x40u, 0u);
    dpoJournalWrite(r0 + 0x44u, 0u);
    dpoJournalWrite(r0 + 0x4cu, iova);
    dpoJournalWrite(r0 + 0x50u, 0u);
    dpoJournalWrite(r0 + 0x54u, 0u);
    dpoJournalWrite(r0 + 0x58u, 0u);
    dpoJournalWrite(r0 + 0x5cu, w * 4u);
    dpoJournalWrite(r0 + 0x60u, 0u);
    dpoJournalWrite(r0 + 0x78u, mmioRd32(gDir.mdss, kVigRec0[0] + 0x78u)); // CDP_CNTL

    // 2. LM_4: single stage 0 = DMA_0, opaque
    dpoJournalWrite(lm + 0x00u, mmioRd32(gDir.mdss, lm) & ~(1u << 31));
    dpoJournalWrite(lm + 0x04u, size);
    dpoJournalWrite(lm + 0x14u, 0xc0c0u);
    dpoJournalWrite(lm + 0x1cu, 0u);
    dpoJournalWrite(lm + 0x20u, 0u);
    dpoJournalWrite(lm + 0x40u, 0x100u);
    dpoJournalWrite(lm + 0x44u, 0xc000u | kDpoPipeIdx);
    dpoJournalWrite(lm + 0x48u, 0x03ff0000u);
    for (uint32_t s = 1u; s <= 10u; ++s) {
        if (mmioRd32(gDir.mdss, lm + 0x44u + s * 0x30u) != 0xc0c0u) {
            dpoJournalWrite(lm + 0x44u + s * 0x30u, 0xc0c0u);
        }
    }

    // 3. INTF_0 timing engine (still disabled) + PP_4 mux
    dpoJournalWrite(in + 0x08u, t.hsync);
    dpoJournalWrite(in + 0x0cu, t.vper);
    dpoJournalWrite(in + 0x14u, t.vpw);
    dpoJournalWrite(in + 0x3cu, t.dhctl);
    dpoJournalWrite(in + 0x1cu, t.dvs);
    dpoJournalWrite(in + 0x24u, t.dve);
    dpoJournalWrite(in + 0x40u, t.dhctl);
    dpoJournalWrite(in + 0x2cu, t.avs);
    dpoJournalWrite(in + 0x34u, t.ave);
    dpoJournalWrite(in + 0x44u, 0u);
    dpoJournalWrite(in + 0x48u, 0xffu);
    dpoJournalWrite(in + 0x4cu, 0u);
    dpoJournalWrite(in + 0x50u, t.pol);
    dpoJournalWrite(in + 0xa8u, 3u);
    if (t.fetch) dpoJournalWrite(in + 0x170u, t.fetch);
    dpoJournalWrite(in + 0x04u,
                    (mmioRd32(gDir.mdss, in + 0x04u) & ~(1u << 31)) | (1u << 29) | (1u << 30) |
                    (t.fetch ? (1u << 31) : 0u));
    dpoJournalWrite(in + 0x90u, 0x213fu);
    dpoJournalWrite(in + 0x60u, t.cfg2);
    dpoJournalWrite(in + 0x64u, t.ddhctl);
    dpoJournalWrite(in + 0x68u, 0u);
    dpoJournalWrite(in + 0x25cu, (mmioRd32(gDir.mdss, in + 0x25cu) & ~0xfu) | kDpoLmIdx);

    // 4. CTL_1 video mode (NO CTL_START on DPU 13.0!) + flush + enable INTF_0 + switch DP off TPG
    dpoJournalWrite(c1 + 0x14u, 0xfu << 28);
    dpoJournalWrite(c1 + 0xf4u, 1u);
    dpoJournalWrite(c1 + 0xfcu, 1u << kDpoPipeIdx);
    dpoJournalWrite(c1 + 0x12cu, 1u << kDpoPipeIdx);
    dpoJournalWrite(c1 + 0x130u, 1u << kDpoLmIdx);
    mmioWr32(gDir.mdss, c1 + 0x110u, 1u);
    mmioWr32(gDir.mdss, c1 + 0x018u, kDpoFlushMask);

    const uint32_t f0 = mmioRd32(gDir.mdss, in + 0xacu);
    mmioWr32(gDir.mdss, in, 1u);
    __atomic_store_n(&gDpo.hwOn, 1u, __ATOMIC_RELEASE);
    gDpo.activeHalf = half;

    opd2515_dp_stream(true);

    uint32_t ms = 0u;
    for (; ms < 100u && (mmioRd32(gDir.mdss, c1 + 0x018u) & kDpoFlushMask); ++ms) {
        IOSleep(1);
    }
    const uint32_t f1  = mmioRd32(gDir.mdss, in + 0xacu);
    const uint32_t fsr = (gDir.smmu && gDir.cbOff) ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
    gDpo.lastFrame = f1;
    sm8845_usbcon_printf("[dpout] START %ux%u@%u half=%u iova=0x%08x flush=0x%08x(%ums) fr=%u->%u top=0x%08x cb3_fsr=0x%08x\r\n",
                         w, h, (m.vrefreshMhz + 500u) / 1000u, half, iova,
                         mmioRd32(gDir.mdss, c1 + 0x018u), ms, f0, f1,
                         mmioRd32(gDir.mdss, kDpoTopStatus), fsr);
    return true;
}

__attribute__((noinline))
bool dpoFlipHalfLocked(uint32_t half, uint32_t pageCount) {
    if (!gDir.live || !gDir.mdss || !gDpo.pages) return false;
    const uint32_t iova = dpoMapHalf(half, gDpo.pages, pageCount);
    if (iova == 0u) return false;
    const Opd2515DpMode &m = gDpo.curLink.modes[gDpo.curLink.chosen];
    const uint32_t w = m.hdisplay, h = m.vdisplay;
    const uint32_t size = (h << 16) | w;
    const uint32_t r0 = kDpoDma0Off + 0x1000u;
    const uint32_t dmaBit = 1u << 11;
    if (gDpo.flipLock) IOLockLock(gDpo.flipLock);
    mmioWr32(gDir.mdss, r0 + 0x14u, size);
    mmioWr32(gDir.mdss, r0 + 0x18u, 0u);
    mmioWr32(gDir.mdss, r0 + 0x1cu, size);
    mmioWr32(gDir.mdss, r0 + 0x20u, 0u);
    mmioWr32(gDir.mdss, r0 + 0x4cu, iova);
    mmioWr32(gDir.mdss, r0 + 0x5cu, w * 4u);
    mmioWr32(gDir.mdss, kDpoCtl1Off + 0x018u, dmaBit);
    if (gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
    uint32_t ms = 0u;
    for (; ms < 100u && (mmioRd32(gDir.mdss, kDpoCtl1Off + 0x018u) & dmaBit); ++ms) {
        IOSleep(1);
    }
    gDpo.activeHalf = half;
    sm8845_usbcon_printf("[dpout] flip half=%u iova=0x%08x (%s in %ums)\r\n",
                         half, iova, (mmioRd32(gDir.mdss, kDpoCtl1Off + 0x018u) & dmaBit) ? "pending" : "latched", ms);
    return true;
}

__attribute__((noinline))
void dpoOffLocked(bool quiet) {
    const MdssUse use;
    if (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) == 0u || !use.ok) return;
    if (!quiet && gDpo.flipLock) IOLockLock(gDpo.flipLock);
    __atomic_store_n(&gDpo.hwOn, 0u, __ATOMIC_RELEASE);
    if (!quiet && gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
    if (!gDir.mdss) return;
    if (!quiet) opd2515_dp_stream(false);
    const uint32_t f0 = mmioRd32(gDir.mdss, kDpoIntf0Off + 0xacu);
    mmioWr32(gDir.mdss, kDpoIntf0Off, 0u);
    for (uint32_t i = 0u; i < 60u && mmioRd32(gDir.mdss, kDpoIntf0Off + 0xacu) == f0; ++i) {
        IODelay(1000);
    }
    dpoUndoJournal(quiet);
    IODelay(2000); // let any final DMA_0 AXI bursts drain before clearing CB3 PTEs
    if (gDir.live) {
        for (uint32_t s = 0u; s < kDpoDirSlots; ++s) {
            (void)opd2515_dpout_map_slot(s, nullptr, 0u);
        }
        (void)dpoMapHalf(0u, nullptr, 0u);
        (void)dpoMapHalf(1u, nullptr, 0u);
    }
}

__attribute__((noinline))
bool dpoActivateDesktopLocked(bool startPipe) {
    if (!gDpo.dispPrep || !gDpo.dispPlug || !gDpo.pages) return false;
    uint32_t count = 0u;
    if (gDpo.dispPrep(gDpo.dispCtx, &gDpo.curLink, gDpo.pages, kDpoPagesMax, &count) != 0 || count == 0u) {
        sm8845_usbcon_printf("[dpout] second display prep refused mode %u\r\n", gDpo.curLink.chosen);
        return false;
    }
    const bool ok = startPipe ? dpoStartPipeLocked(1u, count) : dpoFlipHalfLocked(1u, count);
    if (!ok) return false;
    dpoForgetFaults();
    gDpo.dispPlug(gDpo.dispCtx, 1);
    gDpo.plugged = true;
    sm8845_usbcon_printf("[dpout] macOS second display hot-plug 1\r\n");
    return true;
}

void dpoWatchThread(void *, wait_result_t) {
    for (;;) {
        const uint32_t quietMs = opd2515_quiet_delay_ms(16u); // on the pollers' grid while nothing goes on
        IOSleep(quietMs != 0u ? quietMs : 100u);
        const bool haveLink = opd2515_dp_get_link(&gDpo.newLink);
        const uint32_t want = __atomic_load_n(&gDpo.wantMode, __ATOMIC_ACQUIRE);
        const bool linkValid = haveLink && gDpo.newLink.up && gDpo.newLink.nModes > 0u &&
                               gDpo.newLink.nModes <= OPD2515_DP_LINK_MODES &&
                               gDpo.newLink.chosen < gDpo.newLink.nModes;

        IOLockLock(gDpo.lock);
        if (__atomic_load_n(&gDpo.killed, __ATOMIC_ACQUIRE) != 0u) {
            const bool wasPlugged = gDpo.plugged;
            if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, 0); gDpo.plugged = false; }
            dpoOffLocked(false);
            if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, -1); }
            dpoFreeTestBuf();
            IOLockUnlock(gDpo.lock);
            thread_terminate(current_thread());
            return;
        }

        const bool hw = (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) != 0u);
        if (hw && (want == 0u || !linkValid || gDpo.newLink.seq != gDpo.seq || !gDir.live)) {
            const bool wasPlugged = gDpo.plugged;
            if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, 0); gDpo.plugged = false; }
            dpoOffLocked(false);
            if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, -1); }
            dpoFreeTestBuf();
        }

        const bool hwAfter = (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) != 0u);
        if (want != 0u && linkValid && gDir.live) {
            if (!hwAfter && (gDpo.newLink.seq != gDpo.failedSeq || want != gDpo.failedWant)) {
                memcpy(&gDpo.curLink, &gDpo.newLink, sizeof(gDpo.curLink));
                gDpo.seq = gDpo.curLink.seq;
                bool ok = false;
                if (want == 2u) {
                    const Opd2515DpMode &m = gDpo.curLink.modes[gDpo.curLink.chosen];
                    const uint32_t n = dpoBuildColorBars(m.hdisplay, m.vdisplay);
                    ok = (n > 0u) && dpoStartPipeLocked(0u, n);
                } else if (want == 1u && gDpo.dispPrep) {
                    ok = dpoActivateDesktopLocked(true);
                }
                if (!ok && (want == 2u || gDpo.dispPrep != nullptr)) {
                    dpoFreeTestBuf();
                    gDpo.failedSeq = gDpo.seq;
                    gDpo.failedWant = want;
                }
            } else if (hwAfter && want == 1u && gDpo.activeHalf == 0u && gDpo.dispPrep) {
                // Seamless upgrade from S2b RAM color bars -> S3 macOS dual display
                if (dpoActivateDesktopLocked(false)) {
                    dpoFreeTestBuf();
                } else {
                    gDpo.failedSeq = gDpo.seq;
                    gDpo.failedWant = want;
                }
            } else if (hwAfter && want == 2u && gDpo.activeHalf == 1u) {
                // Downgrade from S3 macOS dual display -> S2b RAM color bars
                const bool wasPlugged = gDpo.plugged;
                if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, 0); gDpo.plugged = false; }
                const Opd2515DpMode &m = gDpo.curLink.modes[gDpo.curLink.chosen];
                const uint32_t n = dpoBuildColorBars(m.hdisplay, m.vdisplay);
                if (n > 0u) (void)dpoFlipHalfLocked(0u, n);
                if (gDir.live) {
                    for (uint32_t s = 0u; s < kDpoDirSlots; ++s) {
                        (void)opd2515_dpout_map_slot(s, nullptr, 0u);
                    }
                }
                if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, -1); }
            }
        }

        // Clear any INTF_0 underrun status bit while running
        if (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) != 0u && gDir.mdss) {
            const uint32_t top = mmioRd32(gDir.mdss, kDpoTopStatus);
            if (top & kDpoUnderBit) {
                mmioWr32(gDir.mdss, kDpoTopClear, kDpoUnderBit);
                gDpo.underCnt++;
            }
        }
        IOLockUnlock(gDpo.lock);
    }
}

} // namespace

void dpoEmergencyKill(bool quiet) {
    if (!gDpo.inited) return;
    __atomic_store_n(&gDpo.killed, 1u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) != 0u && gDir.mdss) {
        dpoOffLocked(quiet);
    }
}

void dpoPrintStatus(void) {
    if (!gDpo.inited) {
        sm8845_usbcon_printf("\r\n[dpout] not started\r\n");
        return;
    }
    const uint32_t hw = __atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE);
    const uint32_t fr = (hw && gDir.mdss) ? mmioRd32(gDir.mdss, kDpoIntf0Off + 0xacu) : 0u;
    const uint32_t ln = (hw && gDir.mdss) ? mmioRd32(gDir.mdss, kDpoIntf0Off + 0xb0u) : 0u;
    const uint32_t fl = (hw && gDir.mdss) ? mmioRd32(gDir.mdss, kDpoCtl1Off + 0x018u) : 0u;
    const uint32_t fsr = (gDir.smmu && gDir.cbOff) ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
    sm8845_usbcon_printf(
        "\r\n[dpout] want=%u hw=%u plugged=%u half=%u seq=%u fr=%u ln=%u ctl1_fl=0x%08x under=%u cb3_fsr=0x%08x reg=%u\r\n"
        "[dpout] direct: flips=%u faults=%u lastIova=0x%08x stride=%u dst=%ux%u@(%u,%u)\r\n",
        __atomic_load_n(&gDpo.wantMode, __ATOMIC_ACQUIRE), hw, gDpo.plugged ? 1u : 0u,
        gDpo.activeHalf, gDpo.seq, fr, ln, fl, gDpo.underCnt, fsr, gDpo.dispPrep ? 1u : 0u,
        gDpo.directFlips, gDpo.directFaults + gDpoFaults.seen, gDpo.lastIova, gDpo.lastStride,
        gDpo.lastDstW, gDpo.lastDstH, gDpo.lastDstX, gDpo.lastDstY);
}

uint32_t opd2515_dpout_max_width(void) {
    return kDpoMaxWidth;
}

void opd2515_dpout_start(void) {
    if (gDpo.inited) return;
    gDpo.lock = IOLockAlloc();
    gDpo.flipLock = IOLockAlloc();
    gDpo.pages = static_cast<uint64_t *>(IOMallocData(static_cast<size_t>(kDpoPagesMax) * sizeof(uint64_t)));
    if (!gDpo.lock || !gDpo.flipLock || !gDpo.pages) return;
    gDpo.inited = true;
    thread_t th = nullptr;
    if (kernel_thread_start(dpoWatchThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}

uint32_t opd2515_dpout_map_slot(unsigned slot, const uint64_t *pages, unsigned count) {
    if (!gDir.live || slot >= kDpoDirSlots || count > kDpoPagesMax) {
        return 0u;
    }
    if (gCb3Lock) IOLockLock(gCb3Lock);
    uint64_t *l3 = ptPage(3u + kSlotL3Count + slot * (kSlotBytes >> 21));
    for (uint32_t i = 0u; i < kDpoPagesMax; ++i) {
        l3[i] = (pages && i < count) ? pteLeafRo(pages[i]) : 0ULL;
    }
    cleanDcacheRange(l3, static_cast<size_t>(kDpoPagesMax) * sizeof(uint64_t));
    cbTlbAll();
    if (gCb3Lock) IOLockUnlock(gCb3Lock);
    return (pages && count > 0u) ? (kDpoDirBase + slot * kSlotBytes) : 0u;
}

bool opd2515_dpout_flip(uint32_t iova, uint32_t stride,
                        uint32_t srcX, uint32_t srcY, uint32_t srcW, uint32_t srcH,
                        uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH) {
    if (!gDpo.inited || !gDir.live || !gDir.mdss) return false;
    if (stride == 0u || stride > 0xffffu || srcW == 0u || srcH == 0u || dstW == 0u || dstH == 0u) return false;
    const bool keep = faultKeep();
    if (keep) noteFault();  // the picture goes on; a run of faults shows in opd2515_dpout_direct_ok
    if (gDpo.flipLock) IOLockLock(gDpo.flipLock);
    if (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) == 0u) {
        if (gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
        return false;
    }
    const uint32_t fsr = (!keep && gDir.smmu && gDir.cbOff) ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
    if (fsr & kFsrFault) {
        gDpo.directFaults++;
        const uint32_t farHi = mmioRd32(gDir.smmu, gDir.cbOff + 0x64u);
        const uint32_t farLo = mmioRd32(gDir.smmu, gDir.cbOff + 0x60u);
        if (gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
        sm8845_usbcon_printf("[dpout] DIRECT FAULT on flip #%u: CB%u FSR=0x%08x FAR=0x%08x%08x\r\n",
                             gDpo.directFlips, gDir.bank, fsr, farHi, farLo);
        return false;
    }
    const uint32_t r0 = kDpoDma0Off + 0x1000u;
    mmioWr32(gDir.mdss, r0 + 0x14u, (srcH << 16) | (srcW & 0xffffu));
    mmioWr32(gDir.mdss, r0 + 0x18u, (srcY << 16) | (srcX & 0xffffu));
    mmioWr32(gDir.mdss, r0 + 0x1cu, (dstH << 16) | (dstW & 0xffffu));
    mmioWr32(gDir.mdss, r0 + 0x20u, (dstY << 16) | (dstX & 0xffffu));
    mmioWr32(gDir.mdss, r0 + 0x4cu, iova);
    mmioWr32(gDir.mdss, r0 + 0x5cu, stride & 0xffffu);
    mmioWr32(gDir.mdss, kDpoCtl1Off + 0x018u, 1u << 11); // DMA_0 flush
    gDpo.directFlips++;
    gDpo.lastIova   = iova;
    gDpo.lastStride = stride;
    gDpo.lastDstX   = dstX;
    gDpo.lastDstY   = dstY;
    gDpo.lastDstW   = dstW;
    gDpo.lastDstH   = dstH;
    if (gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
    return true;
}

bool opd2515_dpout_flushed(void) {
    if (!gDpo.inited || !gDir.live || !gDir.mdss ||
        __atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) == 0u) {
        return true;
    }
    return (mmioRd32(gDir.mdss, kDpoCtl1Off + 0x018u) & (1u << 11)) == 0u;
}

uint32_t opd2515_dpout_boot_iova(void) {
    return kDpoIova + kDpoHalfBytes;
}

int opd2515_dpout_register(void *ctx, opd2515_dpo_prep_t prep, opd2515_dpo_plug_t plug) {
    if (!gDpo.inited) opd2515_dpout_start();
    if (!gDpo.inited || !gDpo.lock) return -1;
    IOLockLock(gDpo.lock);
    gDpo.dispCtx  = ctx;
    gDpo.dispPrep = prep;
    gDpo.dispPlug = plug;
    IOLockUnlock(gDpo.lock);
    return 0;
}

int opd2515_dpout_set_mode(uint32_t index) {
    return opd2515_dp_set_mode(index);
}

void opd2515_dpout_set_want(uint32_t wantMode) {
    if (wantMode > 2u) wantMode = 0u;
    if (wantMode != 0u && !gDpo.inited) opd2515_dpout_start();
    __atomic_store_n(&gDpo.wantMode, wantMode, __ATOMIC_RELEASE);
}

int opd2515_dpout_is_hw_on(void) {
    return (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

// Nothing uses the display hardware for an external display: no stream, no link, nobody inside the code that ends one. None starts until
// opd2515_dp_rest_end().
static bool externalIdle(void) {
    if (!opd2515_dp_rest()) return false;
    if (gDpo.lock) {   // the end of a stream is announced before its last accesses
        IOLockLock(gDpo.lock);
        IOLockUnlock(gDpo.lock);
    }
    if (!opd2515_dpout_is_hw_on()) return true;
    opd2515_dp_rest_end();
    return false;
}

} // extern "C"
