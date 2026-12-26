// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// OPPO Pad Mini (OPD2515): "Require password after display is turned off" and the locked state of a login session for
// AppleKeyStore.
//
// The password of an unlock is checked here, against the account's local record (Opd2515ShadowRecord.cpp), one at a
// time. Only for an account whose record has no usable hash it goes to opd-unlockd, as a change of the setting does:
// opd-unlockd waits here, checks the password with OpenDirectory, stores a changed value and answers. Without a password,
// with a wrong one, or when nobody could check it, nothing changes and a locked session stays locked. A root process may
// answer and restore; it could replace opd-unlockd too.
// Passwords are never logged, and every buffer that held one is wiped.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "Opd2515AccountCredential.h"
#include "Opd2515KeyStoreGrace.h"
#include "Opd2515KeyStoreGraceService.h"
#include "Opd2515ShadowHash.h"

using namespace opd2515_grace;
using opd2515_sec::wipe;

namespace {

// How long a caller waits until opd-unlockd takes a request, and until it answers.
struct Patience {
    uint32_t take, answer;  // seconds
};
constexpr Patience kChangePatience = {3, 15};
constexpr Patience kUnlockPatience = {2, 8};  // the lock screen of loginwindow stands still meanwhile
// opd-unlockd is back in kSelGraceTakeAny right after each answer. Without it an unlock fails at once, and so it does after
// a request that it left unanswered, until it is back: loginwindow makes several unlocks in a row.
constexpr uint64_t kCheckerSeconds = 20;

IOLock *gLock;       // guards everything below but gLevel, gService and gExpiry
GraceBoard gBoard;
uint32_t gCheckers;      // threads in kSelGraceTakeAny
uint64_t gCheckerTook;   // seconds(), 0: it has gone or does not answer
uint32_t gLevel = kLockIgnored;  // LockLevel
IOLock *gCheckLock;      // one password checked against a record at a time; taken before gLock
IOService *gService;     // AppleKeyStore, whose clients hear of changes
thread_call_t gExpiry;   // makes a pending lock take effect when its time has come

bool lockOnce(IOLock *&slot) {
    IOLock *lock = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *fresh = IOLockAlloc();
        if (!fresh) return false;
        if (__atomic_compare_exchange_n(&slot, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lock = fresh;
        } else {
            IOLockFree(fresh);
        }
    }
    IOLockLock(lock);
    return true;
}

bool lockBoard() { return lockOnce(gLock); }

uint64_t milliseconds() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / NSEC_PER_MSEC;
}

uint64_t seconds() { return milliseconds() / 1000; }

uint32_t level() { return __atomic_load_n(&gLevel, __ATOMIC_ACQUIRE); }

bool checkerPresent() { return gCheckers || (gCheckerTook && seconds() - gCheckerTook <= kCheckerSeconds); }

uint64_t deadlineAfter(uint32_t s) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(s, NSEC_PER_SEC, &deadline);
    return deadline;
}

void changed() { IOLockWakeup(gLock, &gBoard, false); }  // everybody looks at the state again

// The board is locked and `before` is LockTable::changes from before a change. Arms the timer for the next pending lock
// and tells whether the clients have to hear of a change.
bool settled(uint32_t before) {
    const uint64_t next = gBoard.lock.nextDeadline(milliseconds());
    if (next && gExpiry) {
        uint64_t deadline = 0;
        if (next <= UINT32_MAX) clock_interval_to_deadline(static_cast<uint32_t>(next), NSEC_PER_MSEC, &deadline);
        else clock_interval_to_deadline(static_cast<uint32_t>((next + 999) / 1000), NSEC_PER_SEC, &deadline);
        thread_call_enter_delayed(gExpiry, deadline);
    }
    return gBoard.lock.changes != before;
}

// The board is not locked.
void notify() {
    IOService *service = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
    if (!service) return;
    const uint32_t handle = static_cast<uint32_t>(kSessionKeybag);
    service->messageClients(kLockStateChanged, reinterpret_cast<void *>(static_cast<uintptr_t>(handle)), 0);
}

// Only 7, 17 and 35 at level 2 report the state, so only then is a change news.
void announce() {
    if (level() == kLockReported) notify();
}

// The timer is not exact: it runs on a clock that stops during sleep. Every query and every unlock settles the state too.
void expire(thread_call_param_t, thread_call_param_t) {
    if (!lockBoard()) return;
    const uint32_t before = gBoard.lock.changes;
    gBoard.lock.settle(milliseconds());
    const bool news = settled(before);
    IOLockUnlock(gLock);
    if (news) announce();
}

// The board is locked. Returns false when the deadline has passed or the thread is being terminated.
bool waitChange(uint64_t deadline, int32_t &rc) {
    const int woken = deadline ? IOLockSleepDeadline(gLock, &gBoard, deadline, THREAD_ABORTSAFE)
                               : IOLockSleep(gLock, &gBoard, THREAD_ABORTSAFE);
    if (woken == THREAD_AWAKENED) return true;
    rc = woken == THREAD_TIMED_OUT ? kNotReady : static_cast<int32_t>(kIOReturnAborted);
    return false;
}

IOReturn request(Origin from, uint32_t uid, uint32_t value, const Bytes &password) {
    if (!lockBoard()) return kIOReturnNoMemory;
    const Patience patience = from == kFromSettings ? kChangePatience : kUnlockPatience;
    int32_t rc = from != kFromSettings && !checkerPresent() ? kNotReady : kOk;
    const uint64_t idleBy = deadlineAfter(patience.answer);
    while (rc == kOk && gBoard.state != GraceBoard::kIdle && waitChange(idleBy, rc)) {}
    if (rc == kOk && from != kFromSettings && !checkerPresent()) rc = kNotReady;  // the request before was not answered
    if (rc == kOk) rc = gBoard.post(from, uid, value, password, seconds());
    if (rc == kOk) {
        changed();
        const uint64_t takeBy = deadlineAfter(patience.take), answerBy = deadlineAfter(patience.answer);
        while (gBoard.state != GraceBoard::kDone &&
               waitChange(gBoard.state == GraceBoard::kPosted ? takeBy : answerBy, rc)) {}
        if (rc == kNotReady && gBoard.state != GraceBoard::kDone) gCheckerTook = 0;  // the deadline has passed
        rc = gBoard.finish(rc, seconds());
        changed();
    }
    IOLockUnlock(gLock);
    return rc;
}

struct SetWork {
    uint8_t request[kMaxSetRequest];
    uint8_t fromAcm[opd2515_sec::kAcmMaxPassword];
};

IOReturn setConfiguration(const IOExternalMethodArguments *args, SetWork &work) {
    if (args->scalarInputCount != 3 || !args->scalarInput || args->scalarOutputCount || args->structureInputSize ||
        args->structureInputDescriptor) return kIOReturnBadArgument;
    if (static_cast<int32_t>(args->scalarInput[0]) != kSessionKeybag) return kUnsupported;
    const uint64_t address = args->scalarInput[1], length = args->scalarInput[2];
    if (!address || !length || length > sizeof(work.request)) return kIOReturnBadArgument;
    if (copyin(static_cast<user_addr_t>(address), work.request, static_cast<size_t>(length))) return kIOReturnVMError;

    SetRequest set;
    const int32_t rc = parseSet({work.request, static_cast<size_t>(length)}, set);
    if (rc != kOk) return rc;
    if (set.acm.data) {
        size_t n = 0;
        const IOReturn read = opd2515_acm_copy_password(set.acm.data, work.fromAcm, sizeof(work.fromAcm), &n);
        if (read != kIOReturnSuccess) return read;
        set.password = {work.fromAcm, n};
    }
    const uid_t uid = kauth_cred_getuid(kauth_cred_get());
    if (!uid || !set.password.data) return kDenied;  // root has no login password here
    return request(kFromSettings, uid, set.seconds, set.password);
}

bool entitled(const char *name) {
    OSObject *value = IOUserClient::copyClientEntitlement(current_task(), name);
    const bool granted = value == kOSBooleanTrue;
    OSSafeReleaseNULL(value);
    return granted;
}

// loginwindow, applekeystored, keybagd and sharingd have this entitlement. Others could lock the session or try passwords.
bool mayLock() { return kauth_cred_issuser(kauth_cred_get()) || entitled("com.apple.keystore.device"); }

// Of the programs above, only loginwindow has this one.
Origin unlockOrigin() { return entitled("com.apple.keystore.config.set") ? kFromLockScreen : kFromOthers; }

// Against the account's record. Only an account without a usable hash there waits for opd-unlockd.
IOReturn checkUnlock(Origin from, uint32_t uid, const Bytes &password) {
    if (!opd2515_sec::isPassword(password) || password.size > kGraceMaxPassword) return kDenied;
    if (!lockOnce(gCheckLock)) return kIOReturnNoMemory;
    if (!lockBoard()) {
        IOLockUnlock(gCheckLock);
        return kIOReturnNoMemory;
    }
    DirectCheck check = {};
    int32_t rc = gBoard.beginCheck(from, uid, seconds(), check);
    IOLockUnlock(gLock);
    int32_t verdict = opd2515_shadow::kShadowMissing;
    bool news = false;
    if (rc == kOk) verdict = opd2515_shadow_check(uid, password.data, password.size);
    if (rc == kOk && verdict != opd2515_shadow::kShadowMissing) {
        IOLockLock(gLock);
        const uint32_t before = gBoard.lock.changes;
        rc = gBoard.endCheck(check, verdict == opd2515_shadow::kShadowMatch, seconds());
        news = settled(before);
        IOLockUnlock(gLock);
    }
    IOLockUnlock(gCheckLock);
    if (news) announce();
    if (rc == kOk && verdict == opd2515_shadow::kShadowMissing) return request(from, uid, 0, password);
    return rc;
}

struct UnlockWork {
    uint8_t secret[kGraceMaxPassword];
    uint8_t fromAcm[opd2515_sec::kAcmMaxPassword];
};

IOReturn unlockWithSecret(const IOExternalMethodArguments *args, uint32_t uid, UnlockWork &work) {
    const uint64_t address = args->scalarInput[1], length = args->scalarInput[2];
    if (!length || length > sizeof(work.secret)) return kDenied;
    if (copyin(static_cast<user_addr_t>(address), work.secret, static_cast<size_t>(length))) return kIOReturnVMError;
    Bytes password = {work.secret, static_cast<size_t>(length)};
    if (args->scalarInput[3]) {
        if (length != opd2515_sec::kAcmHandleBytes) return kIOReturnBadArgument;
        size_t n = 0;
        const IOReturn read = opd2515_acm_copy_password(work.secret, work.fromAcm, sizeof(work.fromAcm), &n);
        if (read != kIOReturnSuccess) return read;
        password = {work.fromAcm, n};
    }
    return checkUnlock(unlockOrigin(), uid, password);
}

IOReturn lockSelector(uint32_t selector, const IOExternalMethodArguments *args) {
    if (level() == kLockIgnored) return selector == kSelLock || selector == kSelLockNow ? kUnsupported : kOk;
    if (selector == kSelUnlockBag) return kNotFound;
    if (args->scalarInputCount != (selector == kSelUnlock ? 4u : 1u) || !args->scalarInput) return kIOReturnBadArgument;
    const uint32_t caller = kauth_cred_getuid(kauth_cred_get()), uid = handleUid(args->scalarInput[0], caller);
    if (!mayUse(uid, caller) || !mayLock()) return kIOReturnNotPrivileged;
    if (selector != kSelUnlock) {
        if (!lockBoard()) return kIOReturnNoMemory;
        const uint32_t before = gBoard.lock.changes;
        gBoard.lock.lock(uid, selector == kSelLockNow ? 0 : gBoard.table.get(uid), milliseconds());
        const bool news = settled(before);
        IOLockUnlock(gLock);
        if (news) announce();
        return kOk;
    }
    if (!args->scalarInput[1] && args->scalarInput[2]) return kIOReturnBadArgument;
    if (!uid) return kNotFound;
    if (!args->scalarInput[1]) {
        if (!lockBoard()) return kIOReturnNoMemory;
        const uint32_t before = gBoard.lock.changes;
        const bool open = gBoard.lock.resume(uid, milliseconds());
        const bool news = settled(before);
        IOLockUnlock(gLock);
        if (news) announce();
        return open ? kOk : kDenied;
    }
    UnlockWork *work = static_cast<UnlockWork *>(IOMallocData(sizeof(UnlockWork)));
    if (!work) return kIOReturnNoMemory;
    const IOReturn rc = unlockWithSecret(args, uid, *work);
    wipe(work, sizeof(*work));
    IOFreeData(work, sizeof(*work));
    if (rc != kIOReturnSuccess) IOLog("OPD2515-LOCK: uid %u not unlocked, rc=0x%x\n", uid, rc);
    return rc;
}

IOReturn take(const IOExternalMethodArguments *args, bool unlocksToo) {
    if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarInput[1] != sizeof(GraceRequest))
        return kIOReturnBadArgument;
    GraceRequest *request = static_cast<GraceRequest *>(IOMallocData(sizeof(GraceRequest)));
    if (!request) return kIOReturnNoMemory;
    bzero(request, sizeof(*request));
    int32_t rc = kOk;
    if (!lockBoard()) {
        rc = kIOReturnNoMemory;
    } else {
        if (unlocksToo) ++gCheckers;
        while (!gBoard.take(*request, unlocksToo) && waitChange(0, rc)) {}
        if (unlocksToo) {
            --gCheckers;
            gCheckerTook = rc == kOk ? seconds() : 0;
        }
        if (rc == kOk) changed();
        IOLockUnlock(gLock);
    }
    if (rc == kOk && copyout(request, static_cast<user_addr_t>(args->scalarInput[0]), sizeof(*request)))
        rc = kIOReturnVMError;
    wipe(request, sizeof(*request));
    IOFreeData(request, sizeof(*request));
    return rc;
}

IOReturn answerOrRestore(uint32_t selector, const IOExternalMethodArguments *args) {
    if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarInput[1] > UINT32_MAX)
        return kIOReturnBadArgument;
    const uint64_t first = args->scalarInput[0];
    const uint32_t second = static_cast<uint32_t>(args->scalarInput[1]);
    if (selector == kSelGraceRestore && (!first || first > UINT32_MAX || second > kGraceNever))
        return kIOReturnBadArgument;
    if (!lockBoard()) return kIOReturnNoMemory;
    int32_t rc;
    const uint32_t before = gBoard.lock.changes;
    if (selector == kSelGraceAnswer) {
        rc = gBoard.answer(first, second, seconds());
        if (rc != kNotFound) changed();
    } else {
        rc = gBoard.table.set(static_cast<uint32_t>(first), second) ? kOk : kNoSpace;
    }
    const bool news = settled(before);
    IOLockUnlock(gLock);
    if (news) announce();
    return rc;
}

// Writing needs root. Level 0 also forgets every lock. Going to level 2 or leaving it changes what 7, 17 and 35 report.
int sysctlLevel(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    const uint32_t old = level();
    int value = static_cast<int>(old);
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || value > static_cast<int>(kLockReported)) return EINVAL;
    if (!lockBoard()) return ENOMEM;
    if (value == static_cast<int>(kLockIgnored)) bzero(&gBoard.lock, sizeof(gBoard.lock));
    __atomic_store_n(&gLevel, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
    IOLockUnlock(gLock);
    if ((old == kLockReported) != (value == static_cast<int>(kLockReported))) notify();
    return 0;
}

// Of the calling user: LockState, seconds until a pending lock, seconds of the setting, 1 if opd-unlockd can check a
// password. Root has no session here, and its state is kStateOff.
int sysctlState(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int out[4] = {};
    const uid_t uid = kauth_cred_getuid(kauth_cred_get());
    if (level() != kLockIgnored) {
        if (!lockBoard()) return ENOMEM;
        const uint32_t before = gBoard.lock.changes;
        const uint64_t now = milliseconds();
        out[0] = static_cast<int>(uid ? gBoard.lock.state(uid, now) : kStateOff);
        out[1] = static_cast<int>((gBoard.lock.remaining(uid, now) + 999) / 1000);
        out[2] = static_cast<int>(gBoard.table.get(uid));
        out[3] = checkerPresent() ? 1 : 0;
        const bool news = settled(before);
        IOLockUnlock(gLock);
        if (news) announce();
    }
    return SYSCTL_OUT(req, out, sizeof(out));
}

struct sysctl_oid gLevelOid, gStateOid;

void publish(struct sysctl_oid &oid, const char *name, unsigned kind, int (*handler) SYSCTL_HANDLER_ARGS, const char *text) {
    oid.oid_parent = &sysctl__kern_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = static_cast<int>(kind | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = name;
    oid.oid_handler = handler;
    oid.oid_fmt = "I";
    oid.oid_descr = text;
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
}

} // namespace

extern "C" void opd2515_lock_publish(IOService *service) {
    if (gLevelOid.oid_name) return;
    if (service) service->retain();
    __atomic_store_n(&gService, service, __ATOMIC_RELEASE);
    gExpiry = thread_call_allocate(expire, nullptr);
    unsigned value = kLockDefault;
    if (!PE_parse_boot_argn("aks-lock", &value, sizeof(value)) || value > kLockReported) value = kLockDefault;
    __atomic_store_n(&gLevel, value, __ATOMIC_RELEASE);
    publish(gLevelOid, "opd2515_screen_lock", CTLTYPE_INT | CTLFLAG_RW, sysctlLevel,
            "Locked state of login sessions (0=ignored 1=enforced 2=also reported)");
    publish(gStateOid, "opd2515_screen_lock_state", CTLTYPE_INT | CTLFLAG_RD, sysctlState,
            "Own session: state (1=unlocked 2=pending 3=locked), seconds left, setting, opd-unlockd present");
}

extern "C" bool opd2515_lock_reported(const IOExternalMethodArguments *args) {
    if (level() != kLockReported || !args->scalarInputCount || !args->scalarInput) return false;
    // Reading needs no right: the I/O Registry shows every program whether a session is locked.
    const uint32_t uid = handleUid(args->scalarInput[0], kauth_cred_getuid(kauth_cred_get()));
    if (!uid || !lockBoard()) return false;
    const uint32_t before = gBoard.lock.changes;
    const bool locked = gBoard.lock.state(uid, milliseconds()) == kLocked;
    const bool news = settled(before);
    IOLockUnlock(gLock);
    if (news) announce();
    return locked;
}

extern "C" uint32_t opd2515_grace_seconds(void) {
    const uid_t uid = kauth_cred_getuid(kauth_cred_get());
    if (!lockBoard()) return 0;
    const uint32_t value = gBoard.table.get(uid);
    IOLockUnlock(gLock);
    return value;
}

extern "C" IOReturn opd2515_grace_external_method(uint32_t selector, IOExternalMethodArguments *args) {
    if (isGraceSelector(selector)) {
        if (!kauth_cred_issuser(kauth_cred_get())) return kIOReturnNotPrivileged;
        if (selector == kSelGraceTake || selector == kSelGraceTakeAny) return take(args, selector == kSelGraceTakeAny);
        return answerOrRestore(selector, args);
    }
    if (selector == kSelLock || selector == kSelLockNow || selector == kSelUnlock || selector == kSelUnlockBag) {
        args->scalarOutputCount = 0;
        return lockSelector(selector, args);
    }
    if (selector != kSelSetConfiguration) return kUnsupported;
    SetWork *work = static_cast<SetWork *>(IOMallocData(sizeof(SetWork)));
    if (!work) return kIOReturnNoMemory;
    const IOReturn rc = setConfiguration(args, *work);
    wipe(work, sizeof(*work));
    IOFreeData(work, sizeof(*work));
    if (rc != kIOReturnSuccess) IOLog("OPD2515-GRACE: screen lock delay not changed, rc=0x%x\n", rc);
    return rc;
}
