/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests: what qcom_iris/kernel/VtHost.cpp uses of the kernel, over the C library and pthreads. Memory is real, a memory descriptor's
 * wiring and mapping always work, the only IOSurfaces are those of the test's own IOSurfaceRoot (opdHostSurfaceRoot), and the clock is the
 * test's to put forward (opdHostClockAhead). */
#ifndef OPD_HOST_VT_HOST_KERNEL_H
#define OPD_HOST_VT_HOST_KERNEL_H
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <vector>

typedef int kern_return_t, IOReturn, wait_result_t;
typedef uint32_t IOOptionBits, natural_t, mach_msg_type_number_t, mach_port_name_t;
typedef uint64_t AbsoluteTime, IOByteCount, mach_vm_address_t;
typedef struct opdHostTask *task_t;
typedef struct opdHostMap *vm_map_t;
typedef struct opdHostSpace *ipc_space_t;
typedef struct opdHostThread *thread_t;
constexpr task_t kernel_task = nullptr;
inline task_t current_task() { return nullptr; }
enum { KERN_SUCCESS = 0, KERN_FAILURE = 5, THREAD_UNINT = 0, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1 };
enum : int { kIOReturnSuccess = 0, kIOReturnUnsupported = -1 };
enum : IOOptionBits {
    kIODirectionIn = 1, kIODirectionOut = 2, kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 0x10, kIOMemoryPageable = 0x20,
    kIOMemoryMapperNone = 0x800, kIOMemoryPersistent = 0x10000, kIOMapAnywhere = 1, kIOMemoryIncoherentIOFlush = 1,
};

/* The clock: a tick is a nanosecond. */
inline std::atomic<uint64_t> opdHostClockAhead{0};
inline uint64_t mach_absolute_time() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec) + opdHostClockAhead;
}
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *ticks) { *ticks = ns; }
inline void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) { *ns = ticks; }
constexpr uint32_t kMillisecondScale = 1000000;
inline void clock_interval_to_deadline(uint32_t count, uint32_t scale, uint64_t *deadline) { *deadline = mach_absolute_time() + uint64_t(count) * scale; }
inline void clock_interval_to_absolutetime_interval(uint32_t count, uint32_t scale, uint64_t *t) { *t = uint64_t(count) * scale; }
inline void IOSleep(unsigned ms) { usleep(ms * 1000); }

/* Sleeps end at every wake-up of the lock, whatever the event: the callers look again, as they must in the kernel. */
struct IOLock { pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER; pthread_cond_t wake = PTHREAD_COND_INITIALIZER; };
inline IOLock *IOLockAlloc() { return new IOLock(); }
inline void IOLockFree(IOLock *l) {   /* kept: a worker's last wake-up may come after it, and the kernel's does not touch the lock */
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    static std::vector<IOLock *> *freed = new std::vector<IOLock *>();
    pthread_mutex_lock(&mutex);
    freed->push_back(l);
    pthread_mutex_unlock(&mutex);
}
inline void IOLockLock(IOLock *l) { pthread_mutex_lock(&l->mutex); }
inline void IOLockUnlock(IOLock *l) { pthread_mutex_unlock(&l->mutex); }
inline int IOLockSleep(IOLock *l, volatile void *, int) { return pthread_cond_wait(&l->wake, &l->mutex); }
inline int IOLockSleepDeadline(IOLock *l, volatile void *, uint64_t deadline, int) {
    if (mach_absolute_time() >= deadline) return THREAD_TIMED_OUT;
    timespec t;   /* a millisecond at a time: the test's clock may jump past the deadline */
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_nsec += 1000000;
    if (t.tv_nsec >= 1000000000) { t.tv_nsec -= 1000000000; ++t.tv_sec; }
    pthread_cond_timedwait(&l->wake, &l->mutex, &t);
    return mach_absolute_time() >= deadline ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}
inline void IOLockWakeup(IOLock *l, volatile void *, bool) { pthread_cond_broadcast(&l->wake); }

struct opdHostThread { void (*run)(void *, wait_result_t); void *argument; };
inline void *opdHostThreadStart(void *p) {
    const opdHostThread t = *static_cast<opdHostThread *>(p);
    delete static_cast<opdHostThread *>(p);
    t.run(t.argument, 0);
    return nullptr;
}
inline int kernel_thread_start(void (*run)(void *, wait_result_t), void *argument, thread_t *thread) {
    pthread_t made;
    *thread = nullptr;   /* no one looks at it */
    if (pthread_create(&made, nullptr, opdHostThreadStart, new opdHostThread{run, argument})) return KERN_FAILURE;
    pthread_detach(made);
    return KERN_SUCCESS;
}
inline void thread_deallocate(thread_t) {}
inline thread_t current_thread() { return nullptr; }
inline void thread_terminate(thread_t) {}   /* its callers return right after it */

/* A thread call: a thread of its own that looks at the test's clock every millisecond. */
typedef void *thread_call_param_t;
struct opdHostCall {
    void (*run)(thread_call_param_t, thread_call_param_t);
    void *argument;
    IOLock lock;
    uint64_t deadline = 0;   /* 0: not entered */
    bool running = false, freed = false;
};
typedef opdHostCall *thread_call_t;
inline void *opdHostCallThread(void *p) {
    thread_call_t c = static_cast<thread_call_t>(p);
    IOLockLock(&c->lock);
    while (!c->freed) {
        if (!c->deadline || mach_absolute_time() < c->deadline) {
            IOLockSleepDeadline(&c->lock, nullptr, mach_absolute_time() + 1000000, THREAD_UNINT);
            continue;
        }
        c->deadline = 0;
        c->running = true;
        IOLockUnlock(&c->lock);
        c->run(c->argument, nullptr);
        IOLockLock(&c->lock);
        c->running = false;
        IOLockWakeup(&c->lock, nullptr, false);
    }
    IOLockUnlock(&c->lock);
    delete c;
    return nullptr;
}
inline bool gNoThreadCalls;   // thread_call_allocate finds no memory
inline thread_call_t thread_call_allocate(void (*run)(thread_call_param_t, thread_call_param_t), void *argument) {
    if (gNoThreadCalls) return nullptr;
    pthread_t made;
    thread_call_t c = new opdHostCall{run, argument, {}};
    if (pthread_create(&made, nullptr, opdHostCallThread, c)) { delete c; return nullptr; }
    pthread_detach(made);
    return c;
}
inline bool thread_call_enter_delayed(thread_call_t c, uint64_t deadline) {
    IOLockLock(&c->lock);
    const bool was = c->deadline;
    c->deadline = deadline;
    IOLockUnlock(&c->lock);
    return was;
}
/* As the kernel's for a call not made with THREAD_CALL_OPTIONS_ONCE: it waits for the one that runs only if it cancelled none. */
inline bool thread_call_cancel_wait(thread_call_t c) {
    IOLockLock(&c->lock);
    const bool was = c->deadline;
    c->deadline = 0;
    while (!was && c->running) IOLockSleep(&c->lock, nullptr, THREAD_UNINT);
    IOLockUnlock(&c->lock);
    return was;
}
inline bool thread_call_free(thread_call_t c) {   /* as the kernel's: not one that is entered */
    IOLockLock(&c->lock);
    const bool free = !c->deadline;
    c->freed = free;
    IOLockUnlock(&c->lock);
    return free;
}

/* What else happens while a thread is at its next allocation: a test's step between two looks of the driver at its state. Once. */
inline thread_local void (*opdHostAtMalloc)() = nullptr;
/* Memory is short for allocations of this many bytes, so many times. */
inline std::atomic<size_t> opdHostShortOf{0};
inline std::atomic<unsigned> opdHostShortTimes{0};
inline void *IOMalloc(size_t n) {
    if (n && n == opdHostShortOf && opdHostShortTimes) { --opdHostShortTimes; return nullptr; }
    if (void (*step)() = opdHostAtMalloc) { opdHostAtMalloc = nullptr; step(); }
    return malloc(n ? n : 1);
}
inline void *IOMallocZero(size_t n) { return calloc(1, n ? n : 1); }
inline void IOFree(void *p, size_t) { free(p); }
#define IOMallocData IOMalloc
#define IOMallocZeroData IOMallocZero
#define IOFreeData IOFree
inline void IOLog(const char *, ...) {}
inline size_t opdHostStrlcpy(char *to, const char *from, size_t room) {
    if (room) snprintf(to, room, "%s", from);
    return strlen(from);
}
#define strlcpy opdHostStrlcpy
inline const char *opdHostStrnstr(const char *in, const char *what, size_t) { return strstr(in, what); }
#define strnstr opdHostStrnstr   /* a Mac's <string.h> has one of its own */
inline bool PE_parse_boot_argn(const char *, void *, int) { return false; }
#define OSCompareAndSwapPtr(from, to, at) __sync_bool_compare_and_swap((at), decltype(+*(at))(from), (to))

class OSObject {
public:
    virtual ~OSObject() {}
    void retain() { ++count; }
    void release() { if (!--count) delete this; }
    struct Meta { const char *getClassName() const { return "none"; } };
    const Meta *getMetaClass() const { static const Meta m; return &m; }
private:
    std::atomic<int> count{1};
};
#define OSDynamicCast(type, object) (dynamic_cast<type *>(object))
#define OSSafeReleaseNULL(object) do { if (object) (object)->release(); (object) = nullptr; } while (0)
class OSString : public OSObject {
public:
    explicit OSString(const char *s = "") : text(s) {}
    const char *getCStringNoCopy() const { return text; }
private:
    const char *text;
};
class OSDictionary : public OSObject {};
class OSIterator : public OSObject { public: virtual OSObject *getNextObject() { return nullptr; } };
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
class IOUserClient;
class IOService;
inline IOService *opdHostSurfaceRoot = nullptr;
class IOService : public OSObject {
public:
    static OSDictionary *serviceMatching(const char *) { return opdHostSurfaceRoot ? new OSDictionary() : nullptr; }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t) { return opdHostSurfaceRoot; }
    virtual OSIterator *getClientIterator() { return nullptr; }
    virtual IOReturn newUserClient(task_t, void *, uint32_t, OSDictionary *, IOUserClient **) { return kIOReturnUnsupported; }
    virtual OSObject *getProperty(const char *) { return nullptr; }
};
class IOUserClient : public IOService {
public:
    virtual IOReturn callExternalMethod(uint32_t, IOExternalMethodArguments *) { return kIOReturnUnsupported; }
    IOReturn clientClose() { return kIOReturnSuccess; }
};
class IOUserClient2022 : public IOUserClient { public: IOReturn externalMethod(uint32_t, IOExternalMethodArgumentsOpaque *) { return kIOReturnUnsupported; } };

class IOMemoryMap : public OSObject { public: uint64_t getVirtualAddress() const { return at; } uint64_t at = 0; };
class IOMemoryDescriptor : public OSObject {
public:
    static IOMemoryDescriptor *withAddressRange(uint64_t address, uint64_t length, IOOptionBits, task_t) {
        IOMemoryDescriptor *m = new IOMemoryDescriptor();
        m->bytes = reinterpret_cast<uint8_t *>(uintptr_t(address));
        m->length = length;
        return m;
    }
    IOReturn prepare(IOOptionBits = 0) { return kIOReturnSuccess; }
    IOReturn complete(IOOptionBits = 0) { return kIOReturnSuccess; }
    uint64_t getLength() const { return length; }
    IOReturn performOperation(IOOptionBits, uint64_t, uint64_t) { return kIOReturnSuccess; }
    uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *run, IOOptionBits) { *run = length - offset; return uint64_t(uintptr_t(bytes)) + offset; }
    IOMemoryMap *createMappingInTask(task_t, uint64_t, IOOptionBits) { IOMemoryMap *m = new IOMemoryMap(); m->at = uint64_t(uintptr_t(bytes)); return m; }
protected:
    uint8_t *bytes = nullptr;
    uint64_t length = 0;
};
class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits, uint64_t capacity, uint64_t = 1) {
        IOBufferMemoryDescriptor *m = new IOBufferMemoryDescriptor();
        m->bytes = static_cast<uint8_t *>(calloc(1, capacity));
        m->length = capacity;
        return m;
    }
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t t, IOOptionBits o, uint64_t capacity, uint64_t) { return inTaskWithOptions(t, o, capacity); }
    void *getBytesNoCopy() { return bytes; }
    ~IOBufferMemoryDescriptor() override { free(bytes); }
};

struct vm_region_submap_short_info_data_64_t { uint64_t offset; uint32_t object_id; int is_submap; };
typedef struct vm_region_submap_info_64 *vm_region_submap_info_64_t;
constexpr mach_msg_type_number_t VM_REGION_SUBMAP_SHORT_INFO_COUNT_64 = sizeof(vm_region_submap_short_info_data_64_t) / 4;
#endif
