// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan test for the UniXNU restart-to-Android request
// (RebootRequest.c from board/opd2515/unixnu-patches), together with the boot
// guard state machine of Opd2515BootGuardProto.h that mirrors UniXNU BootGuard.c.
// Built and run by tests/test_unixnu_reboot_request.py, which extracts the
// patched sources, writes the [boot] android lines the patch adds to Config.c
// ApplyRoot to ConfigAndroid.inc, and supplies a host Base.h.

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" {
#include "RebootRequest.c"
}

#include "../board/opd2515/package/Opd2515BootGuardProto.h"

using namespace opd2515_bootguard;

// The UniXNU names the ConfigAndroid.inc lines use, with only the fields they read and write.
namespace cfg {

enum UNIXNU_ENTRY_TYPE { UniXNUEntryXnu, UniXNUEntryEfi, UniXNUEntryAction };

struct UNIXNU_ENTRY {
    CHAR8 *Id;
    UNIXNU_ENTRY_TYPE Type;
    CHAR16 *Confirm;
};

struct UNIXNU_CONFIG {
    UNIXNU_ENTRY Entries[6];
    UINTN EntryCount;
    UINTN AndroidIndex;
    BOOLEAN AndroidRequest;
};

struct TOML_NODE {
    const CHAR8 *android;  // value of [boot] android, nullptr when the key is absent
    int lookups;
};

int gLogs;

CONST CHAR8 *TomlGetString(TOML_NODE *Table, CONST CHAR8 *Key, CONST CHAR8 *Default) {
    Table->lookups++;
    assert(std::strcmp(Key, "android") == 0);
    return (Table->android != nullptr) ? Table->android : Default;
}

int AsciiStrCmp(CONST CHAR8 *A, CONST CHAR8 *B) { return std::strcmp(A, B); }

void UniXNULog(CONST CHAR8 *Format, ...) {
    assert(std::strstr(Format, "[boot] android") != nullptr);
    gLogs++;
}

// The lines run inside ApplyRoot, where Index is a UINTN and Boot the [boot] table.
void ApplyAndroid(UNIXNU_CONFIG *Config, TOML_NODE *Boot) {
    UINTN Index = 0;
    CONST CHAR8 *Android = nullptr;
#include "ConfigAndroid.inc"
}

}  // namespace cfg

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

// Menu loop of UniXNURun after a taken request: Apply replaced the default and the timeout,
// the Android entry returns, and the menu starts its default again when the timer ends
// (no input: fallback_timeout). Entries: 0 = macos-stable, 1 = macos-next, 2 = opd-android.
void testOneShotPutsMenuBack() {
    UNIXNU_RR_ONE_SHOT os;
    std::memset(&os, 0, sizeof(os));  // UniXNUConfigLoad zeroes UNIXNU_CONFIG; mBgOneShot is a zeroed static
    UINTN def = 1;
    INTN timeout = 3;

    // Nothing taken: a return of any entry changes nothing.
    for (UINTN i = 0; i < 3; ++i) {
        assert(!UniXNURebootRequestOneShotEnd(&os, i, &def, &timeout));
        assert(def == 1 && timeout == 3);
    }

    UniXNURebootRequestOneShotBegin(&os, 2, &def, &timeout);
    assert(def == 2 && timeout == 0 && os.Active && os.Target == 2);
    assert(os.SavedDefault == 1 && os.SavedTimeout == 3);

    // Another entry returning (chosen by a key) leaves the request in place.
    assert(!UniXNURebootRequestOneShotEnd(&os, 0, &def, &timeout));
    assert(def == 2 && timeout == 0 && os.Active);

    // Android returned or failed: the configured default and timeout come back, once.
    assert(UniXNURebootRequestOneShotEnd(&os, 2, &def, &timeout));
    assert(def == 1 && timeout == 3 && !os.Active);
    assert(!UniXNURebootRequestOneShotEnd(&os, 2, &def, &timeout));
    assert(def == 1 && timeout == 3);

    // A timeout that waits for input (-1) is kept as it was.
    UINTN def2 = 0;
    INTN timeout2 = -1;
    UniXNURebootRequestOneShotBegin(&os, 2, &def2, &timeout2);
    assert(def2 == 2 && timeout2 == 0);
    assert(UniXNURebootRequestOneShotEnd(&os, 2, &def2, &timeout2));
    assert(def2 == 0 && timeout2 == -1);

    // A failing Android entry on a tablet with no input: the menu loop boots its default each time the
    // timer ends. With the default put back it starts macOS once, not Android every fallback_timeout.
    UINTN d = 1;
    INTN t = 3;
    UniXNURebootRequestOneShotBegin(&os, 2, &d, &t);
    unsigned androidStarts = 0, macStarts = 0;
    for (int round = 0; round < 4; ++round) {
        const UINTN launched = d;  // UniXNUMenuRun returns DefaultIndex when the timer ends
        if (launched == 2) {
            androidStarts++;
            UniXNURebootRequestOneShotEnd(&os, launched, &d, &t);  // ABL_normal.efi returned an error
        } else {
            macStarts++;
            break;  // macOS does not return to the menu
        }
    }
    assert(androidStarts == 1 && macStarts == 1);
}

// Config.c ApplyRoot: which [boot] android values turn requests on.
void testConfigAndroidKey() {
    using namespace cfg;
    static CHAR8 kStable[] = "macos-stable", kNext[] = "macos-next", kAndroid[] = "opd-android";
    static CHAR8 kReset[] = "reset", kInstall[] = "install";
    static CHAR16 kSure[] = { 'S', 'u', 'r', 'e', '?', 0 };
    auto base = [&]() {
        UNIXNU_CONFIG c;
        std::memset(&c, 0, sizeof(c));
        c.Entries[0] = { kStable, UniXNUEntryXnu, nullptr };
        c.Entries[1] = { kNext, UniXNUEntryXnu, nullptr };
        c.Entries[2] = { kReset, UniXNUEntryAction, nullptr };
        c.Entries[3] = { kAndroid, UniXNUEntryEfi, nullptr };
        c.Entries[4] = { nullptr, UniXNUEntryEfi, nullptr };
        c.Entries[5] = { kInstall, UniXNUEntryEfi, kSure };
        c.EntryCount = 6;
        c.AndroidRequest = TRUE;  // stale values: ApplyRoot sets both every time
        c.AndroidIndex = 1;
        return c;
    };
    struct Case {
        const char *android;
        bool on;
        UINTN index;
        int logs;
    };
    const Case cases[] = {
        { nullptr, false, MAX_UINTN, 0 },          // no key: off, nothing logged
        { "opd-android", true, 3, 0 },             // efi entry without confirm
        { "android", false, MAX_UINTN, 1 },        // id not found
        { "", false, MAX_UINTN, 1 },               // empty id matches nothing (the entry without an id is skipped)
        { "macos-next", false, MAX_UINTN, 1 },     // xnu entry
        { "reset", false, MAX_UINTN, 1 },          // action entry
        { "install", false, MAX_UINTN, 1 },        // efi entry with confirm
    };
    for (const Case &k : cases) {
        UNIXNU_CONFIG c = base();
        TOML_NODE boot = { k.android, 0 };
        gLogs = 0;
        ApplyAndroid(&c, &boot);
        assert(boot.lookups == 1);
        assert((c.AndroidRequest != FALSE) == k.on);
        assert(c.AndroidIndex == k.index);
        assert(gLogs == k.logs);
    }

    // The id is matched against entries only: an id beyond EntryCount is not found.
    UNIXNU_CONFIG c = base();
    c.EntryCount = 3;
    TOML_NODE boot = { "opd-android", 0 };
    gLogs = 0;
    ApplyAndroid(&c, &boot);
    assert(!c.AndroidRequest && c.AndroidIndex == MAX_UINTN && gLogs == 1);

    // Two entries with the id: the first one decides.
    c = base();
    c.Entries[1] = { kAndroid, UniXNUEntryXnu, nullptr };
    gLogs = 0;
    boot = { "opd-android", 0 };
    ApplyAndroid(&c, &boot);
    assert(!c.AndroidRequest && gLogs == 1);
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
    testOneShotPutsMenuBack();
    testConfigAndroidKey();
    std::printf("unixnu_reboot_request_host_test: 11 groups passed\n");
    return 0;
}
