/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests: the kernel interfaces that Opd2515KeyStoreGrace.cpp uses, over pthreads. A thread sets its own credentials
 * with opd_host. Waiting for a deadline takes 1/40 of the time; the clock for lock delays only moves when the test moves it.
 * Messages to the clients of AppleKeyStore are counted, and the timer only records its callback and deadline. */
#pragma once
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace opd_host {
struct Caller { uint32_t uid = 501; bool entitled = true, loginwindow = true; };
inline thread_local Caller caller;
inline std::atomic<uint64_t> clockMs{1000000};
inline std::atomic<int> liveObjects{0};
inline std::atomic<bool> aborting{false};
inline unsigned bootArgument = 0;
inline bool hasBootArgument = false;
constexpr unsigned kFaster = 40;
}

typedef int32_t IOReturn;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn hostError(uint32_t e) { return static_cast<IOReturn>(e); }
constexpr IOReturn kIOReturnNoMemory = hostError(0xe00002bd), kIOReturnNotPrivileged = hostError(0xe00002c1),
                   kIOReturnBadArgument = hostError(0xe00002c2), kIOReturnVMError = hostError(0xe00002c8),
                   kIOReturnAborted = hostError(0xe00002eb);

struct IOExternalMethodArguments {
    const uint64_t *scalarInput;
    uint32_t scalarInputCount;
    uint32_t structureInputSize;
    void *structureInputDescriptor;
    uint32_t scalarOutputCount;
};

struct OSObject {
    virtual ~OSObject() = default;
    void release() const { --opd_host::liveObjects; }
};
inline OSObject hostTrue, hostFalse;
#define kOSBooleanTrue (&hostTrue)
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)
inline int current_task() { return 0; }
struct IOUserClient {
    static OSObject *copyClientEntitlement(int, const char *name) {
        const bool device = !std::strcmp(name, "com.apple.keystore.device") && opd_host::caller.entitled;
        const bool set = !std::strcmp(name, "com.apple.keystore.config.set") && opd_host::caller.loginwindow;
        if (!device && !set) return nullptr;
        ++opd_host::liveObjects;
        return &hostTrue;
    }
};

struct IOService {
    std::atomic<unsigned> messages{0};
    uint32_t lastType = 0;
    uintptr_t lastArgument = 0;
    int retains = 0;
    void retain() { ++retains; }
    IOReturn messageClients(uint32_t type, void *argument = nullptr, size_t size = 0) {
        lastType = type;
        lastArgument = reinterpret_cast<uintptr_t>(argument);
        if (size) std::abort();
        ++messages;
        return kIOReturnSuccess;
    }
};

typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
struct HostThreadCall { thread_call_func_t func; uint64_t deadline; unsigned armed; };
typedef HostThreadCall *thread_call_t;
namespace opd_host { inline HostThreadCall expiry; }
inline thread_call_t thread_call_allocate(thread_call_func_t func, thread_call_param_t) {
    opd_host::expiry = {func, 0, 0};
    return &opd_host::expiry;
}
inline bool thread_call_enter_delayed(thread_call_t call, uint64_t deadline) {
    call->deadline = deadline;
    ++call->armed;
    return false;
}

struct IOLock { std::mutex mutex; std::condition_variable_any wake; };
enum { THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1, THREAD_INTERRUPTED = 2, THREAD_ABORTSAFE = 2 };
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->mutex.lock(); }
inline void IOLockUnlock(IOLock *l) { l->mutex.unlock(); }
inline void IOLockWakeup(IOLock *l, void *, bool) { l->wake.notify_all(); }
inline uint64_t hostNow() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
inline int IOLockSleepDeadline(IOLock *l, void *, uint64_t deadline, int) {
    const uint64_t now = hostNow();
    if (now >= deadline) return THREAD_TIMED_OUT;
    return l->wake.wait_for(l->mutex, std::chrono::microseconds(deadline - now)) == std::cv_status::timeout
               ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}
inline int IOLockSleep(IOLock *l, void *, int) {
    if (opd_host::aborting) return THREAD_INTERRUPTED;
    l->wake.wait(l->mutex);
    return opd_host::aborting ? THREAD_INTERRUPTED : THREAD_AWAKENED;
}

#define NSEC_PER_SEC 1000000000ull
#define NSEC_PER_MSEC 1000000ull
inline uint64_t mach_continuous_time() { return opd_host::clockMs * NSEC_PER_MSEC; }
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
inline void clock_interval_to_deadline(uint32_t n, uint64_t scale, uint64_t *deadline) {
    *deadline = hostNow() + n * (scale / 1000) / opd_host::kFaster;
}

#define IOMallocData(n) std::calloc(1, n)
#define IOFreeData(p, n) std::free(p)
#define IOLog(...) static_cast<void>(sizeof(std::printf(__VA_ARGS__)))
inline void bzero(void *p, size_t n) { std::memset(p, 0, n); }

typedef uint64_t user_addr_t;
typedef uint32_t uid_t;
inline int kauth_cred_get() { return 0; }
inline uid_t kauth_cred_getuid(int) { return opd_host::caller.uid; }
inline bool kauth_cred_issuser(int) { return opd_host::caller.uid == 0; }
inline int copyin(user_addr_t from, void *to, size_t n) {
    if (from < 4096) return EFAULT;
    std::memcpy(to, reinterpret_cast<const void *>(from), n);
    return 0;
}
inline int copyout(const void *from, user_addr_t to, size_t n) {
    std::memcpy(reinterpret_cast<void *>(to), from, n);
    return 0;
}

struct sysctl_req { const int *newptr; int out[4]; };
struct sysctl_oid;
#define SYSCTL_HANDLER_ARGS (struct sysctl_oid *, void *, int, struct sysctl_req *)
struct sysctl_oid {
    void *oid_parent;
    int oid_number, oid_kind;
    const char *oid_name;
    int (*oid_handler) SYSCTL_HANDLER_ARGS;
    const char *oid_fmt, *oid_descr;
    int oid_version;
};
enum : unsigned { OID_AUTO = 0, CTLTYPE_INT = 2, CTLFLAG_RD = 0x80000000u, CTLFLAG_WR = 0x40000000u,
                  CTLFLAG_RW = CTLFLAG_RD | CTLFLAG_WR, CTLFLAG_ANYBODY = 0x10000000u, CTLFLAG_LOCKED = 0x00800000u,
                  CTLFLAG_OID2 = 0x00400000u, SYSCTL_OID_VERSION = 1 };
inline int sysctl__kern_children;
inline sysctl_oid *hostOids[4];
inline void sysctl_register_oid(sysctl_oid *oid) {
    for (sysctl_oid *&slot : hostOids) {
        if (!slot) {
            slot = oid;
            return;
        }
    }
    std::abort();
}
inline int sysctl_handle_int(sysctl_oid *, int *value, int, sysctl_req *req) {
    req->out[0] = *value;
    if (req->newptr) *value = *req->newptr;
    return 0;
}
#define SYSCTL_OUT(req, from, n) (std::memcpy((req)->out, from, n), 0)

inline bool PE_parse_boot_argn(const char *name, unsigned *value, size_t) {
    if (!opd_host::hasBootArgument || std::strcmp(name, "aks-lock")) return false;
    *value = opd_host::bootArgument;
    return true;
}
