// SPDX-License-Identifier: BSD-2-Clause-Patent
// The display controller (MDSS / DPU 13.0), its clock controller and the DSI link to the panel, switched off in order and built up again. Before
// that the configuration words are read; afterwards the clocks, the PHY and its PLL, the DSI host and the DPU get them back, and one frame is
// armed. Values are the boot chain's and this driver's own, never computed here. The rebuild also covers a clock controller that lost its
// contents with the power rail (MMCX).
//
// Order and register meaning: yzddmr6/onepluspad-2pro-macos Sm8750Dpu/DpuCold.h (BSD-2-Clause-Patent) for the SM8750's video mode pair;
// here one DSI link in command mode. Clock offsets: the published dispcc-canoe.c ("qcom,alor-dispcc"). Block offsets: the device tree.
//
// No kernel types: compiled by Opd2515DispCold.cpp and by tests/disp_cold_host_test.cpp, which runs it on a model of the hardware.
#pragma once
#include <stdint.h>

namespace opd2515_dispcold {

// All offsets count from here.
constexpr uint64_t kPhys = 0x09800000ULL;
constexpr uint32_t kSpan = 0x003b5000u;
constexpr uint32_t kDsi = 0x2c0000u, kPhy = 0x2c1000u, kPll = 0x2c1500u, kCc = 0x3a2000u, kVbif = 0x316000u, kTop = 0x1000u, kCtl0 = 0x20000u,
                   kIntf1 = 0x18f000u;

// Only words a published driver knows (dispcc-canoe.c; Linux dpu_13_0_kaanapali.h and dpu_hw_catalog.c, +0x1000 here), all inside the ranges
// that the device tree gives to the display: the gaps between the blocks answer to nobody, and a read of one restarts the tablet. The colour
// blocks (DSPP) are not kept: they come back bypassed. Opd2515PanelMask.h writes its two units there again by itself.
enum Kind : uint8_t { kCc_, kPhy_, kPll_, kDsi_, kMdss_, kVbif_, kTop_, kUidle_, kPlain_, kIntf_, kCtl_ };
struct Block { const char *name; uint32_t off; uint16_t words; Kind kind; };
constexpr Block kBlocks[] = {
    {"pll0", kCc, 13, kCc_}, {"pll1", kCc + 0x1000u, 13, kCc_},
    {"cc", kCc + 0x8004u, 1, kCc_}, {"cc", kCc + 0x8010u, 1, kCc_}, {"cc", kCc + 0x8020u, 1, kCc_}, {"cc", kCc + 0x8030u, 1, kCc_},
    {"cc", kCc + 0x8040u, 3, kCc_}, {"cc", kCc + 0x8054u, 1, kCc_}, {"cc", kCc + 0x80c0u, 4, kCc_}, {"cc", kCc + 0x80d4u, 5, kCc_},
    {"cc", kCc + 0x8104u, 5, kCc_}, {"cc", kCc + 0x811cu, 5, kCc_}, {"cc", kCc + 0x8164u, 5, kCc_}, {"cc", kCc + 0x817cu, 5, kCc_},
    {"cc", kCc + 0x8194u, 5, kCc_}, {"cc", kCc + 0x81acu, 1, kCc_}, {"cc", kCc + 0x81ccu, 5, kCc_}, {"cc", kCc + 0x8374u, 1, kCc_},
    {"cc", kCc + 0x8378u, 5, kCc_}, {"gdsc", kCc + 0x9000u, 2, kCc_}, {"cc", kCc + 0xa004u, 1, kCc_}, {"cc", kCc + 0xa014u, 1, kCc_},
    {"cc", kCc + 0xa024u, 2, kCc_}, {"gdsc2", kCc + 0xb000u, 2, kCc_}, {"cc", kCc + 0xc004u, 3, kCc_}, {"cc", kCc + 0xe05cu, 3, kCc_},
    {"cc", kCc + 0xf000u, 1, kCc_},
    {"phy", kPhy, 0x200 / 4, kPhy_}, {"lanes", kPhy + 0x200u, 0x280 / 4, kPhy_}, {"phypll", kPll, 0x280 / 4, kPll_}, {"dsi", kDsi, 0x3a0 / 4, kDsi_},
    {"mdss", 0x144u, 1, kMdss_}, {"mdss", 0x150u, 2, kMdss_}, {"vbif", kVbif, 0x600 / 4, kVbif_}, {"top", kTop, 0x490 / 4, kTop_},
    {"uidle", 0x6000u, 0x80 / 4, kUidle_},
    {"vig0", 0x2c000u, 0x84 / 4, kPlain_}, {"vig0r", 0x2d000u, 0x180 / 4, kPlain_}, {"vig0c", 0x2d800u, 0x100 / 4, kPlain_}, {"vig0s", 0x2e000u, 0xec / 4, kPlain_},
    {"vig1", 0x35000u, 0x84 / 4, kPlain_}, {"vig1r", 0x36000u, 0x180 / 4, kPlain_}, {"vig1c", 0x36800u, 0x100 / 4, kPlain_}, {"vig1s", 0x37000u, 0xec / 4, kPlain_},
    {"lm0", 0x104000u, 0x400 / 4, kPlain_}, {"lm1", 0x10c000u, 0x400 / 4, kPlain_},
    {"pp0", 0x109000u, 16, kPlain_}, {"pp0d", 0x1090a0u, 4, kPlain_}, {"pp0t", 0x1090c0u, 16, kPlain_},
    {"pp1", 0x111000u, 16, kPlain_}, {"pp1d", 0x1110a0u, 4, kPlain_}, {"pp1t", 0x1110c0u, 16, kPlain_},
    {"merge", 0x164000u, 7, kPlain_}, {"dsc", 0x182000u, 2, kPlain_}, {"dsce0", 0x182100u, 64, kPlain_}, {"dsce1", 0x182200u, 64, kPlain_},
    {"dscc0", 0x182f00u, 9, kPlain_}, {"dscc1", 0x182f80u, 9, kPlain_}, {"intf", kIntf1, 0x4bc / 4, kIntf_}, {"ctl", kCtl0, 0x400 / 4, kCtl_}};

constexpr uint32_t totalWords() { uint32_t n = 0; for (const Block &b : kBlocks) n += b.words; return n; }
constexpr uint32_t kTotal = totalWords();

constexpr uint32_t kPllLock = 1u << 31, kPllReset = 1u << 2, kPllOut = 1u << 0, kPllPcal = 1u << 8;
constexpr uint32_t kRcgMdp = 0x8164u, kRcgAhb = 0x8378u, kRcgEsc0 = 0x81ccu, kRcgVsync = 0x817cu, kRcgByte0 = 0x8194u, kRcgPclk0 = 0x811cu,
                   kRcgOsc = 0x8104u, kRcgEsync0 = 0x80d4u;
constexpr uint16_t kPhyEarly[] = {0x114, 0x034, 0x038, 0x018, 0x020, 0x110, 0x030, 0x10c, 0x0ec, 0x0f0, 0x104, 0x108, 0x0f4, 0x0f8, 0x0fc, 0x100};
constexpr uint16_t kPhyLate[] = {0x0a0, 0x0b0, 0x028, 0x02c, 0x1b0, 0x040, 0x0b4, 0x0b8, 0x0bc, 0x0c0, 0x0c4, 0x0c8, 0x0cc, 0x0d0, 0x0d4, 0x0d8, 0x0dc,
                                 0x0e0, 0x0e4, 0x0e8};   // without the ULPS request, exit and clear words 0xa4..0xac
constexpr uint16_t kPllOrder[] = {0x0bc, 0x0e0, 0x0e4, 0x0e8, 0x0ec, 0x158, 0x194, 0x250, 0x248, 0x258, 0x240, 0x018, 0x004, 0x010, 0x020, 0x024, 0x044,
                                  0x068, 0x078, 0x0a8, 0x0b8, 0x0c8, 0x160, 0x168, 0x170, 0x178, 0x190, 0x090, 0x094, 0x260, 0x150, 0x154,
                                  0x0ac, 0x198, 0x230, 0x27c};   // the last four only the boot chain sets
constexpr uint32_t kDsiCtrl = kDsi + 0x004u, kDsiIntr = kDsi + 0x110u, kDsiClk = kDsi + 0x11cu, kDsiReset = kDsi + 0x118u;
constexpr uint16_t kDsiWords[] = {0x010, 0x014, 0x018, 0x01c, 0x020, 0x024, 0x028, 0x02c, 0x030, 0x034, 0x038, 0x03c, 0x040, 0x044, 0x050, 0x054, 0x058, 0x05c,
                                  0x060, 0x064, 0x084, 0x088, 0x08c, 0x0a0, 0x0a4, 0x0ac, 0x0b0, 0x0b8, 0x0bc, 0x0c4, 0x0c8, 0x0cc, 0x10c, 0x124, 0x130, 0x144,
                                  0x160, 0x164, 0x168, 0x16c, 0x170, 0x174, 0x178, 0x194, 0x19c, 0x1a0, 0x1a4, 0x1a8, 0x1ac, 0x1b0, 0x1b4, 0x1b8, 0x1bc, 0x1c0,
                                  0x1cc, 0x1d0, 0x1d4, 0x1e8, 0x1f0, 0x1f8, 0x1fc, 0x200, 0x2a0, 0x2a4, 0x2a8, 0x2ac, 0x2b0, 0x2b4, 0x2bc, 0x2c0, 0x2c8, 0x2d0,
                                  0x2d4, 0x2d8, 0x310, 0x330, 0x390};

// Of a block that is written back whole: a trigger, a status or an interrupt word.
constexpr bool skip(Kind k, uint32_t o) {
    switch (k) {
    case kTop_: return !(o == 0x004u || o == 0x028u || (o >= 0x2f4u && o <= 0x2f8u) || o == 0x3f0u || (o >= 0x410u && o < 0x490u) || o == 0x124u ||
                        (o >= 0x060u && o < 0x070u));
    case kVbif_: return !((o >= 0x004u && o < 0x190u) || o >= 0x550u);   // not the error and halt words
    case kIntf_:   // on/off, counters, status, the old interrupt words; auto refresh is the driver's
        return o == 0x000u || o == 0x0acu || o == 0x0b0u || (o >= 0x1c0u && o <= 0x1c8u) || o == 0x26cu || o == 0x278u || o == 0x298u ||
               (o >= 0x2acu && o <= 0x2b4u);
    case kCtl_: return !(o == 0x000u || o == 0x004u || o == 0x008u || o == 0x00cu || o == 0x010u || o == 0x014u || (o >= 0x040u && o < 0x0c0u) ||
                        (o >= 0x0e4u && o <= 0x0fcu) || (o >= 0x12cu && o <= 0x134u));
    default: return false;
    }
}

// Reads and writes go through Io: rd(offset), wr(offset, value), memoryPath(on), delayUs(us), sleepMs(ms).
template <class Io> struct Cold {
    Io io;
    uint32_t *snap;            // kTotal words
    uint32_t pending;          // switched off in order: every register behind the domains is out of reach
    const char *step, *failed;
    uint32_t diff[4], first[4];   // after a rebuild, words that read otherwise than before: clocks, PHY, DSI host, DPU; and the first of each
    struct Changed { uint32_t off, was, now; } changed[32] = {};
    uint32_t changes = 0u;        // how many of them are filled in

    // The stored word of an offset, 0 when it is in no block.
    uint32_t was(uint32_t off) const {
        const uint32_t *s = snap;
        for (const Block &b : kBlocks) {
            if (off >= b.off && off < b.off + 4u * b.words) return s[(off - b.off) / 4u];
            s += b.words;
        }
        return 0u;
    }
    bool fail(const char *what) { if (!failed[0]) failed = what; return false; }
    bool poll(uint32_t off, uint32_t mask, uint32_t want, uint32_t stepUs, uint32_t limitUs, const char *what) {
        for (uint32_t t = 0;; t += stepUs) {
            if ((io.rd(off) & mask) == want) return true;
            if (t >= limitUs) return fail(what);
            io.delayUs(stepUs);
        }
    }
    void back(uint32_t off) { io.wr(off, was(off)); }

    // ---- 1. the clock controller -------------------------------------------------------------------------------------------------------
    bool pllUsed(unsigned p) {   // by the MDP or the bus clock: 0 crystal, 1 PLL0, 4/6 PLL1
        const uint32_t a = (was(kCc + kRcgMdp + 4u) >> 8) & 7u, b = (was(kCc + kRcgAhb + 4u) >> 8) & 7u;
        return p == 0u ? a == 1u : (a == 4u || a == 6u || b == 4u || b == 6u);
    }
    bool pllRuns(uint32_t b) { return (io.rd(b + 4u) & 1u) != 0u && (io.rd(b) & (kPllLock | kPllOut)) == (kPllLock | kPllOut); }
    bool pllEnable(uint32_t b) {
        io.wr(b, io.rd(b) | kPllReset);
        io.wr(b + 4u, 1u);
        if (!poll(b, kPllLock, kPllLock, 1, 1500, "a display PLL did not lock")) return false;
        io.wr(b + 0x18u, io.rd(b + 0x18u) | 7u);
        io.wr(b, io.rd(b) | kPllOut);
        return true;
    }
    bool pllOn(unsigned p) {
        static const uint8_t words[] = {0x10, 0x14, 0x20, 0x24, 0x28, 0x18, 0x1c, 0x2c, 0x30};
        const uint32_t b = kCc + 0x1000u * p;
        if (pllRuns(b)) return true;
        for (uint8_t w : words) io.wr(b + w, w == 0x18u ? was(b + w) & ~7u : was(b + w));
        io.wr(b, io.rd(b) & ~kPllOut);
        io.wr(b + 4u, 0u);
        io.wr(b, io.rd(b) | kPllReset);
        if (io.rd(b) & kPllPcal) {   // never calibrated since its power came: once up and down
            if (!pllEnable(b)) return false;
            io.wr(b, io.rd(b) & ~kPllOut);
            io.wr(b + 0x18u, io.rd(b + 0x18u) & ~7u);
            io.wr(b + 4u, 0u);
        }
        return pllEnable(b);
    }
    bool branchOn(uint32_t cbcr) {   // only when it was on
        if (!(was(kCc + cbcr) & 1u)) return true;
        io.wr(kCc + cbcr, was(kCc + cbcr) & 0x7fffffffu);
        return poll(kCc + cbcr, 1u << 31, 0u, 1, 500, "a display clock did not start");
    }
    bool rcgBack(uint32_t cmd, bool mnd) {
        const uint32_t c = kCc + cmd;
        // While bit 0 is set the source still runs from its old parent, whatever the configuration reads.
        if (!(io.rd(c) & 1u) && io.rd(c + 4u) == was(c + 4u) && (!mnd || (io.rd(c + 8u) == was(c + 8u) && io.rd(c + 0xcu) == was(c + 0xcu) && io.rd(c + 0x10u) == was(c + 0x10u)))) return true;
        if (mnd) for (uint32_t k = 8u; k <= 0x10u; k += 4u) back(c + k);
        back(c + 4u);
        io.wr(c, io.rd(c) | 1u);
        return poll(c, 1u, 0u, 1, 1000, "a display clock source did not switch");
    }
    bool clocksOn() {
        step = "clocks";
        io.memoryPath(true);   // gcc_disp_hf_axi_clk
        static const uint32_t list1[] = {0xe05cu, 0xe064u, 0xc008u, 0xc00cu, 0xf000u};
        for (uint32_t o : list1) back(kCc + o);
        for (unsigned p = 0; p < 2u; ++p) if (pllUsed(p) && !pllOn(p)) return false;
        static const uint32_t list2[] = {0x9000u, 0xb000u};
        for (uint32_t g : list2) {
            if (was(kCc + g) & 1u) continue;   // it was off
            io.wr(kCc + g, was(kCc + g) & 0x7ffffffeu);
            if (!poll(kCc + g + 4u, 1u << 16, 1u << 16, 1, 3000, "the display power domain did not come up")) return false;
        }
        if (!rcgBack(kRcgAhb, false)) return false;
        back(kCc + 0x8374u);
        static const uint32_t list3[] = {0x80c4u, 0x80c0u, 0xa028u, 0xc004u};
        for (uint32_t c : list3) if (!branchOn(c)) return false;
        if (!rcgBack(kRcgMdp, false)) return false;
        static const uint32_t list4[] = {0x8010u, 0xa004u, 0x8020u, 0xa014u, 0x8030u};
        for (uint32_t c : list4) if (!branchOn(c)) return false;
        if (!rcgBack(kRcgVsync, false)) return false;
        static const uint32_t list5[] = {0x8040u, 0xa024u};
        for (uint32_t c : list5) if (!branchOn(c)) return false;
        return rcgBack(kRcgEsc0, false);
    }

    // ---- 2. the PHY, its PLL and the link clocks -----------------------------------------------------------------------------------------
    // PHY v7.2 (the 3 nm one): the words between CTRL_0 = 0x60 and its full value, then the rest; the PLL in the order Linux writes it.
    bool phyOn() {
        step = "PHY";
        io.wr(kPhy + 0x1acu, 1u);   // the reference
        io.delayUs(500);
        if (!poll(kPhy + 0x140u, 1u, 1u, 5, 1000, "the PHY's reference did not come up")) return false;
        io.wr(kPhy + 0x024u, 0x60u);
        io.wr(kPhy + 0x03cu, 0u);
        io.wr(kPhy + 0x01cu, 0u);
        for (uint16_t w : kPhyEarly) back(kPhy + w);
        back(kPhy + 0x024u);
        for (uint16_t w : kPhyLate) back(kPhy + w);
        io.wr(kPhy + 0x0a8u, 0u);
        io.wr(kPhy + 0x0acu, 0u);
        back(kPhy + 0x0a4u);   // the lanes rested when it went off and rest again: the panel's wake ends that the usual way
        for (uint32_t lane = 0; lane < 5u; ++lane) for (uint32_t w = 0; w < 0x1cu; w += 4u) back(kPhy + 0x200u + 0x80u * lane + w);
        step = "PLL";
        io.wr(kPll + 0x028u, 0xc0u);
        io.delayUs(1);
        for (uint16_t w : kPllOrder) back(kPll + w);
        back(kPhy + 0x010u);
        io.wr(kPhy + 0x03cu, 1u);
        if (!poll(kPll + 0x1b0u, 1u, 1u, 100, 5000, "the panel link's PLL did not lock")) { io.wr(kPhy + 0x03cu, 0u); return false; }
        io.wr(kPhy + 0x128u, 1u);
        io.wr(kPhy + 0x128u, 0u);
        back(kPhy + 0x030u);
        back(kPhy + 0x014u);
        io.wr(kPhy + 0x01cu, 1u);
        step = "link clocks";
        if (!rcgBack(kRcgByte0, false) || !rcgBack(kRcgPclk0, true)) return false;
        back(kCc + 0x81acu);
        static const uint32_t list7[] = {0x8054u, 0x8044u, 0x8004u, 0x8048u};
        for (uint32_t c : list7) if (!branchOn(c)) return false;
        if ((was(kCc + 0x80c8u) & 1u) && (!rcgBack(kRcgOsc, false) || !branchOn(0x80c8u))) return false;
        if ((was(kCc + 0x80ccu) & 1u) && (!rcgBack(kRcgEsync0, true) || !branchOn(0x80ccu))) return false;
        return true;
    }

    // ---- 3. the DSI host -------------------------------------------------------------------------------------------------------------------
    bool dsiOn() {
        step = "DSI host";
        io.wr(kDsiCtrl, 0u);
        for (uint16_t w : kDsiWords) back(kDsi + w);
        io.wr(kDsi + 0x15cu, 0u);   // no test pattern
        io.wr(kDsiClk, 0x23fu);
        io.wr(kDsiReset, was(kDsiReset) | 1u);
        io.sleepMs(1);
        io.wr(kDsiReset, was(kDsiReset) & ~1u);   // 0x1c00: without it the panel takes eleven lines of a picture and no more
        back(kDsiClk);
        io.wr(kDsiIntr, was(kDsiIntr) & 0xaaaaaaaau);
        io.wr(kDsiCtrl, was(kDsiCtrl));
        io.wr(kPhy + 0x01cu, 0u);   // the retime FIFO starts anew with the host's clock
        io.wr(kPhy + 0x01cu, 1u);
        return true;
    }

    // ---- 4. MDSS, VBIF and the DPU ---------------------------------------------------------------------------------------------------------
    // Configuration that reads otherwise than stored is written back. Never a trigger, a status or an interrupt word.
    bool dpuOn() {
        step = "DPU";
        io.wr(kVbif + 0x208u, 0u);
        const uint32_t *s = snap;
        for (const Block &b : kBlocks) {
            for (uint32_t i = 0; b.kind >= kMdss_ && i < b.words; ++i) {
                const uint32_t o = b.off + 4u * i;
                if (!skip(b.kind, 4u * i) && io.rd(o) != s[i]) io.wr(o, s[i]);
            }
            s += b.words;
        }
        return true;
    }

    // ---- 5. one frame ----------------------------------------------------------------------------------------------------------------------
    bool frame() {
        step = "frame";
        const uint32_t dsc = was(kCtl0 + 0x0e8u), merge = was(kCtl0 + 0x0e4u), intf = was(kCtl0 + 0x0f4u);
        uint32_t flush = 0x3u | (1u << 6) | (1u << 7) | (1u << 17) | (1u << 31);   // both pipes, both mixers, the controller, the interface
        if (dsc) { io.wr(kCtl0 + 0x104u, dsc); flush |= 1u << 22; }
        if (merge) { io.wr(kCtl0 + 0x100u, merge); flush |= 1u << 23; }
        io.wr(kCtl0 + 0x110u, intf ? intf : 2u);
        io.wr(kCtl0 + 0x018u, flush);   // taken with the first frame after the panel woke; no start here, the panel sleeps
        return true;
    }

    // ---- 0. off, in order ----------------------------------------------------------------------------------------------------------------------
    // The order of dpu_runtime_suspend, msm_mdss_disable and gdsc_disable: the port to the memory is halted, the clocks stop, then both power
    // domains go off, which also parts the display from the bus and its translation unit. With the rail taken from
    // under a running display, the first fetch after the wake restarts the tablet. Nobody may touch the display from here to the rebuild.
    bool branchOff(uint32_t cbcr) {
        if (!(io.rd(kCc + cbcr) & 1u)) return true;
        io.wr(kCc + cbcr, io.rd(kCc + cbcr) & ~1u);
        return poll(kCc + cbcr, 1u << 31, 1u << 31, 1, 500, "a display clock did not stop");
    }
    bool rcgPark(uint32_t cmd) {   // on the crystal
        const uint32_t c = kCc + cmd;
        if ((io.rd(c + 4u) & 0x71fu) == 0u) return true;
        io.wr(c, io.rd(c) | 2u);
        if (!poll(c, 1u << 31, 0u, 1, 500, "a display clock source did not start")) return false;
        io.wr(c + 4u, io.rd(c + 4u) & ~0x71fu);
        io.wr(c, io.rd(c) | 1u);
        const bool ok = poll(c, 1u, 0u, 1, 1000, "a display clock source did not park");
        io.wr(c, io.rd(c) & ~2u);
        return ok;
    }
    bool allOff() {
        step = "halt the port";
        io.wr(kVbif + 0x004u, io.rd(kVbif + 0x004u) | 1u);
        io.wr(kVbif + 0x208u, 1u);
        if (!poll(kVbif + 0x20cu, 1u, 1u, 100, 4000, "the display's memory port did not halt")) return false;
        step = "link off";
        io.wr(kDsiCtrl, 0u);
        io.wr(kDsiClk, 0u);
        static const uint32_t link[] = {0x8004u, 0x8044u, 0x8048u, 0x80c8u, 0x80ccu, 0x8054u};
        for (uint32_t c : link) if (!branchOff(c)) return false;
        if (!rcgPark(kRcgPclk0) || !rcgPark(kRcgByte0)) return false;
        io.wr(kPhy + 0x01cu, 0u);
        io.wr(kPhy + 0x03cu, 0u);   // the link's PLL
        step = "clocks off";
        static const uint32_t mdp[] = {0xa024u, 0x8040u, 0x8030u, 0xa014u, 0x8020u, 0xa004u, 0x8010u};
        for (uint32_t c : mdp) if (!branchOff(c)) return false;
        if (!rcgPark(kRcgMdp) || !rcgPark(kRcgEsc0)) return false;
        io.memoryPath(false);
        static const uint32_t ahb[] = {0xa028u, 0x80c4u, 0x80c0u};
        for (uint32_t c : ahb) if (!branchOff(c)) return false;
        if (!rcgPark(kRcgAhb)) return false;
        step = "domains off";
        static const uint32_t dom[] = {0xb000u, 0x9000u};
        for (uint32_t g : dom) {
            if (was(kCc + g) & 1u) continue;
            if (io.rd(kCc + g) & 2u) { io.wr(kCc + g, io.rd(kCc + g) & ~2u); io.delayUs(1); }
            io.wr(kCc + g, io.rd(kCc + g) | 1u);
            if (!poll(kCc + g + 4u, 1u << 15, 1u << 15, 1, 3000, "a display power domain did not go off")) return false;
        }
        for (unsigned p = 0; p < 2u; ++p) {
            if (!pllUsed(p)) continue;
            const uint32_t b = kCc + 0x1000u * p;
            io.wr(b, io.rd(b) & ~kPllOut);
            io.wr(b + 0x18u, io.rd(b + 0x18u) & ~7u);
            io.wr(b + 4u, 0u);
        }
        return true;
    }

    bool rebuild() {
        failed = "";
        if (!(clocksOn() && phyOn() && dsiOn() && dpuOn() && frame())) return false;
        compare();
        step = "on";
        return true;
    }

    // Status words differ by themselves, so this is for reading, not for a verdict.
    void compare() {
        const uint32_t *s = snap;
        changes = 0u;
        for (uint32_t g = 0; g < 4u; ++g) diff[g] = first[g] = 0u;
        for (const Block &b : kBlocks) {
            const uint32_t g = b.kind == kCc_ ? 0u : b.kind == kPhy_ || b.kind == kPll_ ? 1u : b.kind == kDsi_ ? 2u : 3u;
            for (uint32_t i = 0; i < b.words; ++i) {
                if (skip(b.kind, 4u * i)) continue;
                const uint32_t now = io.rd(b.off + 4u * i);
                if (now == s[i]) continue;
                if (changes < sizeof(changed) / sizeof(changed[0])) changed[changes++] = {b.off + 4u * i, s[i], now};
                if (diff[g]++ == 0u) first[g] = b.off + 4u * i;
            }
            s += b.words;
        }
    }

    // 0 = stored and off. -2 = not a running display, nothing touched. -3 = a step failed and everything is back.
    // -4 = a step failed and so did the way back: still pending, restore() tries again.
    int save() {
        if (pending || (io.rd(kCc + 0x9000u) & 1u) != 0u || (io.rd(kDsiCtrl) & 5u) != 5u) return -2;
        uint32_t *s = snap;
        for (const Block &b : kBlocks)
            for (uint32_t i = 0; i < b.words; ++i) *s++ = io.rd(b.off + 4u * i);
        failed = "";
        pending = 1u;
        if (allOff()) { step = "off"; return 0; }
        const char *why = failed, *at = step;
        const bool ok = rebuild();
        failed = why;
        step = at;
        if (ok) pending = 0u;
        return ok ? -3 : -4;
    }

    int restore() {   // 1 = rebuilt, 0 = nothing was off, -1 = failed, still off
        if (!pending) return 0;
        if (!rebuild()) return -1;
        pending = 0u;
        return 1;
    }
};

// ---- whether a picture reaches the panel ----
// The frame counter follows the panel's own pulse and says nothing about the link. A flush that was taken and a transfer that ended do: a link
// that breaks off in the middle of a picture never reports the end. For a panel that is awake; `ms` is the limit of each of the two.
enum Miss : uint32_t { kNoMiss = 0u, kNoAnswer, kNotTaken, kNotSent, kMisses };   // kNoAnswer: a command of the panel's wake did not go out
constexpr const char *kMissNames[kMisses] = {"none", "a command did not reach the panel", "the picture was not taken", "no picture was sent"};
constexpr uint32_t kFlushPicture = 0x3u, kDsiIntrStatus = 0x01110101u, kDsiFrameDone = 1u << 8;   // the last stays set until 1 is written
template <class Io> Miss pictureMiss(Io &io, uint32_t ms) {
    for (uint32_t t = 0; (io.rd(kCtl0 + 0x018u) & kFlushPicture) != 0u; ++t) {
        if (t >= ms) return kNotTaken;
        io.sleepMs(1);
    }
    io.wr(kDsiIntr, (io.rd(kDsiIntr) & ~kDsiIntrStatus) | kDsiFrameDone);
    for (uint32_t t = 0; (io.rd(kDsiIntr) & kDsiFrameDone) == 0u; ++t) {
        if (t >= ms) return kNotSent;
        io.sleepMs(1);
    }
    return kNoMiss;
}

// ---- the test: panel off, display off and on again, panel on, without a system sleep ----
struct Cycle {
    int save, back;        // results of save() and restore()
    uint32_t litBefore;    // the panel was on, so it goes on again
    uint32_t frames;       // counted at the panel's pulse after that
    uint32_t fault;        // SMMU fault status of the display's bank
    uint32_t miss;         // Miss, looked at when the panel woke
};
enum Verdict : uint32_t { kPassed = 0, kNotRun, kRefused, kPutBack, kHalfOff, kNotBack, kNoFrames, kFault, kNoPicture };
constexpr const char *kVerdicts[] = {"passed", "not run", "refused", "refused half way, put back", "half off", "did not come back", "no frames", "SMMU fault", "no picture on the panel"};
constexpr Verdict judge(const Cycle &c) {
    if (c.save == -4) return c.back == 1 ? kPutBack : kHalfOff;
    if (c.save == -3) return kPutBack;
    if (c.save != 0) return kRefused;
    if (c.back != 1) return kNotBack;
    if (c.fault != 0u) return kFault;
    if (c.litBefore && c.miss != kNoMiss) return kNoPicture;
    return c.litBefore && c.frames == 0u ? kNoFrames : kPassed;
}
constexpr uint32_t kMaxCycles = 100u, kMinHoldMs = 1u, kMaxHoldMs = 10000u;

// Whether the display has to be brought back after save() answered this.
constexpr bool owesRebuild(int save) { return save == 0 || save == -4; }

}  // namespace opd2515_dispcold
