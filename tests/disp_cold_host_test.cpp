// SPDX-License-Identifier: BSD-2-Clause-Patent
// The display without power: Opd2515DispGate.h (nobody is inside when the power goes, no picture is lost) and Opd2515DispColdProto.h (off in
// order, built up again) on a model of the hardware. The model's rules are the hardware's, not the driver's: an access behind a power domain
// that is off, or without the bus clock, never ends; a domain loses its registers when it goes off; a clock source switches only while both
// its old and its new parent run; a domain goes off only after the port to the
// memory is halted, and a PLL only after the last clock source has left it.
#include "Opd2515DispColdProto.h"
#include "Opd2515DispGate.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <thread>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("disp_cold_host_test: line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

// ---- the gate ----
namespace gate {
using namespace opd2515_dispgate;

static void oneAfterTheOther() {
    Gate g = {};
    {
        Use a(g);
        CHECK(a.ok && !isEmpty(g));
        Use inner(g);                                   // the undo of direct scanout runs inside a flip
        CHECK(inner.ok);
        close(g);
        CHECK(!isEmpty(g));                             // both are still inside: the power stays
        Use late(g);
        CHECK(!late.ok);
    }
    CHECK(isEmpty(g) && isClosed(g));
    open(g);
    Use b(g);
    CHECK(b.ok);
}

// Flips on one thread, power off and on with a rebuild on the other: no access without power, and after a rebuild the pipes hold the
// newest picture, also when a flip came in while the gate opened.
static void flipsAgainstPower() {
    Gate g = {};
    Picture pic = {};
    std::atomic<bool> power{true}, stop{false};
    std::atomic<unsigned> hangs{0}, kept{0}, shown{0};
    std::atomic<uint32_t> pipe{0}, newest{0};
    const auto show = [&](uint32_t iova, uint32_t stride) {
        if (!power || stride != 6720u) ++hangs;
        pipe = iova;
    };
    std::thread flips([&] {
        for (uint32_t n = 1; !stop; ++n) {
            newest = n;
            if (pic.flip(g, n, 6720u, [&] { if (!power) ++hangs; return false; }, show) == kShown) ++shown; else ++kept;
        }
    });
    for (int round = 0; round < 3000; ++round) {
        close(g);
        while (!isEmpty(g)) std::this_thread::yield();
        power = false;
        pipe = 0u;                       // lost with the power
        std::this_thread::yield();
        power = true;
        open(g);
        pic.again(show);
    }
    stop = true;
    flips.join();
    pic.again(show);
    CHECK(hangs == 0 && kept + shown == newest && pipe == newest);
}

// The interleaving that a lost picture needs, step by step: the flip sees the gate shut, then everything opens before it goes on.
static void pictureNotLost() {
    Gate g = {};
    Picture pic = {};
    uint32_t pipe = 0u;
    const auto show = [&](uint32_t iova, uint32_t) { pipe = iova; };
    const auto fine = [] { return false; };
    pic.again(show);
    CHECK(pipe == 0u);                                  // nothing was ever shown
    CHECK(pic.flip(g, 0x80000000u, 6720u, fine, show) == kShown && pipe == 0x80000000u);
    close(g);
    CHECK(pic.flip(g, 0x82000000u, 6720u, fine, show) == kKept && pipe == 0x80000000u);
    CHECK(pic.flip(g, 0x84000000u, 8192u, fine, show) == kKept);
    open(g);
    pic.again(show);
    CHECK(pipe == 0x84000000u);
    // A newer picture arrives while the rebuild shows the older one.
    bool once = false;
    std::vector<uint32_t> order;
    pic.again([&](uint32_t iova, uint32_t) {
        order.push_back(iova);
        if (!once) {
            once = true;
            CHECK(pic.flip(g, 0x86000000u, 6720u, fine, show) == kShown);
        }
        pipe = iova;                                    // the older one lands last
    });
    CHECK(order.size() == 2u && pipe == 0x86000000u);
}

// A fault that the switching leaves behind is no picture's fault: nobody asks while the gate is shut.
static void faultOfTheSwitching() {
    Gate g = {};
    Picture pic = {};
    uint32_t pipe = 0u, asked = 0u;
    bool fault = false;
    const auto show = [&](uint32_t iova, uint32_t) { pipe = iova; };
    const auto faulted = [&] { ++asked; return fault; };
    CHECK(pic.flip(g, 0x80000000u, 6720u, faulted, show) == kShown && asked == 1u);
    close(g);
    fault = true;
    CHECK(pic.flip(g, 0x82000000u, 6720u, faulted, show) == kKept && asked == 1u);
    fault = false;                                      // the rebuild clears it before it opens the gate
    reopen(g, [] {}, [&] { pic.again(show); });
    CHECK(pipe == 0x82000000u);
    fault = true;                                       // a picture's own: not shown, and not the one to come back to
    CHECK(pic.flip(g, 0x84000000u, 6720u, faulted, show) == kFaulted && asked == 2u && pipe == 0x82000000u);
    pic.again(show);
    CHECK(pipe == 0x82000000u && isEmpty(g));
}

// Switching off was refused after the gate was shut: what macOS handed over meanwhile is shown, with the mappings as they are now.
static void refusedKeepsThePicture() {
    Gate g = {};
    Picture pic = {};
    uint32_t pipe = 0u, order = 0u;
    const auto show = [&](uint32_t iova, uint32_t) { CHECK(!isClosed(g)); pipe = iova; order = order * 10u + 2u; };
    const auto fine = [] { return false; };
    CHECK(pic.flip(g, 0x80000000u, 6720u, fine, show) == kShown);
    close(g);
    CHECK(pic.flip(g, 0x82000000u, 6720u, fine, show) == kKept);
    order = 0u;
    reopen(g, [&] { CHECK(!isClosed(g)); order = order * 10u + 1u; }, [&] { pic.again(show); });
    CHECK(pipe == 0x82000000u && order == 12u);
}
}  // namespace gate

// ---- off and on ----
using namespace opd2515_dispcold;

struct Range { uint32_t from, size; };
// live.dts: mdp_phys and vbif_phys of qcom,mdss_mdp@9800000, mdss_dsi0, mdss_dsi_phy0 (PHY and PLL) and the clock controller
constexpr Range kOwned[] = {{0x0u, 0x1c8800u}, {0x316000u, 0x2008u}, {0x2c0000u, 0x1000u}, {0x2c1000u, 0xa00u}, {0x3a2000u, 0x20000u}};

static void tables() {
    uint32_t n = 0u;
    for (const Block &b : kBlocks) {
        CHECK(b.words != 0u && (b.off & 3u) == 0u && b.off + 4u * b.words <= kSpan);
        bool inside = false;
        for (const Range &r : kOwned) inside = inside || (b.off >= r.from && b.off + 4u * b.words <= r.from + r.size);
        CHECK(inside);
        for (const Block &o : kBlocks) CHECK(&o == &b || b.off + 4u * b.words <= o.off || o.off + 4u * o.words <= b.off);
        n += b.words;
    }
    CHECK(n == kTotal);
    CHECK(skip(kCtl_, 0x018u) && skip(kCtl_, 0x01cu) && skip(kCtl_, 0x110u));   // flush, start, interface flush
    CHECK(skip(kVbif_, 0x208u) && skip(kVbif_, 0x20cu) && skip(kVbif_, 0x190u)); // halt, its answer, errors
    CHECK(skip(kIntf_, 0x0acu) && !skip(kIntf_, 0x004u));                       // the frame counter; the configuration
}

struct Machine {
    std::map<uint32_t, uint32_t> reg;
    bool memPath = true;
    bool halted = false;
    bool offInOrder = false;     // the way down: nothing may still use what stops
    uint32_t hangs = 0, badOff = 0, flushes = 0, badSwitch = 0;
    uint32_t noLock = 0u;        // the PHY's PLL does not lock
    uint32_t stuck = 0u;         // this clock does not stop
    uint32_t noGdsc = 0u;        // the domains do not come up
    uint32_t stuckRcg = 0u;      // this clock source never finishes a switch

    static bool mdss(uint32_t o) { return o < kCc; }
    bool domain(uint32_t g) { return (reg[kCc + g] & 1u) == 0u; }
    bool runs(uint32_t cbcr) { return (reg[kCc + cbcr] & 1u) != 0u; }
    bool reach(uint32_t o) { return !mdss(o) || (domain(0x9000u) && runs(0x80c4u)); }
    bool pllLocked(uint32_t p) { return (reg[kCc + p * 0x1000u] & (kPllReset | kPllOut)) == (kPllReset | kPllOut) && (reg[kCc + p * 0x1000u + 4u] & 1u); }
    bool linkPll() { return reg[kPhy + 0x3cu] == 1u && (reg[kPhy + 0x1acu] & 1u) && !noLock; }
    bool parent(uint32_t cmd, uint32_t cfg) {
        const uint32_t src = (cfg >> 8) & 7u;
        if (src == 0u) return true;
        if (cmd == kRcgByte0 || cmd == kRcgPclk0) return linkPll();
        return src == 1u ? pllLocked(0u) : pllLocked(1u);
    }
    void lose(bool rail) {
        for (auto &r : reg) if (mdss(r.first) || rail) r.second = 0u;
        if (rail) { reg[kCc + 0x9000u] = reg[kCc + 0xb000u] = 1u; reg[kCc] = reg[kCc + 0x1000u] = kPllPcal; }
    }
    uint32_t rd(uint32_t o) {
        if (!reach(o)) { ++hangs; return 0u; }
        const uint32_t v = reg[o], c = o - kCc;
        if (o == kVbif + 0x20cu) return reg[kVbif + 0x208u] & 1u;
        if (o == kPhy + 0x140u) return reg[kPhy + 0x1acu] & 1u;
        if (o == kPll + 0x1b0u) return linkPll() ? 1u : 0u;
        if (o < kCc) return v;
        if (c == 0u || c == 0x1000u) return (v & ~kPllLock) | ((v & kPllReset) && (reg[o + 4u] & 1u) ? kPllLock : 0u);
        if (c == 0x9004u || c == 0xb004u) return domain(c - 4u) ? noGdsc ? 0u : 1u << 16 : 1u << 15;
        if (cbcr(c)) return (v & 0x7fffffffu) | ((v & 1u) || c == stuck ? 0u : 1u << 31);
        return v;
    }
    static bool cbcr(uint32_t c) {
        static const uint32_t all[] = {0x8004, 0x8010, 0x8020, 0x8030, 0x8040, 0x8044, 0x8048, 0x8054, 0x80c0, 0x80c4, 0x80c8, 0x80cc, 0xa004, 0xa014, 0xa024, 0xa028, 0xc004};
        for (uint32_t a : all) if (a == c) return true;
        return false;
    }
    void wr(uint32_t o, uint32_t v) {
        if (!reach(o)) { ++hangs; return; }
        const uint32_t c = o - kCc;
        if (o >= kCc && (c == 0x9000u || c == 0xb000u)) {
            const bool was = domain(c);
            reg[o] = v;
            if (was && (v & 1u)) {
                if (!halted || runs(0x8010u) || memPath || (c == 0x9000u && domain(0xb000u))) ++badOff;
                if (c == 0x9000u) lose(false);
            }
            return;
        }
        static const uint32_t rcg[] = {kRcgMdp, kRcgAhb, kRcgEsc0, kRcgVsync, kRcgByte0, kRcgPclk0, kRcgOsc, kRcgEsync0};
        for (uint32_t cmd : rcg) {
            if (o < kCc || c != cmd) continue;
            if (c == stuckRcg) { reg[o] = v | (reg[o] & 1u); return; }
            if ((v & 1u) && !parent(cmd, reg[o + 4u])) { ++badSwitch; reg[o] = v; return; }   // stays pending
            reg[o] = v & ~1u;
            return;
        }
        if (o == kCtl0 + 0x018u) ++flushes;
        reg[o] = v;
        if (o == kVbif + 0x208u) halted = (v & 1u) != 0u;
        // A PLL that stops under a clock source which still uses it.
        for (uint32_t cmd : {kRcgMdp, kRcgAhb, kRcgByte0, kRcgPclk0})
            if ((o == kPhy + 0x3cu || c == 4u || c == 0x1004u) && v == 0u && offInOrder && !parent(cmd, reg[kCc + cmd + 4u])) ++badOff;
    }
};

struct Io {
    Machine *m;
    uint32_t rd(uint32_t o) { return m->rd(o); }
    void wr(uint32_t o, uint32_t v) { m->wr(o, v); }
    void memoryPath(bool on) { m->memPath = on; }
    void delayUs(uint32_t) {}
    void sleepMs(uint32_t) {}
};

// A display as the boot chain leaves it: every known word has a value of its own.
static void boot(Machine &m) {
    for (const Block &b : kBlocks)
        for (uint32_t i = 0; i < b.words; ++i) m.reg[b.off + 4u * i] = 0x01000000u + b.off + 4u * i;
    for (uint32_t c = 0x8000u; c < 0xf100u; c += 4u) {
        if (Machine::cbcr(c) && m.reg.count(kCc + c)) m.reg[kCc + c] = 1u;
    }
    m.reg[kCc + 0x80c8u] = m.reg[kCc + 0x80ccu] = 0u;                 // not used by a panel in command mode
    for (uint32_t p = 0; p < 2u; ++p) { m.reg[kCc + 0x1000u * p] = kPllReset | kPllOut; m.reg[kCc + 0x1000u * p + 4u] = 1u; m.reg[kCc + 0x1000u * p + 0x18u] = 0x107u; }
    m.reg[kCc + 0x9000u] = m.reg[kCc + 0xb000u] = 0xf8020000u;         // on
    const uint32_t src[][2] = {{kRcgMdp, 0x105u}, {kRcgAhb, 0x601u}, {kRcgEsc0, 0u}, {kRcgVsync, 0u}, {kRcgByte0, 0x101u}, {kRcgPclk0, 0x101u}, {kRcgOsc, 0u}, {kRcgEsync0, 0u}};
    for (const auto &s : src) { m.reg[kCc + s[0]] = 0u; m.reg[kCc + s[0] + 4u] = s[1]; }
    m.reg[kPhy + 0x1acu] = m.reg[kPhy + 0x3cu] = m.reg[kPhy + 0x1cu] = 1u;
    m.reg[kPhy + 0x0a4u] = 0x1fu;                                      // the lanes rest
    m.reg[kPhy + 0x0a8u] = m.reg[kPhy + 0x0acu] = m.reg[kPhy + 0x128u] = 0u;
    m.reg[kDsiCtrl] = 0x1f5u;
    m.reg[kDsiReset] = 0x1c00u;
    m.reg[kVbif + 0x208u] = 0u;
}

struct Rig {
    Machine m;
    std::vector<uint32_t> snap = std::vector<uint32_t>(kTotal);
    Cold<Io> cold;
    std::map<uint32_t, uint32_t> before;
    Rig() : cold{{&m}, snap.data(), 0u, "", "", {}, {}} { boot(m); before = m.reg; }
    void same() {   // everything the display works with, except what only reports or triggers
        for (const Block &b : kBlocks) {
            if (b.kind < kMdss_) continue;
            for (uint32_t i = 0; i < b.words; ++i) if (!skip(b.kind, 4u * i)) CHECK(m.reg[b.off + 4u * i] == before[b.off + 4u * i]);
        }
        for (uint32_t c : {0x8004u, 0x8010u, 0x8020u, 0x8030u, 0x8040u, 0x8044u, 0x8048u, 0x8054u, 0x80c0u, 0x80c4u, 0x80c8u, 0x80ccu, 0xa004u, 0xa014u, 0xa024u, 0xa028u, 0xc004u})
            CHECK(m.runs(c) == ((before[kCc + c] & 1u) != 0u));
        for (uint32_t r : {kRcgMdp, kRcgAhb, kRcgEsc0, kRcgByte0, kRcgPclk0}) CHECK(m.reg[kCc + r + 4u] == before[kCc + r + 4u] && (m.reg[kCc + r] & 1u) == 0u);
        CHECK(m.pllLocked(0u) && m.pllLocked(1u) && m.linkPll() && m.domain(0x9000u) && m.domain(0xb000u) && m.memPath);
        CHECK(m.reg[kDsiCtrl] == before[kDsiCtrl] && m.reg[kDsiReset] == 0x1c00u && m.reg[kPhy + 0x0a4u] == 0x1fu && m.reg[kVbif + 0x208u] == 0u);
        CHECK(cold.diff[3] == 0u);
        CHECK(m.hangs == 0u && m.badOff == 0u && m.badSwitch == 0u);
    }
};

static void offAndOn(bool rail) {
    Rig r;
    for (uint32_t n = 1; n <= 3u; ++n) {
        r.m.offInOrder = true;
        CHECK(r.cold.save() == 0);
        r.m.offInOrder = false;
        CHECK(!r.m.domain(0x9000u) && !r.m.domain(0xb000u) && !r.m.memPath && !r.m.runs(0x80c4u) && r.m.hangs == 0u && r.m.badOff == 0u);
        CHECK(r.cold.save() == -2);                          // off already
        if (rail) r.m.lose(true);
        CHECK(r.cold.restore() == 1);
        r.same();
        CHECK(r.m.flushes == n);
        CHECK(r.cold.restore() == 0);                        // once
    }
}

static void refused() {
    Rig r;
    r.m.reg[kDsiCtrl] = 0u;                                  // the DSI host does not run
    const auto was = r.m.reg;
    CHECK(r.cold.save() == -2 && r.cold.pending == 0u && r.m.reg == was && r.cold.restore() == 0);
}

static void clockDoesNotStop() {
    Rig r;
    for (uint32_t c : {0x8004u, 0x8010u, 0x80c4u}) {
        r.m.stuck = c;
        CHECK(r.cold.save() == -3 && r.cold.pending == 0u && r.cold.failed[0] != 0);
        r.m.stuck = 0u;
        r.same();
    }
    CHECK(r.cold.save() == 0 && r.cold.restore() == 1);      // and it works again afterwards
    r.same();
}

static void doesNotComeBack() {
    Rig r;
    CHECK(r.cold.save() == 0);
    r.m.noGdsc = 1u;
    CHECK(r.cold.restore() == -1 && r.cold.pending == 1u && r.cold.failed[0] != 0);
    r.m.noGdsc = 0u;
    r.m.noLock = 1u;
    CHECK(r.cold.restore() == -1 && r.cold.pending == 1u);
    r.m.noLock = 0u;
    CHECK(r.cold.restore() == 1 && r.cold.failed[0] == 0);
    r.same();
    // Half off: a clock that does not stop, and a PLL that then does not lock.
    r.m.stuck = 0x8010u;
    r.m.noLock = 1u;
    CHECK(r.cold.save() == -4 && r.cold.pending == 1u && owesRebuild(-4));
    r.m.stuck = r.m.noLock = 0u;
    CHECK(r.cold.restore() == 1);
    r.same();
}

// A source whose switch hangs reads the wanted configuration all the same. No attempt may take that for done.
static void sourceDoesNotSwitch() {
    for (const bool rail : {false, true}) for (uint32_t cmd : {kRcgByte0, kRcgPclk0, kRcgMdp, kRcgAhb}) {
        Rig r;
        CHECK(r.cold.save() == 0);
        if (rail) r.m.lose(true);
        r.m.stuckRcg = cmd;
        for (int i = 0; i < 4; ++i) CHECK(r.cold.restore() == -1 && r.cold.pending == 1u && (r.m.reg[kCc + cmd] & 1u) != 0u);
        r.m.stuckRcg = 0u;
        CHECK(r.cold.restore() == 1 && r.cold.pending == 0u);
        r.same();
    }
}

// The link after the panel woke: the picture is taken after `take` ms, a transfer ends every `every` ms, 0: never.
struct Link {
    uint32_t take, every, now, intr, others;
    uint32_t rd(uint32_t o) {
        if (o == kCtl0 + 0x018u) return now >= take ? 0u : 0x3u;
        CHECK(o == kDsiIntr);
        return intr;
    }
    void wr(uint32_t o, uint32_t v) {
        CHECK(o == kDsiIntr && (v & 0x01110101u) == 0x100u && (v & 0x02220202u) == (others & 0x02220202u));   // only its own status, the masks stay
        intr &= ~(v & 0x01110101u);
    }
    void sleepMs(uint32_t ms) { while (ms-- != 0u) if (++now, every != 0u && now % every == 0u) intr |= 0x100u; }
};
static void pictures() {
    const uint32_t masks = 0x02020202u;
    for (uint32_t every : {1u, 7u, 17u, 34u}) { Link l = {5u, every, 0u, masks | 0x100u, masks}; CHECK(pictureMiss(l, 100u) == kNoMiss); }
    { Link l = {0u, 0u, 0u, masks | 0x100u, masks}; CHECK(pictureMiss(l, 100u) == kNotSent); }   // an old "ended" does not count
    { Link l = {1000u, 7u, 0u, masks, masks}; CHECK(pictureMiss(l, 100u) == kNotTaken); }
    CHECK(sizeof(kMissNames) / sizeof(kMissNames[0]) == kMisses);
}

static void compareFinds() {
    Rig r;
    CHECK(r.cold.save() == 0 && r.cold.restore() == 1);
    r.m.reg[0x104004u] ^= 1u;
    r.cold.compare();
    CHECK(r.cold.diff[3] == 1u && r.cold.first[3] == 0x104004u);
}

static void verdicts() {
    CHECK(judge({0, 1, 1u, 24u, 0u, 0u}) == kPassed);
    CHECK(judge({0, 1, 0u, 0u, 0u, 0u}) == kPassed);             // the panel stays off, no frames to count
    for (uint32_t miss = 1u; miss < kMisses; ++miss) CHECK(judge({0, 1, 1u, 24u, 0u, miss}) == kNoPicture);   // the pulse alone proves nothing
    CHECK(judge({0, 1, 0u, 0u, 0u, kNoAnswer}) == kPassed);
    CHECK(judge({0, 1, 1u, 0u, 0u, 0u}) == kNoFrames);
    CHECK(judge({0, 1, 1u, 24u, 2u, 0u}) == kFault);
    CHECK(judge({0, -1, 1u, 0u, 0u, 0u}) == kNotBack);
    CHECK(judge({-4, 1, 1u, 24u, 0u, 0u}) == kPutBack && judge({-4, -1, 1u, 0u, 0u, 0u}) == kHalfOff && judge({-3, 0, 1u, 24u, 0u, 0u}) == kPutBack);
    for (int rc : {-1, -2, -5, -6, -8}) CHECK(judge({rc, 0, 1u, 24u, 0u, 0u}) == kRefused && !owesRebuild(rc));
    CHECK(owesRebuild(0) && !owesRebuild(1));
    CHECK(sizeof(kVerdicts) / sizeof(kVerdicts[0]) == kNoPicture + 1u);
}

int main() {
    gate::oneAfterTheOther();
    gate::pictureNotLost();
    gate::faultOfTheSwitching();
    gate::refusedKeepsThePicture();
    gate::flipsAgainstPower();
    tables();
    offAndOn(false);
    offAndOn(true);
    refused();
    clockDoesNotStop();
    doesNotComeBack();
    sourceDoesNotSwitch();
    pictures();
    compareFinds();
    verdicts();
    std::printf("disp_cold_host_test: all passed\n");
}
