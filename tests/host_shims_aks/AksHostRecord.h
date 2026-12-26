/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests: the kernel interfaces that Opd2515ShadowRecord.cpp uses. IOConsoleUsers of the registry root is
 * opd_host::consoleUsers, and the files that vnode_open finds are opd_host::files. Every read of IOConsoleUsers and every
 * path that vnode_open is asked for are recorded; onConsoleUsers runs at each read of IOConsoleUsers. */
#pragma once
#include "AksHostKernel.h"

#include <sys/fcntl.h>
#include <sys/types.h>
#include <sys/uio.h>

#include <algorithm>
#include <cassert>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#define OSDynamicCast(type, inst) dynamic_cast<const type *>(static_cast<const OSObject *>(inst))

struct OSString : OSObject {
    std::string text;
    explicit OSString(std::string t) : text(std::move(t)) {}
    const char *getCStringNoCopy() const { return text.c_str(); }
    unsigned getLength() const { return static_cast<unsigned>(text.size()); }
};
struct OSNumber : OSObject {
    uint64_t value;
    explicit OSNumber(uint64_t v) : value(v) {}
    uint32_t unsigned32BitValue() const { return static_cast<uint32_t>(value); }
};
struct OSDictionary : OSObject {
    std::vector<std::pair<std::string, OSObject *>> entries;
    OSObject *getObject(const char *key) const {
        for (const auto &[k, v] : entries) {
            if (k == key) return v;
        }
        return nullptr;
    }
};
struct OSArray : OSObject {
    std::vector<OSObject *> items;
    unsigned getCount() const { return static_cast<unsigned>(items.size()); }
    OSObject *getObject(unsigned i) const { return i < items.size() ? items[i] : nullptr; }
};

namespace opd_host {
inline OSObject *consoleUsers = nullptr;
inline unsigned consoleReads = 0;
inline std::function<void()> onConsoleUsers;
struct File {
    std::vector<uint8_t> bytes;
    uid_t owner = 0;
    unsigned mode = 0600;
    bool regular = true;
};
inline std::map<std::string, File> files;
inline std::vector<std::string> opened;
inline int openVnodes = 0;
}

struct IORegistryEntry {
    static IORegistryEntry *getRegistryRoot() {
        static IORegistryEntry root;
        return &root;
    }
    OSObject *copyProperty(const char *key) const {
        assert(!std::strcmp(key, "IOConsoleUsers"));
        ++opd_host::consoleReads;
        if (opd_host::onConsoleUsers) opd_host::onConsoleUsers();
        if (!opd_host::consoleUsers) return nullptr;
        ++opd_host::liveObjects;
        return opd_host::consoleUsers;
    }
};

struct vnode { const opd_host::File *file; };
typedef vnode *vnode_t;
#define NULLVP nullptr
struct vfs_context {};
typedef vfs_context *vfs_context_t;
inline vfs_context_t vfs_context_kernel() {
    static vfs_context kernel;
    return &kernel;
}
inline int vfs_context_ucred(vfs_context_t) { return 0; }
inline void *vfs_context_proc(vfs_context_t) { return nullptr; }

enum { VNODE_LOOKUP_NOFOLLOW = 1, UIO_SYSSPACE = 2, IO_NOAUTH = 0x8000 };
enum : uint64_t { VNODE_ATTR_va_uid = 1, VNODE_ATTR_va_mode = 2, VNODE_ATTR_va_data_size = 4 };
struct vnode_attr {
    uint64_t va_supported, va_active;
    uid_t va_uid;
    unsigned va_mode;
    uint64_t va_data_size;
};
#define VATTR_INIT(v) ((v)->va_supported = (v)->va_active = 0)
#define VATTR_WANTED(v, a) ((v)->va_active |= VNODE_ATTR_##a)
#define VATTR_IS_SUPPORTED(v, a) (((v)->va_supported & VNODE_ATTR_##a) != 0)

inline int vnode_open(const char *path, int fmode, int, int flags, vnode_t *vpp, vfs_context_t) {
    assert(fmode == FREAD && (flags & VNODE_LOOKUP_NOFOLLOW));
    opd_host::opened.push_back(path);
    const auto it = opd_host::files.find(path);
    if (it == opd_host::files.end()) return ENOENT;
    *vpp = new vnode{&it->second};
    ++opd_host::openVnodes;
    return 0;
}
inline int vnode_close(vnode_t vp, int, vfs_context_t) {
    delete vp;
    --opd_host::openVnodes;
    return 0;
}
inline int vnode_getattr(vnode_t vp, vnode_attr *va, vfs_context_t) {
    va->va_uid = vp->file->owner;
    va->va_mode = vp->file->mode;
    va->va_data_size = vp->file->bytes.size();
    va->va_supported = va->va_active;
    return 0;
}
inline bool vnode_isreg(vnode_t vp) { return vp->file->regular; }
inline int vn_rdwr(int rw, vnode_t vp, caddr_t base, int length, off_t offset, int segment, int, int, int *resid,
                   void *) {
    assert(rw == UIO_READ && segment == UIO_SYSSPACE && offset == 0 && length >= 0);
    const size_t n = std::min(static_cast<size_t>(length), vp->file->bytes.size());
    std::memcpy(base, vp->file->bytes.data(), n);
    *resid = length - static_cast<int>(n);
    return 0;
}
