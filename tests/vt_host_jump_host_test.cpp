// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: a jump after a drain gets a new decoder session (qcom_iris/kernel/VtHost.cpp, the driver's own source, over tests/host_shims/vt_host).
#include <chrono>
#include "VtModel.h"

namespace {
// A film that stands still for a moment is drained. Played on from there it stays in its device session; after a jump (the tablet, 2026-12-26:
// no more pictures) it gets a new one.
void jumpsAfterAPause() {
    gDisplayOrder = gKeepsBack = true;
    Guest g;
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (const unsigned openings : {1u, 2u, 2u, 3u, 4u}) {
        const int64_t from = n;
        const bool jump = !n || gOpenings != openings;
        for (int64_t k = 0; k < 16; ++k, ++n) g.give(1, n, n, !k && jump);
        assert(g.handed(from, n - 2, 0));
        ahead(250);
        assert(g.handed(from, n, 0) && gOpenings == openings);
    }
    gDisplayOrder = gKeepsBack = false;
}

// A jump while the drain is under way waits for its end: nothing is cut short.
void jumpsBeforeTheDrainIsOver() {
    gDisplayOrder = gKeepsBack = gStopWaits = true;
    Guest g;
    gOpenings = gStops = gCutShort = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 16; ++n) g.give(1, n, n, !n);
    assert(g.handed(0, 14, 0));
    ahead(250);
    for (unsigned ms = 0; ms < 2000 && !stops(); ++ms) usleep(1000);
    std::thread end([] { usleep(30000); endStops(); });
    for (; n < 32; ++n) g.give(1, n, n, n == 16);
    end.join();
    assert(g.handed(0, 30, 0) && gOpenings == 2 && !gCutShort);
    gDisplayOrder = gKeepsBack = gStopWaits = false;
}

// The same in decode order, where the drain is a dfin's, and the jump is quicker than its answer: it is answered all the same.
void jumpsBeforeTheFinishIsAnswered() {
    gKeepsBack = gStopWaits = true;
    gBackTakes = 5000;
    Guest g;
    gOpenings = gStops = gCutShort = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 16; ++n) g.give(1, n, n, !n);
    const uint64_t r = g.send(1, cc("dfin"), {});
    for (unsigned ms = 0; ms < 2000 && !stops(); ++ms) usleep(1000);
    std::thread end([] { usleep(30000); endStops(); });
    g.give(1, n, n, true);
    end.join();
    assert(g.soon(r, 0) && g.handed(0, 16, 0) && gOpenings == 2 && !gCutShort);
    gKeepsBack = gStopWaits = false;
    gBackTakes = 0;
}

// A jump while the worker waits for the guest to answer for a picture of the drain (here a synchronous frame's Demt; a Dbuf is the same). The
// answer comes on the thread that brings the jump, so waiting for the drain there would only stop every session of the program for half a second.
void jumpsWhileTheWorkerWaitsForTheGuest() {
    gKeepsBack = true;
    Guest g;
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 14; ++n) g.give(1, n, n, !n);
    assert(g.handed(0, 12, 0));   // it registers only so many frames whose dfrm is not answered yet
    for (; n < 16; ++n) g.give(1, n, n, false, false);
    assert(g.handed(0, 14, 0));
    g.busy = true;
    const uint64_t r = g.send(1, cc("dfin"), {});
    assert(g.waiting(1));
    const auto from = std::chrono::steady_clock::now();
    g.give(1, n, n, true);
    assert(std::chrono::steady_clock::now() - from < std::chrono::milliseconds(400) && gOpenings == 2);
    g.work();
    assert(g.soon(r, 0) && g.handed(0, 16, 0));
    gKeepsBack = false;
}

// The drain never ends: the jump gets a new device session after half a second, with what the old one kept handed over as dropped.
void jumpsWhenTheDrainHangs() {
    gDisplayOrder = gKeepsBack = gStopHangs = true;
    Guest g;
    gOpenings = gStops = gCutShort = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 16; ++n) g.give(1, n, n, !n);
    assert(g.handed(0, 14, 0));
    ahead(250);
    for (unsigned ms = 0; ms < 2000 && !stops(); ++ms) usleep(1000);
    assert(stops() == 1);
    for (; n < 32; ++n) g.give(1, n, n, n == 16);
    assert(g.handed(0, 30, 0) && gOpenings == 2 && gCutShort == 1 && lastFed() == 31);
    gDisplayOrder = gKeepsBack = gStopHangs = false;
}

// A jump in a session whose start message could not be kept, for want of memory: it cannot begin anew, and goes on in the old one.
void jumpsWithoutAStartMessage() {
    gDisplayOrder = gKeepsBack = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    g.end(1);
    gOpenings = gStops = 0;
    opdHostShortTimes = 1;
    opdHostShortOf = g.startBytes;
    assert(!g.start(1, 1920, 1080) && !opdHostShortTimes);
    int64_t n = 0;
    for (; n < 16; ++n) g.give(1, n, n, !n);
    assert(g.handed(0, 14, 0));
    ahead(250);
    assert(g.handed(0, 16, 0) && stops() == 1);
    g.give(1, n, n, true);
    for (unsigned ms = 0; ms < 2000 && lastFed() != n; ++ms) usleep(1000);
    assert(lastFed() == n && gOpenings == 1);
    opdHostShortOf = 0;
    gDisplayOrder = gKeepsBack = false;
}
}

int main() {
    jumpsAfterAPause();
    jumpsBeforeTheDrainIsOver();
    jumpsBeforeTheFinishIsAnswered();
    jumpsWhileTheWorkerWaitsForTheGuest();
    jumpsWhenTheDrainHangs();
    jumpsWithoutAStartMessage();
    printf("PASS: vt_host_jump_host_test (a jump after a drain, during one that ends, one with a finish, one that waits for the guest and one that never ends, and without a start message)\n");
}
