// Gate C real shared-source host unit test for BOE XN254 OLED / DPU 13.0 / DSI0 protocol codec.
#include <cmath>
#include <initializer_list>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../board/opd2515/package/Opd2515DisplayProto.h"
#include "../board/opd2515/package/Opd2515RefreshPolicy.h"
#include "../tools/tablet/OPDUnlock/OPDProMotionRelay.h"

#include "../board/opd2515/package/Opd2515Backlight.h"
#include "../board/opd2515/package/Opd2515DpuFault.h"
#include "idle_display_cases.h"
using namespace opd2515_disp;

static void test_fps_modes_and_batches() {
    assert(findModeByHz(144u) && findModeByHz(144u)->timingId == kTimingId144Hz && findModeByHz(144u)->dcs2fVal == 0x00u);
    assert(findModeByHz(120u) && findModeByHz(120u)->timingId == kTimingId120Hz && findModeByHz(120u)->dcs2fVal == 0x01u);
    assert(findModeByHz(90u)  && findModeByHz(90u)->timingId  == kTimingId90Hz  && findModeByHz(90u)->dcs2fVal  == 0x02u);
    assert(findModeByHz(60u)  && findModeByHz(60u)->timingId  == kTimingId60Hz  && findModeByHz(60u)->dcs2fVal  == 0x03u);
    assert(findModeByHz(75u) == nullptr);
    assert(findModeByTimingId(1000u)->hz == 120u);
    assert(findModeByTimingId(1001u)->hz == 144u);
    assert(findModeByTimingId(1002u)->hz == 90u);
    assert(findModeByTimingId(1003u)->hz == 60u);
    assert(findModeByTimingId(999u) == nullptr);
    // ProMotion: QuartzCore pairs the variable-rate mode with exactly the 120 Hz timing, so its ID means ProMotion.
    assert(variableSourceMode() && variableSourceMode()->timingId == kTimingIdVariable && variableSourceMode()->hz == kVariableMaxHz);
    assert(isVariableTiming(kTimingId120Hz) && !isVariableTiming(kTimingId144Hz) && !isVariableTiming(kTimingId90Hz) &&
           !isVariableTiming(kTimingId60Hz));
    assert(findModeByHz(kVariableMinHz) && findModeByHz(kVariableMinHz)->hz == kVariableMinHz);

    // 144 Hz batch exact live.dts verification
    DsiCmdBatch b144 = {};
    assert(buildFpsSwitchBatch(144u, &b144));
    assert(b144.count == 9u);
    assert(b144.cmds[0].words[0] == 0x8015002fu); // DCS 2F 00
    assert(b144.cmds[1].words[0] == 0xc0390006u); // Page 0 unlock (6 bytes)
    assert(b144.cmds[1].words[1] == 0x52aa55f0u);
    assert(b144.cmds[1].words[2] == 0x00000008u);
    assert(b144.cmds[2].words[0] == 0x8015416fu); // 6F 41
    assert(b144.cmds[3].words[0] == 0x80154bbeu); // BE 4B
    assert(b144.cmds[4].words[2] == 0x00000808u); // Page 8 unlock (08 08)
    assert(b144.cmds[5].words[0] == 0x8015106fu); // 6F 10
    assert(b144.cmds[6].words[0] == 0xc0390011u); // B7 17 bytes
    assert(b144.cmds[6].nWords == 6u);
    assert((b144.cmds[6].words[4] >> 8) == 0x08ca08u); // bytes 13..15 = 08 ca 08
    assert((b144.cmds[6].words[5] & 0xffu) == 0xcau);  // byte 16 = ca
    assert(b144.cmds[7].words[0] == 0x8015206fu); // 6F 20
    assert(b144.cmds[8].words[0] == 0xc039000fu); // B7 15 bytes
    assert(b144.cmds[8].words[1] == 0x093809b7u); // b7 09 38 09

    // 120 / 90 / 60 Hz specific values
    DsiCmdBatch b120 = {}, b90 = {}, b60 = {};
    assert(buildFpsSwitchBatch(120u, &b120));
    assert(b120.cmds[0].words[0] == 0x8015012fu);
    assert(b120.cmds[3].words[0] == 0x80154bbeu);
    assert(b120.cmds[8].words[1] == 0x06fe06b7u); // b7 06 fe 06

    assert(buildFpsSwitchBatch(90u, &b90));
    assert(b90.cmds[0].words[0] == 0x8015022fu);
    assert(b90.cmds[3].words[0] == 0x801540beu); // BE 40

    assert(buildFpsSwitchBatch(60u, &b60));
    assert(b60.cmds[0].words[0] == 0x8015032fu);
    assert(b60.cmds[3].words[0] == 0x80155fbeu); // BE 5F

    DsiCmdBatch bad = {};
    assert(!buildFpsSwitchBatch(48u, &bad));
}

// Reads the packets back out of the merged buffer the way the controller does: header, word count, four-byte steps.
static void testMergedBatch() {
    for (uint32_t hz : {60u, 90u, 120u, 144u}) {
        DsiCmdBatch b = {};
        DsiMergedBatch m = {};
        assert(buildFpsSwitchBatch(hz, &b) && mergeDsiBatch(b, &m));
        // Five short packets, then 6, 6, 17 and 15 payload bytes, each with a header and rounded up to four bytes.
        assert(m.byteLen == 5u * 4u + 12u + 12u + 24u + 20u && m.nWords * 4u == m.byteLen);
        uint8_t bytes[kDsiMergedMaxBytes];
        for (uint32_t i = 0; i < m.byteLen; ++i) bytes[i] = static_cast<uint8_t>(m.words[i / 4u] >> ((i % 4u) * 8u));
        uint32_t at = 0;
        for (uint32_t c = 0; c < b.count; ++c) {
            assert(at % 4u == 0u && at + 4u <= m.byteLen);
            const uint8_t type = bytes[at + 2u], flags = bytes[at + 3u];
            assert(((flags & 0x80u) != 0u) == (c + 1u == b.count)); // LAST on the final packet only
            assert(((flags & 0x40u) != 0u) == (type == 0x39u) && (flags & 0x3fu) == 0u);
            if (type == 0x15u) {
                assert(((b.cmds[c].words[0] ^ m.words[at / 4u]) & 0x00ffffffu) == 0u);
                at += 4u;
                continue;
            }
            const uint32_t count = bytes[at] | (static_cast<uint32_t>(bytes[at + 1u]) << 8);
            const uint32_t padded = (count + 3u) & ~3u;
            for (uint32_t i = 0; i < padded; ++i) {
                const uint8_t want = static_cast<uint8_t>(b.cmds[c].words[1u + i / 4u] >> ((i % 4u) * 8u));
                assert(bytes[at + 4u + i] == (i < count ? want : 0xffu));
            }
            at += 4u + padded;
        }
        assert(at == m.byteLen);
    }
    DsiCmdBatch b = {};
    DsiMergedBatch m = {};
    assert(!mergeDsiBatch(b, &m)); // empty
    assert(buildFpsSwitchBatch(60u, &b) && !mergeDsiBatch(b, nullptr));
    b.count = kFpsSwitchMaxCmds + 1u;
    assert(!mergeDsiBatch(b, &m));
    // Above 240 bytes the packets do not fit into one trigger.
    b.count = kFpsSwitchMaxCmds;
    const uint8_t payload[28] = {0x51u};
    for (auto &c : b.cmds) assert(encodeDsiDmaPacket(0x39u, payload, sizeof(payload), &c));
    assert(!mergeDsiBatch(b, &m));
}

// A panel that keeps register bytes by page and offset, as 0xF0 and 0x6F select them.
struct FakePanel {
    uint8_t reg[2][256][256] = {}; // pages 0 and 8, with 8-bit register and offset selectors
    uint8_t page = 0, offset = 0;

    void take(const DsiDmaPkt &pkt) {
        const uint32_t h = pkt.words[0];
        uint8_t p[(kDsiMaxPktWords - 1u) * 4u];
        uint32_t n = 2u;
        if (((h >> 16) & 0xffu) == 0x39u) {
            n = h & 0xffffu;
            assert(n >= 2u && n <= sizeof(p) && 1u + (n + 3u) / 4u <= pkt.nWords);
            for (uint32_t i = 0; i < n; ++i) p[i] = static_cast<uint8_t>(pkt.words[1u + i / 4u] >> ((i % 4u) * 8u));
        } else {
            p[0] = static_cast<uint8_t>(h);
            p[1] = static_cast<uint8_t>(h >> 8);
        }
        if (p[0] == 0x6fu) { offset = p[1]; return; }
        if (p[0] == 0xf0u) {
            assert(n >= 6u);
            page = p[5] == 8u ? 1u : 0u;
        } else {
            assert(offset + n - 1u <= sizeof(reg[page][p[0]]));
            for (uint32_t i = 1; i < n; ++i) reg[page][p[0]][offset + i - 1u] = p[i];
        }
        offset = 0;
    }
    // Takes the packets whose bit is set.
    void switchTo(uint32_t hz, uint32_t taken) {
        DsiCmdBatch b = {};
        assert(buildFpsSwitchBatch(hz, &b));
        for (uint32_t c = 0; c < b.count; ++c) if (taken & (1u << c)) take(b.cmds[c]);
    }
    FpsSpotValues read() const {
        FpsSpotValues out = {};
        for (uint32_t i = 0; i < kNumFpsSpots; ++i) {
            const PanelRegSpot &s = kFpsSpots[i];
            out.v[i] = reg[s.page == 8u ? 1u : 0u][s.reg][s.offset];
        }
        return out;
    }
};

static FpsCheck checkFps(uint32_t takenOfMerged) {
    static constexpr uint32_t kAll = (1u << kFpsSwitchMaxCmds) - 1u;
    FakePanel panel;
    FpsSpotValues split[2], merged[2];
    panel.switchTo(144u, kAll);
    panel.switchTo(60u, kAll);
    split[0] = panel.read();
    panel.switchTo(144u, kAll);
    split[1] = panel.read();
    panel.switchTo(60u, takenOfMerged);
    merged[0] = panel.read();
    panel.switchTo(144u, takenOfMerged);
    merged[1] = panel.read();
    return judgeFpsCheck(split, merged);
}

static void testFpsCheck() {
    FakePanel panel;
    const uint8_t select[] = {0x6f, 0x41}, value[] = {0xbe, 0x57};
    DsiDmaPkt cmd = {};
    assert(encodeDsiDmaPacket(0x15, select, sizeof(select), &cmd));
    panel.take(cmd);
    assert(encodeDsiDmaPacket(0x15, value, sizeof(value), &cmd));
    panel.take(cmd);
    assert(panel.reg[0][0xbe][0x41] == 0x57 && panel.reg[0][0xbf][1] == 0);

    static constexpr uint32_t kAll = (1u << kFpsSwitchMaxCmds) - 1u;
    assert(checkFps(kAll) == FpsCheck::Match);
    // Only the first packets arrive, down to 0x2F alone, which gives the right frame rate.
    for (uint32_t n = 0; n < kFpsSwitchMaxCmds; ++n) assert(checkFps((1u << n) - 1u) == FpsCheck::Mismatch);
    // Any single packet behind 0x2F is missing.
    for (uint32_t c = 1; c < kFpsSwitchMaxCmds; ++c) assert(checkFps(kAll & ~(1u << c)) == FpsCheck::Mismatch);
    // Registers that read the same at both rates show nothing, but a difference in another one still counts.
    const FpsSpotValues same[2] = {{{0, 0, 0}}, {{0, 0, 0}}};
    assert(judgeFpsCheck(same, same) == FpsCheck::Unreadable);
    const FpsSpotValues part[2] = {{{0x5f, 0, 0}}, {{0x4b, 0, 0}}}, stuck[2] = {{{0x4b, 0, 0}}, {{0x4b, 0, 0}}};
    assert(judgeFpsCheck(part, part) == FpsCheck::Unreadable);
    assert(judgeFpsCheck(part, stuck) == FpsCheck::Mismatch);

    uint8_t v = 0;
    assert(decodeDcsRead1(0x219c0000u, &v) && v == 0x9cu);
    assert(!decodeDcsRead1(0x02000000u, &v)); // error report
    assert(!decodeDcsRead1(0u, &v) && !decodeDcsRead1(0x219c0000u, nullptr));
}

static void testScreenOffPacing() {
    assert(screenOffDelayUs(false, 100, 101) == 0);
    assert(screenOffDelayUs(true, 0, 101) == 0);
    assert(screenOffDelayUs(true, 101, 100) == 0);
    assert(screenOffDelayUs(true, 100, 50100) == 450000);
    assert(screenOffDelayUs(true, 100, 500099) == 1);
    assert(screenOffDelayUs(true, 100, 500100) == 0);
    assert(screenOffDelayUs(true, 100, UINT64_MAX) == 0);
    assert(screenOffTimerUs(0) == 0);
    assert(screenOffTimerUs(123) == 123);
    assert(screenOffTimerUs(500000) == 100000);
}

static void test_ulps_helpers() {
    // Active-low bits [12:8] in DSI_LANE_STATUS (+0x0a8)
    assert(dsiLanesInUlps(0x00001f00u) == 0x00u); // all 5 active (none in ULPS)
    assert(dsiLanesInUlps(0x00000000u) == 0x1fu); // all 5 in ULPS
    assert(dsiLanesInUlps(0x00001000u) == 0x0fu); // 4 data lanes in ULPS, clk active
    assert(dsiLanesInUlps(0x00000f00u) == 0x10u); // clk lane in ULPS only

    // DSI PHY v7.2 (+0x148 active-LOW ULPS status, +0x14c active-HIGH idle status)
    assert(dsiPhyLanesInUlps(0x1fu) == 0x00u);
    assert(dsiPhyLanesInUlps(0x00u) == 0x1fu);
    assert(dsiPhyLanesInUlps(0x10u) == 0x0fu);
    assert(dsiPhyLanesIdle(0x1fu, kDsiLanesAll5));
    assert(!dsiPhyLanesIdle(0x1eu, kDsiLanesAll5));

    // Preserve bit 24 on exit/clear/idle per msm_drm.ko dsi_ctrl_hw_cmn_ulps_exit
    const uint32_t cur = 0x0100001fu;
    assert(dsiUlpsReqWord(0x01000000u, kDsiLanesAll5) == 0x0100001fu);
    assert(dsiUlpsExitWord(cur, kDsiLanesAll5) == 0x01001f00u);
    assert(dsiUlpsClearWord(cur, kDsiLanesAll5) == 0x011f0000u);
    assert(dsiUlpsIdleWord(cur) == 0x01000000u);
}

static void test_dci_p3_edid_chromaticity() {
    // Verify sRGB round-trip matches standard EDID bytes
    uint8_t srgb[10] = {};
    encodeEdidChromaticityQ16(41943u, 21627u, 19661u, 39322u, 9830u, 3932u, 20493u, 21561u, srgb);
    // Red (0.64, 0.33) -> 655/1024 (0x28f -> hi=0xa3, lo=3), 338/1024 (0x152 -> hi=0x54, lo=2)
    assert(srgb[2] == 0xa3u);
    assert(srgb[3] == 0x54u);

    // Verify BOE XN254 DCI-P3 D65 (R: 0.680,0.320 G: 0.265,0.690 B: 0.150,0.060 W: 0.3127,0.3290)
    uint8_t p3[10] = {};
    encodeEdidChromaticityQ16(kP3RedX_Q16, kP3RedY_Q16, kP3GreenX_Q16, kP3GreenY_Q16,
                              kP3BlueX_Q16, kP3BlueY_Q16, kD65WhiteX_Q16, kD65WhiteY_Q16, p3);
    // Reconstruct 10-bit values and verify within 0.002 of DCI-P3 spec
    uint32_t rx = (uint32_t(p3[2]) << 2) | ((p3[0] >> 6) & 3u);
    uint32_t ry = (uint32_t(p3[3]) << 2) | ((p3[0] >> 4) & 3u);
    uint32_t gx = (uint32_t(p3[4]) << 2) | ((p3[0] >> 2) & 3u);
    uint32_t gy = (uint32_t(p3[5]) << 2) | (p3[0] & 3u);
    uint32_t bx = (uint32_t(p3[6]) << 2) | ((p3[1] >> 6) & 3u);
    uint32_t by = (uint32_t(p3[7]) << 2) | ((p3[1] >> 4) & 3u);
    uint32_t wx = (uint32_t(p3[8]) << 2) | ((p3[1] >> 2) & 3u);
    uint32_t wy = (uint32_t(p3[9]) << 2) | (p3[1] & 3u);
    assert(rx == 696u && ry == 328u);   // 0.6797, 0.3203
    assert(gx == 271u && gy == 707u);   // 0.2646, 0.6904
    assert(bx == 154u && by == 61u);    // 0.1504, 0.0596
    assert(wx == 320u && wy == 337u);   // 0.3125, 0.3291
}

static void testNativeBrightness() {
    using namespace opd2515_bl;
    static_assert(kMaxDbv == kDsiBlNormalMax && kMinDbv == dbv(kMinPct) && kMinDbv == 175u, "the lowest level is DBV 175");
    // The calibration table's 30, 120 and 600 nits
    assert(dbvFromFixedNits(30 << 16) == 176u && dbvFromFixedNits(120 << 16) == 703u);
    assert(dbvFromFixedNits(600 << 16) == kMaxDbv && dbvFromFixedNits(INT32_MAX) == kMaxDbv);
    assert(dbvFromFixedNits(-1) == kMinDbv && dbvFromFixedNits(0) == kMinDbv && dbvFromFixedNits(1 << 16) == kMinDbv);
    assert(dbvFromSlider(0) == kMinDbv && dbvFromSlider(kSliderMax) == kMaxDbv && dbvFromSlider(UINT32_MAX) == kMaxDbv);
    // Every request is the nearest DBV: nits * 3515 / 600, from 30 to 600 nits in steps of 1/16 nit. Below about 300 nits
    // every quarter nit is its own panel level, so a ramp from CoreBrightness moves in steps of about 1/6 nit instead of 6.
    uint32_t prev = kMinDbv, levels = 0u;
    for (uint32_t q = 30u * 16u; q <= 600u * 16u; ++q) {
        const int32_t fixed = static_cast<int32_t>(q << 12);          // q / 16 nits in 16.16
        const uint32_t want = static_cast<uint32_t>(std::lround(q / 16.0 * kMaxDbv / kMaxNits));
        const uint32_t got = dbvFromFixedNits(fixed);
        assert(got == (want < kMinDbv ? kMinDbv : want));
        assert(got >= prev && got - prev <= 1u);
        if (got != prev) ++levels;
        prev = got;
        if (q % 4u == 0u && q < 300u * 16u) assert(dbvFromFixedNits(static_cast<int32_t>((q + 4u) << 12)) > got);
    }
    assert(levels == kMaxDbv - 176u + 1u);
    // WindowServer's swap brightness when the screen wakes (an EDR ramp from 122.175 to 124.99 nits) is 16 panel levels
    assert(dbvFromFixedNits(static_cast<int32_t>(122.175 * 65536)) == 716u);
    assert(dbvFromFixedNits(static_cast<int32_t>(124.99 * 65536)) == 732u);
    // What the backlight service publishes follows the level back: slider, nits and percentage
    for (uint32_t d = kMinDbv; d <= kMaxDbv; ++d) {
        assert(dbvFromSlider(sliderFromDbv(d)) == d);
        assert(dbvFromFixedNits(static_cast<int32_t>((static_cast<uint64_t>(milliNitsFromDbv(d)) << 16) / 1000u)) >= d - 1u);
        assert(std::abs(static_cast<int>(milliNitsFromDbv(d)) - static_cast<int>(std::lround(d * 600000.0 / kMaxDbv))) <= 1);
        assert(pctFromDbv(d) == static_cast<uint32_t>(std::lround(d * 100.0 / kMaxDbv)));
    }
    assert(milliNitsFromDbv(kMaxDbv) == 600000u && sliderFromDbv(kMaxDbv) == kSliderMax && pctFromDbv(kMaxDbv) == 100u);
    for (int p = 5; p <= 100; ++p) assert(pctFromDbv(dbv(p)) == static_cast<uint32_t>(p));
}

// Estimate the luminance of SDR white when macOS raises the panel drive and compensates the SDR pixels.
// The OLED light model uses the same 2.2 exponent as the ambient light sensor's display leakage estimate.
static double hdrWhiteRatio(int32_t nits16, uint32_t multiplier16) {
    using namespace opd2515_bl;
    const auto boosted = static_cast<int32_t>((static_cast<int64_t>(nits16) * multiplier16) >> 16);
    const double base = dbvFromFixedNits(nits16);
    return std::pow(dbvFromFixedNits(boosted) / base, 2.2) * 65536.0 / multiplier16;
}

static void testHdrKeepsWhite() {
    using namespace opd2515_bl;
    assert(kHeadroom == 65536u);
    for (int q = 30 * 16; q <= 600 * 16; ++q) {
        assert(std::abs(hdrWhiteRatio(q << 12, kHeadroom) - 1.0) < 0.01);
    }
    assert(hdrWhiteRatio(180 << 16, 2u << 16) > 2.0);
    assert(hdrWhiteRatio(600 << 16, 2u << 16) == 0.5);
}

static void testBrightnessWhileOff() {
    using namespace opd2515_bl;
    // The panel side of Opd2515Backlight and opd2515_dpu_set_backlight_dbv, and the level the wake restores
    struct Panel {
        bool off = false;
        BacklightState levels;
        uint32_t target() const { return levels.read().target; }
        uint32_t kept() const { return levels.read().kept; }
        uint32_t sent = 0u;
        uint32_t sends = 0u;
        void request(uint32_t raw, bool nits) {
            if (!keepsRequest(raw, off)) return;
            const uint32_t level = nits ? dbvFromFixedNits(static_cast<int32_t>(raw)) : dbvFromSlider(raw);
            const bool changed = levels.request(level, raw == 0u);
            if (sendsLevel(changed, off)) { sent = target(); ++sends; }
        }
        uint32_t wakeSent = 0u;
        // The wake restores the kept level while the display still counts as off; then the display counts as on
        void panelWake() {
            wakeSent = sent = levels.restore();
            ++sends;
        }
        void screenOn() {
            off = false;
            if (resendsAfterWake(wakeSent, target())) { sent = target(); ++sends; }
            wakeSent = 0u;
        }
        void wake() { panelWake(); screenOn(); }
    } p;
    p.request(200u << 16, true);
    assert(p.sent == 1172u && p.sends == 1u);
    p.request(200u << 16, true);                   // the same level again sends nothing
    assert(p.sends == 1u);
    // The display goes off: macOS's zero is left out, and Power + Volume Up (macOS raises its level, the screen stays
    // off) is kept for the wake without lighting the panel
    p.off = true;
    p.request(0u, true);
    assert(p.target() == 1172u && p.sends == 1u);
    p.request(300u << 16, true);
    assert(p.target() == 1758u && p.sends == 1u && p.sent == 1172u);
    p.request(kSliderMax / 4u, false);
    assert(p.target() == 879u && p.sends == 1u);
    p.wake();
    assert(p.sent == 879u && p.sends == 2u);
    // With the display on a zero is the lowest level, but macOS's zero as its display goes off does not become the
    // level of the next wake
    p.request(0u, true);
    assert(p.sent == kMinDbv && p.sends == 3u && p.kept() == 879u);
    p.off = true;
    p.wake();
    assert(p.sent == 879u && p.sends == 4u);
    assert(wakeLevel(0u) == dbv(55) && wakeLevel(4094u) == kMaxDbv && wakeLevel(1u) == kMinDbv);
    static_assert(keptLevel(true, kMinDbv, 879u) == 879u && keptLevel(false, kMinDbv, 879u) == kMinDbv, "zero is no level");
    // A request between the restore and the display counting as on (the last step of macOS's own ramp) is kept, and
    // the panel gets it once the display is on; a later request for the same level then has nothing to send
    p.off = true;
    p.request(100u << 16, true);
    assert(p.target() == 586u && p.sends == 4u);
    p.panelWake();
    assert(p.sent == 586u && p.sends == 5u);
    p.request(110u << 16, true);
    assert(p.target() == 644u && p.sent == 586u && p.sends == 5u);
    p.screenOn();
    assert(p.sent == 644u && p.sends == 6u);
    p.request(110u << 16, true);
    assert(p.sends == 6u);
    // Without such a request the wake's level stands and nothing more is sent
    p.off = true;
    p.wake();
    assert(p.sent == 644u && p.sends == 7u);
    assert(!resendsAfterWake(0u, 644u) && !resendsAfterWake(kMaxDbv, 4094u) && resendsAfterWake(586u, 644u));

    // A zero sent before sleep puts the minimum in IODisplayParameters. The restored panel level must
    // reach the registry even when the next slider request repeats it and needs no panel write.
    p.request(kSliderMax / 4u, false);
    p.request(0u, true);
    uint32_t published = p.sent;
    assert(published == kMinDbv);
    p.off = true;
    p.wake();
    const uint32_t writes = p.sends;
    const uint32_t restored = p.sent;
    if (publishesRestore(restored, p.target(), p.off)) published = restored;
    p.request(kSliderMax / 4u, false);
    assert(published == 879u && p.sends == writes);
    assert(!publishesRestore(0u, p.target(), false));        // incomplete wake
    assert(!publishesRestore(restored, p.target(), true));  // display already off again
    p.request(300u << 16, true);
    assert(!publishesRestore(restored, p.target(), false)); // slider moved before publication

    // The minimum and a blank can issue identical DBVs. Only the nonzero
    // request changes the level retained across a wake.
    p.request(0u, true);
    assert(p.kept() == 1758u && p.target() == 175u && p.levels.read().percent == 5u);
    p.off = true;
    p.request(1u, false);
    assert(p.kept() == 175u && p.target() == 175u);
    p.wake();
    assert(p.sent == 175u && p.levels.read().percent == 5u);
    p.request(49152u, false);
    assert(p.target() == 2636u && p.levels.read().percent == 75u);
    p.levels.diagnostic(4094u, true);
    assert(p.target() == 4094u && p.kept() == 2636u);
    p.off = true;
    p.wake();
    assert(p.sent == 2636u && p.levels.read().percent == 75u);

    // A blank must preserve the last nonzero slider request, including
    // requests which map to the same panel level as the blank itself.
    Panel slider;
    for (uint32_t raw = 0; raw <= kSliderMax; ++raw) {
        const uint32_t kept = raw ? dbvFromSlider(raw) : dbv(55);
        slider.request(raw, false);
        const Levels active = slider.levels.read();
        assert(active.target == dbvFromSlider(raw) && active.kept == kept);
        assert(active.percent == pctFromDbv(active.target));
        slider.request(0u, false);
        slider.off = true;
        slider.wake();
        const Levels restored = slider.levels.read();
        assert(slider.sent == kept && restored.target == kept && restored.kept == kept);
        assert(restored.percent == pctFromDbv(kept));
    }
}

static void test_rgb_layer_max_scale() {
    static_assert(rgbLayerMaxScale(true) == 1u, "external displays have no scaled modes");
    // 1680/1280 = 1.3125 is the largest enlargement of the offered modes.
    static_assert(rgbLayerMaxScale(false) * 1280u >= 1680u, "the panel accepts the 2.625x mode");
}

static void test_dpu_vblank_irq_state_machine() {
    // Independent hardware truth assertions from alor-sde-common.dtsi & DPU 13.0 INTF_1 map:
    static_assert(kMdssGicSpi == 83u && kMdssGicIntId == 115u, "MDSS GIC SPI 83 -> INTID 115");
    static_assert(kMdssHwIntrStatusOff == 0x00010u && kMdssIntrMdpBit == 0x1u, "MDSS HW_INTR_STATUS");
    static_assert(kIntf1TearIntrEnOff == 0x18f800u && kIntf1TearIntrStatOff == 0x18f804u &&
                  kIntf1TearIntrClrOff == 0x18f808u, "SM8845P INTF_1 TEAR IRQ offsets");
    static_assert(kIntf1TearIrqRdPtr == (1u << 2), "INTF_TEAR RD_PTR = BIT(2)");

    struct MockHw {
        uint32_t hwIntrStatus = 0u;
        uint32_t tearEn = 0x09u; // pre-existing unrelated bits (BIT(0) | BIT(3)) must be preserved
        uint32_t tearStat = 0u;
        uint32_t tearClrWrites = 0u;
        uint32_t lastTearClr = 0u;
        bool gicMasked = true;
        uint32_t maskCalls = 0u;
        uint32_t barriers = 0u;
        uint64_t clock = 1000000ULL;
        uint32_t cbCount = 0u;
        // L-09 lock discipline instrumentation
        bool irqsDisabled = false;
        uint32_t threadLockDepth = 0u;
        uint32_t isrLockDepth = 0u;
        uint32_t threadLockCalls = 0u;
        uint32_t isrLockCalls = 0u;
        uint32_t cbSawLockDepth = 99u;
        uint32_t cbSawInFlight = 0u;
        // L-20 teardown drain instrumentation
        DpuVblankState *drainState = nullptr;
        uint32_t drainClearAtPause = 0u;
        uint32_t pauseCalls = 0u;
        bool pauseVerifiedPhase1 = false;
    } hw;

    DpuVblankIo io = {
        &hw,
        [](void *c, uint32_t off) -> uint32_t {
            auto *m = static_cast<MockHw *>(c);
            if (off == kMdssHwIntrStatusOff) return m->hwIntrStatus;
            if (off == kIntf1TearIntrEnOff) return m->tearEn;
            if (off == kIntf1TearIntrStatOff) return m->tearStat;
            return 0u;
        },
        [](void *c, uint32_t off, uint32_t val) {
            auto *m = static_cast<MockHw *>(c);
            if (off == kIntf1TearIntrEnOff) {
                // L-09: every RMW write to TEAR_INTR_EN must hold either thread IRQ-disabled lock or ISR lock.
                assert((m->threadLockDepth == 1u && m->irqsDisabled) || m->isrLockDepth == 1u);
                m->tearEn = val;
            } else if (off == kIntf1TearIntrClrOff) {
                assert((m->threadLockDepth == 1u && m->irqsDisabled) || m->isrLockDepth == 1u);
                m->tearClrWrites++;
                m->lastTearClr = val;
                m->tearStat &= ~val;
            }
        },
        [](void *c, bool masked) {
            auto *m = static_cast<MockHw *>(c);
            assert((m->threadLockDepth == 1u && m->irqsDisabled) || m->isrLockDepth == 1u);
            m->gicMasked = masked;
            m->maskCalls++;
        },
        [](void *c) -> uint64_t {
            return static_cast<MockHw *>(c)->clock;
        },
        [](void *c) {
            static_cast<MockHw *>(c)->barriers++;
        },
        [](void *c) -> uintptr_t {
            auto *m = static_cast<MockHw *>(c);
            assert(m->threadLockDepth == 0u && m->isrLockDepth == 0u);
            const uintptr_t prev = m->irqsDisabled ? 0u : 1u;
            m->irqsDisabled = true;
            m->threadLockDepth++;
            m->threadLockCalls++;
            return prev;
        },
        [](void *c, uintptr_t flags) {
            auto *m = static_cast<MockHw *>(c);
            assert(m->threadLockDepth == 1u && m->irqsDisabled);
            m->threadLockDepth--;
            m->irqsDisabled = (flags == 0u);
        },
        [](void *c) {
            auto *m = static_cast<MockHw *>(c);
            assert(m->isrLockDepth == 0u && m->threadLockDepth == 0u);
            m->isrLockDepth++;
            m->isrLockCalls++;
        },
        [](void *c) {
            auto *m = static_cast<MockHw *>(c);
            assert(m->isrLockDepth == 1u);
            m->isrLockDepth--;
        },
        [](void *c) {
            auto *m = static_cast<MockHw *>(c);
            m->pauseCalls++;
            // Phase 2 drain must run outside the spinlock with IRQs enabled and HW already masked.
            assert(m->threadLockDepth == 0u && m->isrLockDepth == 0u && !m->irqsDisabled);
            assert(m->tearEn == 0x09u && m->gicMasked);
            if (m->drainState) {
                assert(m->drainState->cb == nullptr || m->drainState->suspended == 1u);
                m->pauseVerifiedPhase1 = true;
                if (m->drainClearAtPause > 0u && m->pauseCalls >= m->drainClearAtPause) {
                    __atomic_store_n(&m->drainState->inFlightIsr, 0u, __ATOMIC_RELEASE);
                }
            }
        },
    };

    DpuVblankState st = {};
    struct CbCtx { MockHw *hw; DpuVblankState *st; } cbCtx = { &hw, &st };
    auto onVblank = [](void *ctx) {
        auto *c = static_cast<CbCtx *>(ctx);
        c->hw->cbCount++;
        // Callback must run outside the spinlock while still tracked by inFlightIsr (L-20).
        c->hw->cbSawLockDepth = c->hw->threadLockDepth + c->hw->isrLockDepth;
        c->hw->cbSawInFlight = __atomic_load_n(&c->st->inFlightIsr, __ATOMIC_ACQUIRE);
    };

    vblankInit(&st, io);

    // 1. Before attach: register must fail, arm must not touch hardware registers.
    assert(vblankRegister(&st, onVblank, &cbCtx) == -1);
    vblankArm(&st, true);
    assert(hw.tearEn == 0x09u && hw.gicMasked && hw.maskCalls == 0u);

    // 2. Attach & register: arm(true) sets only BIT(2) via locked RMW and unmasks GIC.
    st.attached = 1u;
    assert(vblankRegister(&st, onVblank, &cbCtx) == 0);
    vblankArm(&st, true);
    assert(hw.tearEn == (0x09u | kIntf1TearIrqRdPtr));
    assert(!hw.gicMasked && hw.lastTearClr == kIntf1TearIrqRdPtr && hw.barriers >= 2u);
    assert(hw.threadLockCalls >= 2u && hw.threadLockDepth == 0u && !hw.irqsDisabled);

    // 3. Valid INTF_1 TEAR RD_PTR interrupt: clears only BIT(2), timestamps, invokes callback outside lock.
    hw.hwIntrStatus = kMdssIntrMdpBit | (1u << 4);
    hw.tearStat = kIntf1TearIrqRdPtr | kIntf1TearIrqWrPtr;
    hw.clock = 2500000ULL;
    vblankHandleIrq(&st);
    assert(hw.cbCount == 1u && hw.cbSawLockDepth == 0u && hw.cbSawInFlight == 1u);
    assert(st.inFlightIsr == 0u && hw.isrLockCalls == 1u && hw.isrLockDepth == 0u);
    assert(st.irqCount == 1ULL && vblankLastAbs(&st) == 2500000ULL);
    assert(hw.lastTearClr == kIntf1TearIrqRdPtr);
    assert(hw.tearStat == kIntf1TearIrqWrPtr); // unrelated WR_PTR bit untouched
    assert(st.spuriousStreak == 0u && st.nonMdpStreak == 0u && st.emptyIrqs == 0u);

    // 4. Benign empty IRQ (hwIntrStatus == 0 after race with disarm/CLR): counted in emptyIrqs only.
    const uint32_t clrBeforeEmpty = hw.tearClrWrites;
    hw.hwIntrStatus = 0u;
    hw.tearStat = 0u;
    for (uint32_t i = 0; i < 10u; ++i) vblankHandleIrq(&st);
    assert(hw.cbCount == 1u && hw.tearClrWrites == clrBeforeEmpty);
    assert(st.emptyIrqs == 10u && st.nonMdpIrqs == 0u && st.spuriousTotal == 0u && st.faulted == 0u);
    assert(!hw.gicMasked);

    // 5. Non-MDP shared MDSS IRQ (e.g. DP hwirq 12 / DSI0 hwirq 4): decoupled from MDP spurious counter.
    // Firing more than kVblankMaxSpurious (4096) must NOT pollute spuriousTotal or trip faulted=1.
    const uint32_t clrBeforeNonMdp = hw.tearClrWrites;
    hw.hwIntrStatus = (1u << 12) | (1u << 4);
    hw.tearStat = kIntf1TearIrqRdPtr;
    for (uint32_t i = 0; i < kVblankMaxSpurious + 50u; ++i) vblankHandleIrq(&st);
    assert(hw.cbCount == 1u && hw.tearClrWrites == clrBeforeNonMdp);
    assert(st.nonMdpIrqs == kVblankMaxSpurious + 50u);
    assert(st.nonMdpSeenMask == ((1u << 12) | (1u << 4)) && st.nonMdpLastMask == ((1u << 12) | (1u << 4)));
    assert(st.spuriousTotal == 0u && st.spuriousStreak == 0u && st.faulted == 0u && !hw.gicMasked);

    // 6. Next valid RD_PTR resets both spuriousStreak and nonMdpStreak.
    hw.hwIntrStatus = kMdssIntrMdpBit;
    hw.tearStat = kIntf1TearIrqRdPtr;
    hw.clock = 3333333ULL;
    vblankHandleIrq(&st);
    assert(hw.cbCount == 2u && st.spuriousStreak == 0u && st.nonMdpStreak == 0u && st.spuriousTotal == 0u);
    assert(vblankLastAbs(&st) == 3333333ULL);

    // 7. Suspend / Resume (DSI ULPS / panel sleep): two-phase drain + deferred arm + clean restore.
    hw.drainState = &st;
    hw.pauseCalls = 0u;
    hw.pauseVerifiedPhase1 = false;
    hw.drainClearAtPause = 2u;
    st.inFlightIsr = 1u;
    assert(vblankSuspendAndDrain(&st));
    assert(hw.pauseVerifiedPhase1 && hw.pauseCalls == 2u && st.inFlightIsr == 0u);
    assert(hw.tearEn == 0x09u && hw.gicMasked && st.suspended == 1u);
    vblankArm(&st, true); // armed intent recorded, HW stays masked while suspended
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankResume(&st);
    assert(hw.tearEn == (0x09u | kIntf1TearIrqRdPtr) && !hw.gicMasked);

    // 8. Soft hot-toggle off/on (dpu vblank off / on) for A/B testing without reboot.
    vblankSetSoftEnable(&st, false);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankSetSoftEnable(&st, true);
    assert(hw.tearEn == (0x09u | kIntf1TearIrqRdPtr) && !hw.gicMasked);

    // 9. L-20 two-phase teardown barrier: masks HW + clears callback before draining inFlightIsr == 0.
    hw.pauseCalls = 0u;
    hw.pauseVerifiedPhase1 = false;
    hw.drainClearAtPause = 3u;
    st.inFlightIsr = 1u;
    assert(vblankUnregisterAndDrain(&st));
    assert(hw.pauseVerifiedPhase1 && hw.pauseCalls == 3u && st.inFlightIsr == 0u);
    assert(st.cb == nullptr && st.cbCtx == nullptr && st.armed == 0u);
    assert(hw.tearEn == 0x09u && hw.gicMasked && st.drainLoops == 5u);

    // Bounded timeout check if inFlightIsr never clears within maxSpins.
    hw.pauseCalls = 0u;
    hw.drainClearAtPause = 0u;
    st.inFlightIsr = 1u;
    assert(!vblankUnregisterAndDrain(&st, 4u));
    assert(hw.pauseCalls == 4u);
    st.inFlightIsr = 0u;
    hw.drainState = nullptr;

    // 10. Late RD_PTR and empty IRQ received while disarmed: clears pending, stays masked, no callback.
    assert(vblankRegister(&st, onVblank, &cbCtx) == 0);
    vblankArm(&st, false);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    hw.hwIntrStatus = kMdssIntrMdpBit;
    hw.tearStat = kIntf1TearIrqRdPtr;
    vblankHandleIrq(&st);
    assert(hw.cbCount == 2u && st.disarmedIrqs == 1u && hw.tearEn == 0x09u && hw.gicMasked);
    hw.hwIntrStatus = 0u;
    vblankHandleIrq(&st);
    assert(st.emptyIrqs == 11u && hw.tearEn == 0x09u && hw.gicMasked);

    // 11. Independent non-MDP level-high storm guard trips at > kVblankMaxNonMdpStorm.
    vblankArm(&st, true);
    assert(!hw.gicMasked);
    hw.hwIntrStatus = 1u << 4;
    for (uint32_t i = 0; i <= kVblankMaxNonMdpStorm; ++i) {
        vblankHandleIrq(&st);
    }
    assert(st.nonMdpStorm == 1u && st.faulted == 1u && st.spuriousTotal == 0u);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankArm(&st, true);
    vblankResume(&st);
    assert(hw.tearEn == 0x09u && hw.gicMasked); // latched fault stays off

    // 12. Genuine MDP spurious storm guard trips at > kVblankMaxSpurious on fresh state.
    DpuVblankState st2 = {};
    vblankInit(&st2, io);
    st2.attached = 1u;
    vblankArm(&st2, true);
    assert(!hw.gicMasked);
    hw.hwIntrStatus = kMdssIntrMdpBit;
    hw.tearStat = kIntf1TearIrqWrPtr; // MDP set, but no RD_PTR
    for (uint32_t i = 0; i <= kVblankMaxSpurious; ++i) {
        vblankHandleIrq(&st2);
    }
    assert(st2.faulted == 1u && st2.nonMdpStorm == 0u && st2.spuriousTotal == kVblankMaxSpurious + 1u);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankArm(&st2, true);
    vblankResume(&st2);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    assert(hw.threadLockDepth == 0u && hw.isrLockDepth == 0u && !hw.irqsDisabled);

    // 13. Wedge recovery predicate (retireSwap failure must clear transferred iff retirement is enabled).
    assert(!shouldReleaseWedgedSwap(false, false));
    assert(!shouldReleaseWedgedSwap(true, true));
    assert(shouldReleaseWedgedSwap(true, false));
}

// ---------------------------------------------------------------------------
// Automatic refresh rate
// ---------------------------------------------------------------------------
namespace rr = opd2515_refresh;

static rr::Inputs refreshAt(uint64_t ms, uint64_t inputMs, uint64_t framesMs, uint32_t selected, uint32_t panel) {
    rr::Inputs in = {};
    in.nowNs = ms * rr::kMs;
    in.inputNs = inputMs * rr::kMs;
    in.framesNs = framesMs * rr::kMs;
    in.selectedHz = selected;
    in.panelHz = panel;
    in.variable = true;
    return in;
}

static void testRefreshDecisions() {
    rr::Policy p;
    assert(p.mode == rr::kModeOn); // on from boot; kern.opd2515.auto_refresh=0 turns it off
    p.mode = rr::kModeOff;
    assert(rr::decide(p, refreshAt(100000, 1, 1, 120, 120)).action == rr::Action::None);
    assert(rr::decide(p, refreshAt(100000, 1, 1, 120, 120)).wakeNs == 0u); // no timer while off

    p.mode = rr::kModeOn;
    // Active: wait exactly until one second after the latest input or frame.
    rr::Decision d = rr::decide(p, refreshAt(5000, 4700, 4900, 120, 120));
    assert(d.action == rr::Action::None && d.wakeNs == 5900u * rr::kMs);
    assert(rr::decide(p, refreshAt(5900, 4700, 4900, 120, 120)).action == rr::Action::Drop);
    for (uint32_t hz : {90u, 120u, 144u}) assert(rr::decide(p, refreshAt(9000, 1, 1, hz, hz)).action == rr::Action::Drop);
    // 60 Hz chosen by the user leaves nothing to do.
    d = rr::decide(p, refreshAt(9000, 1, 1, 60, 60));
    assert(d.action == rr::Action::None && d.wakeNs == 0u);

    // Low and still: no timer at all. Input or moving picture raises at once, to the mode the user chose.
    d = rr::decide(p, refreshAt(9000, 1, 1, 144, 60));
    assert(d.action == rr::Action::None && d.wakeNs == 0u);
    assert(rr::decide(p, refreshAt(9000, 8999, 1, 144, 60)).action == rr::Action::Raise);
    assert(rr::decide(p, refreshAt(9000, 1, 8999, 144, 60)).action == rr::Action::Raise);
    assert(rr::decide(p, refreshAt(9000, 9001, 1, 144, 60)).action == rr::Action::Raise); // input during the decision

    // A brightness change delays a drop and never raises.
    rr::Inputs in = refreshAt(9000, 1, 1, 120, 120);
    in.holdNs = 8500u * rr::kMs;
    d = rr::decide(p, in);
    assert(d.action == rr::Action::None && d.wakeNs == 9500u * rr::kMs);
    in.panelHz = 60u;
    assert(rr::decide(p, in).action == rr::Action::None);

    // The screen is going off: send nothing, look again later.
    in = refreshAt(9000, 1, 1, 120, 120);
    in.screenOff = true;
    d = rr::decide(p, in);
    assert(d.action == rr::Action::None && d.wakeNs == 10000u * rr::kMs);

    // Turning the feature off, or a stop after failures, brings a low panel back without any input.
    p.mode = rr::kModeOff;
    assert(rr::decide(p, refreshAt(9000, 1, 1, 120, 60)).action == rr::Action::Raise);
    p.mode = rr::kModeObserve;
    assert(rr::decide(p, refreshAt(9000, 1, 1, 120, 60)).action == rr::Action::Raise);
    assert(rr::decide(p, refreshAt(9000, 1, 1, 120, 120)).action == rr::Action::Drop);
    p.mode = rr::kModeOn;
    p.halted = true;
    assert(rr::decide(p, refreshAt(9000, 1, 1, 120, 60)).action == rr::Action::Raise);
    assert(rr::decide(p, refreshAt(9000, 1, 1, 120, 120)).action == rr::Action::None);
    p.halted = false;
    // A panel at a rate that is neither the low nor the selected one is corrected.
    assert(rr::decide(p, refreshAt(9000, 1, 1, 144, 120)).action == rr::Action::Raise);

    // A fixed rate chosen in System Settings: no drop and no timer; a panel still low from ProMotion comes back at once.
    in = refreshAt(9000, 1, 1, 120, 120);
    in.variable = false;
    d = rr::decide(p, in);
    assert(d.action == rr::Action::None && d.wakeNs == 0u);
    in.panelHz = 60u;
    assert(rr::decide(p, in).action == rr::Action::Raise);
    in = refreshAt(9000, 1, 1, 90, 60);
    in.variable = false;
    assert(rr::decide(p, in).action == rr::Action::Raise);
}

static void testRefreshFailures() {
    rr::Policy p;
    p.mode = rr::kModeOn;
    rr::noteDropFailure(p, 9000u * rr::kMs);
    rr::Decision d = rr::decide(p, refreshAt(9000, 1, 1, 120, 120));
    assert(!p.halted && d.action == rr::Action::None && d.wakeNs == 14000u * rr::kMs);
    rr::noteRaiseFailure(p, 9000u * rr::kMs);
    d = rr::decide(p, refreshAt(9000, 8999, 1, 120, 60));
    assert(!p.halted && d.action == rr::Action::None && d.wakeNs == 9100u * rr::kMs);
    assert(rr::decide(p, refreshAt(9100, 9099, 1, 120, 60)).action == rr::Action::Raise);
    // The third failure stops drops; the raise is still retried, slowly.
    rr::noteRaiseFailure(p, 9100u * rr::kMs);
    assert(p.halted);
    d = rr::decide(p, refreshAt(9200, 9199, 1, 120, 60));
    assert(d.action == rr::Action::None && d.wakeNs == 14100u * rr::kMs);
    assert(rr::decide(p, refreshAt(14100, 1, 1, 120, 60)).action == rr::Action::Raise);
    assert(!rr::validIdleMs(499u) && rr::validIdleMs(500u) && rr::validIdleMs(10000u) && !rr::validIdleMs(10001u));
}

static bool cadenceMoves(uint64_t periodUs, uint32_t frames) {
    rr::FrameCadence c;
    bool moving = false;
    for (uint32_t i = 1; i <= frames; ++i) moving = c.note(i * periodUs * 1000u);
    return moving;
}

static void testFrameCadence() {
    assert(cadenceMoves(8333, 13));   // 120 fps, after 100 ms
    assert(!cadenceMoves(8333, 12));
    assert(cadenceMoves(41667, 13));  // 24 fps video
    assert(!cadenceMoves(111000, 600)); // a still desktop with nine updates per second
    // One long pause starts the count again.
    rr::FrameCadence c;
    for (uint64_t i = 1; i <= 20; ++i) (void)c.note(i * 10u * rr::kMs);
    assert(c.note(210u * rr::kMs));
    assert(!c.note(400u * rr::kMs));
}

struct FakeStream {
    uint64_t t = 0;             // us
    uint64_t period, transfer;  // us; transfer = 0: never busy
    uint64_t stallAt = 0, stallUs = 0;
    uint64_t nowUs() { return t; }
    bool busy() {
        t += 1;
        return t % period < transfer;
    }
    void pause(uint32_t us) {
        t += us;
        if (stallUs && t >= stallAt) { t += stallUs; stallUs = 0; }
    }
};

static void testFrameGap() {
    // At every rate and starting phase the edge comes at most one poll after the end of the transfer.
    for (uint32_t hz : {60u, 90u, 120u, 144u}) {
        for (uint64_t phase = 0; phase < 1000000u / hz; phase += 137u) {
            FakeStream io{};
            io.period = 1000000u / hz;
            io.transfer = 5900u;
            io.t = phase + io.period;
            uint32_t waited = 0;
            assert(rr::waitFrameGap(io, rr::kGapTimeoutUs, &waited) == rr::Gap::Edge);
            const uint64_t past = io.t % io.period - io.transfer;
            assert(past <= rr::kGapPollUs + 5u && waited <= io.period + 100u);
            const uint32_t gap = rr::measureGapUs(io, rr::kGapTimeoutUs);
            assert(gap && gap <= io.period - io.transfer + rr::kGapPollUs + 5u);
        }
    }
    // Preempted across the end of a transfer: that edge is not used, the next one is.
    FakeStream io{};
    io.period = 16667u;
    io.transfer = 5900u;
    io.t = 5000u;
    io.stallAt = 5850u;
    io.stallUs = 9000u;
    uint32_t waited = 0;
    assert(rr::waitFrameGap(io, rr::kGapTimeoutUs, &waited) == rr::Gap::Edge);
    assert(waited > 16000u && io.t % io.period - io.transfer < 50u);

    FakeStream idle{};
    idle.period = 16667u;
    assert(rr::waitFrameGap(idle, rr::kGapTimeoutUs, &waited) == rr::Gap::NeverBusy && waited >= rr::kGapTimeoutUs);
    FakeStream full{};
    full.period = full.transfer = 16667u;
    assert(rr::waitFrameGap(full, rr::kGapTimeoutUs, &waited) == rr::Gap::AlwaysBusy);
}

struct FakeShot : FakeStream {
    bool locked = false;
    uint32_t fires = 0, lockStalls = 0;
    uint64_t firedAt = 0;
    void lock() {
        if (lockStalls) { --lockStalls; t += 9000u; } // preempted just before interrupts go off
        locked = true;
    }
    void unlock() { locked = false; }
    void fire() { assert(locked); ++fires; firedAt = t; }
};

static void testFireAtGap() {
    for (uint32_t hz : {60u, 90u, 120u, 144u}) {
        for (uint32_t stalls : {0u, 1u}) {
            for (uint64_t phase = 0; phase < 1000000u / hz; phase += 137u) {
                FakeShot io{};
                io.period = 1000000u / hz;
                io.transfer = 5900u;
                io.t = phase + io.period;
                io.lockStalls = stalls;
                uint32_t waited = 0;
                assert(rr::fireAtGap(io, rr::kGapTimeoutUs, &waited) == rr::Gap::Edge);
                const uint64_t past = io.firedAt % io.period;
                assert(io.fires == 1u && !io.locked && past >= io.transfer && past - io.transfer <= rr::kGapPollUs + 10u);
            }
        }
    }
    uint32_t waited = 0;
    FakeShot idle{};
    idle.period = 16667u;
    assert(rr::fireAtGap(idle, rr::kGapTimeoutUs, &waited) == rr::Gap::NeverBusy && idle.fires == 0u);
    // Preempted at every edge: the wait ends and nothing is triggered.
    FakeShot stalled{};
    stalled.period = 16667u;
    stalled.transfer = 5900u;
    stalled.t = 16667u;
    stalled.lockStalls = 1000u;
    assert(rr::fireAtGap(stalled, rr::kGapTimeoutUs, &waited) == rr::Gap::Missed && stalled.fires == 0u && !stalled.locked);
}

static void testFrameWatch() {
    rr::FrameWatch inTime;
    inTime.sample(false, false);
    inTime.sample(true, false);
    assert(!inTime.late && !inTime.unsure);
    // A whole frame passed between two commands: the stream is idle at the end, the finished frame still counts.
    rr::FrameWatch between;
    between.sample(true, false);
    between.sample(false, true);
    between.sample(true, true);
    assert(between.late);
    // Not looking for a whole frame does not prove that the command was late.
    rr::FrameWatch blind;
    blind.sample(false, false);
    blind.sample(true, true);
    assert(!blind.late && blind.unsure);
}

static void testMeasuredMode() {
    for (uint32_t hz : {60u, 90u, 120u, 144u}) {
        const uint32_t frames = hz / 4u;
        assert(rr::measuredMode(frames, 250u * rr::kMs) == hz);
        assert(rr::measuredMode(frames + 1u, 250u * rr::kMs) == hz);
        assert(rr::measuredMode(frames - 1u, 250u * rr::kMs) == hz);
    }
    assert(rr::measuredMode(0u, 250u * rr::kMs) == 0u);
    assert(rr::measuredMode(75u, 1000u * rr::kMs) == 0u);
    assert(rr::measuredMode(10u, 0u) == 0u);
}

// ---- SMMU faults of the display (Opd2515DpuFault.h) ----
// A context bank as Arm IHI 0062 describes it: a fault sets FSR.TF and FAR, another one before the status is cleared sets FSR.MULTI and leaves
// FAR alone; with SCTLR.HUPCF = 0 every access ends while a fault is outstanding; the status is cleared by writing ones.
struct ModelBank {
    uint32_t sctlr = 0u, fsr = 0u, writesElsewhere = 0u;
    uint64_t far = 0u, missing = 0u;   // the one page that is not mapped
    uint32_t rd(uint32_t off) const {
        return off == 0x00u ? sctlr : off == 0x58u ? fsr : off == 0x60u ? static_cast<uint32_t>(far) : off == 0x64u ? static_cast<uint32_t>(far >> 32) : 0u;
    }
    void wr(uint32_t off, uint32_t v) {
        if (off == 0x58u) fsr &= ~v;
        else ++writesElsewhere;
    }
    bool fetch(uint64_t address) {
        assert(sctlr & 1u);   // never past the translation
        if (fsr != 0u && (sctlr & (1u << 8)) == 0u) return false;
        if (missing == 0u || (address & ~0xfffULL) != missing) return true;
        if (fsr != 0u) fsr |= 1u << 31;
        else { fsr = 1u << 1; far = address; }
        return false;
    }
};

static void test_dpu_fault_rule() {
    using namespace opd2515_dpufault;
    // Arm IHI 0062: M 0, TRE 1, AFE 2, CFRE 5, CFCFG 7, HUPCF 8, ASIDPNE 12. Linux ARM_SMMU_FSR_FAULT is the same set of status bits.
    assert(sctlrOn(true) == 0x1127u && sctlrOn(false) == 0x1027u && (sctlrOn(true) & kSctlrCfcfg) == 0u && kFsrFaults == 0xc00001feu);

    // One page is missing for one picture. The rest of that picture and the next refreshes of a still picture must be fetched: nobody flips, so
    // nobody clears the status.
    ModelBank b;
    b.sctlr = sctlrOn(true);
    b.missing = 0x82001000u;
    assert(!b.fetch(0x82001040u) && b.fetch(0x82002000u));
    b.missing = 0u;
    for (uint32_t i = 0; i < 100u; ++i) assert(b.fetch(0x82000000u + i * 4096u));

    // Without HUPCF, the setting with dpu_fault_keep = 0, that one fault ends every later fetch.
    ModelBank dark = b;
    dark.sctlr = sctlrOn(false);
    assert(!dark.fetch(0x82000000u));
    (void)take(dark);
    assert(dark.fetch(0x82000000u));

    // The next flip reads it, with its address, and clears it; a second fault is then a new one.
    Fault f = take(b);
    assert(f.fsr == 2u && f.address == 0x82001040u && b.fsr == 0u && b.writesElsewhere == 0u);
    assert(take(b).fsr == 0u);
    assert(!within(f, 0x88000000u, 0x94000000u));
    b.missing = 0x88005000u;
    assert(!b.fetch(0x88005000u) && !b.fetch(0x88005fc0u));
    f = take(b);
    assert(f.fsr == (2u | 1u << 31) && f.address == 0x88005000u && b.fsr == 0u);
    assert(within(f, 0x88000000u, 0x94000000u) && !within(f, 0x80000000u, 0x88000000u));

    // A fault now and then, for an hour: counted, and direct scan-out goes on.
    State s = {};
    uint32_t t = 0xffff0000u;   // across the wrap of the millisecond clock
    for (uint32_t i = 0; i < 1200u; ++i, t += 3000u) assert(!note(s, t) && mayShow(s, t + 8u));
    assert(s.seen == 1200u && s.pauses == 0u);
    // Three at once, as three pipes would report them, are not a run either.
    for (uint32_t i = 0; i < 300u; ++i, t += 3000u) { (void)note(s, t); (void)note(s, t + 1u); assert(!note(s, t + 2u)); }
    assert(s.pauses == 0u);

    // A fault with every picture (a surface that is mapped wrong) at 120 Hz: soon copies, a pause, a try, and an end to the tries.
    s = {};
    uint32_t direct = 0u, copied = 0u, back = 0u, longest = 0u, inDirect = 0u;
    bool was = true;
    for (uint32_t ms = 0u; ms < 120000u; ms += 8u, t += 8u) {
        const bool now = mayShow(s, t);
        if (now) { ++direct; ++inDirect; (void)note(s, t); }
        else { ++copied; inDirect = 0u; }
        if (inDirect > longest) longest = inDirect;
        if (now && !was) ++back;
        was = now;
    }
    assert(back == 3u && s.mode == kOff && s.pauses == 4u && longest <= 10u && direct < 50u && copied > 14900u);
    for (uint32_t ms = 0u; ms < 3600000u; ms += 1000u) assert(!mayShow(s, t + ms));

    // The cause goes away during a pause (the app closes): direct again after 5 s, and for good.
    s = {};
    for (uint32_t i = 0; i < 9u; ++i) (void)note(s, t + i * 8u);
    assert(s.mode == kPaused && !mayShow(s, t + 72u) && !mayShow(s, t + 4900u) && mayShow(s, t + 5100u));
    t += 5100u;
    for (uint32_t ms = 0u; ms < 600000u; ms += 8u) assert(mayShow(s, t + ms));
    // Such a success gives the tries back: a run an hour later starts from the first one.
    t += 3600000u;
    for (uint32_t run = 0u; run < 3u; ++run) {
        for (uint32_t i = 0; i < 9u; ++i) (void)note(s, t + i * 8u);
        assert(s.mode == kPaused && mayShow(s, t + 6000u));
        t += 6000u;
    }

    // The log: the first ones, then one in a thousand.
    uint32_t lines = 0u;
    for (uint32_t i = 1u; i <= 5000u; ++i) lines += tell(i) ? 1u : 0u;
    assert(lines == 13u);
}

// The ProMotion state for the built-in panel, as Opd2515DpuProbe.cpp keeps it: kern.opd2515.promotion (opd-unlockd's report
// of SkyLight's IsVRR) and the selected rate, both changed under gDsiLock.
struct VariableSim {
    bool allowed = true;
    bool reported = false;
    bool active = false;
    uint32_t selectedHz = 120u;
    uint32_t refreshRange = kRefreshRangeFixed;
    void report(bool on) {  // opd2515_dpu_promotion_report
        reported = acceptVariableReport(on, selectedHz);
        active = variableActive(reported, allowed, selectedHz);
        refreshRange = active ? kRefreshRangeVariable : kRefreshRangeFixed;
    }
    void select(uint32_t hz, bool ok) {  // runDsiFpsSwitch from setDigitalOutMode
        const VariableAfterSwitch v = variableAfterSwitch(reported, allowed, selectedHz, hz, ok);
        if (ok) selectedHz = hz;
        reported = v.reported;
        active = v.active;
        refreshRange = v.refreshRange;
    }
};

static void testVariableState() {
    // QuartzCore builds the variable-rate mode from the 120 Hz timing; IsPreferred goes to that timing only.
    assert(isPreferredTiming(kTimingId120Hz) && !isPreferredTiming(kTimingId144Hz) && !isPreferredTiming(kTimingId90Hz) &&
           !isPreferredTiming(kTimingId60Hz));
    assert(variableActive(true, true, 120u));
    assert(!variableActive(false, true, 120u) && !variableActive(true, false, 120u));
    assert(!variableActive(true, true, 144u) && !variableActive(true, true, 90u) && !variableActive(true, true, 60u));

    // Boot without any report: the panel stays at the selected rate until opd-unlockd reports.
    VariableSim v;
    assert(!v.active && v.refreshRange == kRefreshRangeFixed);
    // Without APT ProMotion and the fixed 120 Hz mode send the same timing: only opd-unlockd's report switches between them.
    v.report(true);
    assert(v.active && v.refreshRange == kRefreshRangeVariable);
    v.select(120u, true);
    assert(v.active && v.reported);
    v.report(false);
    assert(!v.active && v.refreshRange == kRefreshRangeFixed);

    // ProMotion -> 90 Hz: ProMotion ends with the rate switch, before opd-unlockd reports again.
    v.report(true);
    v.select(90u, true);
    assert(!v.active && !v.reported && v.selectedHz == 90u && v.refreshRange == kRefreshRangeFixed);
    // 90 Hz -> fixed 120 Hz before opd-unlockd reports: the report from before does not come back.
    v.select(120u, true);
    assert(!v.active && !v.reported);

    // A report of ProMotion counts only at 120 Hz: written at 90 Hz it is dropped and does not take effect with a later switch
    // to 120 Hz (a stale reading, or one that came before the switch). opd-unlockd sees the kernel's 0 and writes again.
    v.select(90u, true);
    v.report(true);
    assert(!v.active && !v.reported);
    v.select(120u, true);
    assert(!v.active && !v.reported && v.refreshRange == kRefreshRangeFixed);
    v.report(true);
    assert(v.active && v.refreshRange == kRefreshRangeVariable);
    assert(!acceptVariableReport(true, 144u) && !acceptVariableReport(true, 90u) && !acceptVariableReport(true, 60u));
    assert(acceptVariableReport(true, 120u) && !acceptVariableReport(false, 120u));
    // 90 Hz -> ProMotion, the report after the switch.
    v.select(90u, true);
    v.select(120u, true);
    assert(!v.active);
    v.report(true);
    assert(v.active);

    // A failed switch keeps the rate, the report and the state; setDigitalOutMode publishes IOMFBDisplayRefresh again.
    v.select(90u, false);
    assert(v.active && v.reported && v.selectedHz == 120u && v.refreshRange == kRefreshRangeVariable);
    // A failed switch from 90 Hz to 120 Hz stays at 90 Hz, where a report of ProMotion is dropped.
    v.report(false);
    v.select(90u, true);
    v.select(120u, false);
    v.report(true);
    assert(!v.active && !v.reported && v.selectedHz == 90u && v.refreshRange == kRefreshRangeFixed);
    VariableAfterSwitch f = variableAfterSwitch(true, true, 120u, 144u, false);
    assert(f.reported && f.active && f.refreshRange == kRefreshRangeVariable);
    f = variableAfterSwitch(false, true, 120u, 60u, false);
    assert(!f.reported && !f.active && f.refreshRange == kRefreshRangeFixed);

    // 144 Hz and 60 Hz are fixed whatever was reported, and a report there is not kept for a later fixed 120 Hz mode; boot-arg
    // dpu-vrr=0 turns ProMotion off altogether.
    v.select(144u, true);
    v.report(true);
    assert(!v.active && !v.reported);
    v.select(120u, true);
    assert(!v.active && !v.reported);
    v.select(60u, true);
    v.report(true);
    assert(!v.active && !v.reported);
    VariableSim off;
    off.allowed = false;
    off.report(true);
    assert(!off.active && off.refreshRange == kRefreshRangeFixed);

    // Automatic refresh follows the state: in effect it lowers a still picture, a fixed 120 Hz mode stays at 120 Hz.
    rr::Policy p;
    rr::Inputs in = {};
    in.nowNs = 5000u * rr::kMs;
    in.inputNs = in.framesNs = 1u * rr::kMs;
    in.selectedHz = in.panelHz = 120u;
    in.variable = variableActive(true, true, in.selectedHz);
    assert(rr::decide(p, in).action == rr::Action::Drop);
    in.variable = variableActive(false, true, in.selectedHz);
    assert(rr::decide(p, in).action == rr::Action::None);
}

// opd-unlockd's relay and the kernel together: the relay writes what valueToWrite asks for after comparing the current mode
// with the kernel's value (VariableSim::reported, what the sysctl reads back), at every look.
static void relayLook(VariableSim &k, int vrr) {
    const int value = opd_promotion::valueToWrite(vrr, k.reported ? 1 : 0);
    if (value != opd_promotion::kNothing) k.report(value == 1);
}

static void testProMotionRelay() {
    using opd_promotion::kNothing;
    using opd_promotion::valueToWrite;
    assert(valueToWrite(1, 0) == 1 && valueToWrite(0, 1) == 0 && valueToWrite(1, -1) == 1 && valueToWrite(0, -1) == 0);
    assert(valueToWrite(1, 1) == kNothing && valueToWrite(0, 0) == kNothing);
    assert(valueToWrite(-1, 0) == kNothing && valueToWrite(-1, 1) == kNothing && valueToWrite(2, 0) == kNothing);

    // 90 Hz -> ProMotion, the relay looking before macOS's switch reached the kernel: the 1 is dropped at 90 Hz and written
    // again at the next look, once the kernel runs 120 Hz.
    VariableSim k;
    k.select(90u, true);
    relayLook(k, 1);
    assert(!k.reported && !k.active);
    k.select(120u, true);
    assert(!k.active);
    relayLook(k, 1);
    assert(k.active && k.refreshRange == kRefreshRangeVariable);
    relayLook(k, 1);
    assert(k.active);

    // ProMotion -> the fixed 120 Hz mode (listed without APT): same timing, no rate switch; the next look ends ProMotion.
    relayLook(k, 0);
    assert(!k.active && !k.reported && k.refreshRange == kRefreshRangeFixed);

    // An unknown reading (no built-in display, WindowServer starting) changes nothing.
    relayLook(k, 1);
    relayLook(k, kNothing);
    assert(k.active);
    // WindowServer exits: the helper writes 0, and the next helper reports the mode the new WindowServer runs.
    k.report(false);
    assert(!k.active);
    relayLook(k, 1);
    assert(k.active);

    // ProMotion -> 144 Hz: the switch ends it, the relay then agrees with the kernel and writes nothing.
    k.select(144u, true);
    assert(!k.active && !k.reported);
    assert(valueToWrite(0, k.reported ? 1 : 0) == kNothing);
    // A stale 1 at 144 Hz is dropped, so the fixed 120 Hz mode that may follow is not run as ProMotion.
    relayLook(k, 1);
    assert(!k.reported);
    k.select(120u, true);
    assert(!k.active);
    relayLook(k, 0);
    assert(!k.active);
}

static void test_subrect_letterbox_swaps() {
    using namespace opd2515_disp;

    // 1. Full-panel native mode (1680x2520) is eligible for direct scanout.
    const uint32_t fullSr[4] = {0u, 0u, 1680u, 2520u};
    const uint32_t fullDr[4] = {0u, 0u, 1680u, 2520u};
    assert(isFullPanelRect(fullSr, fullDr, 1680u, 2520u));
    uint32_t needW = 0u, needH = 0u;
    assert(validateSubrectSwap(1680u, 2520u, fullSr, fullDr, &needW, &needH));
    assert(needW == 1680u && needH == 2520u);

    // 2. Top-aligned content: sr=(0,0,1680,1260), dr=(0,0,1680,1260) on 1680x2520.
    const uint32_t srDesk[4] = {0u, 0u, 1680u, 1260u};
    const uint32_t drDesk[4] = {0u, 0u, 1680u, 1260u};
    assert(!isFullPanelRect(srDesk, drDesk, 1680u, 2520u));
    assert(validateSubrectSwap(1680u, 2520u, srDesk, drDesk, &needW, &needH));
    assert(needW == 1680u && needH == 1260u);

    // 3. Centered content: sr=(0,0,1680,1576), dr=(0,472,1680,1576) on 1680x2520.
    const uint32_t srCenter[4] = {0u, 0u, 1680u, 1576u};
    const uint32_t drCenter[4] = {0u, 472u, 1680u, 1576u};
    assert(!isFullPanelRect(srCenter, drCenter, 1680u, 2520u));
    assert(validateSubrectSwap(1680u, 2520u, srCenter, drCenter, &needW, &needH));
    assert(needW == 1680u && needH == 1576u);

    // 4. Reject invalid / null / scaled / out-of-bounds / overflowing subrects.
    assert(!isFullPanelRect(nullptr, fullDr, 1680u, 2520u));
    assert(!isFullPanelRect(fullSr, nullptr, 1680u, 2520u));
    assert(!validateSubrectSwap(1680u, 2520u, nullptr, fullDr, &needW, &needH));
    assert(!validateSubrectSwap(1680u, 2520u, fullSr, nullptr, &needW, &needH));
    const uint32_t zeroW[4] = {0u, 0u, 0u, 100u};
    assert(!validateSubrectSwap(1680u, 2520u, zeroW, zeroW, &needW, &needH));
    const uint32_t scaledDr[4] = {0u, 0u, 1680u, 2520u};
    assert(!validateSubrectSwap(1680u, 2520u, srCenter, scaledDr, &needW, &needH));
    const uint32_t oobDr[4] = {0u, 1000u, 1680u, 1576u}; // 1000 + 1576 > 2520
    assert(!validateSubrectSwap(1680u, 2520u, srCenter, oobDr, &needW, &needH));
    const uint32_t ovfSr[4] = {0xfffffff0u, 0u, 32u, 16u};
    const uint32_t ovfDr[4] = {0u, 0u, 32u, 16u};
    assert(!validateSubrectSwap(1680u, 2520u, ovfSr, ovfDr, &needW, &needH));
    const uint32_t ovfSrY[4] = {0u, 0xfffffff0u, 16u, 32u};
    const uint32_t ovfDrY[4] = {0u, 0u, 16u, 32u};
    assert(!validateSubrectSwap(1680u, 2520u, ovfSrY, ovfDrY, &needW, &needH));
    const uint32_t ovfDrX[4] = {0xfffffff0u, 0u, 32u, 16u};
    assert(!validateSubrectSwap(1680u, 2520u, ovfDr, ovfDrX, &needW, &needH));
    assert(!validateSubrectSwap(0u, 2520u, fullSr, fullDr, &needW, &needH));

    // 5. Pixel-exact copySubrectWithBlackBars verification with padded strides, source offset,
    //    top/bottom letterbox AND left/right pillarbox bars.
    constexpr uint32_t kDstW = 12u, kDstH = 10u;
    constexpr uint32_t kDstStridePx = 16u; // 64 B/row (> 48 B visible)
    constexpr uint32_t kSrcH = 8u;
    constexpr uint32_t kSrcStridePx = 12u; // 48 B/row (> 40 B visible)
    uint32_t srcBuf[kSrcH * kSrcStridePx];
    uint32_t dstBuf[kDstH * kDstStridePx];
    for (uint32_t y = 0u; y < kSrcH; ++y) {
        for (uint32_t x = 0u; x < kSrcStridePx; ++x) {
            srcBuf[y * kSrcStridePx + x] = 0xAA000000u | (y << 8) | x;
        }
    }
    const uint32_t kPadSentinel = 0xDEADBEEFu;
    for (uint32_t i = 0u; i < kDstH * kDstStridePx; ++i) dstBuf[i] = kPadSentinel;

    const uint32_t srBox[4] = {2u, 1u, 6u, 4u}; // source subrect: x=[2..8), y=[1..5)
    const uint32_t drBox[4] = {3u, 2u, 6u, 4u}; // dest subrect: x=[3..9), y=[2..6) inside 12x10
    assert(copySubrectWithBlackBars(
        dstBuf, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
        srcBuf, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));

    for (uint32_t y = 0u; y < kDstH; ++y) {
        for (uint32_t x = 0u; x < kDstStridePx; ++x) {
            const uint32_t got = dstBuf[y * kDstStridePx + x];
            if (x >= kDstW) {
                assert(got == kPadSentinel); // row padding untouched
            } else if (x >= drBox[0] && x < drBox[0] + drBox[2] &&
                       y >= drBox[1] && y < drBox[1] + drBox[3]) {
                const uint32_t sy = srBox[1] + (y - drBox[1]);
                const uint32_t sx = srBox[0] + (x - drBox[0]);
                assert(got == (0xAA000000u | (sy << 8) | sx));
            } else {
                assert(got == 0xff000000U); // top/bottom/left/right black bars
            }
        }
    }

    // 6. Verify copySubrectWithBlackBars fails cleanly on null, unaligned, or truncated buffers.
    assert(!copySubrectWithBlackBars(nullptr, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
                                     nullptr, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(reinterpret_cast<uint8_t *>(dstBuf) + 1, sizeof(dstBuf) - 1,
                                     kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, sizeof(dstBuf), kDstStridePx * 4u + 2u, kDstW, kDstH,
                                     srcBuf, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, (kDstH - 1u) * kDstStridePx * 4u, kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, (4u * kSrcStridePx) * 4u, kSrcStridePx * 4u, srBox, drBox));

    // 7. Tight last-row exact byte count: (dstH - 1) * dstStride + dstW * 4 passes, -4 fails.
    const uint64_t tightDstBytes = uint64_t(kDstH - 1u) * (kDstStridePx * 4u) + uint64_t(kDstW) * 4u;
    const uint64_t tightSrcBytes = uint64_t(5u - 1u) * (kSrcStridePx * 4u) + uint64_t(8u) * 4u;
    assert(copySubrectWithBlackBars(dstBuf, tightDstBytes, kDstStridePx * 4u, kDstW, kDstH,
                                    srcBuf, tightSrcBytes, kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, tightDstBytes - 4u, kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, tightSrcBytes, kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, tightDstBytes, kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, tightSrcBytes - 4u, kSrcStridePx * 4u, srBox, drBox));

    // Every rejected layout leaves the visible area and padding unchanged.
    uint32_t snapshot[kDstH * kDstStridePx];
    memcpy(snapshot, dstBuf, sizeof(snapshot));
    auto refuse = [&](uint64_t dstBytes, uint64_t dstStride, const void *src,
                      uint64_t srcBytes, uint64_t srcStride) {
        assert(!copySubrectWithBlackBars(dstBuf, dstBytes, dstStride, kDstW, kDstH,
                                         src, srcBytes, srcStride, srBox, drBox));
        assert(memcmp(snapshot, dstBuf, sizeof(snapshot)) == 0);
    };
    constexpr uint64_t ds = kDstStridePx * 4u, ss = kSrcStridePx * 4u;
    refuse(sizeof(dstBuf), ds, reinterpret_cast<const uint8_t *>(srcBuf) + 1, sizeof(srcBuf) - 1, ss);
    refuse(sizeof(dstBuf), ds, srcBuf, sizeof(srcBuf), ss + 2u);
    refuse(sizeof(dstBuf), ds, srcBuf, sizeof(srcBuf), 7u * 4u);
    refuse(sizeof(dstBuf), (kDstW - 1u) * 4u, srcBuf, sizeof(srcBuf), ss);
    refuse(tightDstBytes - 1u, ds, srcBuf, tightSrcBytes, ss);
    refuse(tightDstBytes, ds, srcBuf, tightSrcBytes - 1u, ss);
    refuse(UINT64_MAX, ds, srcBuf, sizeof(srcBuf), ss);
    refuse(sizeof(dstBuf), ds, srcBuf, UINT64_MAX, ss);
    refuse(sizeof(dstBuf), ds, srcBuf, sizeof(srcBuf), UINT64_MAX - 3u);
}

int main() {
    testVariableState();
    testProMotionRelay();
    test_dpu_fault_rule();
    testRefreshDecisions();
    testRefreshFailures();
    testFrameCadence();
    testFrameGap();
    testFireAtGap();
    testFrameWatch();
    testMergedBatch();
    testFpsCheck();
    testMeasuredMode();
    testNativeBrightness();
    testHdrKeepsWhite();
    testBrightnessWhileOff();
    test_fps_modes_and_batches();
    test_ulps_helpers();
    testScreenOffPacing();
    test_dci_p3_edid_chromaticity();
    test_rgb_layer_max_scale();
    test_subrect_letterbox_swaps();
    test_dpu_vblank_irq_state_machine();
    if (idle_display_tests::run() != 0) return 1;
    printf("display_host_test: ALL PASS (fps batches, DSI0 ULPS, DCI-P3 EDID, DPU13 VBlank IRQ, automatic refresh, ProMotion state)\n");
    return 0;
}
