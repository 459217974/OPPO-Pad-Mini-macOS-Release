// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Portions adapted from onepluspad-2pro-macos (drivers/common/platform/KeyStoreStandIn.cpp, BSD-2-Clause-Patent),
// Copyright (c) 2026 yzddMr6 and contributors: reading the local record in the kernel's context.
//
// OPPO Pad Mini (OPD2515): a login password checked in the kernel against the local record of the account whose session
// is to be unlocked, as OpenDirectory checks it. That account is the uid of the keybag handle (Opd2515KeyStoreLock.h:
// handleUid). Its short name comes from the console session of that uid in IOConsoleUsers, which only root or a task
// entitled to set properties of IOResources can set, and only users/<name>.plist is read: no other account's record is
// read or tried. The record is read on the caller's thread, in the kernel's context: a root-owned regular file that
// nobody else can write, at most kMaxRecordBytes. Failures log the uid and the reason, never the password or its length.
// Every buffer that held the record or the hash is wiped.
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <stddef.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include "Opd2515ShadowHash.h"

using namespace opd2515_shadow;

namespace {

constexpr char kUsersDirectory[] = "/private/var/db/dslocal/nodes/Default/users/";
constexpr char kSuffix[] = ".plist";
// IOKitKeysPrivate.h: kIOConsoleUsersKey, kIOConsoleSessionUIDKey, kIOConsoleSessionUserNameKey.
constexpr char kConsoleUsers[] = "IOConsoleUsers", kSessionUid[] = "kCGSSessionUserIDKey",
               kSessionName[] = "kCGSSessionUserNameKey";

struct RecordWork {
    char path[sizeof(kUsersDirectory) - 1 + kMaxRecordName + sizeof(kSuffix)];
    ShadowHash hash;
};

// Whether `vp` is a regular file of root's that no one else can write, and its size.
__attribute__((noinline)) bool rootFileSize(vnode_t vp, uint64_t &size, vfs_context_t ctx) {
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) || !VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode) ||
        !VATTR_IS_SUPPORTED(&va, va_data_size) || !vnode_isreg(vp) || va.va_uid != 0 || (va.va_mode & 022))
        return false;
    size = va.va_data_size;
    return true;
}

// The whole file, or nothing. Free with IOFreeData(buffer, length).
uint8_t *readRootFile(const char *path, size_t &length) {
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    if (vnode_open(path, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx)) return nullptr;
    uint64_t size = 0;
    uint8_t *buffer = nullptr;
    if (rootFileSize(vp, size, ctx) && size > 0 && size <= kMaxRecordBytes) {
        length = static_cast<size_t>(size);
        buffer = static_cast<uint8_t *>(IOMallocData(length));
        int resid = 0;
        if (buffer && (vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(buffer), static_cast<int>(length), 0,
                               UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) ||
                       resid)) {
            wipe(buffer, length);
            IOFreeData(buffer, length);
            buffer = nullptr;
        }
    }
    vnode_close(vp, FREAD, ctx);
    return buffer;
}

// The path of the record of the one console session of `uid`. False when the uid has no such session, more than one, or
// a name that is not a record's.
__attribute__((noinline)) bool sessionRecordPath(uint32_t uid, char *path) {
    IORegistryEntry *root = IORegistryEntry::getRegistryRoot();
    OSObject *value = root ? root->copyProperty(kConsoleUsers) : nullptr;
    const OSArray *users = OSDynamicCast(OSArray, value);
    const OSString *found = nullptr;
    unsigned sessions = 0;
    for (unsigned i = 0; users && i < users->getCount(); ++i) {
        const OSDictionary *user = OSDynamicCast(OSDictionary, users->getObject(i));
        const OSNumber *id = user ? OSDynamicCast(OSNumber, user->getObject(kSessionUid)) : nullptr;
        if (!id || id->unsigned32BitValue() != uid) continue;
        ++sessions;
        found = OSDynamicCast(OSString, user->getObject(kSessionName));
    }
    const bool ok = sessions == 1 && found && recordName(found->getCStringNoCopy(), found->getLength());
    if (ok) {
        const size_t at = sizeof(kUsersDirectory) - 1, length = found->getLength();
        __builtin_memcpy(path, kUsersDirectory, at);
        __builtin_memcpy(path + at, found->getCStringNoCopy(), length);
        __builtin_memcpy(path + at + length, kSuffix, sizeof(kSuffix));
    }
    OSSafeReleaseNULL(value);
    return ok;
}

__attribute__((noinline)) RecordKind sessionRecord(uint32_t uid, RecordWork &work) {
    if (!sessionRecordPath(uid, work.path)) return kOtherRecord;
    size_t length = 0;
    uint8_t *bytes = readRootFile(work.path, length);
    if (!bytes) return kOtherRecord;
    const RecordKind kind = readRecord(bytes, length, uid, work.hash);
    wipe(bytes, length);
    IOFreeData(bytes, length);
    return kind;
}

} // namespace

extern "C" int32_t opd2515_shadow_check(uint32_t uid, const uint8_t *password, size_t length) {
    if (!uid || !password || !length) return kShadowMissing;
    RecordWork *work = static_cast<RecordWork *>(IOMallocData(sizeof(RecordWork)));
    if (!work) return kShadowMissing;
    bzero(work, sizeof(*work));
    const RecordKind kind = sessionRecord(uid, *work);
    int32_t verdict = kShadowMissing;
    if (kind == kRecordWithHash) {
        verdict = shadowMatches(password, length, work->hash) ? kShadowMatch : kShadowWrong;
    } else if (kind == kRecordDisabled) {
        verdict = kShadowWrong;
        IOLog("OPD2515-LOCK: uid %u is a disabled account\n", uid);
    } else {
        IOLog("OPD2515-LOCK: uid %u has no password hash the kernel can check (%s)\n", uid,
              kind == kOtherRecord ? "no console session with a readable record" : "record without a usable hash");
    }
    wipe(work, sizeof(*work));
    IOFreeData(work, sizeof(*work));
    return verdict;
}
