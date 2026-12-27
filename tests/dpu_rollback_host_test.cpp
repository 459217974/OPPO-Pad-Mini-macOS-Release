// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test (ASan+UBSan) of how direct scan-out of the panel ends. DPU_ROLLBACK_PIPES and DPU_ROLLBACK_UNDO are cut out of
// Opd2515DpuProbe.cpp by tests/test_dpu_rollback.py: pipesToPanel, restoreBank and bankTranslates, and opd2515_dpu_direct_undo.
//
// The model: while frames go out, the two pipes read the addresses they latched, and the frame counter counts each frame. A frame takes a
// pending flush of the pipes at its start; the panel mask's flush is taken one frame later. The display's context bank translates while
// SCTLR.M is set. Without translation a scan-out address (0x80000000 and up) is a physical address in the firmware's memory, and a read of
// it restarts the tablet; the boot loader's framebuffer is the same address either way. A translated read of an unmapped scan-out address
// sets FSR again. A fault can stop a frame part-way: the counter does not move, and the pipes read the scan-out address again when the
// frame goes on.
#include <map>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "Opd2515DispGate.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

constexpr uint64_t kSplashPhys   = 0xfc800000ULL;
constexpr uint32_t kPanelStride  = 6720u;
constexpr uint32_t kCtl0FlushOff = 0x20018u;
constexpr uint32_t kFlushMask    = (1u << 0) | (1u << 1);
constexpr uint32_t kRcFlush      = 1u << 29;
constexpr uint32_t kVigRec0[2]   = {0x2d000u, 0x36000u};
constexpr uint32_t kRecAddr      = 0x4cu;
constexpr uint32_t kRecStride    = 0x5cu;
constexpr uint32_t kIntf1Frame   = 0x18f0acu;
constexpr uint32_t kFsrFault     = 0x1feu | (1u << 30) | (1u << 31);
constexpr uint32_t kBank = 0x83000u, kSctlr = kBank, kTtbr0 = kBank + 0x20u, kFsr = kBank + 0x58u;
constexpr uint32_t kSctlrOn = 0x1027u, kTables = 0x12340000u, kScanout = 0x80000000u;

struct Mmio { std::map<uint32_t, uint32_t> reg; uint32_t writes = 0u; };
static Mmio gMdssRegs, gSmmuRegs;

struct Panel {
    bool frames = true;     // false: no frame goes out (ULPS, the panel asleep, a frame stopped by a fault), nothing is read
    bool takes = true;      // false: frames go out, but the flush is not taken
    bool unmapped = false;  // the scan-out address faults
    uint32_t reads[2] = {kScanout, kScanout};
    uint32_t rcFrames = 0u;
    bool firmwareRead = false;
    uint32_t fsrWrites = 0u, flushAtRestore = ~0u;
    void read() {
        if (!frames) return;
        const bool translated = (gSmmuRegs.reg[kSctlr] & 1u) != 0u;
        for (uint32_t a : reads) {
            if (a == static_cast<uint32_t>(kSplashPhys)) continue;
            if (!translated) firmwareRead = true;
            else if (unmapped) gSmmuRegs.reg[kFsr] |= 2u;
        }
    }
    void frame() {
        if (!frames) return;
        ++gMdssRegs.reg[kIntf1Frame];
        uint32_t &flush = gMdssRegs.reg[kCtl0FlushOff];
        if (takes && (flush & kFlushMask)) {
            for (uint32_t p = 0; p < 2u; ++p) reads[p] = gMdssRegs.reg[kVigRec0[p] + kRecAddr];
            flush &= ~kFlushMask;
        }
        if (takes && (flush & kRcFlush) && ++rcFrames == 2u) flush &= ~kRcFlush;
        read();
    }
};
static Panel gPanel;

static uint32_t mmioRd32(Mmio *m, uint32_t off) { return m->reg[off]; }
static void mmioWr32(Mmio *m, uint32_t off, uint32_t v) {
    ++m->writes;
    if (m == &gSmmuRegs && off == kFsr) {
        ++gPanel.fsrWrites;
        m->reg[off] &= ~v;   // write one to clear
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
static volatile uint32_t native_ufs_dpu_state = 0u;
static bool gPanelAsleep = false;
static volatile uint32_t gUlpsActive = 0u;
static bool gRcOwned = false;
static int gVblank = 0;
namespace opd2515_disp { static bool vblankSuspendAndDrain(int *) { return true; } }
static void dpoEmergencyKill(bool) {}
static void arefEnd() {}
static void restorePanelMask() { gRcOwned = false; }
static void cbTlbAll() {}

DPU_ROLLBACK_PIPES
DPU_ROLLBACK_UNDO

// Direct scan-out runs: the pipes read a scan-out address through the bank.
static void start(uint32_t fsr) {
    gMdssRegs = {};
    gSmmuRegs = {};
    gPanel = {};
    gRcOwned = false;
    gPanelAsleep = false;
    gUlpsActive = 0u;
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
    CHECK(gSmmuRegs.reg[kSctlr] == 0u && gSmmuRegs.reg[kTtbr0] == 0u && !bankTranslates());
    CHECK(!gDir.live && native_ufs_dpu_state == 0u);

    // The panel mask's flush is taken a frame after that of the pipes, and is waited for as well.
    start(0u);
    gRcOwned = true;
    opd2515_dpu_direct_undo();
    CHECK(!gPanel.firmwareRead && !gRcOwned && gSmmuRegs.reg[kSctlr] == 0u && gPanel.flushAtRestore == 0u);

    // After an SMMU fault, frames go on but the flush is not taken within the wait: the pipes still read the scan-out address, so the
    // translation stays on and only the fault status is cleared. The address is still unmapped, so the next read sets it again.
    start(2u);
    gPanel.takes = false;
    gPanel.unmapped = true;
    opd2515_dpu_direct_undo();
    CHECK(!gPanel.firmwareRead);
    CHECK(gSmmuRegs.reg[kSctlr] == kSctlrOn && gSmmuRegs.reg[kTtbr0] == kTables && bankTranslates());
    CHECK(gPanel.fsrWrites == 1u && gSmmuRegs.reg[kFsr] == 2u);
    CHECK(gMdssRegs.reg[kVigRec0[0] + kRecAddr] == kSplashPhys && gMdssRegs.reg[kVigRec0[1] + kRecAddr] == kSplashPhys);
    gPanel.takes = true;   // a later frame takes the flush: the pipes go over to the framebuffer, still translated
    gPanel.frame();
    CHECK(!gPanel.firmwareRead && gPanel.reads[0] == kSplashPhys);

    // A fault stops the frame part-way and the counter does not move during the wait, the panel awake: the pipes are not done with the
    // scan-out address, so the translation stays on. When the frame goes on it reads that address translated.
    start(2u);
    gPanel.frames = false;
    gPanel.unmapped = true;
    opd2515_dpu_direct_undo();
    CHECK(gSmmuRegs.reg[kSctlr] == kSctlrOn && gSmmuRegs.reg[kTtbr0] == kTables && bankTranslates());
    CHECK(gPanel.fsrWrites == 1u);
    gPanel.frames = true;
    gPanel.read();
    CHECK(!gPanel.firmwareRead && gSmmuRegs.reg[kFsr] == 2u);

    // A fault with the panel asleep as well: the fault decides, the translation stays on.
    start(2u);
    gPanel.frames = false;
    gPanelAsleep = true;
    opd2515_dpu_direct_undo();
    CHECK(gSmmuRegs.reg[kSctlr] == kSctlrOn && bankTranslates());

    // No fault, the panel awake, and the counter does not move: nothing says that no frame is under way, so the translation stays on.
    start(0u);
    gPanel.frames = false;
    opd2515_dpu_direct_undo();
    CHECK(gSmmuRegs.reg[kSctlr] == kSctlrOn && bankTranslates());
    gPanel.frames = true;
    gPanel.read();
    CHECK(!gPanel.firmwareRead);

    // No fault, the panel asleep while the display has power (a restart with the screen off) or its lanes in ULPS, and no frame goes out
    // during the wait: nothing reads the scan-out address, so the bank is put back. The next frame takes the framebuffer at its start.
    for (int ulps = 0; ulps < 2; ++ulps) {
        start(0u);
        gPanel.frames = false;
        if (ulps) gUlpsActive = 0x1fu; else gPanelAsleep = true;
        opd2515_dpu_direct_undo();
        CHECK(gSmmuRegs.reg[kSctlr] == 0u && gSmmuRegs.reg[kTtbr0] == 0u && !bankTranslates());
        gPanel.frames = true;
        gPanel.frame();
        CHECK(!gPanel.firmwareRead && gPanel.reads[0] == kSplashPhys && gPanel.reads[1] == kSplashPhys);
    }

    // The panel asleep, but frames go on and the flush is not taken: the counter moves, the translation stays on.
    start(0u);
    gPanelAsleep = true;
    gPanel.takes = false;
    opd2515_dpu_direct_undo();
    CHECK(!gPanel.firmwareRead && gSmmuRegs.reg[kSctlr] == kSctlrOn);

    // The display has no power (a restart while it sleeps): no register is touched.
    start(0u);
    opd2515_dispgate::close(gMdss);
    opd2515_dpu_direct_undo();
    opd2515_dispgate::open(gMdss);
    CHECK(gMdssRegs.writes == 0u && gSmmuRegs.writes == 0u && !gDir.live);

    printf("dpu_rollback_host_test: ALL PASS\n");
    return 0;
}
