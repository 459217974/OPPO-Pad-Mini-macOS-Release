// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Zero-dependency RAW10 BGGR -> NV12 ('420v') lightweight ISP.
// Shared directly between OPDCamera.systemextension and Mac host ASan+UBSan Gate C unit tests.
#ifndef OPD2515_RAW10_ISP_H
#define OPD2515_RAW10_ISP_H

#include <cmath>
#include <cstdint>
#include <cstring>

namespace opd2515_isp {

struct IspState {
    uint8_t  gammaLut[1024]; // linear [0..1023] -> sRGB [0..255]
    uint32_t gainRQ10;       // EMA-smoothed R AWB gain (1024 = 1.0x)
    uint32_t gainGQ10;       // G reference gain (1024 = 1.0x)
    uint32_t gainBQ10;       // EMA-smoothed B AWB gain (1024 = 1.0x)
    bool     inited;
};

static inline void initIspState(IspState *st) {
    if (!st) return;
    for (uint32_t i = 0u; i < 1024u; ++i) {
        const double x = static_cast<double>(i) / 1023.0;
        const double s = (x <= 0.0031308) ? (12.92 * x)
                                          : (1.055 * std::pow(x, 1.0 / 2.4) - 0.055);
        int v = static_cast<int>(s * 255.0 + 0.5);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        st->gammaLut[i] = static_cast<uint8_t>(v);
    }
    st->gainRQ10 = 1350u; // Mild daylight starting point (converges via grey-world EMA in ~8 frames)
    st->gainGQ10 = 1024u;
    st->gainBQ10 = 1450u;
    st->inited   = true;
}

struct AwbAccum {
    uint64_t sumR;
    uint64_t sumG;
    uint64_t sumB;
    uint64_t samples;
};

static inline uint32_t clampU32(uint32_t v, uint32_t lo, uint32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

// From 720 lines on a picture is BT.709, below that BT.601. The conversion here and the tag in OPDCameraExtension.mm
// both ask this function: an app turns the picture back into RGB with the matrix named in the tag.
static inline bool formatIsBt709(uint32_t dstH) {
    return dstH >= 720u;
}

// RGB8 -> video range ('420v'), Q8. The luma weights add up to 220 (16..235), the chroma weights to 0, so that grey stays grey.
struct YuvMatrix {
    int32_t yR, yG, yB;
    int32_t cbR, cbG, cbB;
    int32_t crR, crG, crB;
};
static constexpr YuvMatrix kBt601 = { 66, 129, 25,   -38, -74, 112,   112,  -94, -18 };
static constexpr YuvMatrix kBt709 = { 47, 157, 16,   -26, -86, 112,   112, -102, -10 };

static inline uint8_t rgbToY(const YuvMatrix &m, uint32_t r, uint32_t g, uint32_t b) {
    const int32_t y = ((m.yR * static_cast<int32_t>(r) + m.yG * static_cast<int32_t>(g) +
                        m.yB * static_cast<int32_t>(b) + 128) >> 8) + 16;
    return static_cast<uint8_t>(y < 16 ? 16 : (y > 235 ? 235 : y));
}

static inline void rgbToCbCr(const YuvMatrix &m, uint32_t r, uint32_t g, uint32_t b,
                             uint8_t *outCb, uint8_t *outCr) {
    const int32_t cb = ((m.cbR * static_cast<int32_t>(r) + m.cbG * static_cast<int32_t>(g) +
                         m.cbB * static_cast<int32_t>(b) + 128) >> 8) + 128;
    const int32_t cr = ((m.crR * static_cast<int32_t>(r) + m.crG * static_cast<int32_t>(g) +
                         m.crB * static_cast<int32_t>(b) + 128) >> 8) + 128;
    *outCb = static_cast<uint8_t>(cb < 16 ? 16 : (cb > 240 ? 240 : cb));
    *outCr = static_cast<uint8_t>(cr < 16 ? 16 : (cr > 240 ? 240 : cr));
}

// Decode two horizontally adjacent 2x2 BGGR Bayer quads sharing ONE 5-byte RAW10 group.
static inline void sampleBggrPairFromGroup(const uint8_t *g0, const uint8_t *g1,
                                           uint32_t blackLevel,
                                           uint32_t gainRQ10, uint32_t gainBQ10,
                                           const uint8_t gammaLut[1024],
                                           uint8_t *rA, uint8_t *gA, uint8_t *bA,
                                           uint8_t *rB, uint8_t *gB, uint8_t *bB,
                                           AwbAccum *awb) {
    const uint8_t lsb0 = g0[4];
    const uint8_t lsb1 = g1[4];

    // Quad A (left: pixels 0,1)
    const uint32_t pB0  = (static_cast<uint32_t>(g0[0]) << 2) | (lsb0 & 3u);
    const uint32_t pGb0 = (static_cast<uint32_t>(g0[1]) << 2) | ((lsb0 >> 2) & 3u);
    const uint32_t pGr0 = (static_cast<uint32_t>(g1[0]) << 2) | (lsb1 & 3u);
    const uint32_t pR0  = (static_cast<uint32_t>(g1[1]) << 2) | ((lsb1 >> 2) & 3u);

    const uint32_t gAvg0 = (pGb0 + pGr0) >> 1;
    const uint32_t blR0  = (pR0   > blackLevel) ? (pR0   - blackLevel) : 0u;
    const uint32_t blG0  = (gAvg0 > blackLevel) ? (gAvg0 - blackLevel) : 0u;
    const uint32_t blB0  = (pB0   > blackLevel) ? (pB0   - blackLevel) : 0u;
    if (awb) {
        awb->sumR += blR0;
        awb->sumG += blG0;
        awb->sumB += blB0;
        awb->samples++;
    }
    *rA = gammaLut[clampU32((blR0 * gainRQ10) >> 10, 0u, 1023u)];
    *gA = gammaLut[clampU32((blG0 * 1094u)    >> 10, 0u, 1023u)];
    *bA = gammaLut[clampU32((blB0 * gainBQ10) >> 10, 0u, 1023u)];

    // Quad B (right: pixels 2,3)
    const uint32_t pB1  = (static_cast<uint32_t>(g0[2]) << 2) | ((lsb0 >> 4) & 3u);
    const uint32_t pGb1 = (static_cast<uint32_t>(g0[3]) << 2) | ((lsb0 >> 6) & 3u);
    const uint32_t pGr1 = (static_cast<uint32_t>(g1[2]) << 2) | ((lsb1 >> 4) & 3u);
    const uint32_t pR1  = (static_cast<uint32_t>(g1[3]) << 2) | ((lsb1 >> 6) & 3u);

    const uint32_t gAvg1 = (pGb1 + pGr1) >> 1;
    const uint32_t blR1  = (pR1   > blackLevel) ? (pR1   - blackLevel) : 0u;
    const uint32_t blG1  = (gAvg1 > blackLevel) ? (gAvg1 - blackLevel) : 0u;
    const uint32_t blB1  = (pB1   > blackLevel) ? (pB1   - blackLevel) : 0u;
    *rB = gammaLut[clampU32((blR1 * gainRQ10) >> 10, 0u, 1023u)];
    *gB = gammaLut[clampU32((blG1 * 1094u)    >> 10, 0u, 1023u)];
    *bB = gammaLut[clampU32((blB1 * gainBQ10) >> 10, 0u, 1023u)];
}

// Decode one BGGR quad with a per-slice channel table. White balance uses linear values.
static inline void sampleBggr2x2(const uint8_t *raw, uint32_t stride,
                                 uint32_t ox, uint32_t oy,
                                 uint32_t blackLevel,
                                 const uint8_t table[3][1024],
                                 uint8_t *outR, uint8_t *outG, uint8_t *outB,
                                 AwbAccum *awb) {
    const uint32_t rx = ox << 1;
    const uint32_t ry = oy << 1;
    const uint8_t *row0 = raw + static_cast<size_t>(ry) * stride;
    const uint8_t *row1 = row0 + stride;
    const uint32_t grp  = (rx >> 2) * 5u;
    const uint32_t sub  = rx & 2u;

    const uint8_t lsb0 = row0[grp + 4u];
    const uint8_t lsb1 = row1[grp + 4u];
    uint32_t pB, pGb, pGr, pR;
    if (sub == 0u) {
        pB  = (static_cast<uint32_t>(row0[grp + 0u]) << 2) | (lsb0 & 3u);
        pGb = (static_cast<uint32_t>(row0[grp + 1u]) << 2) | ((lsb0 >> 2) & 3u);
        pGr = (static_cast<uint32_t>(row1[grp + 0u]) << 2) | (lsb1 & 3u);
        pR  = (static_cast<uint32_t>(row1[grp + 1u]) << 2) | ((lsb1 >> 2) & 3u);
    } else {
        pB  = (static_cast<uint32_t>(row0[grp + 2u]) << 2) | ((lsb0 >> 4) & 3u);
        pGb = (static_cast<uint32_t>(row0[grp + 3u]) << 2) | ((lsb0 >> 6) & 3u);
        pGr = (static_cast<uint32_t>(row1[grp + 2u]) << 2) | ((lsb1 >> 4) & 3u);
        pR  = (static_cast<uint32_t>(row1[grp + 3u]) << 2) | ((lsb1 >> 6) & 3u);
    }

    const uint32_t gAvg = (pGb + pGr) >> 1;
    const uint32_t blR  = (pR   > blackLevel) ? (pR   - blackLevel) : 0u;
    const uint32_t blG  = (gAvg > blackLevel) ? (gAvg - blackLevel) : 0u;
    const uint32_t blB  = (pB   > blackLevel) ? (pB   - blackLevel) : 0u;
    if (awb) {
        awb->sumR += blR;
        awb->sumG += blG;
        awb->sumB += blB;
        awb->samples++;
    }
    *outR = table[0][pR];
    *outG = table[1][gAvg];
    *outB = table[2][pB];
}

static inline void updateIspAwb(IspState *st, const AwbAccum &acc) {
    if (!st || acc.samples == 0ULL) return;
    const uint64_t avgG = acc.sumG / acc.samples;
    if (avgG < 8ULL) return;
    const uint64_t avgR = acc.sumR / acc.samples;
    const uint64_t avgB = acc.sumB / acc.samples;
    const uint32_t targetR = (avgR >= 4ULL)
        ? clampU32(static_cast<uint32_t>((avgG * 1094ULL) / avgR), 650u, 2600u) : st->gainRQ10;
    const uint32_t targetB = (avgB >= 4ULL)
        ? clampU32(static_cast<uint32_t>((avgG * 1094ULL) / avgB), 650u, 2600u) : st->gainBQ10;
    st->gainRQ10 = (st->gainRQ10 * 7u + targetR + 4u) >> 3;
    st->gainBQ10 = (st->gainBQ10 * 7u + targetB + 4u) >> 3;
}

// Sliceable RAW10 BGGR -> NV12 ('420v') converter for row range [yBegin, yEnd) (both even!).
// Thread-safe when multiple slices cover disjoint even row ranges of the same frame.
// `mirrorX = true` horizontally mirrors the upright output image (left<->right).
static inline bool debayerRaw10ToNv12Slice(const uint8_t *raw,
                                           uint32_t rawW, uint32_t rawH, uint32_t rawStride,
                                           uint32_t blackLevel,
                                           uint32_t rotCwDeg,
                                           uint8_t *dstY, uint32_t dstYStride,
                                           uint8_t *dstUV, uint32_t dstUVStride,
                                           uint32_t dstW, uint32_t dstH,
                                           uint32_t yBegin, uint32_t yEnd,
                                           const IspState *st,
                                           AwbAccum *outAwb,
                                           bool mirrorX = false) {
    if (!raw || !dstY || !dstUV || !st) return false;
    const uint32_t srcW = rawW >> 1;
    const uint32_t srcH = rawH >> 1;
    if (srcW < 4u || srcH < 4u || dstW < 4u || dstH < 4u) return false;
    if ((dstW & 1u) != 0u || (dstH & 1u) != 0u) return false;
    if (rawStride < ((rawW + 3u) >> 2) * 5u) return false;
    if (dstYStride < dstW || dstUVStride < dstW) return false;

    if (yBegin > dstH) yBegin = dstH;
    if (yEnd   > dstH) yEnd   = dstH;
    yBegin &= ~1u;
    yEnd   &= ~1u;
    if (yBegin >= yEnd) return true;

    const uint32_t rot = (rotCwDeg / 90u) * 90u % 360u;
    const uint32_t gR = st->gainRQ10;
    const uint32_t gB = st->gainBQ10;
    const uint8_t *lut = st->gammaLut;
    const YuvMatrix yuv = formatIsBt709(dstH) ? kBt709 : kBt601;
    AwbAccum acc = {};

    if ((rot == 0u || rot == 180u) && dstW == srcW && dstH == srcH) {
        // Fast 1:1 full-frame landscape path: 2 horizontal output pixels per 5-byte RAW10 group, 1 CbCr per 2x2
        const bool flipY = (rot == 180u);
        const bool flipX = (rot == 180u) ^ mirrorX;
        const uint32_t maxGrpOff = ((srcW >> 1) - 1u) * 5u;
        for (uint32_t y = yBegin; y < yEnd; y += 2u) {
            uint8_t *yRow0 = dstY  + static_cast<size_t>(y) * dstYStride;
            uint8_t *yRow1 = yRow0 + dstYStride;
            uint8_t *uvRow = dstUV + static_cast<size_t>(y >> 1) * dstUVStride;
            const uint32_t sy0 = flipY ? (srcH - 1u - y) : y;
            const uint32_t sy1 = flipY ? (srcH - 2u - y) : (y + 1u);
            const uint8_t *r00 = raw + static_cast<size_t>(sy0 << 1) * rawStride;
            const uint8_t *r01 = r00 + rawStride;
            const uint8_t *r10 = raw + static_cast<size_t>(sy1 << 1) * rawStride;
            const uint8_t *r11 = r10 + rawStride;
            const bool sampleAwb = ((y & 7u) == 0u);

            if (!flipX) {
                for (uint32_t x = 0u, gOff = 0u; x < dstW; x += 2u, gOff += 5u) {
                    uint8_t ra0, ga0, ba0, rb0, gb0, bb0;
                    uint8_t ra1, ga1, ba1, rb1, gb1, bb1;
                    AwbAccum *awbPtr = (sampleAwb && ((x & 7u) == 0u)) ? &acc : nullptr;
                    sampleBggrPairFromGroup(r00 + gOff, r01 + gOff, blackLevel, gR, gB, lut,
                                            &ra0, &ga0, &ba0, &rb0, &gb0, &bb0, awbPtr);
                    sampleBggrPairFromGroup(r10 + gOff, r11 + gOff, blackLevel, gR, gB, lut,
                                            &ra1, &ga1, &ba1, &rb1, &gb1, &bb1, nullptr);

                    yRow0[x]     = rgbToY(yuv, ra0, ga0, ba0);
                    yRow0[x + 1] = rgbToY(yuv, rb0, gb0, bb0);
                    yRow1[x]     = rgbToY(yuv, ra1, ga1, ba1);
                    yRow1[x + 1] = rgbToY(yuv, rb1, gb1, bb1);
                    rgbToCbCr(yuv, (static_cast<uint32_t>(ra0) + rb0 + ra1 + rb1 + 2u) >> 2,
                                 (static_cast<uint32_t>(ga0) + gb0 + ga1 + gb1 + 2u) >> 2,
                                 (static_cast<uint32_t>(ba0) + bb0 + ba1 + bb1 + 2u) >> 2,
                                 &uvRow[x], &uvRow[x + 1]);
                }
            } else {
                for (uint32_t x = 0u, gOff = maxGrpOff; x < dstW; x += 2u, gOff -= 5u) {
                    uint8_t ra0, ga0, ba0, rb0, gb0, bb0;
                    uint8_t ra1, ga1, ba1, rb1, gb1, bb1;
                    AwbAccum *awbPtr = (sampleAwb && ((x & 7u) == 0u)) ? &acc : nullptr;
                    sampleBggrPairFromGroup(r00 + gOff, r01 + gOff, blackLevel, gR, gB, lut,
                                            &ra0, &ga0, &ba0, &rb0, &gb0, &bb0, awbPtr);
                    sampleBggrPairFromGroup(r10 + gOff, r11 + gOff, blackLevel, gR, gB, lut,
                                            &ra1, &ga1, &ba1, &rb1, &gb1, &bb1, nullptr);

                    yRow0[x]     = rgbToY(yuv, rb0, gb0, bb0);
                    yRow0[x + 1] = rgbToY(yuv, ra0, ga0, ba0);
                    yRow1[x]     = rgbToY(yuv, rb1, gb1, bb1);
                    yRow1[x + 1] = rgbToY(yuv, ra1, ga1, ba1);
                    rgbToCbCr(yuv, (static_cast<uint32_t>(ra0) + rb0 + ra1 + rb1 + 2u) >> 2,
                                 (static_cast<uint32_t>(ga0) + gb0 + ga1 + gb1 + 2u) >> 2,
                                 (static_cast<uint32_t>(ba0) + bb0 + ba1 + bb1 + 2u) >> 2,
                                 &uvRow[x], &uvRow[x + 1]);
                }
            }
        }
    } else {
        // Scaled (e.g. 1280x720, 640x480) and/or 90/270 rotated path.
        // - Landscape (0/180): aspect-fill center crop so 16:9 1280x720 fills the frame cleanly with zero black bars.
        // - Portrait (90/270): aspect-preserving pillarbox fit inside dstW x dstH so nothing is cropped.
        const uint32_t effW = (rot == 90u || rot == 270u) ? srcH : srcW;
        const uint32_t effH = (rot == 90u || rot == 270u) ? srcW : srcH;

        uint32_t cropX0 = 0u, cropY0 = 0u, cropW = effW, cropH = effH;
        uint32_t fitW = dstW, fitH = dstH, offX = 0u, offY = 0u;
        if (rot == 0u || rot == 180u) {
            // Aspect-fill center crop in landscape
            if (static_cast<uint64_t>(effW) * dstH > static_cast<uint64_t>(effH) * dstW) {
                cropW = static_cast<uint32_t>((static_cast<uint64_t>(effH) * dstW) / dstH);
                if (cropW < 2u) cropW = 2u;
                cropX0 = (effW - cropW) >> 1;
            } else if (static_cast<uint64_t>(effW) * dstH < static_cast<uint64_t>(effH) * dstW) {
                cropH = static_cast<uint32_t>((static_cast<uint64_t>(effW) * dstH) / dstW);
                if (cropH < 2u) cropH = 2u;
                cropY0 = (effH - cropH) >> 1;
            }
        } else {
            // Aspect-preserving pillarbox in portrait
            if (static_cast<uint64_t>(effW) * dstH > static_cast<uint64_t>(effH) * dstW) {
                fitH = static_cast<uint32_t>((static_cast<uint64_t>(dstW) * effH) / effW) & ~1u;
            } else {
                fitW = static_cast<uint32_t>((static_cast<uint64_t>(dstH) * effW) / effH) & ~1u;
            }
            if (fitW < 2u) fitW = 2u;
            if (fitH < 2u) fitH = 2u;
            offX = ((dstW - fitW) >> 1) & ~1u;
            offY = ((dstH - fitH) >> 1) & ~1u;
        }

        // Fill black bars only when pillarboxed/letterboxed
        if (fitW < dstW || fitH < dstH) {
            for (uint32_t y = yBegin; y < yEnd; ++y) {
                std::memset(dstY + static_cast<size_t>(y) * dstYStride, 16, dstW);
            }
            for (uint32_t y = (yBegin >> 1); y < (yEnd >> 1); ++y) {
                std::memset(dstUV + static_cast<size_t>(y) * dstUVStride, 128, dstW);
            }
        }

        // Map RAW10 samples to the same gamma-corrected channels for this slice.
        uint8_t table[3][1024];
        const uint32_t levels[3] = {gR, 1094u, gB};
        for (uint32_t channel = 0; channel < 3; ++channel)
            for (uint32_t val = 0; val < 1024; ++val) {
                const uint32_t corrected = val > blackLevel ? val - blackLevel : 0u;
                table[channel][val] = lut[clampU32((corrected * levels[channel]) >> 10, 0, 1023)];
            }

        // Every output row shares the column map. A row pair only needs its two source rows.
        uint16_t mapEx[2048];
        const uint32_t lutW = (fitW <= 2048u) ? fitW : 2048u;
        const uint32_t lutH = (fitH <= 2048u) ? fitH : 2048u;
        for (uint32_t i = 0u; i < lutW; ++i) {
            const uint32_t srcI = mirrorX ? (fitW - 1u - i) : i;
            uint32_t v = cropX0 + (srcI * cropW) / fitW;
            if (v >= effW) v = effW - 1u;
            mapEx[i] = static_cast<uint16_t>(v);
        }
        const auto mapRow = [cropY0, cropH, fitH, effH](uint32_t y) {
            const uint32_t v = cropY0 + (y * cropH) / fitH;
            return static_cast<uint16_t>(v < effH ? v : effH - 1u);
        };

        const uint32_t dyStart = (yBegin > offY) ? yBegin : offY;
        const uint32_t dyStop  = (yEnd < offY + fitH) ? yEnd : (offY + fitH);
        for (uint32_t dy = dyStart; dy < dyStop; dy += 2u) {
            const uint32_t fy = dy - offY;
            if (fy + 1u >= lutH) break;
            const uint32_t ey0 = mapRow(fy);
            const uint32_t ey1 = mapRow(fy + 1u);
            uint8_t *yRow0 = dstY  + static_cast<size_t>(dy) * dstYStride;
            uint8_t *yRow1 = yRow0 + dstYStride;
            uint8_t *uvRow = dstUV + static_cast<size_t>(dy >> 1) * dstUVStride;
            const bool sampleAwb = ((fy & 7u) == 0u);

            for (uint32_t fx = 0u; fx + 1u < lutW; fx += 2u) {
                const uint32_t dx = offX + fx;
                const uint32_t ex0 = mapEx[fx];
                const uint32_t ex1 = mapEx[fx + 1u];
                uint32_t sx[4], sy[4];
                if (rot == 90u) {
                    sx[0] = ey0; sy[0] = srcH - 1u - ex0;
                    sx[1] = ey0; sy[1] = srcH - 1u - ex1;
                    sx[2] = ey1; sy[2] = srcH - 1u - ex0;
                    sx[3] = ey1; sy[3] = srcH - 1u - ex1;
                } else if (rot == 270u) {
                    sx[0] = srcW - 1u - ey0; sy[0] = ex0;
                    sx[1] = srcW - 1u - ey0; sy[1] = ex1;
                    sx[2] = srcW - 1u - ey1; sy[2] = ex0;
                    sx[3] = srcW - 1u - ey1; sy[3] = ex1;
                } else if (rot == 180u) {
                    sx[0] = srcW - 1u - ex0; sy[0] = srcH - 1u - ey0;
                    sx[1] = srcW - 1u - ex1; sy[1] = srcH - 1u - ey0;
                    sx[2] = srcW - 1u - ex0; sy[2] = srcH - 1u - ey1;
                    sx[3] = srcW - 1u - ex1; sy[3] = srcH - 1u - ey1;
                } else {
                    sx[0] = ex0; sy[0] = ey0;
                    sx[1] = ex1; sy[1] = ey0;
                    sx[2] = ex0; sy[2] = ey1;
                    sx[3] = ex1; sy[3] = ey1;
                }
                uint8_t rr[4], gg[4], bb[4];
                AwbAccum *awbPtr = (sampleAwb && ((fx & 7u) == 0u)) ? &acc : nullptr;
                sampleBggr2x2(raw, rawStride, sx[0], sy[0], blackLevel, table, &rr[0], &gg[0], &bb[0], awbPtr);
                sampleBggr2x2(raw, rawStride, sx[1], sy[1], blackLevel, table, &rr[1], &gg[1], &bb[1], nullptr);
                sampleBggr2x2(raw, rawStride, sx[2], sy[2], blackLevel, table, &rr[2], &gg[2], &bb[2], nullptr);
                sampleBggr2x2(raw, rawStride, sx[3], sy[3], blackLevel, table, &rr[3], &gg[3], &bb[3], nullptr);

                yRow0[dx]     = rgbToY(yuv, rr[0], gg[0], bb[0]);
                yRow0[dx + 1] = rgbToY(yuv, rr[1], gg[1], bb[1]);
                yRow1[dx]     = rgbToY(yuv, rr[2], gg[2], bb[2]);
                yRow1[dx + 1] = rgbToY(yuv, rr[3], gg[3], bb[3]);
                rgbToCbCr(yuv, (static_cast<uint32_t>(rr[0]) + rr[1] + rr[2] + rr[3] + 2u) >> 2,
                             (static_cast<uint32_t>(gg[0]) + gg[1] + gg[2] + gg[3] + 2u) >> 2,
                             (static_cast<uint32_t>(bb[0]) + bb[1] + bb[2] + bb[3] + 2u) >> 2,
                             &uvRow[dx], &uvRow[dx + 1]);
            }
        }
    }

    if (outAwb) *outAwb = acc;
    return true;
}

// Full-frame single-threaded wrapper (used by host tests and fallback paths).
static inline bool debayerRaw10ToNv12(const uint8_t *raw,
                                      uint32_t rawW, uint32_t rawH, uint32_t rawStride,
                                      uint32_t blackLevel,
                                      uint32_t rotCwDeg,
                                      uint8_t *dstY, uint32_t dstYStride,
                                      uint8_t *dstUV, uint32_t dstUVStride,
                                      uint32_t dstW, uint32_t dstH,
                                      IspState *st,
                                      bool mirrorX = false) {
    if (!st) return false;
    if (!st->inited) initIspState(st);
    AwbAccum acc = {};
    const bool ok = debayerRaw10ToNv12Slice(raw, rawW, rawH, rawStride, blackLevel, rotCwDeg,
                                            dstY, dstYStride, dstUV, dstUVStride, dstW, dstH,
                                            0u, dstH, st, &acc, mirrorX);
    if (ok) updateIspAwb(st, acc);
    return ok;
}

} // namespace opd2515_isp

#endif // OPD2515_RAW10_ISP_H
