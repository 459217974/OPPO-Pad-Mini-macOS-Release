// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opd2515PanelMask.h on a model of the two rounded corner units. The model's rules are the hardware's: a configuration counts from the first
// frame after its flush bits, the memory at once; without power an access never ends and everything is lost.
#include "Opd2515DispColdProto.h"
#include "Opd2515PanelMask.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("panel_mask_host_test: line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

using namespace opd2515_mask;

struct Machine {
    std::map<uint32_t, uint32_t> reg, live;   // as written; as the frames use it
    std::vector<uint32_t> port;               // 18 bits each, from address 0
    bool power = true, frames = true, takes = true;
    bool readsLive = false;                   // which of the two a read answers with is not documented
    uint32_t hangs = 0, outside = 0, writes = 0, slept = 0, now = 0, torn = 0;

    Machine() { boot(); }
    void boot() {
        for (const auto &e : kExpected) reg[e[0]] = e[1];
        for (uint32_t base : kRc) {
            for (uint32_t o = 0; o < kRcSize; o += 4u) reg[base + o] = live[base + o] = 0u;
            reg[base] = live[base] = kIdleValue;
            reg[base + kFirstLine] = live[base + kFirstLine] = 7u;   // something to give back
        }
        reg[kFrames] = 100u;
    }
    void lose() {
        power = false;
        for (uint32_t base : kRc) for (uint32_t o = 0; o < kRcSize; o += 4u) reg[base + o] = live[base + o] = 0u;
        port.clear();
        reg[kCtlFlush] = reg[kDsppFlush[0]] = reg[kDsppFlush[1]] = 0u;
    }
    static bool unit(uint32_t o) {
        for (uint32_t base : kRc) if (o >= base && o < base + kRcSize) return true;
        return false;
    }
    void frame() {
        ++reg[kFrames];
        if (!takes) return;
        if (reg[kCtlFlush] & kFlushDspp) {
            for (uint32_t u = 0; u < kUnits; ++u) {
                if (!(reg[kDsppFlush[u]] & kFlushRc)) continue;
                for (uint32_t o = 0; o < kRcSize; o += 4u) live[kRc[u] + o] = reg[kRc[u] + o];
                reg[kDsppFlush[u]] = 0u;
            }
        }
        reg[kCtlFlush] = 0u;
    }
    bool shows(uint32_t u) const { return live.at(kRc[u] + kConfig) == kOn && port.size() == 2u * kStreamWords; }
};

struct Io {
    Machine *m;
    uint32_t rd(uint32_t o) {
        if (!m->power) { ++m->hangs; return 0u; }
        if (!Machine::unit(o) && !m->reg.count(o)) ++m->outside;
        return m->readsLive && Machine::unit(o) ? m->live[o] : m->reg[o];
    }
    void wr(uint32_t o, uint32_t v) {
        if (!m->power) { ++m->hangs; return; }
        ++m->writes;
        if (o == kCtlFlush || o == kDsppFlush[0] || o == kDsppFlush[1]) { m->reg[o] |= v; return; }   // bits are only added
        if (!Machine::unit(o)) { ++m->outside; return; }
        if (o == kRc[0] + kData) {
            if (v & (1u << 30)) m->port.clear();
            if (m->frames && m->live[kRc[0] + kConfig] != 0u) ++m->torn;   // the memory of a mask on the screen
            m->port.push_back(v & 0x3ffffu);
            return;
        }
        m->reg[o] = v;
    }
    void sleepMs(uint32_t ms) { while (ms-- != 0u) if (++m->slept, m->frames && m->slept % 8u == 0u) m->frame(); }
    uint32_t us() { return ++m->now; }
};

struct Rig {
    Machine m;
    Mask<Io> mask = {{&m}, {}, false, false, kNever, 0u, 0u, 0u, 0u};
    void fine() { CHECK(m.hangs == 0u && m.outside == 0u && m.torn == 0u); }
    bool asFound() {
        for (uint32_t base : kRc) for (uint32_t o : kKept) if (m.live[base + o] != (o == kFirstLine ? 7u : 0u)) return false;
        return true;
    }
};

static void onAndOff() {
    for (const bool readsLive : {false, true}) {
        Rig r;
        r.m.readsLive = readsLive;
        CHECK(r.mask.set(false, true) == kPutAway && r.m.writes == 0u && r.mask.last == kNever);
        CHECK(r.mask.set(true, true) == kActive && r.mask.on && r.m.shows(0u) && r.m.shows(1u));
        const uint32_t writes = r.m.writes;
        CHECK(r.mask.set(true, true) == kActive && r.m.writes == writes);   // nothing to do
        for (uint32_t base : kRc) {
            CHECK(r.m.live[base + 0x08u] == (2350u << 16 | 169u) && r.m.live[base + 0x0cu] == (420u << 16 | 420u) && r.m.live[base + 0x10u] == (420u << 16 | 420u));
            CHECK(r.m.live[base + 0x14u] == 242u << 16 && r.m.live[base + 0x20u] == (958u << 16 | 956u) && r.m.live[base + 0x24u] == 1u && r.m.live[base + 0x34u] == 0u);
        }
        CHECK(r.mask.set(false, true) == kPutAway && !r.mask.on && r.asFound());
        CHECK(r.mask.set(true, true) == kActive && r.m.shows(0u));
        r.mask.leave();
        CHECK(!r.mask.on);
        r.m.frame();
        CHECK(r.asFound() && r.mask.writes == 2u);
        r.fine();
    }
}

static void refused() {
    for (uint32_t i = 0; i < 4u + 2u * kUnits; ++i) {
        Rig r;
        const uint32_t at = i < 4u ? kExpected[i][0] : kRc[(i - 4u) / 2u] + ((i & 1u) ? kConfig : kIdle);
        r.m.reg[at] = 0x111u;
        CHECK(r.mask.set(true, true) == (i < 4u ? kOtherSetup : kInUse) && !r.mask.on && r.m.writes == 0u && r.mask.oddAt == at && r.mask.oddValue == 0x111u);
        r.fine();
    }
}

static void notTaken() {
    for (const bool stopped : {false, true}) {   // no flush taken; no frame at all
        Rig r;
        (stopped ? r.m.frames : r.m.takes) = false;
        CHECK(r.mask.set(true, true) == kNoFrame && !r.mask.on && r.m.slept == 45u);
        r.m.takes = true;
        r.m.frame();
        CHECK(r.asFound());                      // what comes late is the original
        r.m.frames = true;
        CHECK(r.mask.set(true, true) == kActive);
        r.fine();
    }
}

// The panel sleeps with the display powered: written now, checked by nobody, there with the first picture.
static void asleep() {
    Rig r;
    r.m.frames = false;
    CHECK(r.mask.set(true, false) == kActive && r.m.slept == 0u && !r.m.shows(0u));
    r.m.frame();
    CHECK(r.m.shows(0u) && r.m.shows(1u));
    r.fine();
}

// The display's power goes with the panel asleep, once with the mask and once without.
static void powerLost() {
    for (const bool on : {true, false}) {
        Rig r;
        CHECK(r.mask.set(true, true) == kActive);
        if (!on) CHECK(r.mask.set(false, true) == kPutAway);
        r.m.frames = false;
        for (uint32_t round = 1; round <= 3u; ++round) {
            r.m.lose();
            r.m.power = true;
            r.mask.back();
            CHECK(!r.m.shows(0u));
            r.m.reg[kCtlFlush] |= 3u;            // the newest picture
            r.m.frame();                         // the first one after the panel's wake
            CHECK(r.m.shows(0u) == on && r.m.shows(1u) == on);
            CHECK(r.mask.writes == 1u + (on ? round : 0u));
        }
        r.m.frames = true;
        CHECK(r.mask.set(!on, true) == (on ? kPutAway : kActive));
        r.fine();
    }
}

// Every register lies in the display's range of the device tree and none is written by the rebuild as well.
static void ranges() {
    for (uint32_t base : kRc) {
        CHECK(base + kRcSize <= 0x1c8800u);
        for (uint32_t o : kKept) CHECK(o + 4u <= kRcSize && o != kData);
        for (const auto &b : opd2515_dispcold::kBlocks) CHECK(b.off + 4u * b.words <= base || base + kRcSize <= b.off);
    }
    for (uint32_t at : {kCtlFlush, kDsppFlush[0], kDsppFlush[1]}) CHECK(opd2515_dispcold::skip(opd2515_dispcold::kCtl_, at - opd2515_dispcold::kCtl0));
}

// What the data port got, read as the unit reads it: 0 black, 16 clear.
static std::vector<std::vector<uint8_t>> decode(const std::vector<uint32_t> &port, bool bottom) {
    const auto token = [&](uint32_t i) { const uint32_t at = 6u * i; return port[at / 18u] >> (at % 18u) & 63u; };
    std::vector<std::vector<uint8_t>> rows(kTopEnd + 1u);
    for (uint32_t column = 0; column < 4u; ++column) {
        uint32_t t = 6u * kOffsets[(bottom ? 4u : 0u) + column];
        for (uint32_t y = 0; y < rows.size();) {
            uint32_t repeat = 1u;
            std::vector<uint8_t> line;
            while (line.size() < kSliceWidth) {
                CHECK(t < 6u * kStreamWords);
                const uint32_t v = token(t++);
                if ((v & 3u) == 0u) line.push_back(static_cast<uint8_t>(v >> 2));
                else if ((v & 3u) == 2u || v == 63u) {
                    const uint32_t n = token(t) | token(t + 1u) << 6;
                    t += 2u;
                    CHECK(n != 0u && line.size() + n <= kSliceWidth);
                    line.insert(line.end(), n, static_cast<uint8_t>(v == 63u ? 16u : v >> 2));
                } else if ((v & 3u) == 3u) {
                    CHECK(line.empty() && repeat == 1u && t % 6u <= 4u);
                    repeat = token(t) | token(t + 1u) << 6;
                    t += 2u;
                }
            }
            CHECK(repeat != 0u && y + repeat <= rows.size());
            for (; repeat != 0u; --repeat, ++y) rows[y].insert(rows[y].end(), line.begin(), line.end());
        }
    }
    return rows;
}

static void picture() {
    Rig r;
    CHECK(r.mask.set(true, true) == kActive);
    const auto top = decode(r.m.port, false), bottom = decode(r.m.port, true);
    const uint32_t last = kWidth - 1u, end = kTopEnd;
    for (const auto *part : {&top, &bottom}) for (const auto &row : *part) {
        CHECK(row.size() == kWidth);
        for (uint32_t x = 0; x < kWidth; ++x) CHECK(row[x] <= 16u && row[x] == row[last - x]);   // left and right alike
    }
    CHECK(top[0][0] == 0u && bottom[end][0] == 0u && top[34][34] == 0u && bottom[end - 34u][34] == 0u);   // the outermost pixels
    CHECK(top[80][80] == 16u && bottom[end - 80u][80] == 16u && top[0][400] == 16u && bottom[end][400] == 16u);
    CHECK(top[63][840] == 0u && top[63][810] == 0u && top[63][800] == 16u && top[110][840] == 16u && top[20][840] == 16u);   // the camera, only at the top
    uint32_t black = 0;
    for (const auto &row : bottom) for (uint32_t x = 200; x < kWidth - 200u; ++x) black += row[x] != 16u;
    CHECK(black == 0u);
}

#ifdef PANEL_MASK_DRIVER
// The driver's own end of direct scan-out and its way back from a shut gate, cut out of Opd2515DpuProbe.cpp by tests/test_panel_mask.py.
#include "Opd2515DispGate.h"

static Rig *gRig;
static opd2515_dispgate::Gate gMdss;
static struct { bool live; Machine *mdss; uint32_t smmu, cbOff, faultCount; } gDir;
static struct { uint32_t seen; } gPanelFaults;
static opd2515_dispgate::Picture gPicture;
static uint32_t native_ufs_dpu_state, gColdFaults, gWakeMiss, gVblank, gFirmwarePictures;
static bool gRebuilt;
#define gMask (gRig->mask)
struct MdssUse : opd2515_dispgate::Use { MdssUse() : Use(gMdss) {} };
namespace opd2515_disp { static bool vblankSuspendAndDrain(uint32_t *) { return true; } }
static void dpoEmergencyKill(bool) {}
static void cbTlbAll() {}
static void restoreBank() {}
static uint32_t mmioRd32(uint32_t, uint32_t) { return 0u; }
static uint32_t mmioRd32(Machine *m, uint32_t o) { return Io{m}.rd(o); }   // the display's registers
static constexpr uint32_t kIntf1Frame = kFrames;
static void mmioWr32(uint32_t, uint32_t, uint32_t) {}
static void showPicture(uint32_t, uint32_t) { gMask.io.wr(kCtlFlush, 3u); }
static bool pipesToPanel(bool) { ++gFirmwarePictures; showPicture(0u, 0u); return true; }
#include "panel_mask_driver.inc"

// Direct scan-out ends with the gate shut or open; the power goes, or taking it away was called off.
static void endsWhileShut() {
    for (const bool ends : {true, false}) for (const bool lost : {true, false}) for (const bool on : {true, false}) {
        Rig r;
        gRig = &r;
        gMdss = {};
        gFirmwarePictures = 0u;
        gDir = {true, &r.m, 1u, 1u, 0u};
        gPicture.last = 1u;
        if (on) CHECK(r.mask.set(true, true) == kActive);
        r.m.frames = false;
        opd2515_dispgate::close(gMdss);
        if (lost) r.m.lose();
        if (ends) opd2515_dpu_direct_undo();
        CHECK(r.m.hangs == 0u && gFirmwarePictures == 0u);
        r.m.power = true;
        if (lost) builtLocked();
        reopenLocked();
        r.m.frame();   // the first one after the panel's wake
        CHECK(r.mask.on == (on && !ends) && r.m.shows(0u) == r.mask.on && r.m.shows(1u) == r.mask.on);
        CHECK(gFirmwarePictures == (ends ? 1u : 0u) && r.mask.writes == (on ? 1u + (lost && !ends) : 0u));
        if (ends && on) CHECK(r.asFound() && r.mask.last == kPutAway);
        r.fine();
    }
    Rig r;
    gRig = &r;
    gMdss = {};
    gDir = {true, &r.m, 1u, 1u, 0u};
    CHECK(r.mask.set(true, true) == kActive);
    opd2515_dpu_direct_undo();
    r.m.frame();
    CHECK(!r.mask.on && r.asFound());
    r.fine();
}
#endif

int main() {
#ifdef PANEL_MASK_DRIVER
    endsWhileShut();
#endif
    onAndOff();
    refused();
    notTaken();
    asleep();
    powerLost();
    ranges();
    picture();
    std::printf("panel_mask_host_test: all passed\n");
}
