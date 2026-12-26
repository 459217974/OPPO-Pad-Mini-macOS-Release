// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: locked login sessions. The state table, the board, the selectors with their callers, waiting and sysctls
// (Opd2515KeyStoreGrace.cpp over tests/host_shims_aks), passwords checked against the record of the session's account
// (Opd2515ShadowRecord.cpp over the same shims) and by opd-unlockd, the messages to the clients of AppleKeyStore, the
// timer of pending locks, and the call counts.
#include "host_shims_aks/AksHostKernel.h"
#include "host_shims_aks/AksHostRecord.h"

#include <algorithm>
#include <cassert>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../board/opd2515/package/Opd2515KeyStoreGrace.cpp"
#include "../board/opd2515/package/Opd2515ShadowRecord.cpp"
#include "OPDScreenLockDelay.h"
#include "Opd2515KeyStoreCalls.h"

using opd_host::caller;
using opd_host::clockMs;

constexpr IOReturn kOkay = 0, kUnsupportedError = hostError(0xe00002c7), kNotReadyError = hostError(0xe00002d8),
                   kDeniedError = hostError(0xe00002e2), kNotFoundError = hostError(0xe00002f0);

static std::string gAcmPassword;
extern "C" IOReturn opd2515_acm_copy_password(const uint8_t handle[16], uint8_t *out, size_t capacity, size_t *length) {
    assert(capacity >= gAcmPassword.size() && handle[0] == 0xab);
    std::memcpy(out, gAcmPassword.data(), gAcmPassword.size());
    *length = gAcmPassword.size();
    return gAcmPassword.empty() ? kDeniedError : kOkay;
}

// The records, written by Python's plistlib with sort_keys and a SALTED-SHA512-PBKDF2 entry of 1000 iterations:
// kCaodaHex is uid 501, name "caoda", [";ShadowHash;HASHLIST:<...>"], the password "right", salt[i] = 7 * i + 3.
// kRetiredHex is a disabled account: uid 503, name "retired", [";DisabledUser;", ";ShadowHash;HASHLIST:<...>"], a real
// hash of "retired-password", salt[i] = 11 * i + 5.
static const char kCaodaHex[] =
    "62706c6973743030d4010203040507090b5e536861646f7748617368446174615f101861757468656e7469636174696f6e5f617574686f72"
    "697479546e616d6553756964a1064f11011362706c6973743030d101025f101453414c5445442d5348413531322d50424b444632d3030405"
    "06070857656e74726f70795a697465726174696f6e735473616c744f1080be4954eee13597994d149f71f74c53a39e6c31d9b7db3beb7107"
    "e53f2f2ed6393f7fc3fdd681c7720b56376f3582ca80019c755d9eca48b3360a856eec0d9f64f0118a239cad4d78238f3ea1134eaaf9dbf5"
    "1fd983c30e24a717d7f3da4112824ff27aadd17f50089bc6b31d79582c06769921e7ad7a7a84109a5c63b72369c81103e84f1020030a1118"
    "1f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dc080b2229313c41c4c700000000000001010000000000000009000000"
    "000000000000000000000000eaa1085f102b3b536861646f77486173683b484153484c4953543a3c53414c5445442d5348413531322d5042"
    "4b4446323ea10a5563616f6461a10c53353031000800110020003b004000440046015d015f018d018f019501970000000000000201000000"
    "000000000d0000000000000000000000000000019b";
static const char kRetiredHex[] =
    "62706c6973743030d40102030405070a0c5e536861646f7748617368446174615f101861757468656e7469636174696f6e5f617574686f72"
    "697479546e616d6553756964a1064f11011362706c6973743030d101025f101453414c5445442d5348413531322d50424b444632d3030405"
    "06070857656e74726f70795a697465726174696f6e735473616c744f1080a31303c810c0163bd264efb78525e4fa765a4be98016e5a541e4"
    "bb235f3d4aadf96ca17cb764b36f18fcf5240dd6bef552cc9e34fbee2a60173e5af27b9050f2a1ee957a478378315b0af00c29374bc51819"
    "60e432eb36ee8ea4eb0484449f52d1e348a9bfe0ef0df8aa57b435f0d8132d276b6cc18cb695424dd3c63d34617b1103e84f102005101b26"
    "313c47525d68737e89949faab5c0cbd6e1ecf7020d18232e39444f5a080b2229313c41c4c700000000000001010000000000000009000000"
    "000000000000000000000000eaa208095e3b44697361626c6564557365723b5f102b3b536861646f77486173683b484153484c4953543a3c"
    "53414c5445442d5348413531322d50424b4446323ea10b5772657469726564a10d53353033000800110020003b004000440046015d016001"
    "6f019d019f01a701a90000000000000201000000000000000e000000000000000000000000000001ad";

static std::vector<uint8_t> hex(const char *text) {
    std::vector<uint8_t> out;
    for (size_t i = 0; text[i] && text[i + 1]; i += 2) {
        unsigned v = 0;
        std::sscanf(text + i, "%2x", &v);
        out.push_back(static_cast<uint8_t>(v));
    }
    return out;
}

// `record` with its one `from` replaced by `to` of the same length.
static std::vector<uint8_t> edited(const std::vector<uint8_t> &record, const std::string &from, const std::string &to) {
    assert(from.size() == to.size());
    const auto at = std::search(record.begin(), record.end(), from.begin(), from.end());
    assert(at != record.end() && std::search(at + 1, record.end(), from.begin(), from.end()) == record.end());
    std::vector<uint8_t> out = record;
    std::copy(to.begin(), to.end(), out.begin() + (at - record.begin()));
    return out;
}

static std::string recordPath(const std::string &name) {
    return "/private/var/db/dslocal/nodes/Default/users/" + name + ".plist";
}

static std::vector<std::unique_ptr<OSObject>> gObjects;
template <class T, class... A> static T *make(A &&...a) {
    gObjects.push_back(std::make_unique<T>(std::forward<A>(a)...));
    return static_cast<T *>(gObjects.back().get());
}
static OSDictionary *session(uint32_t uid, const std::string &name) {
    OSDictionary *d = make<OSDictionary>();
    d->entries = {{"kCGSSessionUserIDKey", make<OSNumber>(uid)}, {"kCGSSessionUserNameKey", make<OSString>(name)}};
    return d;
}
static OSArray *sessions(std::vector<OSObject *> entries) {
    OSArray *a = make<OSArray>();
    a->items = std::move(entries);
    return a;
}

// The records of caoda (501), other (502, the record of caoda with another uid and name) and retired (503).
static void installRecords() {
    const std::vector<uint8_t> caoda = hex(kCaodaHex);
    opd_host::files[recordPath("caoda")].bytes = caoda;
    opd_host::files[recordPath("other")].bytes = edited(edited(caoda, "caoda", "other"), "501", "502");
    opd_host::files[recordPath("retired")].bytes = hex(kRetiredHex);
}

// Whether the kernel reads records: the console sessions of 501 caoda, 502 other and 503 retired, or none, so that no
// record is read and every password goes to opd-unlockd.
static void useRecords(bool on) {
    static OSArray *const all = sessions({session(501, "caoda"), session(502, "other"), session(503, "retired")});
    opd_host::consoleUsers = on ? all : nullptr;
}

static int32_t check(uint32_t uid, const std::string &pw) {
    return opd2515_shadow_check(uid, reinterpret_cast<const uint8_t *>(pw.data()), pw.size());
}

static IOService gAks;

static IOReturn call(uint32_t selector, std::vector<uint64_t> in) {
    IOExternalMethodArguments args = {in.data(), static_cast<uint32_t>(in.size()), 0, nullptr, 7};
    return opd2515_grace_external_method(selector, &args);
}
static uint64_t handleOf(int32_t h) { return static_cast<uint32_t>(h); }
static IOReturn lockLater(int32_t h = -3) { return call(8, {handleOf(h)}); }
static IOReturn lockNow(int32_t h = -3) { return call(32, {handleOf(h)}); }
static IOReturn enter(int32_t h = -3) { return call(9, {handleOf(h), 0, 0, 0}); }
static IOReturn unlock(const std::string &pw, int32_t h = -3) {
    return call(9, {handleOf(h), reinterpret_cast<uint64_t>(pw.data()), pw.size(), 0});
}
static bool reported(int32_t h) {
    const uint64_t in = handleOf(h);
    const IOExternalMethodArguments args = {&in, 1, 0, nullptr, 1};
    return opd2515_lock_reported(&args);
}
static sysctl_oid *oid(const char *name) {
    for (sysctl_oid *o : hostOids) {
        if (o && !std::strcmp(o->oid_name, name)) return o;
    }
    std::abort();
}
static int setLevel(int value) {
    sysctl_oid *o = oid("opd2515_screen_lock");
    sysctl_req req = {&value, {}};
    return o->oid_handler(o, nullptr, 0, &req);
}
static std::vector<int> sessionState() {
    sysctl_oid *o = oid("opd2515_screen_lock_state");
    sysctl_req req = {};
    assert(o->oid_handler(o, nullptr, 0, &req) == 0);
    return {req.out, req.out + 4};
}
static void restoreSetting(uint32_t uid, uint32_t s) {
    const auto before = caller;
    caller = {0, false};
    assert(call(0x4f504403, {uid, s}) == kOkay);
    caller = before;
}

static void testTable() {
    LockTable t{};
    assert(t.state(501, 0) == kUnlocked && t.resume(501, 0) && !t.resume(0, 0));
    t.lock(501, 300, 1000);
    assert(t.state(501, 300999) == kPending && t.remaining(501, 300999) == 1 && t.state(502, 0) == kUnlocked);
    t.lock(501, 300, 200000);  // a second request does not start the delay again
    assert(t.state(501, 301000) == kLocked && t.remaining(501, 301000) == 0 && !t.resume(501, 301000));
    t.lock(501, 300, 302000);
    assert(t.state(501, 302000) == kLocked);
    t.lock(501, kNever, 302000);
    assert(t.state(501, 302000) == kLocked);  // "never" does not unlock
    assert(t.verified(501, t.lockId(501)) && t.state(501, 302000) == kUnlocked);
    t.lock(501, kNever, 302000);
    assert(t.state(501, UINT64_MAX) == kUnlocked);
    t.lock(501, 300, 400000);
    assert(t.resume(501, 500000) && t.state(501, UINT64_MAX) == kUnlocked);  // back in time: the delay is over
    t.lock(501, 300, 400000);
    t.lock(501, 0, 400001);
    assert(t.state(501, 400001) == kLocked);
    const uint64_t id = t.lockId(501);
    t.lock(501, 0, 400002);
    assert(!t.verified(501, id) && t.state(501, 400002) == kLocked);  // locked again while a password was checked
    t.lock(0, 0, 0);
    assert(t.state(0, 0) == kUnlocked);

    LockTable full{};
    for (uint32_t uid = 1; uid <= LockTable::kSlots; ++uid) full.lock(uid, 0, 0);
    full.lock(1000, 0, 0);
    assert(full.state(1000, 0) == kLocked && !full.resume(1000, 0) && full.state(0, 0) == kUnlocked);
    LockTable reuse{};
    for (uint32_t uid = 1; uid <= 200; ++uid) {
        reuse.lock(uid, 0, 0);
        assert(reuse.state(uid, 0) == kLocked && reuse.verified(uid, reuse.lockId(uid)));
    }
    assert(!reuse.full);
}

// An opd-unlockd that only takes changes gets those, and no unlock.
static void testKinds() {
    static GraceBoard b{};
    const Bytes pw = {reinterpret_cast<const uint8_t *>("right"), 5};
    GraceRequest r{};
    assert(b.postUnlock(501, pw, 0) == 0 && !b.take(r) && b.take(r, true) && r.kind == kGraceUnlock && r.seconds == 0);
    assert(b.answer(r.id, kGraceUnverified, 0) == 0 && b.finish(0, 0) == kNotReadyError);
    for (const bool any : {false, true}) {
        assert(b.post(501, 60, pw, 0) == 0 && b.take(r, any) && r.kind == kGraceChange && b.finish(0, 0) == kNotReadyError);
    }
    // A verified change of the setting does not unlock.
    b.lock.lock(501, 0, 0);
    assert(b.post(501, 60, pw, 0) == 0 && b.take(r) && b.answer(r.id, kGraceVerified, 0) == 0 && b.finish(0, 0) == 0);
    assert(b.lock.state(501, 0) == kLocked && b.table.get(501) == 60);
    // Locked again while opd-unlockd was checking.
    assert(b.postUnlock(501, pw, 0) == 0 && b.take(r, true));
    b.lock.lock(501, 0, 1);
    assert(b.answer(r.id, kGraceVerified, 0) == 0 && b.finish(0, 0) == kNotReadyError && b.lock.state(501, 1) == kLocked);
}

static void testHandles() {
    assert(handleUid(handleOf(-3), 501) == 501 && handleUid(static_cast<uint64_t>(int64_t(-3)), 501) == 501);
    assert(handleUid(handleOf(-501), 501) == 501 && handleUid(handleOf(-501), 0) == 501 && handleUid(handleOf(-3), 0) == 0);
    for (const int32_t h : {0, 1, -1, -2, -6, INT32_MAX}) assert(handleUid(handleOf(h), 501) == 0);
    assert(handleUid(handleOf(INT32_MIN), 0) == 0x80000000u);
    assert(mayUse(501, 501) && mayUse(501, 0) && mayUse(0, 501) && !mayUse(501, 502));
}

static opd_screen_lock::Ops ops(const std::string &right, unsigned &saves) {
    using namespace opd_screen_lock;
    Ops o;
    o.check = [right](uint32_t, const uint8_t *p, size_t n) {
        return std::string(reinterpret_cast<const char *>(p), n) == right ? Check::right : Check::wrong;
    };
    o.uuid = [](uint32_t) { return std::string("01234567-89AB-CDEF-0123-456789ABCDEF"); };
    o.load = [] { return Entries(); };
    o.save = [&saves](const Entries &) { return ++saves != 0; };
    o.answer = [](uint64_t id, uint32_t a) { return call(0x4f504402, {id, a}); };
    return o;
}

// opd-unlockd as a thread that takes with `selector`, until stop().
struct Daemon {
    unsigned saves = 0, seen = 0;
    std::string dropFor;  // takes this password and never answers
    std::thread thread;
    void start(uint32_t selector) {
        opd_host::aborting = false;
        thread = std::thread([this, selector] {
            caller = {0, false};
            const opd_screen_lock::Ops o = ops("right", saves);
            GraceRequest r{};
            for (;;) {
                const IOReturn rc = call(selector, {reinterpret_cast<uint64_t>(&r), sizeof(r)});
                if (rc != kOkay) {
                    assert(rc == kIOReturnAborted);
                    return;
                }
                ++seen;
                if (std::string(reinterpret_cast<const char *>(r.password), r.passwordLength) == dropFor) continue;
                opd_screen_lock::handle(r, o);
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    void stop() {
        opd_host::aborting = true;
        IOLockLock(gLock);
        IOLockWakeup(gLock, nullptr, false);
        IOLockUnlock(gLock);
        thread.join();
        opd_host::aborting = false;
    }
};

static void testSelectors() {
    // The level is 0 until the boot argument has been read.
    assert(lockNow() == kUnsupportedError && enter() == kOkay && unlock("wrong") == kOkay && call(12, {5, 0, 0, 0, 0}) == kOkay);
    opd2515_lock_publish(&gAks);
    opd2515_lock_publish(&gAks);
    assert(hostOids[1] && !hostOids[2] && gAks.retains == 1 && level() == kLockReported);
    // At level 1 the clients hear nothing: 7, 17 and 35 always report unlocked.
    assert(setLevel(1) == 0 && gAks.messages == 1);
    const unsigned level = static_cast<unsigned>(oid("opd2515_screen_lock")->oid_kind);
    const unsigned state = static_cast<unsigned>(oid("opd2515_screen_lock_state")->oid_kind);
    assert(!(level & CTLFLAG_ANYBODY) && (level & CTLFLAG_WR) && !(state & CTLFLAG_WR));
    assert((sessionState() == std::vector<int>{1, 0, 0, 0}));

    // Setting "at once".
    assert(enter() == kOkay && lockLater() == kOkay && enter() == kDeniedError && sessionState()[0] == 3);
    // Nobody can check the password: no success, and the answer does not take long.
    const auto began = std::chrono::steady_clock::now();
    assert(unlock("right") == kNotReadyError && sessionState()[0] == 3);
    assert(std::chrono::steady_clock::now() - began < std::chrono::milliseconds(20));
    assert(call(12, {5, 0, 0, 0, 0}) == kNotFoundError);

    Daemon d;
    d.start(0x4f504404);
    assert(sessionState()[3] == 1);
    assert(unlock("wrong") == kDeniedError && enter() == kDeniedError);
    assert(unlock("right") == kOkay && enter() == kOkay && sessionState()[0] == 1 && d.saves == 0);
    // Also while the session is open, a password is only accepted after a check.
    assert(unlock("wrong") == kDeniedError && sessionState()[0] == 1);

    // The login window (root) names the session.
    assert(lockNow() == kOkay);
    caller = {0, false};
    assert(unlock("wrong", -501) == kDeniedError && unlock("right", -501) == kOkay);
    // Root itself and the handles without a session have nothing to unlock, and that is not a success.
    assert(lockNow() == kOkay && enter() == kNotFoundError && unlock("right") == kNotFoundError && sessionState()[0] == 0);
    caller = {501, true};
    assert(enter() == kOkay && lockNow() == kOkay);
    for (const int32_t h : {0, 1, 5, -1, -2, -6}) assert(enter(h) == kNotFoundError && unlock("right", h) == kNotFoundError);
    assert(enter() == kDeniedError && unlock("right") == kOkay);

    // Others: another account, a program without the entitlement.
    caller = {502, true};
    assert(lockNow(-501) == kIOReturnNotPrivileged && unlock("right", -501) == kIOReturnNotPrivileged);
    caller = {501, false};
    const unsigned seen = d.seen;
    assert(lockNow() == kIOReturnNotPrivileged && enter() == kIOReturnNotPrivileged && unlock("right") == kIOReturnNotPrivileged);
    assert(call(0x4f504404, {0, sizeof(GraceRequest)}) == kIOReturnNotPrivileged && d.seen == seen);
    caller = {501, true};

    // Arguments.
    const std::string pw = "right", longest(kGraceMaxPassword + 1, 'a');
    const uint64_t at = reinterpret_cast<uint64_t>(pw.data());
    assert(call(8, {}) == kIOReturnBadArgument && call(9, {handleOf(-3)}) == kIOReturnBadArgument);
    assert(call(9, {handleOf(-3), 0, 5, 0}) == kIOReturnBadArgument && call(9, {handleOf(-3), 1, 5, 0}) == kIOReturnVMError);
    assert(call(9, {handleOf(-3), at, 0, 0}) == kDeniedError && unlock(longest) == kDeniedError);
    assert(call(9, {handleOf(-3), at, 5, 1}) == kIOReturnBadArgument);

    // The password from an ACM context.
    const std::vector<uint8_t> acm(16, 0xab);
    assert(lockNow() == kOkay);
    const std::vector<uint64_t> viaAcm = {handleOf(-3), reinterpret_cast<uint64_t>(acm.data()), 16, 1};
    assert(call(9, viaAcm) == kDeniedError && enter() == kDeniedError);
    gAcmPassword = "right";
    assert(call(9, viaAcm) == kOkay && enter() == kOkay);

    // Delays, with time asleep.
    restoreSetting(501, 300);
    assert(lockLater() == kOkay && (sessionState() == std::vector<int>{2, 300, 300, 1}) && enter() == kOkay);
    assert(sessionState()[0] == 1 && lockLater() == kOkay);
    clockMs += 299999;
    assert(sessionState()[1] == 1);
    clockMs += 1;
    assert(sessionState()[0] == 3 && enter() == kDeniedError && unlock("right") == kOkay);
    assert(lockLater() == kOkay && lockNow() == kOkay && enter() == kDeniedError && unlock("right") == kOkay);
    restoreSetting(501, 0x7fffffff);
    assert(lockLater() == kOkay);
    clockMs += 1000ull * 3600 * 24 * 365;
    assert(enter() == kOkay && lockNow() == kOkay && enter() == kDeniedError);

    // 7, 17 and 35.
    assert(!reported(-3) && setLevel(2) == 0 && reported(-3) && !reported(0) && !reported(-6));
    caller = {0, false};
    assert(reported(-501) && !reported(-3) && !reported(-502));
    caller = {502, true};
    assert(!reported(-3) && reported(-501));  // reading needs no right
    caller = {501, true};

    // The switch.
    assert(setLevel(3) == EINVAL && setLevel(-1) == EINVAL && reported(-3));
    assert(setLevel(0) == 0 && !reported(-3) && enter() == kOkay && lockNow() == kUnsupportedError);
    assert((sessionState() == std::vector<int>{0, 0, 0, 0}) && unlock("wrong") == kOkay);
    assert(setLevel(1) == 0 && enter() == kOkay && lockNow() == kOkay && enter() == kDeniedError);

    // opd-unlockd takes the password and does not answer: it counts as wrong and the session stays locked.
    d.dropFor = "slow";
    assert(unlock("slow") == kNotReadyError && enter() == kDeniedError && unlock("right") == kOkay);

    // Guessing. Other accounts and the setting are not held up.
    assert(lockNow() == kOkay);
    unsigned tries = 0;
    while (unlock("guess") == kDeniedError) assert(++tries < 20);
    assert(tries == opd2515_sec::kFvFreeFailures && unlock("right") == kNotReadyError);
    caller = {502, true};
    assert(unlock("right") == kOkay);
    caller = {501, true};
    clockMs += 30000;
    assert(unlock("right") == kOkay && enter() == kOkay);
    // Any program can make securityd try passwords. That does not hold up the lock screen, nor the other way round.
    assert(lockNow() == kOkay);
    const opd_host::Caller applekeystored = {0, true, false};
    caller = applekeystored;
    for (tries = 0; unlock("guess", -501) == kDeniedError; ++tries) assert(tries < 20);
    assert(tries == opd2515_sec::kFvFreeFailures && unlock("right", -501) == kNotReadyError);
    caller = {501, true};
    assert(enter() == kDeniedError && unlock("right") == kOkay && enter() == kOkay);
    d.stop();

    // opd-unlockd hangs: only the first unlock waits for it. The next ones fail at once until it is back.
    std::atomic<bool> hang{true};
    std::thread stuck([&] {
        caller = {0, false};
        GraceRequest r{};
        assert(call(0x4f504404, {reinterpret_cast<uint64_t>(&r), sizeof(r)}) == kOkay);
        while (hang) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(call(0x4f504402, {r.id, kGraceVerified}) == kNotFoundError);
    });
    while (sessionState()[3] == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    // A second caller queues up behind the first and is not posted.
    assert(lockNow() == kOkay);
    const uint64_t posted = gBoard.lastId;
    std::thread second([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        assert(unlock("right") == kNotReadyError);
    });
    assert(unlock("right") == kNotReadyError);
    second.join();
    assert(sessionState()[3] == 0 && unlock("right") == kNotReadyError && gBoard.lastId == posted + 1);
    hang = false;
    stuck.join();
    assert(enter() == kDeniedError);  // the late answer changed nothing
    d.start(0x4f504404);
    assert(sessionState()[3] == 1 && unlock("right") == kOkay && enter() == kOkay);
    d.stop();

    // opd-unlockd has gone.
    assert(lockNow() == kOkay && sessionState()[3] == 0 && unlock("right") == kNotReadyError);
    // One that only knows changes never gets an unlock, so it cannot store one as a setting.
    Daemon old;
    old.start(0x4f504401);
    assert(unlock("right") == kNotReadyError && old.seen == 0 && old.saves == 0);
    old.stop();
    // After an update or a restart of opd-unlockd the same password works.
    Daemon again;
    again.start(0x4f504404);
    assert(unlock("right") == kOkay && enter() == kOkay);
    again.stop();
    assert(opd_host::liveObjects == 0);
}

// The kernel checks the password against the account's record: no opd-unlockd needed. Every change of the state is
// announced at level 2.
static void testDirect() {
    useRecords(true);
    caller = {501, true};
    assert(sessionState()[3] == 0 && enter() == kOkay);  // opd-unlockd has gone
    const unsigned atStart = gAks.messages;
    assert(setLevel(2) == 0 && gAks.messages == atStart + 1);
    assert(gAks.lastType == 0xe3ffd00d && gAks.lastArgument == 0xfffffffdu);  // -3: each listener's own session

    unsigned m = gAks.messages, checks = opd_host::consoleReads;
    assert(lockNow() == kOkay && reported(-3) && gAks.messages == m + 1);
    assert(lockNow() == kOkay && gAks.messages == m + 1);  // locking a locked session changes nothing
    assert(unlock("wrong") == kDeniedError && enter() == kDeniedError && reported(-3) && gAks.messages == m + 1);
    assert(unlock("right") == kOkay && !reported(-3) && sessionState()[0] == 1 && gAks.messages == m + 2);
    assert(opd_host::consoleReads == checks + 2);
    // A password is checked also while the session is open, and a wrong one is refused.
    assert(unlock("wrong") == kDeniedError && unlock("right") == kOkay && gAks.messages == m + 2);
    // Only the account of the session is checked: the password of the disabled account is a wrong password of caoda's,
    // and only caoda's record is read.
    opd_host::opened.clear();
    assert(lockNow() == kOkay && unlock("retired-password") == kDeniedError && reported(-3));
    assert(opd_host::opened == std::vector<std::string>{recordPath("caoda")});
    assert(unlock("right") == kOkay && !reported(-3));
    // The disabled account's own password, which the hash in its record matches (testSessionRecord), does not open it
    // and counts as a wrong password: after kFvFreeFailures of them the account waits, and no record is read meanwhile.
    caller = {0, false};
    assert(lockNow(-503) == kOkay);
    opd_host::opened.clear();
    checks = opd_host::consoleReads;
    unsigned denied = 0;
    while (unlock("retired-password", -503) == kDeniedError) assert(++denied < 20);
    assert(denied == opd2515_sec::kFvFreeFailures && opd_host::consoleReads == checks + denied);
    assert(opd_host::opened == std::vector<std::string>(denied, recordPath("retired")));
    assert(unlock("retired-password", -503) == kNotReadyError && opd_host::consoleReads == checks + denied);
    assert(reported(-503) && !reported(-501));
    // The account itself cannot name caoda's session, and waits as well.
    caller = {503, true};
    assert(unlock("retired-password", -501) == kIOReturnNotPrivileged && unlock("retired-password") == kNotReadyError);
    assert(opd_host::consoleReads == checks + denied && reported(-3));
    caller = {501, true};
    assert(!reported(-3));

    // The login window (root) names the session; the password from an ACM context.
    caller = {0, false};
    assert(lockNow(-501) == kOkay && reported(-501) && unlock("wrong", -501) == kDeniedError);
    assert(unlock("right", -501) == kOkay && !reported(-501));
    caller = {501, true};
    const std::vector<uint8_t> acm(16, 0xab);
    const std::vector<uint64_t> viaAcm = {handleOf(-3), reinterpret_cast<uint64_t>(acm.data()), 16, 1};
    gAcmPassword = "right";
    assert(lockNow() == kOkay && call(9, viaAcm) == kOkay && enter() == kOkay);

    // Locked again while the password was checked: the check does not undo the later lock.
    assert(lockNow() == kOkay);
    opd_host::onConsoleUsers = [] { assert(lockNow() == kOkay); };
    lockNow();
    opd_host::onConsoleUsers = [] {
        opd_host::onConsoleUsers = nullptr;
        IOLockLock(gLock);
        gBoard.lock.lock(501, 0, clockMs);  // a new lock request
        IOLockUnlock(gLock);
    };
    assert(unlock("right") == kNotReadyError && enter() == kDeniedError && unlock("right") == kOkay);

    // A pending lock takes effect when its time has come, announced by the timer.
    restoreSetting(501, 60);
    const unsigned armed = opd_host::expiry.armed;
    m = gAks.messages;
    assert(lockLater() == kOkay && sessionState()[0] == 2 && opd_host::expiry.armed > armed && gAks.messages == m + 1);
    assert(enter() == kOkay && sessionState()[0] == 1 && gAks.messages == m + 2);  // back before the time
    assert(lockLater() == kOkay && gAks.messages == m + 3);
    clockMs += 59999;
    opd_host::expiry.func(nullptr, nullptr);
    assert(!reported(-3) && gAks.messages == m + 3);  // too early: nothing changes
    clockMs += 1;
    opd_host::expiry.func(nullptr, nullptr);
    assert(gAks.messages == m + 4 && reported(-3) && enter() == kDeniedError);
    assert(unlock("right") == kOkay && gAks.messages == m + 5);
    // Without the timer, as after sleep, the first query settles the state and announces it.
    assert(lockLater() == kOkay);
    clockMs += 60000;
    m = gAks.messages;
    assert(reported(-3) && gAks.messages == m + 1 && unlock("right") == kOkay);
    restoreSetting(501, 0);

    // Guessing: the same counts and delays as with opd-unlockd, separately for each origin. No hash is computed while
    // an account waits. The guesses of other programs in testSelectors still count until a right password.
    const opd_host::Caller applekeystored = {0, true, false};
    clockMs += 900000;
    caller = applekeystored;
    assert(unlock("right", -501) == kOkay);
    caller = {501, true};
    assert(lockNow() == kOkay);
    unsigned tries = 0;
    while (unlock("guess") == kDeniedError) assert(++tries < 20);
    checks = opd_host::consoleReads;
    assert(tries == opd2515_sec::kFvFreeFailures && unlock("right") == kNotReadyError && opd_host::consoleReads == checks);
    caller = {502, true};
    assert(unlock("right") == kOkay);
    caller = applekeystored;
    for (tries = 0; unlock("guess", -501) == kDeniedError; ++tries) assert(tries < 20);
    assert(tries == opd2515_sec::kFvFreeFailures && unlock("right", -501) == kNotReadyError);
    caller = {501, true};
    clockMs += 30000;
    assert(unlock("right") == kOkay && enter() == kOkay);
    caller = applekeystored;
    assert(unlock("right", -501) == kOkay);
    caller = {501, true};

    // An account without a usable record waits for opd-unlockd.
    useRecords(false);
    assert(lockNow() == kOkay && unlock("right") == kNotReadyError && reported(-3));
    Daemon d;
    d.start(0x4f504404);
    m = gAks.messages;
    assert(unlock("wrong") == kDeniedError && unlock("right") == kOkay && !reported(-3) && gAks.messages == m + 1);
    d.stop();
    useRecords(true);

    // Level 1: the same checks, and no messages. Leaving level 2 and coming back are news.
    m = gAks.messages;
    assert(setLevel(1) == 0 && gAks.messages == m + 1);
    assert(lockNow() == kOkay && unlock("right") == kOkay && gAks.messages == m + 1);
    assert(setLevel(0) == 0 && setLevel(1) == 0 && gAks.messages == m + 1);
    assert(setLevel(2) == 0 && gAks.messages == m + 2);
    assert(opd_host::liveObjects == 0);
}

static void testBootArgument() {
    opd_host::hasBootArgument = false;
    gLevelOid = gStateOid = {};
    std::memset(hostOids, 0, sizeof(hostOids));
    opd2515_lock_publish(&gAks);
    assert(level() == kLockReported);  // the default: 7, 17 and 35 report a locked session
    opd_host::hasBootArgument = true;
    const std::pair<unsigned, int> cases[] = {{0, 0}, {1, 1}, {2, 2}, {9, 2}};
    for (const auto &[given, want] : cases) {
        opd_host::bootArgument = given;
        gLevelOid = gStateOid = {};
        std::memset(hostOids, 0, sizeof(hostOids));
        opd2515_lock_publish(&gAks);
        assert(static_cast<int>(level()) == want);
    }
}

static void testDaemonProtocol() {
    using namespace opd_screen_lock;
    assert(nextTakeSelector(kSelGraceTakeAny, kUnsupportedError, kUnsupportedError) == kSelGraceTake);
    assert(!nextTakeSelector(kSelGraceTake, kUnsupportedError, kUnsupportedError));
    assert(!nextTakeSelector(kSelGraceTakeAny, kIOReturnNotPrivileged, kUnsupportedError));
    // A request of a kind that is not known is neither stored nor confirmed.
    GraceRequest r{};
    r.uid = 501;
    r.passwordLength = 5;
    r.kind = 2;
    std::memcpy(r.password, "right", 5);
    unsigned saves = 0;
    uint32_t answered = 0;
    Ops o = ops("right", saves);
    o.answer = [&](uint64_t, uint32_t a) { answered = a; return 0; };
    assert(handle(r, o) == Outcome::unchecked && answered == kGraceUnverified && saves == 0);
    r.kind = kGraceUnlock;
    assert(handle(r, o) == Outcome::unlocked && answered == kGraceVerified && saves == 0);
    r.kind = kGraceChange;
    assert(handle(r, o) == Outcome::changed && saves == 1);
}

static void testCalls() {
    using namespace opd2515_aks;
    static CallCounts c{};
    std::vector<char> out(kCallText, 'x');
    assert(formatCalls(c, out.data(), out.size(), std::snprintf) == 0 && !out[0]);
    c.add(9, 0);
    c.add(9, static_cast<int32_t>(0xe00002e2));
    c.add(9, 0);
    c.add(0x4f504401, 0);
    c.add(0x4f504404, 0);
    c.add(176, 1);
    c.add(UINT32_MAX, 2);
    formatCalls(c, out.data(), out.size(), std::snprintf);
    assert(std::string(out.data()) == "9 3 1 0xe00002e2\nopd1 1 0 0x0\nopd4 1 0 0x0\nother 2 2 0x2\n");
    for (CallCounts::Slot &s : c.slots) s = {UINT32_MAX, UINT32_MAX, -1};
    const size_t n = formatCalls(c, out.data(), out.size(), std::snprintf);
    assert(n < out.size() && !out[n] && std::string(out.data(), n).find("\nother 4294967295 ") != std::string::npos);
}

// The record of the one console session of a uid: IOConsoleUsers names the account, users/<name>.plist alone is read, and
// its uid must be the session's. Anything else is missing, and the password goes to opd-unlockd.
static void testSessionRecord() {
    using namespace opd2515_shadow;
    char path[sizeof(RecordWork::path)];
    opd_host::consoleUsers = nullptr;
    assert(!sessionRecordPath(501, path) && check(501, "right") == kShadowMissing);

    opd_host::consoleUsers = sessions({session(501, "caoda"), session(503, "retired")});
    assert(sessionRecordPath(501, path) && path == recordPath("caoda"));
    assert(sessionRecordPath(503, path) && path == recordPath("retired") && !sessionRecordPath(502, path));
    opd_host::opened.clear();
    assert(check(501, "right") == kShadowMatch && check(501, "wrong") == kShadowWrong);
    assert(check(501, "retired-password") == kShadowWrong && check(502, "right") == kShadowMissing);
    assert(opd_host::opened == std::vector<std::string>(3, recordPath("caoda")));
    // The disabled account: its own password is wrong, though the hash matches it once the tag is gone.
    assert(check(503, "retired-password") == kShadowWrong && check(503, "right") == kShadowWrong);
    opd_host::File &retired = opd_host::files[recordPath("retired")];
    const std::vector<uint8_t> disabled = retired.bytes;
    retired.bytes = edited(disabled, ";DisabledUser;", ";EnabledUser_;");
    assert(check(503, "retired-password") == kShadowMatch && check(503, "right") == kShadowWrong);
    retired.bytes = disabled;

    // Not exactly one session of the uid.
    for (OSArray *users : {sessions({}), sessions({session(501, "caoda"), session(501, "other")}),
                           sessions({session(501, "caoda"), session(501, "caoda")}), sessions({session(502, "caoda")})}) {
        opd_host::consoleUsers = users;
        opd_host::opened.clear();
        assert(!sessionRecordPath(501, path) && check(501, "right") == kShadowMissing && opd_host::opened.empty());
    }
    // Entries that are not sessions of the uid with a name.
    OSDictionary *noUid = make<OSDictionary>(), *numberName = make<OSDictionary>(), *noName = make<OSDictionary>();
    noUid->entries = {{"kCGSSessionUserNameKey", make<OSString>("caoda")}};
    numberName->entries = {{"kCGSSessionUserIDKey", make<OSNumber>(501)}, {"kCGSSessionUserNameKey", make<OSNumber>(1)}};
    noName->entries = {{"kCGSSessionUserIDKey", make<OSNumber>(501)}};
    opd_host::consoleUsers = sessions({make<OSString>("caoda"), noUid, numberName});
    assert(!sessionRecordPath(501, path));
    opd_host::consoleUsers = sessions({noName});
    assert(!sessionRecordPath(501, path));
    opd_host::consoleUsers = sessions({noUid, session(501, "caoda")});
    assert(sessionRecordPath(501, path) && path == recordPath("caoda"));
    // Names that are not a record's file name; the longest one fills the path.
    const std::string longest(kMaxRecordName, 'a');
    for (const std::string &name : {std::string(), std::string(".hidden"), std::string("../caoda"), std::string("a/b"),
                                   std::string("ca oda"), longest + "a"}) {
        opd_host::consoleUsers = sessions({session(501, name)});
        assert(!sessionRecordPath(501, path));
    }
    opd_host::consoleUsers = sessions({session(501, longest)});
    assert(sessionRecordPath(501, path) && path == recordPath(longest) && std::strlen(path) + 1 == sizeof(path));

    // The record that the session names belongs to another uid.
    opd_host::consoleUsers = sessions({session(501, "other")});
    opd_host::opened.clear();
    assert(check(501, "right") == kShadowMissing && opd_host::opened == std::vector<std::string>{recordPath("other")});
    // Files that are not root's own regular files of at most kMaxRecordBytes, and no file.
    opd_host::consoleUsers = sessions({session(501, "caoda")});
    opd_host::File &caoda = opd_host::files[recordPath("caoda")];
    const opd_host::File saved = caoda;
    const auto missingWith = [&](const std::function<void(opd_host::File &)> &change) {
        change(caoda);
        const bool missing = check(501, "right") == kShadowMissing;
        caoda = saved;
        return missing;
    };
    assert(missingWith([](opd_host::File &f) { f.owner = 501; }) && missingWith([](opd_host::File &f) { f.mode = 0620; }));
    assert(missingWith([](opd_host::File &f) { f.mode = 0602; }) && missingWith([](opd_host::File &f) { f.regular = false; }));
    assert(missingWith([](opd_host::File &f) { f.bytes.resize(kMaxRecordBytes + 1); }));
    assert(missingWith([](opd_host::File &f) { f.bytes.clear(); }));
    assert(!missingWith([](opd_host::File &f) { f.mode = 0644; }) && check(501, "right") == kShadowMatch);
    opd_host::consoleUsers = sessions({session(501, "nobody")});
    assert(check(501, "right") == kShadowMissing);
    opd_host::consoleUsers = nullptr;
    assert(opd_host::openVnodes == 0 && opd_host::liveObjects == 0);
}

int main() {
    installRecords();
    testSessionRecord();
    testTable();
    testKinds();
    testHandles();
    testSelectors();
    testDirect();
    testBootArgument();
    testDaemonProtocol();
    testCalls();
    std::puts("PASS: keystore_lock_host_test (session records, delays, callers, checks against the record and by "
              "opd-unlockd, disabled accounts, messages, timer, old and missing opd-unlockd, switch, default 2, counts)");
}
