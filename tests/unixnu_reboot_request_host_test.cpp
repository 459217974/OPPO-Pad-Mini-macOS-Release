// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan test for the UniXNU restart-to-Android request
// (RebootRequest.c from board/opd2515/unixnu-patches), together with the boot
// guard state machine of Opd2515BootGuardProto.h that mirrors UniXNU BootGuard.c.
// Built and run by tests/test_unixnu_reboot_request.py, which extracts the
// patched sources and supplies a host Base.h.

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" {
#include "RebootRequest.c"
}

#include "../board/opd2515/package/Opd2515BootGuardProto.h"

using namespace opd2515_bootguard;

namespace {

// sdam@7148 as seen through the SPMI read and write paths, with failure injection.
struct FakeReason {
    uint8_t reg = 0;
    int reads = 0;
    int writes = 0;
    int failReadAt = 0;      // fail the n-th read (1-based), 0 = never
    bool failWrite = false;  // the write transaction reports an error
    bool stuck = false;      // the write completes but the register keeps its value
    std::string log;
};

BOOLEAN fakeRead(VOID *ctx, UINT8 *value) {
    FakeReason *f = static_cast<FakeReason *>(ctx);
    f->reads++;
    f->log += "R";
    if (f->failReadAt == f->reads) {
        return FALSE;
    }
    *value = f->reg;
    return TRUE;
}

BOOLEAN fakeWrite(VOID *ctx, UINT8 value) {
    FakeReason *f = static_cast<FakeReason *>(ctx);
    char buf[8];
    f->writes++;
    std::snprintf(buf, sizeof(buf), "W%02x", value);
    f->log += buf;
    if (f->failWrite) {
        return FALSE;
    }
    if (!f->stuck) {
        f->reg = value;
    }
    return TRUE;
}

UNIXNU_RR_RESULT consume(FakeReason &f, bool hasTarget = true, UINT8 *seenOut = nullptr) {
    UINT8 seen = 0xAA;
    UNIXNU_RR_RESULT r = UniXNURebootRequestConsume(hasTarget ? TRUE : FALSE, fakeRead, fakeWrite, &f, &seen);
    if (seenOut != nullptr) {
        *seenOut = seen;
    }
    return r;
}

void testDecodeEveryByte() {
    for (unsigned v = 0; v < 256u; ++v) {
        const bool want = (v == 0x7cu) || (v == 0x7du);
        assert((UniXNURebootRequestIsAndroid(static_cast<UINT8>(v)) != FALSE) == want);
        assert(UniXNURebootRequestClearValue(static_cast<UINT8>(v)) == (v & 1u));
    }
    // The unshifted reason and the neighbouring reasons the kernel also writes are not requests.
    assert(!UniXNURebootRequestIsAndroid(0x3e));
    assert(!UniXNURebootRequestIsAndroid(0x7a));  // 0x3d GBL Fastboot
    assert(!UniXNURebootRequestIsAndroid(0x04));  // 0x02 ABL Fastboot
}

void testTargetRule() {
    assert(UniXNURebootRequestTargetOk(TRUE, FALSE));
    assert(!UniXNURebootRequestTargetOk(TRUE, TRUE));
    assert(!UniXNURebootRequestTargetOk(FALSE, FALSE));
    assert(!UniXNURebootRequestTargetOk(FALSE, TRUE));
}

void testNoTargetNeverTouchesRegister() {
    FakeReason f;
    f.reg = 0x7c;
    UINT8 seen = 0xAA;
    assert(consume(f, false, &seen) == UniXNURebootRequestNone);
    assert(f.reads == 0 && f.writes == 0 && f.reg == 0x7c && seen == 0);
    UINT8 s2 = 0xAA;
    assert(UniXNURebootRequestConsume(TRUE, nullptr, fakeWrite, &f, &s2) == UniXNURebootRequestNone);
    assert(UniXNURebootRequestConsume(TRUE, fakeRead, nullptr, &f, &s2) == UniXNURebootRequestNone);
    assert(f.reads == 0 && f.writes == 0);
}

void testForeignValuesAreLeftAlone() {
    const uint8_t values[] = { 0x00, 0x01, 0x04, 0x05, 0x3e, 0x7a, 0x7b, 0x7e, 0x7f, 0xfc, 0xfd, 0xff };
    for (uint8_t v : values) {
        FakeReason f;
        f.reg = v;
        UINT8 seen = 0;
        assert(consume(f, true, &seen) == UniXNURebootRequestNone);
        assert(seen == v);
        assert(f.reads == 1 && f.writes == 0 && f.reg == v && f.log == "R");
    }
}

void testRequestIsClearedBeforeItIsTaken() {
    FakeReason f;
    f.reg = 0x7c;
    assert(consume(f) == UniXNURebootRequestTaken);
    assert(f.log == "RW00R");
    assert(f.reg == 0x00);

    FakeReason g;
    g.reg = 0x7d;  // firmware bit 0 set: it survives the clear
    UINT8 seen = 0;
    assert(consume(g, true, &seen) == UniXNURebootRequestTaken);
    assert(seen == 0x7d && g.log == "RW01R" && g.reg == 0x01);

    // One-shot: the next start sees no request.
    assert(consume(f) == UniXNURebootRequestNone);
    assert(consume(g) == UniXNURebootRequestNone);
}

void testUnclearedRequestIsDropped() {
    FakeReason readFail;
    readFail.reg = 0x7c;
    readFail.failReadAt = 1;
    assert(consume(readFail) == UniXNURebootRequestNone);
    assert(readFail.writes == 0 && readFail.reg == 0x7c);

    FakeReason writeFail;
    writeFail.reg = 0x7c;
    writeFail.failWrite = true;
    assert(consume(writeFail) == UniXNURebootRequestDropped);
    assert(writeFail.log == "RW00" && writeFail.reg == 0x7c);

    FakeReason stuck;
    stuck.reg = 0x7d;
    stuck.stuck = true;
    assert(consume(stuck) == UniXNURebootRequestDropped);
    assert(stuck.log == "RW01R");
    // A register that cannot be cleared is dropped on every start, so Android is never chosen.
    for (int i = 0; i < 3; ++i) {
        assert(consume(stuck) == UniXNURebootRequestDropped);
    }

    FakeReason verifyFail;
    verifyFail.reg = 0x7c;
    verifyFail.failReadAt = 2;
    assert(consume(verifyFail) == UniXNURebootRequestDropped);
    assert(verifyFail.log == "RW00R");
}

// One UniXNU start: boot guard Prepare, then the request, then the launch of the chosen entry.
// Entries: 0 = macos-stable (xnu, fallback), 1 = macos-next (xnu, default), 2 = opd-android (efi).
struct Start {
    unsigned chosen;
    bool tookRequest;
};

Start uniXnuStart(uint32_t &cell, FakeReason &reason, bool androidConfigured) {
    const unsigned kStable = 0, kNext = 1, kAndroid = 2;
    unsigned defaultIndex = kNext;
    BgBootDecision d = bgEvaluateOnBoot(cell, false, 2u);
    if (d.shouldWrite) {
        cell = d.newRaw;
    }
    if (d.useFallback) {
        defaultIndex = kStable;
    }
    const bool took = consume(reason, androidConfigured) == UniXNURebootRequestTaken;
    if (took) {
        defaultIndex = kAndroid;
    }
    // UniXNUBootGuardOnLaunch writes the cell only for xnu entries.
    if (defaultIndex != kAndroid) {
        uint32_t next = 0;
        const bool tripped = d.useFallback;
        if (bgComputeOnLaunch(cell, defaultIndex == kStable, tripped, d.failCount, &next)) {
            cell = next;
        }
    }
    return { defaultIndex, took };
}

void testBootGuardCycleThroughAndroid() {
    uint32_t cell = 0;
    FakeReason reason;

    // macOS next starts and is confirmed; the restart to Android confirms it again at leaving.
    Start s = uniXnuStart(cell, reason, true);
    assert(s.chosen == 1 && !s.tookRequest);
    uint32_t confirmed = 0;
    assert(bgComputeConfirmHealthy(cell, &confirmed));
    cell = confirmed;
    reason.reg = 0x7c;  // kernel: kern.opd2515_reboot_gbl=2

    s = uniXnuStart(cell, reason, true);
    assert(s.chosen == 2 && s.tookRequest && reason.reg == 0x00);
    assert(cell == confirmed);  // the Android launch leaves the cell as it was

    // Android restarts: back to macOS next, not counted as a failed macOS start.
    s = uniXnuStart(cell, reason, true);
    assert(s.chosen == 1 && !s.tookRequest);
    BgRecord rec = {};
    assert(bgUnpack(cell, &rec));
    assert(rec.slot == kBgSlotNext && rec.pending && rec.failCount == 0 && !rec.fallbackTripped);
}

void testRequestDoesNotEraseTrippedFallback() {
    // The last macOS next start was not confirmed once already (fails = 1), and a request is pending.
    BgRecord pendingRec = { kBgSlotNext, true, false, 1u };
    uint32_t cell = bgPack(pendingRec);
    FakeReason reason;
    reason.reg = 0x7d;

    Start s = uniXnuStart(cell, reason, true);
    assert(s.chosen == 2 && s.tookRequest);
    BgRecord rec = {};
    assert(bgUnpack(cell, &rec));
    assert(rec.fallbackTripped && rec.failCount == 2);

    // After Android the fallback still holds.
    s = uniXnuStart(cell, reason, true);
    assert(s.chosen == 0 && !s.tookRequest);
}

void testWithoutConfigNothingChanges() {
    uint32_t cellA = 0, cellB = 0;
    FakeReason withReq, without;
    withReq.reg = 0x7c;
    Start a = uniXnuStart(cellA, withReq, false);
    Start b = uniXnuStart(cellB, without, false);
    assert(a.chosen == b.chosen && cellA == cellB);
    assert(withReq.reads == 0 && withReq.writes == 0 && withReq.reg == 0x7c);
}

}  // namespace

int main() {
    testDecodeEveryByte();
    testTargetRule();
    testNoTargetNeverTouchesRegister();
    testForeignValuesAreLeftAlone();
    testRequestIsClearedBeforeItIsTaken();
    testUnclearedRequestIsDropped();
    testBootGuardCycleThroughAndroid();
    testRequestDoesNotEraseTrippedFallback();
    testWithoutConfigNothingChanges();
    std::printf("unixnu_reboot_request_host_test: 9 groups passed\n");
    return 0;
}
