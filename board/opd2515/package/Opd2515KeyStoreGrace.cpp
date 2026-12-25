// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// OPPO Pad Mini (OPD2515): "Require password after display is turned off" for AppleKeyStore.
//
// The kernel cannot check a login password: it has no keybag, and the hash is in the account's record. opd-unlockd waits
// here for a change, checks the password with OpenDirectory, stores the value and answers. Without opd-unlockd, without a
// password or with a wrong one nothing changes. A root process may answer and restore; it could replace opd-unlockd too.
// Passwords are never logged, and every buffer that held one is wiped.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <sys/kauth.h>
#include <sys/systm.h>

#include "Opd2515AccountCredential.h"
#include "Opd2515KeyStoreGrace.h"
#include "Opd2515KeyStoreGraceService.h"

using namespace opd2515_grace;
using opd2515_sec::wipe;

namespace {

constexpr uint32_t kTakeSeconds = 3;     // opd-unlockd takes a change much sooner than this
constexpr uint32_t kAnswerSeconds = 15;

IOLock *gLock;       // guards gBoard
GraceBoard gBoard;

bool lockBoard() {
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *fresh = IOLockAlloc();
        if (!fresh) return false;
        if (__atomic_compare_exchange_n(&gLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lock = fresh;
        } else {
            IOLockFree(fresh);
        }
    }
    IOLockLock(lock);
    return true;
}

uint64_t seconds() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / NSEC_PER_SEC;
}

uint64_t deadlineAfter(uint32_t s) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(s, NSEC_PER_SEC, &deadline);
    return deadline;
}

void changed() { IOLockWakeup(gLock, &gBoard, false); }  // everybody looks at the state again

// The board is locked. Returns false when the deadline has passed or the thread is being terminated.
bool waitChange(uint64_t deadline, int32_t &rc) {
    const int woken = deadline ? IOLockSleepDeadline(gLock, &gBoard, deadline, THREAD_ABORTSAFE)
                               : IOLockSleep(gLock, &gBoard, THREAD_ABORTSAFE);
    if (woken == THREAD_AWAKENED) return true;
    rc = woken == THREAD_TIMED_OUT ? kNotReady : static_cast<int32_t>(kIOReturnAborted);
    return false;
}

IOReturn change(uint32_t uid, uint32_t value, const Bytes &password) {
    if (!lockBoard()) return kIOReturnNoMemory;
    int32_t rc = kOk;
    const uint64_t idleBy = deadlineAfter(kAnswerSeconds);
    while (gBoard.state != GraceBoard::kIdle && waitChange(idleBy, rc)) {}
    if (rc == kOk) rc = gBoard.post(uid, value, password, seconds());
    if (rc == kOk) {
        changed();
        const uint64_t takeBy = deadlineAfter(kTakeSeconds), answerBy = deadlineAfter(kAnswerSeconds);
        while (gBoard.state != GraceBoard::kDone &&
               waitChange(gBoard.state == GraceBoard::kPosted ? takeBy : answerBy, rc)) {}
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
    return change(uid, set.seconds, set.password);
}

IOReturn take(const IOExternalMethodArguments *args) {
    if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarInput[1] != sizeof(GraceRequest))
        return kIOReturnBadArgument;
    GraceRequest *request = static_cast<GraceRequest *>(IOMallocData(sizeof(GraceRequest)));
    if (!request) return kIOReturnNoMemory;
    bzero(request, sizeof(*request));
    int32_t rc = kOk;
    if (!lockBoard()) {
        rc = kIOReturnNoMemory;
    } else {
        while (!gBoard.take(*request) && waitChange(0, rc)) {}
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
    if (selector == kSelGraceAnswer) {
        rc = gBoard.answer(first, second, seconds());
        if (rc != kNotFound) changed();
    } else {
        rc = gBoard.table.set(static_cast<uint32_t>(first), second) ? kOk : kNoSpace;
    }
    IOLockUnlock(gLock);
    return rc;
}

} // namespace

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
        return selector == kSelGraceTake ? take(args) : answerOrRestore(selector, args);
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
