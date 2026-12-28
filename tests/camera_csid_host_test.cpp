// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515CameraCsid.h: an event that comes while the driver reads and clears is reported, once.
//
// How the simulated receiver behaves is taken from OPPO's cam_irq_controller.c, not from the code under test: a clear register
// keeps its value, and one command makes all of them count.
#include "../board/opd2515/package/Opd2515CameraCsid.h"

#include <cstdio>

using namespace opd2515_cam_csid;

namespace {
int gFail = 0;

static_assert(kCsidTopMask == 0x184u && kCsidBufMask == 0x1a4u && kCsidRxMask == 0x1b4u && kCsidRdiMask == 0x228u, "cam_ife_csid_common_reg_v1.h");

constexpr int kGroups = 4;
constexpr uint32_t kStatus[kGroups] = { 0x180u, 0x1a0u, 0x1b0u, 0x224u };    // top, buffers, receiver, RDI 0; mask + 4, clear + 8
constexpr uint32_t kEvent[kGroups]  = { 0x4u, 1u << 16, 1u << 27, 1u << 12 }; // the one looked for; 1 << 16: a frame is finished
constexpr uint32_t kOther[kGroups]  = { 0x1u, 1u << 17, 0xffu, 0xc00u };      // what the other groups have all the time, as with the lines of a picture

struct Receiver {
    uint32_t status[kGroups] = {}, clear[kGroups] = {};
    uint32_t step = 0u, eventAt = 1000u;
    int      eventIn = 0;
    bool     othersBusy = false;

    // Something may happen before every access.
    void before() {
        if (step++ == eventAt) status[eventIn] |= kEvent[eventIn];
        if (othersBusy) for (int g = 0; g < kGroups; ++g) if (g != eventIn) status[g] |= kOther[g];
    }
    uint32_t rd(uint32_t off) {
        before();
        for (int g = 0; g < kGroups; ++g) if (off == kStatus[g]) return status[g];
        ++gFail;
        return 0u;
    }
    void wr(uint32_t off, uint32_t v) {
        before();
        if (off == 0x110u) {
            if (v != 1u) ++gFail;   // the other bits set events instead of clearing them
            for (int g = 0; g < kGroups; ++g) status[g] &= ~clear[g];
            return;
        }
        for (int g = 0; g < kGroups; ++g) if (off == kStatus[g] + 8u) { clear[g] = v; return; }
        ++gFail;
    }
};

uint32_t of(const Events &e, int g) { return g == 0 ? e.top : g == 1 ? e.buf : g == 2 ? e.rx : e.rdi; }

void expect(bool ok, const char *what, int g, uint32_t at) {
    if (!ok) { ++gFail; std::fprintf(stderr, "FAIL: %s (group %d, before access %u)\n", what, g, at); }
}

// An event has been reported and cleared, as the start of the stream does it too: its bit stays in the clear register. The same event comes
// again before any access of the polls that follow, in each of the four groups.
void everyEventIsReportedOnce(bool othersBusy) {
    for (int g = 0; g < kGroups; ++g) {
        for (uint32_t at = 0u; at < 40u; ++at) {
            Receiver r;
            r.othersBusy = othersBusy;
            r.eventIn = g;
            r.status[g] = kEvent[g];
            expect((of(acknowledge(r), g) & kEvent[g]) != 0u, "the first event is reported", g, at);
            r.step = 0u;
            r.eventAt = at;
            uint32_t seen = 0u;
            for (uint32_t k = 0u; k < 12u; ++k) seen += (of(acknowledge(r), g) & kEvent[g]) != 0u ? 1u : 0u;
            expect(seen == 1u, "the second event is reported once", g, at);
        }
    }
}

void quietReceiverIsLeftAlone() {
    Receiver r;
    const Events e = acknowledge(r);
    expect((e.top | e.buf | e.rdi | e.rx) == 0u && r.step == 4u, "nothing to clear: four reads, no write", 0, 0u);
    r.status[0] = 0x4u;
    r.status[3] = 0x1000u;
    const Events f = acknowledge(r);
    expect(f.top == 0x4u && f.buf == 0u && f.rdi == 0x1000u && f.rx == 0u, "each group in its own place", 0, 0u);
    expect((r.status[0] | r.status[3]) == 0u, "what was read is cleared", 0, 0u);
}
}  // namespace

int main() {
    everyEventIsReportedOnce(true);
    everyEventIsReportedOnce(false);
    quietReceiverIsLeftAlone();
    if (gFail != 0) { std::fprintf(stderr, "camera_csid_host_test: %d failed\n", gFail); return 1; }
    std::puts("camera_csid_host_test: ok");
    return 0;
}
