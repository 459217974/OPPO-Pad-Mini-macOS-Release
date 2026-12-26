// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: locked login sessions. The state table, the board, the selectors with their callers, waiting and sysctls
// (Opd2515KeyStoreGrace.cpp over tests/host_shims_aks), passwords checked against the record and by opd-unlockd, the
// messages to the clients of AppleKeyStore, the timer of pending locks, and the call counts.
#include "host_shims_aks/AksHostKernel.h"

#include <cassert>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "../board/opd2515/package/Opd2515KeyStoreGrace.cpp"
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

// The record of every account holds the password "right", except uid 503: the disabled account fvtest, whose record
// holds "fvtest-password" and never matches (Opd2515ShadowHash.h). With gShadowMissing no account has a usable record.
// gShadowUid is the account of the last check: the only record that check reads.
constexpr uint32_t kFvtestUid = 503;
static bool gShadowMissing = true;
static std::atomic<unsigned> gShadowChecks{0};
static std::atomic<uint32_t> gShadowUid{0};
static std::function<void()> gDuringCheck;
extern "C" int32_t opd2515_shadow_check(uint32_t uid, const uint8_t *password, size_t length) {
    assert(uid && length);
    ++gShadowChecks;
    gShadowUid = uid;
    if (gDuringCheck) gDuringCheck();
    if (gShadowMissing) return opd2515_shadow::kShadowMissing;
    if (uid == kFvtestUid) return opd2515_shadow::kShadowWrong;
    return std::string(reinterpret_cast<const char *>(password), length) == "right" ? opd2515_shadow::kShadowMatch
                                                                                     : opd2515_shadow::kShadowWrong;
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
    gShadowMissing = false;
    caller = {501, true};
    assert(sessionState()[3] == 0 && enter() == kOkay);  // opd-unlockd has gone
    const unsigned atStart = gAks.messages;
    assert(setLevel(2) == 0 && gAks.messages == atStart + 1);
    assert(gAks.lastType == 0xe3ffd00d && gAks.lastArgument == 0xfffffffdu);  // -3: each listener's own session

    unsigned m = gAks.messages, checks = gShadowChecks;
    assert(lockNow() == kOkay && reported(-3) && gAks.messages == m + 1);
    assert(lockNow() == kOkay && gAks.messages == m + 1);  // locking a locked session changes nothing
    assert(unlock("wrong") == kDeniedError && enter() == kDeniedError && reported(-3) && gAks.messages == m + 1);
    assert(unlock("right") == kOkay && !reported(-3) && sessionState()[0] == 1 && gAks.messages == m + 2);
    assert(gShadowChecks == checks + 2);
    // A password is checked also while the session is open, and a wrong one is refused.
    assert(unlock("wrong") == kDeniedError && unlock("right") == kOkay && gAks.messages == m + 2);
    // Only the account of the session is checked. The password of the disabled account fvtest opens neither caoda's
    // session nor fvtest's own, and counts as a wrong password.
    assert(lockNow() == kOkay && unlock("fvtest-password") == kDeniedError && gShadowUid == 501 && reported(-3));
    assert(unlock("right") == kOkay && !reported(-3));
    caller = {0, false};
    assert(lockNow(-503) == kOkay && unlock("fvtest-password", -503) == kDeniedError && gShadowUid == kFvtestUid);
    assert(unlock("right", -503) == kDeniedError && reported(-503) && reported(-501) == false);
    caller = {kFvtestUid, true};
    assert(unlock("fvtest-password", -501) == kIOReturnNotPrivileged && unlock("fvtest-password") == kDeniedError);
    assert(gShadowUid == kFvtestUid && reported(-3));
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
    gDuringCheck = [] { assert(lockNow() == kOkay); };
    lockNow();
    gDuringCheck = [] {
        gDuringCheck = nullptr;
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
    checks = gShadowChecks;
    assert(tries == opd2515_sec::kFvFreeFailures && unlock("right") == kNotReadyError && gShadowChecks == checks);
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
    gShadowMissing = true;
    assert(lockNow() == kOkay && unlock("right") == kNotReadyError && reported(-3));
    Daemon d;
    d.start(0x4f504404);
    m = gAks.messages;
    assert(unlock("wrong") == kDeniedError && unlock("right") == kOkay && !reported(-3) && gAks.messages == m + 1);
    d.stop();
    gShadowMissing = false;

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

int main() {
    testTable();
    testKinds();
    testHandles();
    testSelectors();
    testDirect();
    testBootArgument();
    testDaemonProtocol();
    testCalls();
    std::puts("PASS: keystore_lock_host_test (delays, callers, checks against the record and by opd-unlockd, messages, "
              "timer, old and missing opd-unlockd, switch, default 2, counts)");
}
