// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: a jump after a drain gets a new decoder session, and a player that waits for every picture keeps its own (qcom_iris/kernel/VtHost.cpp, the driver's own source, over tests/host_shims/vt_host).
#include <chrono>
#include "VtModel.h"

extern volatile uint32_t vt_host_anew;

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
    for (unsigned ms = 0; ms < 600 && !stops(); ++ms) usleep(1000);
    assert(stops() == 1);   // nothing came by itself: drained soon, not at the next second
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

// A player that gives a picture, waits for it, and gives the next (ffmpeg's VTDecompressionSessionWaitForAsynchronousFrames after each):
// every picture goes to the one device session, once, over a sync sample in the stream and over a pause.
void waitsForEveryPicture(bool times) {
    Guest g;
    g.saysTimes = times;
    size_t at = fed();
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    const auto one = [&](int64_t n, bool sync) {
        const uint64_t given = g.give(1, n, n, sync, false);
        assert(g.soon(given, 0) && g.soon(g.send(1, cc("dfin"), {}), 0));
    };
    int64_t n = 0;
    for (; n < 100; ++n) {
        if (n == 60) { ahead(5000); usleep(50000); }
        one(n, n == 0 || n == 48);
        assert(gOpenings == 1);
    }
    assert(g.handed(0, n, 0) && fedOnce(at, 0, n) && openSessions() == 1);
    at = fed();
    // A jump far away begins anew. Without times nobody sees it is one.
    const int64_t far = 5000;
    for (int64_t k = far; k < far + 40; ++k) one(k, k == far);
    assert(g.handed(far, far + 40, 0) && fedOnce(at, far, far + 40) && gOpenings == (times ? 2u : 1u));
    g.end(1);
    assert(closed(0));
}

// A clip read in at once, to its end: its device session goes a second after the finish, and comes back with a sync sample.
void readsToTheEnd() {
    Guest g;
    const size_t at = fed();
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 40; ++n) g.give(1, n, n, !n);
    assert(g.soon(g.send(1, cc("dfin"), {}), 0) && g.handed(0, n, 0));
    usleep(50000);
    assert(openSessions() == 1);
    ahead(1100);
    assert(closed(0));
    for (; n < 80; ++n) g.give(1, n, n, n == 40);
    assert(g.handed(40, n, 0) && gOpenings == 2);
    // Finished again and played from its start at once (a loop): anew, as after a pause.
    assert(g.soon(g.send(1, cc("dfin"), {}), 0));
    for (; n < 120; ++n) g.give(1, n, n, n == 80, true, 16, n - 80);
    assert(g.handed(80, n, 0) && gOpenings == 3 && fedOnce(at, 0, n));
}

// Pictures 1/30 s apart. `frame` and time go up on their own, so that a jump back does not use a frame twice.
struct Film {
    Guest &g;
    int64_t frame = 0, time = 0;
    void give(bool sync, int64_t step = 8, bool asynchronous = true) { time += step; g.give(1, frame, frame * 8, sync, asynchronous, 16, time); ++frame; }
    bool finish() { return g.soon(g.send(1, cc("dfin"), {}), 0); }
};

// Given without waiting, and waited for after every few: the pictures come late, but by themselves, and the device is not stopped for them.
void waitsForPicturesThatComeLate() {
    gSlow = 3;
    Guest g;
    const size_t at = fed();
    gOpenings = gStops = 0;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 40; ++k) {
        for (unsigned i = 0; i < 3; ++i) f.give(!(f.frame % 30));
        assert(f.finish());
    }
    // Ten at once: the last comes long after it was given, but one comes all the time
    gSlow = 40;
    for (unsigned i = 0; i < 10; ++i) f.give(false);
    assert(f.finish() && g.handed(0, f.frame, 0) && gOpenings == 1 && !stops() && fedOnce(at, 0, f.frame));
    gSlow = 0;
}

// Every picture a sync sample, every one waited for.
void waitsForSyncSamples(bool times) {
    Guest g;
    g.saysTimes = times;
    const size_t at = fed();
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 40; ++k) { f.give(true); assert(f.finish()); }
    ahead(5000);
    usleep(50000);
    assert(g.handed(0, f.frame, 0) && gOpenings == 1 && openSessions() == 1 && fedOnce(at, 0, f.frame));
}

// Without times a sync sample after a finish is the next clip, or a jump, when so much was given before it that this was no waiting.
void beginsAnewWithoutTimes() {
    Guest g;
    g.saysTimes = false;
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 40; ++k) f.give(!k);
    assert(f.finish());
    f.give(true);
    assert(f.finish() && g.handed(0, f.frame, 0) && gOpenings == 2);
}

// Which sync sample after a dfin is a jump: any that is not later, and one far away; not one at an odd step.
void tellsAJump() {
    Guest g;
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    const auto some = [&](int64_t step, unsigned openings) {
        f.give(true, step);
        for (unsigned i = 0; i < 11; ++i) f.give(false);
        assert(f.finish() && gOpenings == openings);
    };
    some(0, 1);
    some(8, 1);
    f.give(false, 1);                       // once a step of 1/240 s
    assert(f.finish());
    some(8, 1);
    some(200, 1);                           // less than a second
    some(-80, 2);                           // ten pictures back
    some(8, 2);
    some(0, 3);
    some(2400, 4);                          // ten seconds on
    vt_host_anew = 0;                       // the switch is for jumps after a drain
    some(-80, 5);
    vt_host_anew = 1;
    assert(g.handed(0, f.frame, 0));
    ahead(1100);                            // what came after a jump was no waiting: at its end the device session goes
    assert(closed(0));
    f.give(true, 8);
    assert(g.handed(0, f.frame, 0) && gOpenings == 6);
    f.give(true, -80);                      // no finish before it: as ever
    assert(g.handed(0, f.frame, 0) && gOpenings == 6);
    // One picture every two seconds: a step of that length goes on
    Guest slow;
    gOpenings = 0;
    assert(!slow.start(1, 1920, 1080));
    Film s{slow};
    for (unsigned k = 0; k < 20; ++k) s.give(!k, 200);
    assert(s.finish());
    s.give(true, 480);
    assert(s.finish() && slow.handed(0, s.frame, 0) && gOpenings == 1);
}

// It waited once near the start, then the clip was read to its end: that is the end all the same.
void waitsOnceAndReadsToTheEnd() {
    Guest g;
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    f.give(true);
    assert(f.finish());
    for (unsigned k = 0; k < 17; ++k) f.give(false);
    assert(f.finish() && g.handed(0, f.frame, 0));
    ahead(700);
    usleep(50000);
    assert(openSessions() == 1);
    ahead(400);
    assert(closed(0) && gOpenings == 1);
}

// A player that waited, then the session started again for a short clip: that begins from nothing.
void startsAgain() {
    Guest g;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 5; ++k) { f.give(!k); assert(f.finish()); }
    assert(!g.start(1, 1920, 1080));
    for (unsigned k = 0; k < 5; ++k) f.give(!k);
    assert(f.finish() && g.handed(0, f.frame, 0) && openSessions() == 1);
    ahead(1100);
    assert(closed(0));
}

// Room for a sixth session comes from the one that was given nothing for longest, not from a player that paused after its last picture.
void keepsAWaitingPlayer() {
    Guest g;
    gOpenings = 0;
    for (uint8_t id = 2; id < 6; ++id) {
        assert(!g.start(id, 1920, 1080));
        g.give(id, 1000 * id, 0, true);
        assert(g.handed(1000 * id, 1000 * id + 1, 0));
    }
    ahead(3000);
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 40; ++k) { f.give(!k); assert(f.finish()); }
    ahead(600);
    assert(!g.start(6, 1920, 1080) && gOpenings == 6 && closed(5));
    const size_t at = fed();
    f.give(false);
    assert(f.finish() && g.handed(0, f.frame, 0) && gOpenings == 6 && fed() == at + 1);
    // Another sync sample, a few pictures, and now it is the one that has to go. It comes back from those, and still is a player that waits.
    for (unsigned k = 0; k < 3; ++k) { f.give(!k); assert(f.finish()); }
    ahead(600);
    for (uint8_t id = 3; id < 7; ++id) {
        g.give(id, 1000 * id + 1, 0, true);
        assert(g.handed(1000 * id + 1, 1000 * id + 2, 0));
    }
    assert(!g.start(7, 1920, 1080) && gOpenings == 7 && closed(5));
    g.end(7);
    g.end(6);
    f.give(false);
    assert(f.finish() && g.handed(0, f.frame, 0) && gOpenings == 8);
    const size_t open = openSessions();
    ahead(5000);
    usleep(50000);
    assert(openSessions() == open);
}

// In display order a finish is the end, as before.
void finishesInDisplayOrder() {
    gDisplayOrder = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 20; ++k) f.give(!k);
    assert(f.finish() && g.handed(0, f.frame, 0));
    usleep(300000);
    assert(!openSessions());
    gDisplayOrder = false;
}
}

int main() {
    jumpsAfterAPause();
    jumpsBeforeTheDrainIsOver();
    jumpsBeforeTheFinishIsAnswered();
    jumpsWhileTheWorkerWaitsForTheGuest();
    jumpsWhenTheDrainHangs();
    jumpsWithoutAStartMessage();
    waitsForEveryPicture(true);
    waitsForEveryPicture(false);
    readsToTheEnd();
    waitsForPicturesThatComeLate();
    waitsForSyncSamples(true);
    waitsForSyncSamples(false);
    beginsAnewWithoutTimes();
    tellsAJump();
    waitsOnceAndReadsToTheEnd();
    startsAgain();
    keepsAWaitingPlayer();
    finishesInDisplayOrder();
    printf("PASS: vt_host_jump_host_test (a jump after a drain, during one that ends, one with a finish, one that waits for the guest and one that never ends, and without a start message; every picture waited for, also late ones and sync samples alone; a clip read to its end; what counts as a jump; who makes room)\n");
}
