// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only the EDID parser, mode publication, submission and consumption run here.
// Hardware operations are counters. Injection points run a second action inline.
#include "Opd2515Dp.h"
#include "Opd2515DpProto.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace opd2515_dp;
struct State {
    bool inited, panHpd, panIrq;
    bool *lock;
    uint8_t panPort, panMux;
    uint32_t panRxCnt;
    volatile uint32_t s1Active;
    volatile int32_t enableMode;
    uint8_t panOrient, panPin, panMode, trainedLanes;
    volatile uint32_t s2Active, dpuStreamOn, lkGen;
    uint32_t linkSeq, edidLen, tmdsMaxKhz;
    int trainedRateIdx, chosenEdidIdx;
#include "pending_field.inc"
    uint8_t linkMap[OPD2515_DP_LINK_MODES], edidBuf[256];
    DpcdCaps dpcd;
    EdidSummary edid;
    Opd2515DpLink lk;
};
static State gDp;
static uint32_t width, submitted, changes, muted, trained, delays, failures;
static int retrain;
static constexpr uint32_t kDpCmdSetMode = 1u << 7;
static constexpr uint32_t kDpCmdReconcile = 1u << 6;
static bool held;
static uint32_t reconcile;
static void IOLockLock(bool *p) { assert(!*p); *p = true; }
static void IOLockUnlock(bool *p) { assert(*p); *p = false; }
static void queueDpCmd(uint32_t bits) {
    assert(!held);
    if (bits == kDpCmdReconcile) ++reconcile;
    else { assert(bits == kDpCmdSetMode); ++submitted; }
}
static void sm8845_usbcon_printf(const char *, ...) {}
static void IODelay(unsigned) { ++delays; }
static void IOSleep(unsigned) { assert(false); }
uint32_t opd2515_dpout_max_width() { return width; }
int opd2515_dpout_is_hw_on() { return 0; }
static void setStage(const char *) {}
static void s2AudioOffLocked(const char *) { ++muted; }
static void s2TeardownLocked(const char *) { gDp.s2Active = 0; }
static bool s2TrainLinkLocked(int, int, unsigned, bool) {
    ++trained;
    gDp.trainedRateIdx = retrain;
    return retrain >= 0;
}
static bool s2ConfigureStreamLocked(int i, bool) {
    ++changes;
    assert(i >= 0 && uint32_t(i) < gDp.edid.modeCount);
    gDp.chosenEdidIdx = i;
    gDp.s2Active = 1;
    return true;
}
#include "pending_switch.inc"

using Hook = void (*)();
static Hook atFence, atCommit;
static void fire(Hook &slot) {
    Hook f = slot;
    slot = nullptr;
    if (f) f();
}
static void snapshotFence() { __atomic_thread_fence(__ATOMIC_SEQ_CST); fire(atFence); }
#define pendingCommit(...) (fire(atCommit), __atomic_compare_exchange_n(__VA_ARGS__))
#include "pending_submit.inc"
#undef pendingCommit

static void publish(std::initializer_list<unsigned> vics) {
    uint8_t *e = gDp.edidBuf;
    memset(e, 0, sizeof(gDp.edidBuf));
    memset(e + 1, 0xff, 6);
    memset(e + 38, 1, 16);
    e[126] = 1;
    e[128] = 2;
    e[129] = 3;
    e[130] = uint8_t(5 + vics.size());
    e[132] = uint8_t(0x40 + vics.size());
    unsigned n = 133;
    for (unsigned vic : vics) e[n++] = uint8_t(vic);
    for (unsigned off : {0u, 128u})
        for (unsigned i = 0; i < 127; ++i) e[off + 127] -= e[off + i];
    gDp.edidLen = sizeof(gDp.edidBuf);
    parseEdidInto(e, gDp.edidLen, &gDp.edid);
    assert(gDp.edid.valid && gDp.edid.extValid && gDp.edid.modeCount == vics.size());
    gDp.chosenEdidIdx = 0;
    gDp.s2Active = 1;
    gDp.panHpd = true;
    publishLinkLocked(true, "connected");
    assert(gDp.lk.up && gDp.lk.nModes);
}
static void setup(uint32_t maxWidth, uint32_t sequence = 0) {
    gDp = {};
#include "pending_init.inc"
    gDp.linkSeq = sequence;
    assert(!held);
    gDp.lock = &held;
    gDp.s1Active = 1;
    gDp.enableMode = 4;
    reconcile = 0;
    gDp.inited = true;
    gDp.dpcd.maxBwCode = kRateHbr2;
    gDp.trainedRateIdx = retrain = 2;
    gDp.dpcd.maxLanes = gDp.trainedLanes = 2;
    gDp.panPin = gDp.panOrient = 1;
    gDp.panMode = 2;
    width = maxWidth;
    muted = changes = submitted = delays = trained = 0;
    atFence = atCommit = nullptr;
    publish({16, 63, 4});
    assert(gDp.lk.nModes == 3 && gDp.lk.modes[1].pclkKhz == 297000);
}
static void disconnect() {
    gDp.panHpd = false;
    publishLinkLocked(false, "disconnected");
    gDp.s2Active = 0;
    assert(!gDp.lk.up);
}
static void reorder() { disconnect(); publish({16, 4, 63}); }
static void check(const char *name, bool result) {
    if (result) return;
    ++failures;
    std::printf("FAIL %s width=%u generation=%u chosen=%u clock_kHz=%u submitted=%u audio=%u changes=%u\n",
                name, width, gDp.lk.seq, gDp.lk.chosen, gDp.lk.modes[gDp.lk.chosen].pclkKhz, submitted, muted, changes);
}
static void expectIdle(const char *name) {
    uint32_t generation = gDp.lk.seq;
    applyPendingModeSwitchLocked();
    check(name, !changes && !muted && !trained && gDp.lk.seq == generation);
}
static void pan(bool hpd = true, uint8_t orient = 1, uint8_t pin = 1, int irq = 0) {
    opd2515_dp_on_altmode(0, orient, 3, pin, 2, hpd, irq);
}
static void interruptOnly() { pan(true, 1, 1, 1); pan(); }
static void bounce() { pan(false); pan(); }
static void reverseBack() { pan(true, 2); pan(); }
static void changePin() { pan(true, 1, 2); }
static void portChanges(uint32_t w) {
    for (Hook change : {bounce, reverseBack, changePin}) {
        setup(w);
        assert(opd2515_dp_set_mode(1) == 0);
        change();
        assert(reconcile && gDp.lk.seq == 1);
        expectIdle("port-change");
        for (Hook *at : {&atFence, &atCommit}) {
            setup(w);
            *at = change;
            int result = opd2515_dp_set_mode(1);
            check("racing-change", !*at && result < 0 && !submitted);
            expectIdle("racing-change-consume");
        }
    }
    setup(w);
    atCommit = [] { bounce(); assert(opd2515_dp_set_mode(2) == 0); };
    (void)opd2515_dp_set_mode(1);
    applyPendingModeSwitchLocked();
    check("new-port-request", changes == 1 && gDp.lk.chosen == 2);
    setup(w);
    atCommit = interruptOnly;
    assert(opd2515_dp_set_mode(1) == 0);
    interruptOnly();
    assert(!reconcile);
    applyPendingModeSwitchLocked();
    check("irq-only", changes == 1 && gDp.lk.chosen == 1);
}
static void cases(uint32_t w) {
    portChanges(w);
    setup(w);
    assert(opd2515_dp_set_mode(1) == 0);
    reorder();
    assert(gDp.lk.seq == 3 && gDp.lk.modes[1].pclkKhz == 74250 && gDp.lk.modes[2].pclkKhz == 297000);
    expectIdle("reordered");
    setup(w);
    assert(opd2515_dp_set_mode(1) == 0);
    disconnect();
    publish({16, 63, 4});
    expectIdle("same-list-replug");
    setup(w);
    assert(opd2515_dp_set_mode(1) == 0);
    gDp.panHpd = false;
    expectIdle("hotplug-low-before-reconcile");
    setup(w);
    assert(opd2515_dp_set_mode(1) == 0);
    publishLinkLocked(false, "unpublished");
    expectIdle("publication-down");
    setup(w);
    assert(opd2515_dp_set_mode(1) == 0);
    disconnect();
    assert(opd2515_dp_set_mode(0) < 0);
    expectIdle("disconnected");
    setup(w);
    atFence = [] { disconnect(); publish({16}); };
    int result = opd2515_dp_set_mode(1);
    check("shrunk-snapshot", result < 0 && !submitted);
    expectIdle("shrunk-consume");
    setup(w);
    atFence = reorder;
    result = opd2515_dp_set_mode(1);
    check("reordered-snapshot", result < 0 && !submitted);
    expectIdle("reordered-consume");
    setup(w);
    atCommit = [] { reorder(); assert(opd2515_dp_set_mode(2) == 0); };
    (void)opd2515_dp_set_mode(1);
    assert(!atCommit);
    applyPendingModeSwitchLocked();
    check("newer-request-wins", changes == 1 && gDp.lk.chosen == 2);
    setup(w);
    assert(opd2515_dp_set_mode(1) == 0 && opd2515_dp_set_mode(2) == 0);
    applyPendingModeSwitchLocked();
    applyPendingModeSwitchLocked();
    check("last-same-link", changes == 1 && muted == 1 && gDp.lk.chosen == 2);
    setup(w);
    assert(opd2515_dp_set_mode(0) == 0);
    expectIdle("already-selected");
    assert(opd2515_dp_set_mode(3) < 0 && opd2515_dp_set_mode(UINT32_MAX) < 0);
    expectIdle("invalid");
    setup(w);
    gDp.pendingEdidMode = kDpModeGenerationMask;
    assert(opd2515_dp_set_mode(1) == 0);
    bounce();
    expectIdle("wrapped-port-change");
    assert(opd2515_dp_set_mode(2) == 0);
    applyPendingModeSwitchLocked();
    check("fresh-after-wrap", changes == 1 && gDp.lk.chosen == 2);
    gDp.pendingEdidMode = kDpModeGenerationMask;
    changePin();
    assert(gDp.pendingEdidMode == 0 && opd2515_dp_set_mode(0) == 0);
    applyPendingModeSwitchLocked();
    check("zero-generation-and-index", changes == 2 && gDp.lk.chosen == 0);
    setup(w, UINT32_MAX);
    assert(gDp.lk.seq == 0 && opd2515_dp_set_mode(1) == 0);
    applyPendingModeSwitchLocked();
    check("wrapped-sequence", changes == 1 && gDp.lk.chosen == 1);
    setup(w);
    gDp.trainedRateIdx = retrain = 1;
    assert(opd2515_dp_set_mode(1) == 0);
    applyPendingModeSwitchLocked();
    check("trained-fallback", changes == 1 && trained == 1 && gDp.lk.up && gDp.lk.chosen == 0);
    setup(w);
    gDp.lkGen |= 1u;
    assert(opd2515_dp_set_mode(1) < 0 && !submitted && delays == 64);
    setup(w);
    publish({16, 95, 4});
    const bool wide = w >= 3840;
    assert(gDp.linkMap[1] == (wide ? 1 : 2));
    assert(opd2515_dp_set_mode(1) == 0);
    applyPendingModeSwitchLocked();
    check("filtered-map", changes == 1 && gDp.lk.chosen == 1 && gDp.chosenEdidIdx == (wide ? 1 : 2));
}
int main() {
    cases(1920);
    cases(2560);
    cases(3840);
    std::printf("DP pending mode failures=%u\n", failures);
    return failures ? 1 : 0;
}
