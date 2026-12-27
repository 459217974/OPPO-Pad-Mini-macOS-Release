// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: a decoder session closed with pictures inside gives every one of them back before the close is answered (qcom_iris/kernel/VtHost.cpp, the driver's own source, over tests/host_shims/vt_host).
#include "VtModel.h"

namespace {
// A program that closes its session with pictures still in the device (the tablet, 2026-12-25: VTDecompressionSessionInvalidate never came
// back): they are handed over as dropped, once each.
void closesWithPicturesInside() {
    for (const bool coming : {false, true}) {
        gHolds = !coming;
        Guest g;
        assert(!g.start(1, 7680, 4320));
        for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
        assert(g.answered(g.send(1, cc("dinv"), {}), 0));
        assert(g.handed(0, 12, 0) && closed(0));
        g.send(1, cc("-dec"), {});
        assert(g.handed(0, 12, 0));
    }
    gHolds = false;
}

// The same, and the program's thread for the decoder's messages comes to them late: after the answer to the close it takes no picture any
// more, and VTDecompressionSessionInvalidate waited for the rest for ever (the tablet, 2026-12-26). So that answer is the last thing.
void closesBeforeThePicturesAreTaken() {
    gHolds = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
    g.busy = true;
    const uint64_t r = g.send(1, cc("dinv"), {});
    assert(!g.answered(r, 0));
    g.work();
    assert(g.handed(0, 12, 0) && g.answered(r, 0));
    g.send(1, cc("-dec"), {});
    gHolds = false;
    assert(!g.start(2, 1920, 1080) && g.answered(g.send(2, cc("dinv"), {}), 0));   // nothing inside: at once
}

// The same with one synchronous frame, whose Demt the worker waits for when the close comes and cuts that short.
void closesDuringASynchronousFrame() {
    Guest g;
    assert(!g.start(1, 1920, 1080));
    g.busy = true;
    const uint64_t f = g.give(1, 0, 0, true, false);
    assert(g.waiting(1));
    const uint64_t r = g.send(1, cc("dinv"), {});
    assert(!g.answered(r, 0) && g.soon(f, -12903));
    g.work();
    assert(g.handed(0, 1, 0) && g.answered(r, 0));
    g.send(1, cc("-dec"), {});
}

// The same when the last picture is one of a layer that is given up while it waits for the device.
void closesAfterALayerLeftOut() {
    gDisplayOrder = gKeepsInputs = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 32 + 4; ++n) g.give(1, n, n, !n);   // four are in the device, 32 wait: behind
    for (; Guest::layer(n) != 4; ++n) g.give(1, n, n, false);
    g.busyFrom = n;
    g.busy = true;
    ahead(500);   // the next layer may go
    g.give(1, n, n, false);
    sendInputs();
    assert(g.handed(0, n, 0) && g.waiting(1));
    const uint64_t r = g.send(1, cc("dinv"), {});
    assert(!g.answered(r, 0));
    g.work();
    assert(g.handed(n, n + 1, 0) && g.answered(r, 0));
    g.send(1, cc("-dec"), {});
    gDisplayOrder = false;
}

// A program that never takes its pictures: the close is answered after two seconds all the same, once. One that lets the session go while the
// close waits hears the answer then, and nothing looks at the session after that.
void closesAndNeverTakesThePictures() {
    gHolds = true;
    {
        Guest g;
        assert(!g.start(1, 1920, 1080));
        for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
        g.busy = true;
        const uint64_t r = g.send(1, cc("dinv"), {});
        ahead(1500);
        usleep(20000);
        assert(!g.answered(r, 0));
        ahead(500);
        assert(g.soon(r, 0));
        g.work();   // too late, and harmless
        g.send(1, cc("-dec"), {});
    }
    for (const bool all : {false, true}) {   // the session alone, or the whole program
        Guest g;
        assert(!g.start(1, 1920, 1080));
        for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
        g.busy = true;
        const uint64_t r = g.send(1, cc("dinv"), {});
        assert(!g.answered(r, 0));
        if (all) continue;
        g.send(1, cc("-dec"), {});
        assert(g.answered(r, 0));
        ahead(2000);
        usleep(20000);
    }
    ahead(2000);
    usleep(20000);
    gHolds = false;
}

// No memory for the two seconds' limit: the close is answered at once, as nothing would answer it if the program never took its pictures.
void closesWithoutALimit() {
    gHolds = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
    g.busy = true;
    gNoThreadCalls = true;
    assert(g.answered(g.send(1, cc("dinv"), {}), 0));
    gNoThreadCalls = false;
    g.work();
    g.send(1, cc("-dec"), {});
    gHolds = false;
}

// Two closes of one session, before its pictures are taken: each is answered.
void closesTwice() {
    gHolds = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
    g.busy = true;
    const uint64_t first = g.send(1, cc("dinv"), {}), second = g.send(1, cc("dinv"), {});
    assert(!g.answered(first, 0) && !g.answered(second, 0));
    g.work();
    assert(g.handed(0, 12, 0) && g.answered(first, 0) && g.answered(second, 0));
    g.send(1, cc("-dec"), {});
    gHolds = false;
}

// A second close while the answer to the first one, two seconds late, is still on its way: the session that goes then waits for that.
void closesAgainAfterTwoSeconds() {
    gHolds = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
    g.busy = g.stalls = true;
    const uint64_t first = g.send(1, cc("dinv"), {});
    ahead(2000);
    while (!g.stalled) usleep(1000);
    const uint64_t second = g.send(1, cc("dinv"), {});
    std::thread across([&g] { usleep(50000); g.stalls = false; });
    g.send(1, cc("-dec"), {});
    across.join();
    assert(g.answered(first, 0) && g.answered(second, 0));
    gHolds = false;
}

// A program that waits for its pictures on one thread and closes the session on another: the wait ends after every picture is back.
void closesWhileAFinishWaits() {
    gHolds = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    for (int64_t n = 0; n < 12; ++n) g.give(1, n, n, !n);
    const uint64_t finish = g.send(1, cc("dfin"), {});
    assert(!g.answered(finish, 0));
    assert(g.answered(g.send(1, cc("dinv"), {}), 0) && g.answered(finish, 0) && g.handed(0, 12, 0));
    {
        std::lock_guard<std::mutex> l(g.lock);
        assert(g.handedBefore[finish] == 12);
    }
    g.send(1, cc("-dec"), {});
    gHolds = false;
}

// A dfin that comes while the device session is let go after the one before it, or once it is gone.
void finishesTwice() {
    for (unsigned us = 0; us <= 40000; us += 2000) {
        Guest g;
        assert(!g.start(1, 3840, 2160));
        for (int64_t n = 0; n < 4; ++n) g.give(1, n, n, !n);
        assert(g.soon(g.send(1, cc("dfin"), {}), 0) && g.handed(0, 4, 0));
        usleep(us);
        assert(g.soon(g.send(1, cc("dfin"), {}), 0));
    }
}
}

int main() {
    closesWithPicturesInside();
    closesBeforeThePicturesAreTaken();
    closesDuringASynchronousFrame();
    closesAfterALayerLeftOut();
    closesAndNeverTakesThePictures();
    closesWithoutALimit();
    closesTwice();
    closesAgainAfterTwoSeconds();
    closesWhileAFinishWaits();
    finishesTwice();
    printf("PASS: vt_host_close_host_test (a close with pictures inside, before they are taken, during a synchronous frame, without a limit, twice, while a finish waits; two finishes in a row)\n");
}
