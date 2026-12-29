// SPDX-License-Identifier: BSD-2-Clause-Patent
// Built by tests/test_dpout_fault.py, which cuts the driver's and the display's code out of the sources (the four .inc files).
// The external display shows pictures 1, 2, 3 ... at 60 Hz. The model latches the registers of DMA_0 at the next refresh after a flush, fetches the
// picture through a context bank, and says which picture is on the screen.
#include <map>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "Opd2515DispGate.h"
#include "Opd2515DisplayProto.h"
#include "Opd2515DpuFault.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

struct IOLock { bool held; };
static void IOLockLock(IOLock *l) { CHECK(!l->held); l->held = true; }
static void IOLockUnlock(IOLock *l) { CHECK(l->held); l->held = false; }
static uint64_t gNowNs = 5000000000ull;
static uint64_t mach_absolute_time() { return gNowNs; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static void sm8845_usbcon_printf(const char *, ...) {}

constexpr uint32_t kFsrFault = opd2515_dpufault::kFsrFaults;
constexpr uint32_t kDpoDirBase = 0x88000000u, kDpoIova = 0x90000000u, kDpoHalfBytes = 32u << 20, kSlotBytes = 32u << 20;
constexpr uint32_t kDpoCtl1Off = 0x021000u, kDpoDma0Off = 0x098000u, kRec = kDpoDma0Off + 0x1000u, kFlush = kDpoCtl1Off + 0x18u, kBank = 0x3000u;
constexpr uint32_t kWidth = 2560u, kHeight = 1440u, kStride = 3072u * 4u;

struct Mmio { std::map<uint32_t, uint32_t> reg; };
static Mmio gMdss, gSmmu;
static uint32_t mmioRd32(Mmio *m, uint32_t off) { return m->reg[off]; }
static void mmioWr32(Mmio *m, uint32_t off, uint32_t v) {
    if (m == &gSmmu && off == kBank + 0x58u) m->reg[off] &= ~v;  // write one to clear
    else m->reg[off] = v;
}
static struct { bool live; Mmio *mdss, *smmu; uint32_t cbOff, bank, lastIova, faultCount; } gDir = {true, &gMdss, &gSmmu, kBank, 3u, 0x80000000u, 0u};
static IOLock gLocks[2];
static IOLock *gCb3Lock = &gLocks[0];
static struct {
    bool inited; IOLock *flipLock; volatile uint32_t hwOn;
    uint32_t directFlips, directFaults, lastIova, lastStride, lastDstX, lastDstY, lastDstW, lastDstH;
} gDpo = {true, &gLocks[1], 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
static int opd2515_dpout_is_hw_on() { return gDpo.hwOn != 0u; }
static opd2515_dispgate::Gate gPower = {};   // shut while the display has no power
struct MdssUse : opd2515_dispgate::Use { MdssUse() : Use(gPower) {} };

#include "dpout_fault_driver.inc"

static uint32_t opd2515_fb_direct_enable = 1u;

struct Display {
    bool dpout = true, directOn = true, directBoot = true;
    int shownSlot = -1;
    uint32_t shownStride = 0u, dpoDirectFlips = 0u, copies = 0u;
    void getDisplayDimensions(uint32_t *w, uint32_t *h) const { *w = kWidth; *h = kHeight; }
#include "dpout_fault_members.inc"
    // The guard is the one of NativeLegacyDisplay::directToBoot.
    void directToBoot() {
        if (!directOn || directBoot) return;
        {
#include "dpout_fault_boot.inc"
        }
    }
    // The next picture, as kickOnce hands it over. True when it is shown directly; false when it is copied.
    bool show(uint32_t slot) {
        const bool half = false, gpuBypass = false;
        const void *latchRequest = nullptr;
        const uint64_t sourceStride = kStride;
        const uint32_t sr[4] = {8u, 4u, 1920u, 1080u}, dr[4] = {320u, 180u, 1920u, 1080u};  // letterboxed, unlike the copy
        const bool fullRect = opd2515_disp::isFullPanelRect(sr, dr, kWidth, kHeight);
        CHECK(!fullRect);
#include "dpout_fault_choice.inc"
            flipDpOut(kDpoDirBase + slot * kSlotBytes, uint32_t(sourceStride), sr, dr);
            directBoot = false;
            return true;
        }
        directToBoot();
        ++copies;
        return false;
    }
};

struct Screen {
    uint32_t slotPicture[4] = {}, copyPicture = 0u, onScreen = 0u;
    uint32_t src = 0u, srcAt = 0u, dst = 0u, dstAt = 0u, iova = 0u, stride = 0u;   // latched
    bool badDirect = false, hupcf = true;
    void refresh() {
        gSmmu.reg[kBank] = opd2515_dpufault::sctlrOn(hupcf);
        fetch();   // the rest of the refresh that was under way at the flip still reads the old picture
        if (gMdss.reg[kFlush] & 1u << 11) {
            gMdss.reg[kFlush] = 0u;
            src = gMdss.reg[kRec + 0x14u]; srcAt = gMdss.reg[kRec + 0x18u]; dst = gMdss.reg[kRec + 0x1cu]; dstAt = gMdss.reg[kRec + 0x20u];
            iova = gMdss.reg[kRec + 0x4cu]; stride = gMdss.reg[kRec + 0x5cu];
        }
        fetch();
    }
    void fetch() {
        uint32_t &fsr = gSmmu.reg[kBank + 0x58u];
        if (fsr != 0u && !hupcf) return;   // every fetch ends until the fault is cleared
        if (iova == opd2515_dpout_boot_iova()) {
            if (src == (kHeight << 16 | kWidth) && dst == src && srcAt == 0u && dstAt == 0u && stride == kWidth * 4u) onScreen = copyPicture;
        } else if (iova >= kDpoDirBase && iova < kDpoIova) {
            if (!badDirect) onScreen = slotPicture[(iova - kDpoDirBase) / kSlotBytes];
            else if (fsr == 0u) { fsr = 2u; gSmmu.reg[kBank + 0x60u] = iova + 0x1000u; }
        }
    }
};

static void run(bool hupcf) {
    Display d;
    Screen s;
    s.hupcf = hupcf;
    uint32_t picture = 0u;
    auto frames = [&](uint32_t n, uint32_t &behind, uint32_t &direct) {
        behind = direct = 0u;
        for (uint32_t i = 0u; i < n; ++i, gNowNs += 16666667ull) {
            const uint32_t slot = ++picture % 4u;
            s.slotPicture[slot] = picture;
            if (d.show(slot)) ++direct;
            else s.copyPicture = picture;
            s.refresh();
            if (s.onScreen != picture) ++behind;
        }
    };
    uint32_t behind, direct;
    opd2515_dpu_fault_keep_set(true);
    dpoForgetFaults();
    frames(120u, behind, direct);
    CHECK(behind == 0u && direct == 120u);

    // Every direct picture faults. The run costs its own pictures and one more, then the copies are on the screen for five seconds.
    s.badDirect = true;
    frames(60u, behind, direct);
    CHECK(gDpoFaults.mode == opd2515_dpufault::kPaused && d.directOn && direct <= 10u && behind <= direct + 2u && s.onScreen == picture);
    CHECK(gPanelFaults.mode == opd2515_dpufault::kDirect && gPanelFaults.seen == 0u && opd2515_dpu_direct_ok());
    frames(200u, behind, direct);
    CHECK(behind == 0u && direct == 0u);
    // The cause is gone: direct again after the pause.
    s.badDirect = false;
    frames(120u, behind, direct);
    CHECK(behind == 0u && direct > 40u && gDpoFaults.mode == opd2515_dpufault::kDirect);

    // It stays: after three tries only copies, and the screen never stands still.
    s.badDirect = true;
    frames(3600u, behind, direct);
    CHECK(gDpoFaults.mode == opd2515_dpufault::kOff && behind < 60u && s.onScreen == picture);
    frames(3600u, behind, direct);
    CHECK(behind == 0u && direct == 0u);
    // Started again, as a replug does.
    s.badDirect = false;
    dpoForgetFaults();
    frames(120u, behind, direct);
    CHECK(behind == 0u && direct == 120u);

    // The same way by dpu_fault_inject, without a fault of the hardware.
    const uint32_t panel = gPanelFaults.seen;
    CHECK(opd2515_dpu_fault_inject(9u, true));
    frames(60u, behind, direct);
    CHECK(behind == 0u && direct <= 10u && gDpoFaults.mode == opd2515_dpufault::kPaused && gPanelFaults.seen == panel);
    frames(300u, behind, direct);
    CHECK(behind == 0u && direct > 0u && gDpoFaults.mode == opd2515_dpufault::kDirect);
    CHECK(opd2515_dpu_fault_inject(9u, false));
    frames(60u, behind, direct);
    CHECK(direct == 60u && gPanelFaults.seen == panel + 9u && gPanelFaults.mode == opd2515_dpufault::kPaused);
    // A fault that switching the display off leaves behind is no picture's: nobody takes it before the rebuild does.
    const uint32_t dpout = gDpoFaults.seen;
    opd2515_dispgate::close(gPower);
    gSmmu.reg[kBank + 0x58u] = 2u;
    CHECK(!opd2515_dpu_direct_ok() && gPanelFaults.seen == panel + 9u && gDpoFaults.seen == dpout && gSmmu.reg[kBank + 0x58u] == 2u);
    gSmmu.reg[kBank + 0x58u] = 0u;
    opd2515_dispgate::open(gPower);
    gDpo.hwOn = 0u;
    CHECK(!opd2515_dpu_fault_inject(1u, true) && opd2515_dpu_fault_inject(0u, true));
    gDpo.hwOn = 1u;
    char text[256];
    opd2515_dpu_fault_format(text, sizeof(text));

    // With the switch off nothing is counted and the first fault ends direct scan-out.
    opd2515_dpu_fault_keep_set(false);
    CHECK(!opd2515_dpu_fault_inject(1u, true));
    const uint32_t seen = gDpoFaults.seen;
    s.badDirect = true;
    frames(5u, behind, direct);
    CHECK(!d.directOn && direct == 2u && gDpoFaults.seen == seen && gDpo.directFaults != 0u);
    gDpo.directFaults = 0u;
    gSmmu.reg.clear();
    gMdss.reg.clear();
    gPanelFaults = {};
}

int main() {
    CHECK(opd2515_dpu_fault_keep_get());  // kern.opd2515.dpu_fault_keep is 1 from boot
    run(true);
    run(false);
    printf("dpout_fault_host_test: ALL PASS\n");
    return 0;
}
