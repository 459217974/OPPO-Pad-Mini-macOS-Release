// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Portions adapted from onepluspad-2pro-macos (drivers/common/platform/KeyStoreStandIn.cpp, BSD-2-Clause-Patent),
// Copyright (c) 2026 yzddMr6 and contributors: reading the local records in the kernel's context.
//
// OPPO Pad Mini (OPD2515): a login password checked in the kernel against the account's local record, as OpenDirectory
// checks it. The records are read on the caller's thread, in the kernel's context: only root-owned regular files that
// nobody else can write, at most kMaxRecordBytes each. Failures log the uid and the reason, never the password or its
// length. Every buffer that held the record or the hash is wiped.
#include <IOKit/IOLib.h>
#include <stddef.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include "Opd2515ShadowHash.h"

using namespace opd2515_shadow;

namespace {

constexpr char kUsersDirectory[] = "/private/var/db/dslocal/nodes/Default/users";
constexpr size_t kDirectoryChunk = 8192;

struct SearchWork {
    char entries[kDirectoryChunk];
    char path[sizeof(kUsersDirectory) + 1 + 256];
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

// work.path holds the record's path.
void addRecord(SearchWork &work, RecordSearch &search) {
    size_t length = 0;
    uint8_t *bytes = readRootFile(work.path, length);
    if (!bytes) return;
    search.add(bytes, length, work.hash);
    wipe(bytes, length);
    IOFreeData(bytes, length);
}

// Goes through one chunk of directory entries. False when an entry does not fit.
bool addEntries(SearchWork &work, size_t got, RecordSearch &search) {
    constexpr size_t kNameAt = offsetof(struct dirent, d_name);
    for (size_t at = 0; at < got;) {
        const struct dirent *entry = reinterpret_cast<const struct dirent *>(work.entries + at);
        if (got - at <= kNameAt || entry->d_reclen <= kNameAt || entry->d_reclen > got - at) return false;
        const size_t reclen = entry->d_reclen, room = reclen - kNameAt;
        const size_t nameLength = strnlen(entry->d_name, room);
        if (nameLength >= room || nameLength > 255) return false;
        if (RecordSearch::candidate(entry->d_name, nameLength)) {
            __builtin_memcpy(work.path + sizeof(kUsersDirectory), entry->d_name, nameLength + 1);
            addRecord(work, search);
        }
        at += reclen;
    }
    return true;
}

// False when the directory could not be read to its end.
bool searchRecords(SearchWork &work, RecordSearch &search) {
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t dir = NULLVP;
    if (vnode_open(kUsersDirectory, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &dir, ctx)) return false;
    bool ok = vnode_isdir(dir);
    off_t offset = 0;
    for (int eof = 0; ok && !eof;) {
        uio_t uio = uio_create(1, offset, UIO_SYSSPACE, UIO_READ);
        int count = 0;
        ok = uio && !uio_addiov(uio, CAST_USER_ADDR_T(work.entries), kDirectoryChunk) &&
             !VNOP_READDIR(dir, uio, 0, &eof, &count, ctx);
        const size_t got = ok ? kDirectoryChunk - static_cast<size_t>(uio_resid(uio)) : 0;
        ok = ok && (got || eof) && (eof || uio_offset(uio) != offset);
        if (uio) {
            offset = uio_offset(uio);
            uio_free(uio);
        }
        ok = ok && addEntries(work, got, search);
    }
    vnode_close(dir, FREAD, ctx);
    return ok;
}

} // namespace

extern "C" int32_t opd2515_shadow_check(uint32_t uid, const uint8_t *password, size_t length) {
    if (!uid || !password || !length) return kShadowMissing;
    SearchWork *work = static_cast<SearchWork *>(IOMallocData(sizeof(SearchWork)));
    if (!work) return kShadowMissing;
    bzero(work, sizeof(*work));
    __builtin_memcpy(work->path, kUsersDirectory, sizeof(kUsersDirectory) - 1);
    work->path[sizeof(kUsersDirectory) - 1] = '/';
    RecordSearch search(uid);
    const bool read = searchRecords(*work, search);
    int32_t verdict = kShadowMissing;
    if (read && search.found()) {
        verdict = shadowMatches(password, length, work->hash) ? kShadowMatch : kShadowWrong;
    } else {
        IOLog("OPD2515-LOCK: uid %u has no password hash the kernel can check (directory %s, %u records)\n", uid,
              read ? "read" : "unreadable", search.matches);
    }
    wipe(work, sizeof(*work));
    IOFreeData(work, sizeof(*work));
    return verdict;
}
