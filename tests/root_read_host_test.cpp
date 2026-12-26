// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the request path of Opd2515RootWindows.cpp (kern.opd2515.root_read) and of the volume name it hands APFS
// (kern.opd2515.root_volname, Opd2515RootVolname.h). tests/test_root_read.py cuts it out of the driver into
// root_read_types.inc and root_read_members.inc. The disk is memory, the hashes are not SHA-256 but as strict here.
#undef NDEBUG
#include <IOKit/IOLib.h>
#include <kern/thread.h>

#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

// ---- What the driver uses of the kernel --------------------------------------------------------------------------------

typedef int IOReturn;
typedef unsigned long long UInt64;
enum : int {
    kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnIOError = 2, kIOReturnNotReady = 3, kIOReturnNotWritable = 4,
    kIOReturnNotPrivileged = 5
};
enum { kIODirectionIn = 1, kIODirectionOut = 2 };
struct IOStorageAttributes {};
struct IOStorageCompletion {
    void *target;
    void (*action)(void *target, void *parameter, IOReturn status, UInt64 bytes);
    void *parameter;
};
struct IOMemoryDescriptor {
    std::vector<uint8_t> data;
    int direction = kIODirectionIn;
    int getDirection() const { return direction; }
    uint64_t getLength() const { return data.size(); }
    uint64_t writeBytes(uint64_t at, const void *src, uint64_t n) {
        assert(at + n <= data.size());
        memcpy(&data[at], src, n);
        return n;
    }
};

std::atomic<size_t> gAllocated{0};
size_t gRefuse = 0; // allocations of this many bytes or more fail
void *IOMalloc(size_t n) {
    if (gRefuse != 0 && n >= gRefuse) return nullptr;
    gAllocated += n;
    return malloc(n);
}
void *IOMallocZero(size_t n) {
    void *p = IOMalloc(n);
    if (p) memset(p, 0, n);
    return p;
}
void IOFree(void *p, size_t n) {
    gAllocated -= n;
    free(p);
}
IOLock *IOLockAlloc() { return new IOLock; }
void IOLockFree(IOLock *l) { delete l; }
void IOLog(const char *, ...) {}
#define THREAD_NULL thread_t()
typedef struct { int importance; } thread_precedence_policy_data_t;
typedef int *thread_policy_t;
enum { THREAD_PRECEDENCE_POLICY = 3, THREAD_PRECEDENCE_POLICY_COUNT = 1 };
std::atomic<int> gThreads{0};
int thread_policy_set(thread_t, int flavor, thread_policy_t info, int count) {
    assert(flavor == THREAD_PRECEDENCE_POLICY && count == 1 && *info < 0);
    ++gThreads;
    return KERN_SUCCESS;
}
int gBootArg = -1;
int PE_parse_boot_argn(const char *name, void *out, int size) {
    assert(std::string(name) == "root-read" && size == 4);
    if (gBootArg < 0) return 0;
    memcpy(out, &gBootArg, 4);
    return 1;
}

// ---- Disk --------------------------------------------------------------------------------------------------------------

typedef struct {
    uint64_t lba;
    uint32_t blocks;
    void *buf;
} OpdUfsRun;

constexpr uint64_t kPart = 1000, kImage = 8 * 1024 * 1024 / 4096, kTable = kImage; // the hash table follows the image
constexpr uint64_t kHead = 7;                                                      // the window starts here in the partition
std::vector<uint8_t> gDisk;
std::mutex gDiskM;
std::set<uint64_t> gBadLba;
std::vector<uint32_t> gSingle, gTogether; // blocks of each call
std::atomic<int> gStall{0};               // readers wait while it is set
std::atomic<int> gWaiting{0};

int diskRead(uint64_t lba, uint32_t blocks, void *dst) {
    if (gStall != 0 && blocks > 1) {
        ++gWaiting;
        while (gStall != 0) usleep(100);
        --gWaiting;
    }
    std::lock_guard<std::mutex> l(gDiskM);
    assert(lba >= kPart && (lba - kPart + blocks) * 4096 <= gDisk.size());
    memcpy(dst, &gDisk[(lba - kPart) * 4096], size_t(blocks) * 4096);
    for (uint32_t i = 0; i < blocks; ++i) if (gBadLba.count(lba + i)) return -1;
    return 0;
}
extern "C" int sm8845_ufs_read_blocks(uint64_t lba, uint32_t count, void *dst) {
    {
        std::lock_guard<std::mutex> l(gDiskM);
        if (count > 1) gSingle.push_back(count);
    }
    assert(count <= 64);
    return diskRead(lba, count, dst);
}
extern "C" int sm8845_ufs_read_runs(const OpdUfsRun *runs, uint32_t count) {
    assert(count == 1);
    {
        std::lock_guard<std::mutex> l(gDiskM);
        gTogether.push_back(runs->blocks);
    }
    return diskRead(runs->lba, runs->blocks, runs->buf);
}

// ---- Hashes ------------------------------------------------------------------------------------------------------------

#define VERIFIED_ROOT_H
enum { VR_OK = 0, VR_BLOCK = 1, VR_HASH_TABLE = 2, VR_BLOCK_BYTES = 4096 };
struct vr_crypto { int (*sha256)(const void *, size_t, uint8_t *); };
struct vr_view {
    const uint8_t *hashes;
    uint64_t image_bytes, block_count;
};
int fakeSha(const void *data, size_t n, uint8_t *out) {
    uint64_t h[4] = {1, 2, 3, 4};
    const uint8_t *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < n; ++i) h[i & 3] = (h[i & 3] ^ p[i] ^ (h[(i + 1) & 3] >> 7)) * 0x100000001b3ull;
    memcpy(out, h, 32);
    return 1;
}
const vr_crypto vr_xnu_crypto = {fakeSha};
int vr_verify_block(const vr_view *v, uint64_t index, const void *data, size_t n, const vr_crypto *crypto) {
    uint8_t digest[32];
    if (index >= v->block_count) return VR_BLOCK;
    crypto->sha256(data, n, digest);
    return memcmp(digest, v->hashes + index * 32, 32) == 0 ? VR_OK : VR_BLOCK;
}
#include "VrootTableCache.h"
#include "Opd2515RootVolname.h"

extern "C" {
volatile uint32_t opd2515_root_window_integrity_failures = 0;
volatile uint32_t opd2515_root_window_read_failures = 0;
volatile uint64_t opd2515_root_window_verified_blocks = 0;
volatile uint64_t opd2515_root_window_requests = 0;
volatile uint32_t opd2515_root_volname = 1;
volatile uint32_t opd2515_root_volname_windows = 0;
volatile uint64_t opd2515_root_volname_replaced = 0;
volatile uint64_t opd2515_root_volname_off = 0;
volatile uint64_t opd2515_root_volname_other = 0;
uint32_t opd2515_root_read_get(void);
int opd2515_root_read_set(uint32_t level);
void opd2515_root_read_format(char *buf, uint32_t cap);
void opd2515_root_volname_format(char *buf, uint32_t cap);
}
class Opd2515RootWindow;

namespace {
#include "root_read_types.inc"
}

class Opd2515RootWindow {
public:
    const UfsPartitionSource *src = nullptr;
    char label[32] = "test";
    uint64_t offset = 0, capacity = 0;
    struct vr_view verified = {};
    struct VrootTable table = {};
    VrootShared *shared = nullptr;
    const opd_volname::Pin *volnamePin = nullptr;
    static constexpr unsigned kReadPool = 8;
    unsigned char *snapshotPool[kReadPool] = {};
    uint32_t pieceBytes = 0, poolInUseMask = 0;
    IOLock *lock = nullptr;
    uint32_t traceReads = 0;

    bool allocPool(uint32_t bytes);
    void freePool();
    unsigned acquireBuf(unsigned char **outBuf);
    void releaseBuf(unsigned slot);
    IOReturn readVerified(uint64_t sector, uint32_t bytes, unsigned char *buf);
    void serve(const RootJob &job);
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, IOStorageAttributes *attributes,
                              IOStorageCompletion *completion);
};
#include "root_read_members.inc"

namespace {

// ---- Harness -----------------------------------------------------------------------------------------------------------

UfsPartitionSource gSource;
std::vector<uint8_t> gHashes, gPageHashes;
std::vector<uint32_t> gWhere;
VrootShared gShared;

void makeDisk() {
    const uint64_t tableBlocks = kImage * 32 / 4096;
    gDisk.resize((kHead + kImage + tableBlocks) * 4096);
    std::mt19937_64 rng(7);
    for (size_t i = 0; i < (kHead + kImage) * 4096; i += 8) {
        const uint64_t v = rng();
        memcpy(&gDisk[i], &v, 8);
    }
    gHashes.resize(kImage * 32);
    for (uint64_t b = 0; b < kImage; ++b) fakeSha(&gDisk[(kHead + b) * 4096], 4096, &gHashes[b * 32]);
    memcpy(&gDisk[(kHead + kTable) * 4096], gHashes.data(), gHashes.size());
    gPageHashes.resize(tableBlocks * 32);
    for (uint64_t p = 0; p < tableBlocks; ++p) fakeSha(&gHashes[p * 4096], 4096, &gPageHashes[p * 32]);
    gSource = {kPart, gDisk.size(), nullptr};
}

// `cached`: the hashes come through VrootTableCache with 2 places, so requests of several threads meet in it.
Opd2515RootWindow *makeWindow(bool cached) {
    auto *w = new Opd2515RootWindow;
    w->src = &gSource;
    w->offset = kHead * 4096;
    w->capacity = kImage * 8;
    w->verified = {cached ? nullptr : gHashes.data(), kImage * 4096, kImage};
    if (cached) {
        gWhere.assign(gPageHashes.size() / 32, 0);
        w->table = {gPageHashes.data(), gWhere.data(), kImage * 32, gPageHashes.size() / 32, (kHead + kTable) * 4096};
        gShared.lock = IOLockAlloc();
        gShared.cache.pages = static_cast<uint8_t *>(malloc(2 * 4096));
        gShared.cache.entries = static_cast<VrootCacheEntry *>(calloc(2, sizeof(VrootCacheEntry)));
        gShared.cache.count = 2;
        w->shared = &gShared;
    }
    w->lock = IOLockAlloc();
    if (!w->allocPool(gRootMax) && (gRootMax == kChunk || !w->allocPool(kChunk))) abort();
    return w;
}

struct Request {
    IOMemoryDescriptor buffer;
    uint64_t sector = 0;
    std::atomic<int> done{0};
    IOReturn status = -1;
    uint64_t bytes = 0;
    std::thread::id on;

    void start(Opd2515RootWindow *w, uint64_t at, uint64_t count) {
        sector = at;
        buffer.data.assign(count * 512, 0xee);
        // Gone when this returns, as in the storage driver above
        IOStorageCompletion c = {this, [](void *t, void *, IOReturn s, UInt64 n) {
            auto *r = static_cast<Request *>(t);
            r->status = s;
            r->bytes = n;
            r->on = std::this_thread::get_id();
            assert(++r->done == 1);
        }, nullptr};
        assert(w->doAsyncReadWrite(&buffer, at, count, nullptr, &c) == kIOReturnSuccess);
        memset(static_cast<void *>(&c), 0x55, sizeof(c));
    }
    void wait() { while (done == 0) usleep(50); }
    bool good() {
        wait();
        return status == kIOReturnSuccess && bytes == buffer.data.size() &&
               memcmp(buffer.data.data(), &gDisk[kHead * 4096 + sector * 512], bytes) == 0;
    }
};
void forgetCalls() {
    std::lock_guard<std::mutex> l(gDiskM);
    gSingle.clear();
    gTogether.clear();
}
typedef std::vector<uint32_t> Calls;

void off() {
    assert(opd2515_root_read_get() == 0);
    rootReadBoot();
    assert(gRootMax == 256 * 1024 && gRootRead == 0);
    Opd2515RootWindow *w = makeWindow(false);
    assert(gAllocated == 8 * (256 * 1024 + 4096)); // the memory of the buffers and nothing else
    Request a, b;
    a.start(w, 0, 512);
    assert(a.done == 1 && a.on == std::this_thread::get_id() && a.good() && gSingle == Calls{64} && gTogether.empty());
    forgetCalls();
    b.start(w, 8 * 100 + 3, 2048); // more than the limit, and not on a block
    assert(b.done == 1 && b.good() && gTogether.empty() && gSingle == (Calls{64, 64, 64, 64}));
    assert(gThreads == 0 && !gRootWorkers && gAllocated == 8 * (256 * 1024 + 4096));
    // Without the boot argument 1 changes nothing for the requests that macOS sends then.
    forgetCalls();
    assert(opd2515_root_read_set(3) == -22 && opd2515_root_read_set(1) == 0);
    Request c;
    c.start(w, 0, 512);
    assert(c.good() && gSingle == Calls{64} && gTogether.empty() && gThreads == 0);
    assert(opd2515_root_read_set(0) == 0);
}

void bigPieces() {
    gBootArg = 1;
    rootReadBoot();
    assert(gRootMax == 1024 * 1024 && gRootRead == 1 && gThreads == 0);
    Opd2515RootWindow *w = makeWindow(false);
    assert(gAllocated == 8 * (1024 * 1024 + 4096));
    Request a, b, c, d;
    a.start(w, 0, 2048);
    assert(a.done == 1 && a.on == std::this_thread::get_id() && a.good() && gTogether == Calls{256} && gSingle.empty());
    forgetCalls();
    b.start(w, 8 * 300 + 5, 2048);
    assert(b.good() && gTogether == Calls{257} && gSingle.empty());
    forgetCalls();
    c.start(w, w->capacity - 2560, 2560);
    assert(c.good() && gTogether == Calls{256} && gSingle == Calls{64}); // the rest is one command
    // Turned off while it runs: the pieces of now, in the same buffers.
    forgetCalls();
    assert(opd2515_root_read_set(0) == 0);
    d.start(w, 0, 2048);
    assert(d.good() && gTogether.empty() && gSingle == (Calls{64, 64, 64, 64}));
    // No memory for large buffers: the window works with small ones.
    w->freePool();
    assert(gAllocated == 0);
    gRefuse = 1024 * 1024;
    Opd2515RootWindow *s = makeWindow(false);
    assert(s->pieceBytes == 256 * 1024 && gAllocated == 8 * (256 * 1024 + 4096));
}

void threads() {
    gBootArg = 2;
    rootReadBoot();
    assert(gRootRead == 2 && gThreads == 4);
    Opd2515RootWindow *w = makeWindow(false);
    // The caller goes on while the disk and the check work; a small request stays with it.
    gStall = 1;
    Request r[4];
    for (int i = 0; i < 4; ++i) r[i].start(w, uint64_t(i) * 2048, 2048);
    while (gWaiting != 4) usleep(100);
    for (Request &x : r) assert(x.done == 0);
    Request small;
    small.start(w, 0, 8);
    assert(small.done == 1 && small.on == std::this_thread::get_id() && small.good());
    gStall = 0;
    for (Request &x : r) assert(x.good() && x.on != std::this_thread::get_id());
    // 64 KB is the first size that goes to them.
    Request below, at;
    below.start(w, 0, 127);
    assert(below.done == 1 && below.good());
    at.start(w, 0, 128);
    assert(at.good() && at.on != std::this_thread::get_id());
    char text[256];
    opd2515_root_read_format(text, sizeof(text));
    assert(std::string(text).find("level=2 max_kb=1024 threads=4 requests=7 handed=5 together=4 ") == 0);
    // All places taken: the caller does it itself, and nothing is lost.
    gStall = 1;
    std::vector<Request> many(4 + RootWorkers::kJobs);
    for (int i = 0; i < 4; ++i) many[size_t(i)].start(w, 0, 128);
    while (gWaiting != 4) usleep(100);
    for (size_t i = 4; i < many.size(); ++i) many[i].start(w, i * 128, 128);
    std::thread late([] { while (gWaiting != 5) usleep(100); gStall = 0; });
    Request own;
    own.start(w, 0, 128);
    assert(own.done == 1 && own.on == std::this_thread::get_id() && own.good());
    late.join();
    for (Request &x : many) assert(x.good());
    // Switching back and forth makes no more threads.
    assert(opd2515_root_read_set(0) == 0 && opd2515_root_read_set(2) == 0 && gThreads == 4);
}

void failures() {
    gBootArg = 2;
    rootReadBoot();
    Opd2515RootWindow *w = makeWindow(false);
    for (uint32_t level = 0; level <= 2; ++level) {
        assert(opd2515_root_read_set(level) == 0);
        // One altered bit: the whole piece is refused and none of it reaches the reader.
        const uint32_t before = opd2515_root_window_integrity_failures;
        gDisk[(kHead + 300) * 4096 + 77] ^= 1;
        Request a;
        a.start(w, 256 * 8, 2048);
        a.wait();
        assert(a.status == kIOReturnNotPrivileged && a.bytes == 0 && opd2515_root_window_integrity_failures == before + 1);
        for (uint8_t v : a.buffer.data) assert(v == 0xee);
        for (uint32_t i = 0; i < Opd2515RootWindow::kReadPool; ++i) {
            const auto &d = w->snapshotPool[i];
            assert(memcmp(d, &gDisk[(kHead + 256) * 4096], 4096) != 0); // nor does it stay in the buffer
        }
        gDisk[(kHead + 300) * 4096 + 77] ^= 1;
        // A read error in the last command
        const uint32_t reads = opd2515_root_window_read_failures;
        gBadLba = {kPart + kHead + 500};
        Request b;
        b.start(w, 256 * 8, 2048);
        b.wait();
        assert(b.status == kIOReturnIOError && b.bytes <= 768 * 1024 && opd2515_root_window_read_failures == reads + 1);
        gBadLba.clear();
        Request c;
        c.start(w, 256 * 8, 2048);
        assert(c.good());
    }
}

// Requests of many threads while the setting changes all the time, with a hash table cache of two pages.
void changesUnderLoad() {
    gBootArg = 2;
    rootReadBoot();
    Opd2515RootWindow *w = makeWindow(true);
    std::atomic<bool> stop{false};
    std::thread knob([&] { for (uint32_t i = 0; !stop; ++i) { assert(opd2515_root_read_set(i % 3) == 0); usleep(300); } });
    std::vector<std::thread> t;
    for (unsigned n = 0; n < 8; ++n) {
        t.emplace_back([w, n] {
            std::mt19937 rng(n);
            for (int i = 0; i < 40; ++i) {
                Request r[3];
                for (Request &x : r) {
                    const uint64_t count = 1 + rng() % 2048;
                    x.start(w, rng() % (w->capacity - count), count);
                }
                for (Request &x : r) assert(x.good());
            }
        });
    }
    for (std::thread &x : t) x.join();
    stop = true;
    knob.join();
    assert(opd2515_root_window_integrity_failures == 0 && gShared.cache.stats.failures == 0 && w->poolInUseMask == 0);
    // A block of the hash table that was altered
    opd2515_root_read_set(2);
    Request a, b;
    a.start(w, 0, 2048); // both places of the cache hold other pages after this
    assert(a.good());
    gDisk[(kHead + kTable + 10) * 4096] ^= 1;
    b.start(w, 1280 * 8, 2048);
    b.wait();
    assert(b.status == kIOReturnNotPrivileged && b.bytes == 0 && opd2515_root_window_integrity_failures == 1);
}

// No memory for the threads at boot: the large pieces work without them, and the threads can be had later.
void noThreads() {
    gBootArg = 2;
    gRefuse = 1;
    rootReadBoot();
    gRefuse = 0;
    assert(gRootMax == 1024 * 1024 && gRootRead == 1 && !gRootWorkers && gThreads == 0 && gAllocated == 0);
    Opd2515RootWindow *w = makeWindow(false);
    Request a, b;
    a.start(w, 0, 2048);
    assert(a.done == 1 && a.good() && gTogether == Calls{256});
    gRefuse = 1;
    assert(opd2515_root_read_set(2) == -16 && gRootRead == 1);
    gRefuse = 0;
    assert(opd2515_root_read_set(2) == 0 && gThreads == 4);
    b.start(w, 0, 2048);
    assert(b.good() && b.on != std::this_thread::get_id());
}

// The threads still finish what they were given when they are turned off.
void offWithRequestsWaiting() {
    gBootArg = 2;
    rootReadBoot();
    Opd2515RootWindow *w = makeWindow(false);
    gStall = 1;
    std::vector<Request> many(4 + 20);
    for (int i = 0; i < 4; ++i) many[size_t(i)].start(w, 0, 2048);
    while (gWaiting != 4) usleep(100);
    for (size_t i = 4; i < many.size(); ++i) many[i].start(w, i * 512, 2048);
    assert(opd2515_root_read_set(0) == 0);
    forgetCalls();
    gStall = 0;
    for (Request &x : many) assert(x.good() && x.on != std::this_thread::get_id());
    assert(gTogether.empty() && gSingle == Calls(20 * 4, 64)); // in the pieces of the new setting
    Request own;
    own.start(w, 0, 2048);
    assert(own.done == 1 && own.good() && w->poolInUseMask == 0);
}

// ---- Volume name -------------------------------------------------------------------------------------------------------

// Block `b` of the window becomes `data`, with the hash tables that go with it.
void setBlock(uint64_t b, const std::vector<uint8_t> &data) {
    assert(data.size() == 4096);
    memcpy(&gDisk[(kHead + b) * 4096], data.data(), 4096);
    fakeSha(data.data(), 4096, &gHashes[b * 32]);
    memcpy(&gDisk[(kHead + kTable) * 4096], gHashes.data(), gHashes.size());
    const uint64_t page = b * 32 / 4096;
    fakeSha(&gHashes[page * 4096], 4096, &gPageHashes[page * 32]);
}

uint64_t storedSum(const uint8_t *block) {
    uint64_t sum = 0;
    for (unsigned i = 0; i < 8; ++i) sum |= uint64_t(block[i]) << (8 * i);
    return sum;
}

void volname() {
    using namespace opd_volname;
    // Fletcher-64 as APFS stores it (values of scripts/root_volname_pin.py, which checks it on Apple's images)
    std::vector<uint8_t> v(4096);
    for (size_t i = 0; i < v.size(); ++i) v[i] = uint8_t(i * 7 + 3);
    assert(fletcher64(v.data(), 4096) == 0x5693ee3ff7a83be8ull);
    std::fill(v.begin(), v.end(), 0);
    assert(fletcher64(v.data(), 4096) == ~0ull);

    // Only the SystemOS window of a pinned image has a pin.
    const Pin &known = kPins[0];
    assert(std::string(known.build) == "26C91" && known.block == 107341);
    assert(pinFor("SystemOS", known.imageSha) == &known);
    assert(!pinFor("OS", known.imageSha) && !pinFor("App", known.imageSha) && !pinFor(nullptr, known.imageSha));
    uint8_t other[32];
    memcpy(other, known.imageSha, 32);
    other[31] ^= 1;
    assert(!pinFor("SystemOS", other));

    // A volume superblock with a name and a good checksum at block 300
    constexpr uint64_t kSb = 300;
    std::mt19937_64 rng(11);
    std::vector<uint8_t> sb(4096);
    for (uint8_t &x : sb) x = uint8_t(rng());
    memcpy(&sb[0x20], "APSB", 4);
    memset(&sb[kNameOffset], 0, kNameBytes);
    memcpy(&sb[kNameOffset], "FizzC26C91.arm64eSystemCryptex", 30);
    const uint64_t sum = fletcher64(sb.data(), 4096);
    for (unsigned i = 0; i < 8; ++i) sb[i] = uint8_t(sum >> (8 * i));
    setBlock(kSb, sb);
    std::vector<uint8_t> named = sb;
    memset(&named[kNameOffset], 0, kNameBytes);
    memcpy(&named[kNameOffset], "Macintosh HD", 12);
    const uint64_t namedSum = fletcher64(named.data(), 4096);
    for (unsigned i = 0; i < 8; ++i) named[i] = uint8_t(namedSum >> (8 * i));
    assert(storedSum(named.data()) == fletcher64(named.data(), 4096) && namedSum != sum);

    Pin pin = {"test", {}, kSb, {}};
    fakeSha(sb.data(), 4096, pin.blockSha);
    const std::vector<uint8_t> disk = gDisk;
    auto counts = [](uint64_t replaced, uint64_t off, uint64_t other) {
        return opd2515_root_volname_replaced == replaced && opd2515_root_volname_off == off &&
               opd2515_root_volname_other == other;
    };
    // `expect` is what the reader gets from sector `at` on: the disk, with the named block where it lies in the request.
    auto expectAt = [&](uint64_t at, uint64_t count, bool replaced) {
        std::vector<uint8_t> want(&gDisk[kHead * 4096 + at * 512], &gDisk[kHead * 4096 + (at + count) * 512]);
        for (uint64_t i = 0; i < want.size(); ++i) {
            const uint64_t pos = at * 512 + i;
            if (replaced && pos / 4096 == kSb) want[i] = named[pos % 4096];
        }
        return want;
    };
    for (int cached = 0; cached < 2; ++cached) {
        opd2515_root_volname_replaced = opd2515_root_volname_off = opd2515_root_volname_other = 0;
        Opd2515RootWindow *w = makeWindow(cached != 0);
        w->volnamePin = &pin;
        for (uint32_t level = 0; level <= 1; ++level) {
            assert(opd2515_root_read_set(level) == 0);
            const uint64_t base = opd2515_root_volname_replaced;
            // The whole block, a request that holds it among others, the sector with the name (0x2C0..0x3C0) and one
            // without a change: each is read with the whole block, so each counts.
            const uint64_t at[] = {kSb * 8, kSb * 8 - 1000, kSb * 8 + 1, kSb * 8 + 5}, count[] = {8, 2048, 1, 1};
            for (unsigned i = 0; i < 4; ++i) {
                Request r;
                r.start(w, at[i], count[i]);
                r.wait();
                assert(r.status == kIOReturnSuccess && r.buffer.data == expectAt(at[i], count[i], true));
            }
            assert(counts(base + 4, 0, 0));
            // Requests without the block do not count.
            Request e;
            e.start(w, (kSb + 1) * 8, 512);
            assert(e.good() && counts(base + 4, 0, 0));
        }
        // The first sector holds the checksum, so it changes too.
        Request first;
        first.start(w, kSb * 8, 1);
        first.wait();
        assert(first.status == kIOReturnSuccess && first.buffer.data == expectAt(kSb * 8, 1, true));
        assert(memcmp(first.buffer.data.data(), named.data(), 8) == 0 && memcmp(first.buffer.data.data(), sb.data(), 8) != 0);
        const uint64_t replaced = opd2515_root_volname_replaced;

        // The switch is read when the window is configured: turning it off later leaves every read of this boot alike.
        opd2515_root_volname = 0;
        Request off;
        off.start(w, kSb * 8, 8);
        off.wait();
        assert(off.status == kIOReturnSuccess && off.buffer.data == expectAt(kSb * 8, 8, true) && counts(replaced + 1, 0, 0));
        opd2515_root_volname = 1;
        const uint64_t afterOff = replaced + 1;

        // A block with another SHA-256 than the pin's stays as it is.
        pin.blockSha[0] ^= 1;
        Request changed;
        changed.start(w, kSb * 8, 8);
        assert(changed.good() && counts(afterOff, 0, 1));
        pin.blockSha[0] ^= 1;

        // Without a pin nothing changes and nothing counts.
        w->volnamePin = nullptr;
        Request none;
        none.start(w, kSb * 8, 8);
        assert(none.good() && counts(afterOff, 0, 1));
        w->volnamePin = &pin;

        // A block that fails the hash check is refused before the name is looked at.
        const uint32_t failures = opd2515_root_window_integrity_failures;
        gDisk[(kHead + kSb) * 4096 + 0x2C0] ^= 1;
        Request bad;
        bad.start(w, kSb * 8, 8);
        bad.wait();
        assert(bad.status == kIOReturnNotPrivileged && bad.bytes == 0 && counts(afterOff, 0, 1) &&
               opd2515_root_window_integrity_failures == failures + 1);
        gDisk[(kHead + kSb) * 4096 + 0x2C0] ^= 1;

        // The disk itself is never changed.
        assert(gDisk == disk);
        assert(opd2515_root_read_set(0) == 0);
    }

    char text[128];
    opd2515_root_volname_format(text, sizeof(text));
    assert(std::string(text) == "on=1 windows=0 replaced=" + std::to_string(opd2515_root_volname_replaced) +
                                " off=0 other=1");
}

}  // namespace

#include <sys/wait.h>

int main() {
    makeDisk();
    void (*const scenarios[])() = {off, bigPieces, threads, failures, changesUnderLoad, noThreads, offWithRequestsWaiting, volname};
    unsigned ran = 0;
    for (auto *fn : scenarios) {
        fflush(nullptr);
        const pid_t child = fork(); // the driver keeps its state in static variables
        if (child == 0) {
            alarm(60);
            fn();
            _exit(0);
        }
        int status = 0;
        assert(child > 0 && waitpid(child, &status, 0) == child);
        if (status != 0) {
            fprintf(stderr, "FAIL: root_read_host_test: scenario %u (status %#x)\n", ran, unsigned(status));
            return 1;
        }
        ++ran;
    }
    std::printf("PASS: root_read_host_test (%u scenarios: off, 1 MB pieces, threads, failures, changes under load, no memory for threads, off with requests waiting, volume name)\n", ran);
    return 0;
}
