/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved. */
/* Host tests: what qcom_iris/kernel/VtHost.cpp uses of the kernel, so that the whole file runs in tests/vt_host_host_test.cpp. Locks and
 * threads are pthreads. Memory is a guest's: the test says which page an address leads to (guestPage), and hears of each page wired or
 * let go. IOSurfaceRootUserClient is the test's. */
#ifndef OPD_VT_HOST_KERNEL_H
#define OPD_VT_HOST_KERNEL_H
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef __APPLE__
inline size_t strlcpy(char *to, const char *from, size_t room) {
    const size_t n = strlen(from), take = n < room ? n : room ? room - 1 : 0;
    if (room) { memcpy(to, from, take); to[take] = 0; }
    return n;
}
inline const char *strnstr(const char *in, const char *what, size_t) { return strstr(in, what); }
#endif

/* --- types and results --- */
typedef int IOReturn;
typedef int kern_return_t;
typedef uint32_t IOOptionBits;
typedef uint64_t IOByteCount;
typedef uint64_t addr64_t;
typedef uint64_t AbsoluteTime;
typedef struct OpdTask *task_t;
typedef struct OpdTask *vm_map_t;
typedef void *ipc_space_t;
typedef uint32_t mach_port_name_t, natural_t, mach_msg_type_number_t;
enum { kIOReturnSuccess = 0, KERN_SUCCESS = 0, KERN_FAILURE = 5 };
constexpr IOReturn kIOReturnBadArgument = IOReturn(0xe00002c2), kIOReturnNoMemory = IOReturn(0xe00002bd);
enum { THREAD_UNINT = 0, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1 };
enum : uint32_t { kMillisecondScale = 1000000 };
extern task_t kernel_task;
inline task_t current_task() { return nullptr; }

/* --- time, in nanoseconds --- */
inline uint64_t mach_absolute_time() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000u + uint64_t(t.tv_nsec);
}
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
inline void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *t) { *t = mach_absolute_time() + uint64_t(n) * scale; }
inline void clock_interval_to_absolutetime_interval(uint32_t n, uint32_t scale, uint64_t *t) { *t = uint64_t(n) * scale; }
inline void IOSleep(unsigned ms) { usleep(ms * 1000); }

/* --- memory --- */
inline void *IOMallocZeroData(size_t n) { return calloc(1, n); }
inline void *IOMallocZero(size_t n) { return calloc(1, n); }
extern int gFailAllocations;   /* so many of IOMalloc's fail, from the next on */
inline void *IOMalloc(size_t n) {
    if (gFailAllocations > 0) { --gFailAllocations; return nullptr; }
    return malloc(n);
}
inline void *IOMallocData(size_t n) { return malloc(n); }
inline void IOFree(void *p, size_t) { free(p); }
inline void IOFreeData(void *p, size_t) { free(p); }
template <class T> bool OSCompareAndSwapPtr(T *old, T *now, T **at) { return __sync_bool_compare_and_swap(at, old, now); }
inline bool OSCompareAndSwapPtr(decltype(nullptr), void *now, void *at) {
    return __sync_bool_compare_and_swap(static_cast<void **>(at), nullptr, now);
}

/* --- locks and threads --- */
struct IOLock { pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER; pthread_cond_t wake = PTHREAD_COND_INITIALIZER; };
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { pthread_mutex_lock(&l->mutex); }
inline void IOLockUnlock(IOLock *l) { pthread_mutex_unlock(&l->mutex); }
inline int IOLockSleep(IOLock *l, const volatile void *, int) { return pthread_cond_wait(&l->wake, &l->mutex); }
inline int IOLockSleepDeadline(IOLock *l, const volatile void *, uint64_t deadline, int) {
    const uint64_t now = mach_absolute_time(), wait = deadline > now ? deadline - now : 0;
    timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    const uint64_t at = uint64_t(t.tv_sec) * 1000000000u + uint64_t(t.tv_nsec) + wait;
    t.tv_sec = time_t(at / 1000000000u);
    t.tv_nsec = long(at % 1000000000u);
    return pthread_cond_timedwait(&l->wake, &l->mutex, &t) == ETIMEDOUT ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}
inline void IOLockWakeup(IOLock *l, const volatile void *, bool) { pthread_cond_broadcast(&l->wake); }
typedef pthread_t thread_t;
typedef int wait_result_t;
struct OpdThreadStart { void (*run)(void *, wait_result_t); void *argument; };
inline void *opdThread(void *p) {
    const OpdThreadStart t = *static_cast<OpdThreadStart *>(p);
    delete static_cast<OpdThreadStart *>(p);
    t.run(t.argument, 0);
    return nullptr;
}
inline int kernel_thread_start(void (*run)(void *, wait_result_t), void *argument, thread_t *thread) {
    return pthread_create(thread, nullptr, opdThread, new OpdThreadStart{run, argument}) ? KERN_FAILURE : KERN_SUCCESS;
}
inline void thread_deallocate(thread_t t) { pthread_detach(t); }
inline thread_t current_thread() { return pthread_self(); }
inline void thread_terminate(thread_t) { pthread_exit(nullptr); }

/* --- libkern's objects --- */
class OSObject {
public:
    virtual ~OSObject() = default;
    void retain() { __atomic_fetch_add(&references_, 1, __ATOMIC_RELAXED); }
    void release() { if (__atomic_fetch_sub(&references_, 1, __ATOMIC_ACQ_REL) == 1) delete this; }
private:
    int references_ = 1;
};
#define OSDynamicCast(type, object) dynamic_cast<type *>(object)
#define OSSafeReleaseNULL(object) do { if (object) (object)->release(); (object) = nullptr; } while (0)
struct OSMetaClass { const char *getClassName() const { return "test"; } };
class OSString : public OSObject { public: const char *getCStringNoCopy() const { return ""; } };
class OSDictionary : public OSObject {};
class OSIterator : public OSObject { public: OSObject *getNextObject() { return nullptr; } };

/* --- the surface root's client --- */
#define kIOUserClientCreatorKey "IOUserClientCreator"
constexpr uint32_t kIOExternalMethodArgumentsCurrentVersion = 2;
struct IOExternalMethodArguments {
    uint32_t version, selector;
    const uint64_t *scalarInput; uint32_t scalarInputCount;
    const void *structureInput; uint32_t structureInputSize;
    uint64_t *scalarOutput; uint32_t scalarOutputCount;
    void *structureOutput; uint32_t structureOutputSize;
};
struct IOExternalMethodArgumentsOpaque;
class IOUserClient : public OSObject {
public:
    const OSMetaClass *getMetaClass() const { static const OSMetaClass m; return &m; }
    OSObject *getProperty(const char *) const { return nullptr; }
    virtual IOReturn callExternalMethod(uint32_t, IOExternalMethodArguments *) { return kIOReturnBadArgument; }
    virtual IOReturn clientClose() { return 0; }
};
class IOUserClient2022 : public IOUserClient {
public:
    virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArgumentsOpaque *) = 0;
};
IOUserClient *openTestSurfaceClient(task_t);
class IOService : public OSObject {
public:
    static OSDictionary *serviceMatching(const char *) { return new OSDictionary; }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t) { return new IOService; }
    IOReturn newUserClient(task_t owner, void *, uint32_t, void *, IOUserClient **client) { *client = openTestSurfaceClient(owner); return 0; }
    OSIterator *getClientIterator() { return nullptr; }
};

/* --- memory descriptors --- */
enum : uint32_t {
    kIODirectionInOut = 3, kIODirectionOut = 2, kIOMemoryPageable = 0x400, kIOMemoryPhysicallyContiguous = 0x10,
    kIOMemoryPersistent = 0x10000, kIOMemoryIncoherentIOFlush = 1, kIOMapAnywhere = 1, kIOMemoryMapperNone = 0x800,
};
uint64_t guestPage(task_t, uint64_t address);        /* what the address leads to now, for writing; 0: nothing */
void guestWired(uint64_t page, bool wired);
void guestFlushed(uint64_t address, uint64_t length);
class IOMemoryMap : public OSObject { public: uint64_t getVirtualAddress() const { return 0; } };
class IOMemoryDescriptor : public OSObject {
public:
    static constexpr uint64_t Page = 4096;
    static IOMemoryDescriptor *withAddressRange(uint64_t address, uint64_t length, IOOptionBits, task_t task) {
        return new IOMemoryDescriptor(address, length, task);
    }
    ~IOMemoryDescriptor() override { if (prepared_) abort(); }
    uint64_t getLength() const { return length_; }
    uint64_t address() const { return address_; }
    IOReturn prepare(IOOptionBits = 0) {
        if (!task_ || prepared_) { ++prepared_; return 0; }
        const uint64_t count = (length_ + Page - 1) / Page;
        pages_ = new uint64_t[count];
        for (uint64_t i = 0; i < count; ++i) {
            if ((pages_[i] = guestPage(task_, address_ + i * Page))) continue;
            delete[] pages_;
            pages_ = nullptr;
            return kIOReturnNoMemory;
        }
        for (uint64_t i = 0; i < count; ++i) guestWired(pages_[i], true);
        prepared_ = 1;
        return 0;
    }
    IOReturn complete(IOOptionBits = 0) {
        if (!prepared_) abort();
        if (--prepared_ || !pages_) return 0;
        for (uint64_t i = 0; i < (length_ + Page - 1) / Page; ++i) guestWired(pages_[i], false);
        delete[] pages_;
        pages_ = nullptr;
        return 0;
    }
    bool wired() const { return prepared_ > 0; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits = 0) {
        if (length) *length = Page - offset % Page;
        return pages_ && offset < length_ ? pages_[offset / Page] + offset % Page : 0;
    }
    IOReturn performOperation(IOOptionBits, IOByteCount, IOByteCount length) { if (task_) guestFlushed(address_, length); return 0; }
    IOMemoryMap *createMappingInTask(task_t, uint64_t, IOOptionBits) { return nullptr; }
protected:
    IOMemoryDescriptor(uint64_t address, uint64_t length, task_t task) : address_(address), length_(length), task_(task) {}
private:
    uint64_t address_, length_;
    task_t task_;
    uint64_t *pages_ = nullptr;
    int prepared_ = 0;
};
class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits, uint64_t length, uint64_t = 1) { return new IOBufferMemoryDescriptor(length); }
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t, IOOptionBits, uint64_t length, uint64_t) { return new IOBufferMemoryDescriptor(length); }
    ~IOBufferMemoryDescriptor() override { free(bytes_); }
    void *getBytesNoCopy() { return bytes_; }
private:
    explicit IOBufferMemoryDescriptor(uint64_t length) : IOMemoryDescriptor(0, length, nullptr), bytes_(calloc(1, length)) {}
    void *bytes_;
};

/* --- the rest --- */
template <class T> bool PE_parse_boot_argn(const char *, T *, size_t) { return false; }
inline void IOLog(const char *, ...) {}
#endif
