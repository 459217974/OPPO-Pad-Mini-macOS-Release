// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test (ASan+UBSan) of how direct scan-out of the panel ends. DPU_ROLLBACK_PIPES and DPU_ROLLBACK_UNDO are cut out of
// Opd2515DpuProbe.cpp by tests/test_dpu_rollback.py: showPicture, pipesToPanel and restoreBank, and opd2515_dpu_direct_undo. The panel
// mask is Opd2515PanelMask.h itself.
//
// The model: while frames go out, the two pipes read the addresses they latched, and the frame counter counts each frame. CTL_0_FLUSH
// collects the bits written to it; a frame takes the pending ones at its start, the pipes' and the panel mask's alike. The display's
// context bank translates while SCTLR.M is set. Without translation a scan-out address (0x80000000 and up) is a physical address in the
// firmware's memory, and a read of it restarts the tablet; the boot loader's framebuffer is the same address either way. A translated read
// of an unmapped scan-out address sets FSR again. Without the display's power no frame goes out, and an access to its registers never ends.
#include <map>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "Opd2515DispGate.h"
#include "Opd2515PanelMask.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

constexpr uint64_t kSplashPhys   = 0xfc800000ULL;
constexpr uint32_t kPanelStride  = 6720u;
constexpr uint32_t kCtl0FlushOff = 0x20018u;
constexpr uint32_t kFlushMask    = (1u << 0) | (1u << 1);
constexpr uint32_t kVigRec0[2]   = {0x2d000u, 0x36000u};
constexpr uint32_t kRecAddr      = 0x4cu;
constexpr uint32_t kRecStride    = 0x5cu;
constexpr uint32_t kIntf1Frame   = 0x18f0acu;
constexpr uint32_t kBank = 0x83000u, kSctlr = kBank, kTtbr0 = kBank + 0x20u, kFsr = kBank + 0x58u;
constexpr uint32_t kSctlrOn = 0x1027u, kTables = 0x12340000u, kScanout = 0x80000000u;
static_assert(kIntf1Frame == opd2515_mask::kFrames && kCtl0FlushOff == opd2515_mask::kCtlFlush, "one counter, one flush register");

struct Mmio { std::map<uint32_t, uint32_t> reg; uint32_t writes = 0u; };
static Mmio gMdssRegs, gSmmuRegs;

struct Panel {
    bool power = true;      // false: the display has no power
    bool frames = true;     // false: no frame goes out (ULPS, the panel asleep), nothing is read
    bool takes = true;      // false: frames go out, but the flush is not taken
    bool unmapped = false;  // the scan-out address faults
    uint32_t reads[2] = {kScanout, kScanout};
    bool firmwareRead = false;
    uint32_t hangs = 0u, fsrWrites = 0u, flushAtRestore = ~0u;
    void read() {
        if (!power || !frames) return;
        const bool translated = (gSmmuRegs.reg[kSctlr] & 1u) != 0u;
        for (uint32_t a : reads) {
            if (a == static_cast<uint32_t>(kSplashPhys)) continue;
            if (!translated) firmwareRead = true;
            else if (unmapped) gSmmuRegs.reg[kFsr] |= 2u;
        }
    }
    void frame() {
        if (!power || !frames) return;
        ++gMdssRegs.reg[kIntf1Frame];
        uint32_t &flush = gMdssRegs.reg[kCtl0FlushOff];
        if (takes && flush != 0u) {
            if (flush & kFlushMask)
                for (uint32_t p = 0; p < 2u; ++p) reads[p] = gMdssRegs.reg[kVigRec0[p] + kRecAddr];
            flush = 0u;
        }
        read();
    }
};
static Panel gPanel;

static uint32_t mmioRd32(Mmio *m, uint32_t off) {
    if (m == &gMdssRegs && !gPanel.power) ++gPanel.hangs;
    return m->reg[off];
}
static void mmioWr32(Mmio *m, uint32_t off, uint32_t v) {
    ++m->writes;
    if (m == &gMdssRegs && !gPanel.power) ++gPanel.hangs;
    if (m == &gSmmuRegs && off == kFsr) {
        ++gPanel.fsrWrites;
        m->reg[off] &= ~v;   // write one to clear
    } else if (m == &gMdssRegs && off == kCtl0FlushOff) {
        m->reg[off] |= v;    // bits are collected until a frame takes them
    } else {
        m->reg[off] = v;
    }
    if (m == &gSmmuRegs && off == kSctlr && (v & 1u) == 0u) gPanel.flushAtRestore = gMdssRegs.reg[kCtl0FlushOff];
    gPanel.read();           // the pipes read all along
}
static void IODelay(unsigned) { gPanel.frame(); }

static struct {
    Mmio *mdss, *smmu;
    uint32_t cbOff;
    bool va64, live;
    uint32_t found[7];   // TCR2, TTBR0_L, TTBR0_H, TCR, MAIR0, MAIR1, SCTLR
} gDir;
static opd2515_dispgate::Gate gMdss = {};
struct MdssUse : opd2515_dispgate::Use { MdssUse() : Use(gMdss) {} };
struct MaskIo {
    uint32_t rd(uint32_t off) { return mmioRd32(gDir.mdss, off); }
    void wr(uint32_t off, uint32_t v) { mmioWr32(gDir.mdss, off, v); }
    void sleepMs(uint32_t) { gPanel.frame(); }
    uint32_t us() { return 0u; }
};
static opd2515_mask::Mask<MaskIo> gMask = {};
static volatile uint32_t native_ufs_dpu_state = 0u;
static int gVblank = 0;
namespace opd2515_disp { static bool vblankSuspendAndDrain(int *) { return true; } }
static void dpoEmergencyKill(bool) {}
static void cbTlbAll(bool = false) {}

DPU_ROLLBACK_PIPES
DPU_ROLLBACK_UNDO

static bool translates() { return (gSmmuRegs.reg[kSctlr] & 1u) != 0u; }

// Direct scan-out runs: the pipes read a scan-out address through the bank.
static void start(uint32_t fsr) {
    gMdssRegs = {};
    gSmmuRegs = {};
    gPanel = {};
    gMask = {};
    opd2515_dispgate::open(gMdss);
    gDir = {&gMdssRegs, &gSmmuRegs, kBank, true, true, {0u, 0u, 0u, 0u, 0u, 0u, 0u}};
    gSmmuRegs.reg[kSctlr] = kSctlrOn;
    gSmmuRegs.reg[kTtbr0] = kTables;
    gSmmuRegs.reg[kFsr] = fsr;
    gMdssRegs.reg[kIntf1Frame] = 1000u;
    for (uint32_t p = 0; p < 2u; ++p) gMdssRegs.reg[kVigRec0[p] + kRecAddr] = kScanout;
    native_ufs_dpu_state = 1u;
    gMdssRegs.writes = gSmmuRegs.writes = 0u;
}

int main() {
    // The pipes take the boot loader's framebuffer with the next frame, and the bank is put back as the boot loader left it.
    start(0u);
    opd2515_dpu_direct_undo();
    CHECK(!gPanel.firmwareRead);
    CHECK(gPanel.reads[0] == kSplashPhys && gPanel.reads[1] == kSplashPhys);
    CHECK(gSmmuRegs.reg[kSctlr] == 0u && gSmmuRegs.reg[kTtbr0] == 0u && !translates());
    CHECK(!gDir.live && native_ufs_dpu_state == 0u);

    // With the panel mask on, its flush goes out with that of the pipes and is taken by the same frame.
    start(0u);
    gMask.known = gMask.on = true;
    opd2515_dpu_direct_undo();
    CHECK(!gMask.on && !gPanel.firmwareRead && gSmmuRegs.reg[kSctlr] == 0u && gPanel.flushAtRestore == 0u);

    // After an SMMU fault, frames go on but the flush is not taken within the wait: the pipes still read the scan-out address, so the
    // translation stays on and only the fault status is cleared. The address is still unmapped, so the next read sets it again.
    start(2u);
    gPanel.takes = false;
    gPanel.unmapped = true;
    opd2515_dpu_direct_undo();
    CHECK(!gPanel.firmwareRead);
    CHECK(gSmmuRegs.reg[kSctlr] == kSctlrOn && gSmmuRegs.reg[kTtbr0] == kTables && translates());
    CHECK(gPanel.fsrWrites == 1u && gSmmuRegs.reg[kFsr] == 2u);
    CHECK(gMdssRegs.reg[kVigRec0[0] + kRecAddr] == kSplashPhys && gMdssRegs.reg[kVigRec0[1] + kRecAddr] == kSplashPhys);
    gPanel.takes = true;   // a later frame takes the flush: the pipes go over to the framebuffer, still translated
    gPanel.frame();
    CHECK(!gPanel.firmwareRead && gPanel.reads[0] == kSplashPhys);

    // No frame goes out during the wait (ULPS, the panel asleep while the display has power; a restart with the screen off): nothing reads
    // the scan-out address, so the bank is put back. The next frame takes the framebuffer at its start.
    start(0u);
    gPanel.frames = false;
    opd2515_dpu_direct_undo();
    CHECK(gSmmuRegs.reg[kSctlr] == 0u && gSmmuRegs.reg[kTtbr0] == 0u && !translates());
    gPanel.frames = true;
    gPanel.frame();
    CHECK(!gPanel.firmwareRead && gPanel.reads[0] == kSplashPhys && gPanel.reads[1] == kSplashPhys);

    // The display has no power (a restart while it is off): none of its registers is touched, and the translation stays on.
    start(0u);
    gPanel.power = false;
    opd2515_dispgate::close(gMdss);
    opd2515_dpu_direct_undo();
    CHECK(gPanel.hangs == 0u && gMdssRegs.writes == 0u && !gDir.live);
    CHECK(gSmmuRegs.reg[kSctlr] == kSctlrOn && gSmmuRegs.reg[kTtbr0] == kTables);

    printf("dpu_rollback_host_test: ALL PASS\n");
    return 0;
}
