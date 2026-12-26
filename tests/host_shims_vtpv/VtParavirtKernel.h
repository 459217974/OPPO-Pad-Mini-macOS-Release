/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved. */
/* Host tests: what qcom_iris/kernel/VtParavirt.cpp uses of the kernel, so that its user client runs in tests/vt_paravirt_host_test.cpp.
 * Locks are pthreads. A lock counts the threads waiting to take it, and gIOLockWillTake, when set, is called before each take: a test
 * holds callers at a lock of the file's, all of them or only some. A mapping into a task is counted per task.
 * OSDeclareDefaultStructors opens the members of its class to the test. */
#ifndef OPD_VT_PARAVIRT_KERNEL_H
#define OPD_VT_PARAVIRT_KERNEL_H
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define VT_NATIVE_KEXT 1

/* --- types and results --- */
typedef int IOReturn;
typedef uint32_t IOOptionBits, UInt32, mach_port_t;
typedef uint64_t AbsoluteTime, io_user_reference_t, addr64_t, IOByteCount;
typedef struct OpdTask *task_t;
struct OpdTask { int mappings; };
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = IOReturn(0xe00002c2), kIOReturnNoMemory = IOReturn(0xe00002bd),
                   kIOReturnUnsupported = IOReturn(0xe00002c7), kIOReturnNotReady = IOReturn(0xe00002d8),
                   kIOReturnNotAttached = IOReturn(0xe00002dd);
enum { THREAD_UNINT = 0 };
enum : uint32_t { kMillisecondScale = 1000000 };
enum : uint32_t { kIODirectionInOut = 3, kIOMemoryKernelUserShared = 0x2000, kIOMemoryPhysicallyContiguous = 0x10, kIOMapAnywhere = 1,
                  kIOMemoryMapperNone = 0x800, kIOServiceSynchronous = 2 };
constexpr uint64_t page_size = 16384;
extern task_t kernel_task;

/* --- time, in nanoseconds --- */
inline uint64_t mach_absolute_time() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000u + uint64_t(t.tv_nsec);
}
inline void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *t) { *t = mach_absolute_time() + uint64_t(n) * scale; }

/* --- locks --- */
struct IOLock { pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER; pthread_cond_t wake = PTHREAD_COND_INITIALIZER; int waiting = 0; };
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void (*gIOLockWillTake)(IOLock *) = nullptr;
inline void IOLockLock(IOLock *l) {
    if (gIOLockWillTake) gIOLockWillTake(l);
    __atomic_fetch_add(&l->waiting, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&l->mutex);
    __atomic_fetch_sub(&l->waiting, 1, __ATOMIC_SEQ_CST);
}
inline void IOLockUnlock(IOLock *l) { pthread_mutex_unlock(&l->mutex); }
inline int IOLockSleepDeadline(IOLock *l, const volatile void *, uint64_t deadline, int) {
    const uint64_t now = mach_absolute_time(), wait = deadline > now ? deadline - now : 0;
    timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    const uint64_t at = uint64_t(t.tv_sec) * 1000000000u + uint64_t(t.tv_nsec) + wait;
    t.tv_sec = time_t(at / 1000000000u);
    t.tv_nsec = long(at % 1000000000u);
    return pthread_cond_timedwait(&l->wake, &l->mutex, &t);
}
inline void IOLockWakeup(IOLock *l, const volatile void *, bool) { pthread_cond_broadcast(&l->wake); }

/* --- libkern's objects --- */
class OSObject {   /* zeroed when made, as the kernel's are */
public:
    static void *operator new(size_t n) { return calloc(1, n); }
    static void operator delete(void *p) { ::free(p); }
    virtual ~OSObject() = default;
    virtual bool init() { return true; }
    virtual void free() { delete this; }
    void retain() { __atomic_fetch_add(&references_, 1, __ATOMIC_RELAXED); }
    void release() { if (__atomic_fetch_sub(&references_, 1, __ATOMIC_ACQ_REL) == 1) free(); }
private:
    int references_ = 1;
};
class OSDictionary : public OSObject {};
#define OSDeclareDefaultStructors(type) public:
#define OSDefineMetaClassAndStructors(type, super)
#define OSTypeAlloc(type) (new type)
#define OSSafeReleaseNULL(object) do { if (object) (object)->release(); (object) = nullptr; } while (0)
struct kmod_info_t { char name[64]; };

/* --- memory --- */
class IOMemoryMap : public OSObject {
public:
    explicit IOMemoryMap(task_t task) : task_(task) { ++task_->mappings; }
    ~IOMemoryMap() override { --task_->mappings; }
    uint64_t getAddress() const { return uint64_t(uintptr_t(this)); }
private:
    task_t task_;
};
class IOMemoryDescriptor : public OSObject {
public:
    IOMemoryMap *createMappingInTask(task_t task, uint64_t, IOOptionBits) { return new IOMemoryMap(task); }
};
class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits, uint64_t size, uint64_t) {
        return new IOBufferMemoryDescriptor(size);
    }
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t, IOOptionBits, uint64_t size, uint64_t) {
        return new IOBufferMemoryDescriptor(size);
    }
    ~IOBufferMemoryDescriptor() override { ::free(bytes_); }
    void *getBytesNoCopy() { return bytes_; }
    addr64_t getPhysicalSegment(IOByteCount, IOByteCount *, IOOptionBits) { return 0; }
private:
    explicit IOBufferMemoryDescriptor(uint64_t size) : bytes_(calloc(1, size)) {}
    void *bytes_;
};
/* The queue's shared header (IODataQueueShared.h): the guest reads from head, the kernel writes at tail. */
struct IODataQueueMemory { UInt32 queueSize; volatile UInt32 head, tail; };
/* A queue of `room` messages, whatever their size. Each one enqueued moves tail; nothing dequeues, so head stays 0. */
class IOSharedDataQueue : public OSObject {
public:
    ~IOSharedDataQueue() override { delete dataQueue; }
    virtual bool initWithCapacity(UInt32 size) {
        dataQueue = new IODataQueueMemory{size, 0, 0};
        return true;
    }
    IOMemoryDescriptor *getMemoryDescriptor() { return new IOMemoryDescriptor; }
    bool enqueue(void *, UInt32) {
        if (room <= 0) return false;
        --room;
        __atomic_fetch_add(&dataQueue->tail, 1, __ATOMIC_RELEASE);
        return true;
    }
    void setNotificationPort(mach_port_t) {}
    int room = 1 << 20;
protected:
    virtual void sendDataAvailableNotification() {}
    IODataQueueMemory *dataQueue;
};

/* --- services and user clients --- */
struct IOExternalMethodArguments {
    uint32_t version, selector;
    const uint64_t *scalarInput; uint32_t scalarInputCount;
    const void *structureInput; uint32_t structureInputSize;
    uint64_t *scalarOutput; uint32_t scalarOutputCount;
};
struct IOExternalMethodDispatch;
class IOService : public OSObject {
public:
    virtual bool start(IOService *) { return true; }
    bool attach(IOService *) { return true; }
    void detach(IOService *) {}
    void setProperty(const char *, const char *) {}
    void registerService(IOOptionBits) {}
    bool isInactive() const { return inactive_; }
    bool terminate() { inactive_ = true; return true; }
    static IOService *getResourceService() { return nullptr; }
private:
    bool inactive_ = false;
};
class IOUserClient : public IOService {
public:
    virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
    virtual IOReturn clientClose() { return kIOReturnSuccess; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) {
        return kIOReturnUnsupported;
    }
    virtual IOReturn registerNotificationPort(mach_port_t, UInt32, io_user_reference_t) { return kIOReturnUnsupported; }
};

/* --- sysctl and boot arguments --- */
struct sysctl_req { void *newptr; };
struct sysctl_oid_list {};
struct sysctl_oid {
    sysctl_oid_list *oid_parent;
    int oid_number, oid_kind;
    const char *oid_name;
    int (*oid_handler)(sysctl_oid *, void *, int, sysctl_req *);
    const char *oid_fmt, *oid_descr;
    int oid_version;
};
enum { OID_AUTO = -1, CTLTYPE_INT = 2, CTLFLAG_RW = 0x18, CTLFLAG_LOCKED = 0x00800000, CTLFLAG_OID2 = 0x00400000,
       SYSCTL_OID_VERSION = 1 };
extern sysctl_oid_list sysctl__kern_children;
inline int sysctl_handle_int(sysctl_oid *, int *, int, sysctl_req *) { return 0; }
inline void sysctl_register_oid(sysctl_oid *) {}
inline bool PE_parse_boot_argn(const char *, void *, int) { return false; }
#endif
