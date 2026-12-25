// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: "Require password after display is turned off", kernel state and opd-unlockd logic together.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "OPDScreenLockDelay.h"
#include "Opd2515KeyStoreGrace.h"

using namespace opd2515_grace;
using Data = std::vector<uint8_t>;

static Bytes view(const Data &d) { return {d.data(), d.size()}; }
static Bytes view(const std::string &s) { return {reinterpret_cast<const uint8_t *>(s.data()), s.size()}; }

// Requests as MobileKeyBag of macOS 27.3 (26C62) encodes them, for the password "dummy" and an ACM handle of 0xab.
static const Data kPassword200 = {0x31, 0x16, 0x30, 0x08, 0x0c, 0x02, 0x67, 0x70, 0x02, 0x02, 0x00, 0xc8, 0x30,
                                  0x0a, 0x0c, 0x01, 0x70, 0x04, 0x05, 0x64, 0x75, 0x6d, 0x6d, 0x79};
static const Data kPasswordNever = {0x31, 0x18, 0x30, 0x0a, 0x0c, 0x02, 0x67, 0x70, 0x02, 0x04, 0x7f, 0xff, 0xff,
                                    0xff, 0x30, 0x0a, 0x0c, 0x01, 0x70, 0x04, 0x05, 0x64, 0x75, 0x6d, 0x6d, 0x79};
static const Data kAcm300 = {0x31, 0x24, 0x30, 0x18, 0x0c, 0x04, 0x61, 0x63, 0x6d, 0x68, 0x04, 0x10, 0xab,
                             0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab, 0xab,
                             0xab, 0xab, 0x30, 0x08, 0x0c, 0x02, 0x67, 0x70, 0x02, 0x02, 0x01, 0x2c};
static const Data kNoSecret = {0x31, 0x0a, 0x30, 0x08, 0x0c, 0x02, 0x67, 0x70, 0x02, 0x02, 0x01, 0x2c};

static Data set(std::initializer_list<Data> entries) {
    Data out = {0x31, 0};
    for (const Data &e : entries) out.insert(out.end(), e.begin(), e.end());
    out[1] = static_cast<uint8_t>(out.size() - 2);
    return out;
}
static Data gp(Data value) {
    Data out = {0x30, static_cast<uint8_t>(6 + value.size()), 0x0c, 2, 'g', 'p', 2, static_cast<uint8_t>(value.size())};
    out.insert(out.end(), value.begin(), value.end());
    return out;
}

static void testParse() {
    SetRequest r;
    assert(parseSet(view(kPassword200), r) == kOk && r.seconds == 200 && r.password.size == 5 && !r.acm.data);
    assert(std::memcmp(r.password.data, "dummy", 5) == 0);
    assert(parseSet(view(kPasswordNever), r) == kOk && r.seconds == kGraceNever);
    assert(parseSet(view(kAcm300), r) == kOk && r.seconds == 300 && !r.password.data && r.acm.size == 16);
    // The request is well formed, but there is nothing to check: the caller has to refuse it.
    assert(parseSet(view(kNoSecret), r) == kOk && !r.password.data && !r.acm.data);

    for (const Data *d : {&kPassword200, &kPasswordNever, &kAcm300}) {
        for (size_t n = 0; n < d->size(); ++n) assert(parseSet({d->data(), n}, r) != kOk);
        Data longer = *d;
        longer.push_back(0);
        assert(parseSet(view(longer), r) == kBadArgument);
        // Every change of one byte must stay inside the buffer (ASan) and give a value that is in range.
        for (size_t i = 0; i < d->size(); ++i) {
            for (unsigned v = 0; v < 256; ++v) {
                Data changed = *d;
                changed[i] = static_cast<uint8_t>(v);
                if (parseSet(view(changed), r) == kOk) assert(r.seconds <= kGraceNever && !(r.password.data && r.acm.data));
            }
        }
    }
    const Data p = {0x30, 6, 0x0c, 1, 'p', 4, 1, 'x'}, shortAcm = {0x30, 9, 0x0c, 4, 'a', 'c', 'm', 'h', 4, 1, 1};
    for (const Data &bad : {Data{}, Data{0x80}, Data{0xff, 0xff}, Data{0, 5}, Data{0, 0x7f}, Data{1, 0, 0, 0, 0}})
        assert(parseSet(view(set({gp(bad), p})), r) == kBadArgument);
    assert(parseSet(view(set({gp({0, 0x80}), p})), r) == kOk && r.seconds == 128);
    assert(parseSet(view(set({p, gp({5})})), r) == kOk && r.seconds == 5);  // any order
    assert(parseSet(view(set({gp({5}), gp({5}), p})), r) == kBadArgument);
    assert(parseSet(view(set({gp({5}), p, p})), r) == kBadArgument);
    assert(parseSet(view(set({gp({5}), p, shortAcm})), r) == kBadArgument);
    assert(parseSet(view(set({gp({5}), shortAcm})), r) == kBadArgument);
    assert(parseSet(view(set({p})), r) == kUnsupported);
    assert(parseSet(view(set({gp({5}), p, {0x30, 7, 0x0c, 2, 'b', 'd', 2, 1, 1}})), r) == kUnsupported);
}

static bool wiped(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i]) return false;
    }
    return true;
}

static void testBoard() {
    static GraceBoard b{};
    GraceRequest r{};
    const std::string pw = "right";
    assert(!b.take(r) && b.answer(1, kGraceVerified, 0) == kNotFound);
    for (const std::string &bad : {std::string(), std::string("a\0b", 3), std::string(kGraceMaxPassword + 1, 'a')})
        assert(b.post(501, 60, view(bad), 0) == kDenied && b.state == GraceBoard::kIdle);
    assert(b.post(0, 60, view(pw), 0) == kBadArgument && b.post(501, kGraceNever + 1u, view(pw), 0) == kBadArgument);

    assert(b.post(501, 60, view(pw), 0) == kOk && b.post(502, 60, view(pw), 0) == kBadArgument);
    assert(b.answer(b.request.id, kGraceVerified, 0) == kNotFound);  // nobody has taken it
    assert(b.take(r) && !std::memcmp(r.password, "right", 5) && r.uid == 501 && r.seconds == 60);
    assert(wiped(b.request.password, sizeof(b.request.password)));
    GraceRequest again{};
    assert(!b.take(again));
    assert(b.answer(r.id + 1, kGraceVerified, 0) == kNotFound && b.table.get(501) == 0);
    assert(b.answer(r.id, kGraceVerified, 0) == kOk && b.answer(r.id, kGraceVerified, 0) == kNotFound);
    assert(b.finish(kNotReady, 0) == kOk && b.table.get(501) == 60 && b.table.get(502) == 0 && b.table.get(0) == 0);
    assert(wiped(reinterpret_cast<uint8_t *>(&b.request), sizeof(b.request)));

    // Without a verdict of "verified" nothing changes, and it is never reported as success.
    for (const uint32_t verdict : {uint32_t(kGraceWrong), uint32_t(kGraceUnverified), 0u, 4u, UINT32_MAX}) {
        assert(b.post(501, 5, view(pw), 0) == kOk && b.take(r) && b.answer(r.id, verdict, 0) == kOk);
        assert(b.finish(kOk, 0) == (verdict == kGraceWrong ? kDenied : kNotReady) && b.table.get(501) == 60);
    }
    // The caller gave up, before and after the change was taken.
    assert(b.post(501, 5, view(pw), 0) == kOk && b.finish(kNotReady, 0) == kNotReady && !b.take(r));
    assert(b.post(501, 5, view(pw), 0) == kOk && b.take(r) && b.finish(kOk, 0) == kNotReady);
    assert(b.answer(r.id, kGraceVerified, 0) == kNotFound && b.table.get(501) == 60);
    const uint64_t old = r.id;
    assert(b.post(502, 7, view(pw), 0) == kOk && b.take(r) && b.answer(old, kGraceVerified, 0) == kNotFound);
    assert(b.answer(r.id, kGraceVerified, 0) == kOk && b.finish(kOk, 0) == kOk && b.table.get(502) == 7);
}

static void testLimiter() {
    static GraceBoard b{};
    GraceRequest r{};
    const std::string pw = "guess";
    for (unsigned i = 0; i < opd2515_sec::kFvFreeFailures; ++i) {
        assert(b.post(501, 5, view(pw), 100) == kOk && b.take(r) && b.answer(r.id, kGraceWrong, 100) == kOk);
        assert(b.finish(kOk, 100) == kDenied);
    }
    assert(b.post(501, 5, view(pw), 129) == kNotReady && b.state == GraceBoard::kIdle);
    assert(b.post(502, 5, view(pw), 129) == kOk && b.finish(kNotReady, 0) == kNotReady);  // others are not affected
    assert(b.post(501, 5, view(pw), 130) == kOk && b.take(r) && b.answer(r.id, kGraceVerified, 130) == kOk);
    assert(b.finish(kOk, 0) == kOk && b.post(501, 5, view(pw), 130) == kOk);
}

// Giving up before the answer is not a way around the delays.
static void testGivingUp() {
    static GraceBoard b{};
    GraceRequest r{};
    const std::string pw = "guess";
    // Nobody saw these passwords, so they do not count.
    for (unsigned i = 0; i < 20; ++i) assert(b.post(501, 5, view(pw), 100) == kOk && b.finish(kNotReady, 100) == kNotReady);
    for (unsigned i = 0; i < opd2515_sec::kFvFreeFailures; ++i) {
        assert(b.post(501, 5, view(pw), 100) == kOk && b.take(r) && b.finish(kNotReady, 100) == kNotReady);
        assert(b.answer(r.id, kGraceVerified, 100) == kNotFound && b.table.get(501) == 0);
    }
    assert(b.post(501, 5, view(pw), 129) == kNotReady && b.post(501, 5, view(pw), 130) == kOk);
}

static void testTable() {
    GraceTable t{};
    for (uint32_t uid = 1; uid <= GraceTable::kSlots; ++uid) assert(t.set(uid, uid * 10));
    assert(!t.set(1000, 1) && t.get(1000) == 0 && t.set(3, 0) && t.get(3) == 0 && t.get(32) == 320);
    assert(!t.set(0, 1) && !t.set(5, kGraceNever + 1u) && t.get(5) == 50);
}

static void testAcmPacket() {
    uint8_t handle[16], packet[opd2515_sec::kAcmGetDataPacket];
    std::memset(handle, 0xab, sizeof(handle));
    opd2515_sec::acmGetDataPacket(handle, opd2515_sec::kAcmSecurePassword, packet);
    const uint8_t header[8] = {0x44, 0x52, 0x43, 0x53, 0x29, 0, 0, 2}, tail[9] = {5};
    assert(!std::memcmp(packet, header, 8) && !std::memcmp(packet + 8, handle, 16) && !std::memcmp(packet + 24, tail, 9));
}

static const std::string kUuid = "01234567-89AB-CDEF-0123-456789ABCDEF", kOther = "11234567-89AB-CDEF-0123-456789ABCDEF";

static void testFile() {
    using namespace opd_screen_lock;
    Entries e;
    const Entries two = {{501, kUuid, 300}, {502, kOther, kGraceNever}};
    assert(parse(serialize(two), e) && e.size() == 2 && e[1].seconds == kGraceNever && serialize(e) == serialize(two));
    assert(parse(kHeader, e) && e.empty());
    const std::string h = kHeader;
    for (const std::string &bad : {std::string(), std::string("OPDScreenLockDelay 2\n"), h + "501", h + "0 " + kUuid + " 1\n",
                                   h + "501 " + kUuid + " 1", h + "501 " + kUuid + " 2147483648\n", h + "501 " + kUuid + " -1\n",
                                   h + "501 zz 1\n", h + "501 " + kUuid + " 1\n501 " + kUuid + " 2\n", h + "\n",
                                   h + "99999999999 " + kUuid + " 1\n"}) {
        e = two;
        assert(!parse(bad, e) && e.empty());
    }
    assert(with(two, {501, kUuid, 0})[0].seconds == 0 && with(two, {503, kUuid, 9}).size() == 3);
}

// opd-unlockd against the board of the kernel.
static void testTogether() {
    using namespace opd_screen_lock;
    static GraceBoard b{};
    std::string disk;
    bool diskFull = false, callerGone = false, directoryUp = true;
    std::map<uint32_t, std::string> uuids = {{501, kUuid}, {502, kOther}};
    Ops ops;
    ops.check = [&](uint32_t uid, const uint8_t *p, size_t n) {
        if (!directoryUp) return Check::unknown;
        return std::string(reinterpret_cast<const char *>(p), n) == "pw" + std::to_string(uid) ? Check::right : Check::wrong;
    };
    ops.uuid = [&](uint32_t uid) { return uuids.count(uid) ? uuids[uid] : std::string(); };
    ops.load = [&] { Entries e; parse(disk, e); return e; };
    ops.save = [&](const Entries &e) { if (diskFull) return false; disk = serialize(e); return true; };
    ops.answer = [&](uint64_t id, uint32_t a) {
        if (callerGone) (void)b.finish(kNotReady, 0);
        return b.answer(id, a, 0);
    };
    ops.restore = [&](uint32_t uid, uint32_t s) { return b.table.set(uid, s); };
    auto change = [&](uint32_t uid, uint32_t s, const std::string &pw, Outcome want) {
        GraceRequest r{};
        assert(b.post(uid, s, view(pw), 0) == kOk && b.take(r));
        assert(handle(r, ops) == want);
        return callerGone ? kNotReady : b.finish(kOk, 0);
    };
    assert(change(501, 300, "pw501", Outcome::changed) == kOk && b.table.get(501) == 300);
    const std::string good = disk;
    assert(change(501, 0, "pw502", Outcome::wrongPassword) == kDenied);  // the password of another account
    directoryUp = false;
    assert(change(501, 0, "pw501", Outcome::unchecked) == kNotReady);
    directoryUp = true;
    diskFull = true;
    assert(change(501, 0, "pw501", Outcome::notSaved) == kNotReady);
    diskFull = false;
    callerGone = true;
    assert(change(501, 0, "pw501", Outcome::tooLate) == kNotReady);
    callerGone = false;
    assert(disk == good && b.table.get(501) == 300);
    assert(change(502, kGraceNever, "pw502", Outcome::changed) == kOk);

    // Restart. The account that has taken over uid 502 does not get the value.
    b = {};
    assert(b.table.get(501) == 0);
    uuids[502] = kUuid;
    assert(restoreAll(ops) == 1 && b.table.get(501) == 300 && b.table.get(502) == 0);
}

int main() {
    testParse();
    testBoard();
    testLimiter();
    testGivingUp();
    testTable();
    testAcmPacket();
    testFile();
    testTogether();
    std::puts("PASS: keystore_grace_host_test (DER, one verified change at a time, back-off, ACM packet, file, restart)");
}
