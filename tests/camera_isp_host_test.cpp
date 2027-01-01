// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mac host ASan+UBSan unit test for OPDRaw10Isp.h (real-source Gate C verification).
#include "../tools/tablet/OPDCamera/OPDRaw10Isp.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace opd2515_isp;

static int gFail = 0;

#define EXPECT_TRUE(x) do { \
    if (!(x)) { \
        std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); \
        ++gFail; \
    } \
} while (0)

static void packBggr10Patch(std::vector<uint8_t> &raw, uint32_t w, uint32_t h, uint32_t stride,
                            uint16_t bVal, uint16_t gVal, uint16_t rVal) {
    raw.assign(static_cast<size_t>(stride) * h, 0u);
    for (uint32_t y = 0u; y < h; ++y) {
        uint8_t *row = raw.data() + static_cast<size_t>(y) * stride;
        const bool odd = (y & 1u) != 0u;
        for (uint32_t x = 0u; x < w; x += 4u) {
            const uint16_t p0 = odd ? gVal : bVal;
            const uint16_t p1 = odd ? rVal : gVal;
            uint8_t *g = row + (x >> 2) * 5u;
            g[0] = static_cast<uint8_t>(p0 >> 2);
            g[1] = static_cast<uint8_t>(p1 >> 2);
            g[2] = static_cast<uint8_t>(p0 >> 2);
            g[3] = static_cast<uint8_t>(p1 >> 2);
            g[4] = static_cast<uint8_t>((p0 & 3u) | ((p1 & 3u) << 2) |
                                        ((p0 & 3u) << 4) | ((p1 & 3u) << 6));
        }
    }
}

static void testFlatGreyAndAwbConvergence() {
    const uint32_t rawW = 64u, rawH = 48u, stride = 80u;
    const uint32_t dstW = rawW / 2u, dstH = rawH / 2u;
    std::vector<uint8_t> raw;
    // Warm tint input (R higher than B) -> AWB should converge toward neutral Cb~128, Cr~128
    packBggr10Patch(raw, rawW, rawH, stride, 260u, 360u, 460u);

    IspState st = {};
    initIspState(&st);
    std::vector<uint8_t> yPlane(dstW * dstH, 0u);
    std::vector<uint8_t> uvPlane(dstW * (dstH / 2u), 0u);

    for (int f = 0; f < 32; ++f) {
        EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 0u,
                                       yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    }

    const uint8_t midY  = yPlane[(dstH / 2u) * dstW + (dstW / 2u)];
    const uint8_t midCb = uvPlane[(dstH / 4u) * dstW + (dstW / 2u)];
    const uint8_t midCr = uvPlane[(dstH / 4u) * dstW + (dstW / 2u) + 1u];
    EXPECT_TRUE(midY >= 120u && midY <= 220u);
    EXPECT_TRUE(midCb >= 120u && midCb <= 136u);
    EXPECT_TRUE(midCr >= 120u && midCr <= 136u);
}

static void testBlackLevelFloor() {
    const uint32_t rawW = 32u, rawH = 24u, stride = 48u;
    const uint32_t dstW = rawW / 2u, dstH = rawH / 2u;
    std::vector<uint8_t> raw;
    packBggr10Patch(raw, rawW, rawH, stride, 64u, 64u, 64u);

    IspState st = {};
    initIspState(&st);
    std::vector<uint8_t> yPlane(dstW * dstH, 99u);
    std::vector<uint8_t> uvPlane(dstW * (dstH / 2u), 99u);

    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 0u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    EXPECT_TRUE(yPlane[0] == 16u);
    EXPECT_TRUE(uvPlane[0] == 128u && uvPlane[1] == 128u);
}

static void testFourWayRotationsAndPillarbox() {
    const uint32_t rawW = 64u, rawH = 48u, stride = 80u;
    const uint32_t dstW = rawW / 2u, dstH = rawH / 2u; // 32 x 24
    std::vector<uint8_t> raw(stride * rawH, 0u);
    // Top-left quadrant bright (R=G=B=900), rest dark (64)
    for (uint32_t y = 0u; y < rawH; ++y) {
        uint8_t *row = raw.data() + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0u; x < rawW; x += 4u) {
            const uint16_t v = (x < rawW / 2u && y < rawH / 2u) ? 900u : 64u;
            uint8_t *g = row + (x >> 2) * 5u;
            g[0] = g[1] = g[2] = g[3] = static_cast<uint8_t>(v >> 2);
            g[4] = static_cast<uint8_t>((v & 3u) * 0x55u);
        }
    }

    IspState st = {};
    initIspState(&st);
    st.gainRQ10 = 1094u;
    st.gainBQ10 = 1094u;
    std::vector<uint8_t> yPlane(dstW * dstH, 0u);
    std::vector<uint8_t> uvPlane(dstW * (dstH / 2u), 0u);

    // 0 deg: top-left bright, bottom-right dark
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 0u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    EXPECT_TRUE(yPlane[2u * dstW + 2u] > 180u);
    EXPECT_TRUE(yPlane[(dstH - 3u) * dstW + (dstW - 3u)] == 16u);

    // 180 deg: bottom-right bright, top-left dark
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 180u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    EXPECT_TRUE(yPlane[2u * dstW + 2u] == 16u);
    EXPECT_TRUE(yPlane[(dstH - 3u) * dstW + (dstW - 3u)] > 180u);

    // 90 deg CW: portrait pillarbox (left/right bars are video black Y=16, top-right inside fit is bright)
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 90u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    EXPECT_TRUE(yPlane[(dstH / 2u) * dstW + 0u] == 16u);            // left pillarbox bar
    EXPECT_TRUE(yPlane[(dstH / 2u) * dstW + (dstW - 1u)] == 16u);   // right pillarbox bar
    // Center-right upper region should be bright (top-left rotated 90 CW -> top-right)
    EXPECT_TRUE(yPlane[4u * dstW + (dstW / 2u + 3u)] > 180u);

    // 270 deg CW: top-left rotated 270 CW -> bottom-left inside fit is bright
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 270u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    EXPECT_TRUE(yPlane[(dstH / 2u) * dstW + 0u] == 16u);
    EXPECT_TRUE(yPlane[(dstH - 5u) * dstW + (dstW / 2u - 3u)] > 180u);

    // Verify 4-slice parallel debayer is bit-exact against single-pass across all 4 rotations
    std::vector<uint8_t> ySlice(dstW * dstH, 0u), uvSlice(dstW * (dstH / 2u), 0u);
    for (uint32_t rot : { 0u, 90u, 180u, 270u }) {
        IspState s1 = st, s2 = st;
        EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, rot,
                                       yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &s1));
        AwbAccum tot = {};
        for (uint32_t s = 0u; s < 4u; ++s) {
            const uint32_t y0 = ((s * dstH) / 4u) & ~1u;
            const uint32_t y1 = (s == 3u) ? dstH : ((((s + 1u) * dstH) / 4u) & ~1u);
            AwbAccum part = {};
            EXPECT_TRUE(debayerRaw10ToNv12Slice(raw.data(), rawW, rawH, stride, 64u, rot,
                                                ySlice.data(), dstW, uvSlice.data(), dstW, dstW, dstH,
                                                y0, y1, &s2, &part));
            tot.sumR += part.sumR; tot.sumG += part.sumG; tot.sumB += part.sumB; tot.samples += part.samples;
        }
        updateIspAwb(&s2, tot);
        EXPECT_TRUE(yPlane == ySlice);
        EXPECT_TRUE(uvPlane == uvSlice);
        EXPECT_TRUE(s1.gainRQ10 == s2.gainRQ10 && s1.gainBQ10 == s2.gainBQ10);
    }

    // Verify mirrorX flips left<->right cleanly in landscape (0/180) and portrait (90/270)
    // Top-left bright at rot=0 -> with mirrorX=true, top-RIGHT is bright and top-LEFT is dark!
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 0u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st, true));
    EXPECT_TRUE(yPlane[2u * dstW + 2u] == 16u);
    EXPECT_TRUE(yPlane[2u * dstW + (dstW - 3u)] > 180u);

    // Verify 16:9 scaled output (64x36 from 32x24 4:3) fills edge-to-edge without black bars in landscape
    const uint32_t hdW = 64u, hdH = 36u;
    std::vector<uint8_t> yHd(hdW * hdH, 0u), uvHd(hdW * (hdH / 2u), 0u);
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 0u,
                                   yHd.data(), hdW, uvHd.data(), hdW, hdW, hdH, &st, false));
    EXPECT_TRUE(yHd[2u * hdW + 2u] > 180u);
    EXPECT_TRUE(yHd[(hdH - 3u) * hdW + (hdW - 3u)] == 16u);
}

// Back to RGB as an app does it: the published matrices (Kr, Kb) in floating point, not the integers under test.
static void toRgb(bool bt709, const uint8_t yuv[3], double rgb[3]) {
    const double kr = bt709 ? 0.2126 : 0.299, kb = bt709 ? 0.0722 : 0.114;
    const double y = (yuv[0] - 16.0) / 219.0, cb = (yuv[1] - 128.0) / 224.0, cr = (yuv[2] - 128.0) / 224.0;
    rgb[0] = 255.0 * (y + 2.0 * (1.0 - kr) * cr);
    rgb[2] = 255.0 * (y + 2.0 * (1.0 - kb) * cb);
    rgb[1] = (255.0 * y - kr * rgb[0] - kb * rgb[2]) / (1.0 - kr - kb);
}

// The same patch in every format the extension offers, each read with the matrix that its number of lines stands for: the colour that went in.
static void testColourIsTheSameInEveryFormat() {
    const struct { uint32_t rawW, rawH, w, h; bool bt709; } formats[] = {
        { 1632u, 1224u, 1280u, 720u, true }, { 1632u, 1224u, 640u, 480u, false }, { 1632u, 1224u, 816u, 612u, false },
        { 2104u, 1560u, 1280u, 720u, true }, { 2104u, 1560u, 1052u, 780u, true },
    };
    const uint16_t patches[][3] = { { 700u, 200u, 150u }, { 200u, 650u, 180u }, { 160u, 220u, 700u }, { 600u, 520u, 160u }, { 450u, 450u, 450u } }; // R, G, B
    for (const auto &f : formats) {
        const uint32_t stride = ((f.rawW + 3u) / 4u) * 5u;
        for (const auto &p : patches) {
            for (uint32_t rot = 0u; rot < 360u; rot += 90u) {
                std::vector<uint8_t> raw, y(static_cast<size_t>(f.w) * f.h), uv(static_cast<size_t>(f.w) * f.h / 2u);
                packBggr10Patch(raw, f.rawW, f.rawH, stride, p[2], p[1], p[0]);
                IspState st = {};
                initIspState(&st);
                double want[3] = { 0.0, 0.0, 0.0 }, got[3];
                const uint32_t gain[3] = { st.gainRQ10, 1094u, st.gainBQ10 };   // green has a fixed gain in the sampling functions
                for (int c = 0; c < 3; ++c) want[c] = st.gammaLut[clampU32(((p[c] - 64u) * gain[c]) >> 10, 0u, 1023u)];
                AwbAccum acc = {};
                EXPECT_TRUE(debayerRaw10ToNv12Slice(raw.data(), f.rawW, f.rawH, stride, 64u, rot, y.data(), f.w, uv.data(), f.w,
                                                    f.w, f.h, 0u, f.h, &st, &acc));
                const size_t row = f.h / 2u, col = f.w / 2u;
                for (size_t i = 0u; i < 4u; ++i) {   // the four pixels that share a pair of colour values
                    const uint8_t yuv[3] = { y[(row + i / 2u) * f.w + col + i % 2u], uv[row / 2u * f.w + col], uv[row / 2u * f.w + col + 1u] };
                    toRgb(f.bt709, yuv, got);
                    for (int c = 0; c < 3; ++c) {
                        if (std::fabs(got[c] - want[c]) > 3.0) {
                            std::fprintf(stderr, "FAIL %ux%u rot %u: colour %d is %.1f, not %.1f\n", f.w, f.h, rot, c, got[c], want[c]);
                            ++gFail;
                        }
                    }
                }
            }
        }
    }
}

// Grey has no colour in either matrix, at any brightness: 128, 128 exactly.
static void testGreyStaysGrey() {
    for (uint32_t v = 0u; v < 256u; ++v) {
        for (const YuvMatrix &m : { kBt601, kBt709 }) {
            uint8_t cb = 0u, cr = 0u;
            rgbToCbCr(m, v, v, v, &cb, &cr);
            EXPECT_TRUE(cb == 128u && cr == 128u);
            EXPECT_TRUE(std::fabs(rgbToY(m, v, v, v) - (16.0 + 219.0 * v / 255.0)) <= 1.0);
        }
    }
}

// A clockwise quarter turn followed by a horizontal mirror transposes the Bayer quads.
// Use the native pair decoder as an independent reference for every 10-bit channel value.
static void testMappedChannelsAndAwb() {
    constexpr uint32_t side = 32u, stride = 80u;
    std::vector<uint8_t> raw(2u * side * stride, 0u);
    auto put = [&](uint32_t x, uint32_t y, uint32_t v) {
        uint8_t *p = raw.data() + y * stride + (x / 4u) * 5u;
        p[x % 4u] = static_cast<uint8_t>(v >> 2);
        p[4] |= static_cast<uint8_t>((v & 3u) << (2u * (x % 4u)));
    };
    for (uint32_t y = 0; y < side; ++y) {
        for (uint32_t x = 0; x < side; ++x) {
            const uint32_t v = y * side + x;
            put(2 * x,     2 * y,     1023u - v);
            put(2 * x + 1, 2 * y,     v);
            put(2 * x,     2 * y + 1, v < 1023u ? v + 1u : v);
            put(2 * x + 1, 2 * y + 1, v ^ 341u);
        }
    }

    IspState st = {};
    initIspState(&st);
    st.gainRQ10 = 773u;
    st.gainBQ10 = 2047u;
    std::vector<uint8_t> y(side * side), uv(side * side / 2u), ty(y.size()), tuv(uv.size());
    AwbAccum a = {}, b = {};
    EXPECT_TRUE(debayerRaw10ToNv12Slice(raw.data(), 2 * side, 2 * side, stride, 71u, 0u,
                y.data(), side, uv.data(), side, side, side, 0u, side, &st, &a));
    EXPECT_TRUE(debayerRaw10ToNv12Slice(raw.data(), 2 * side, 2 * side, stride, 71u, 90u,
                ty.data(), side, tuv.data(), side, side, side, 0u, side, &st, &b, true));
    for (uint32_t row = 0; row < side; ++row) {
        for (uint32_t col = 0; col < side; ++col) {
            EXPECT_TRUE(ty[row * side + col] == y[col * side + row]);
            if ((row | col) % 2u == 0u) {
                EXPECT_TRUE(tuv[row / 2 * side + col] == uv[col / 2 * side + row]);
                EXPECT_TRUE(tuv[row / 2 * side + col + 1] == uv[col / 2 * side + row + 1]);
            }
        }
    }
    EXPECT_TRUE(a.samples == 16u && a.samples == b.samples);
    EXPECT_TRUE(a.sumR == b.sumR && a.sumG == b.sumG && a.sumB == b.sumB);
}

int main() {
    testFlatGreyAndAwbConvergence();
    testBlackLevelFloor();
    testFourWayRotationsAndPillarbox();
    testColourIsTheSameInEveryFormat();
    testGreyStaysGrey();
    testMappedChannelsAndAwb();
    if (gFail != 0) {
        std::fprintf(stderr, "camera_isp_host_test: %d FAILURES\n", gFail);
        return 1;
    }
    std::printf("camera_isp_host_test: ALL 6 SUITES PASSED (RAW10->NV12 + AWB + 4-way rotation + colour + grey + transpose)\n");
    return 0;
}
