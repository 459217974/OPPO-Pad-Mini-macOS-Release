// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the generated NativeRamBlock attachment and write latch on a fallible memory store.
// tests/test_ram_block_latch.py extracts the members under test from the patched source.
#undef NDEBUG
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "DirectDisk.h"
#include "Opd2515RamLatch.h"

typedef int IOReturn;
enum { kIOReturnSuccess = 0, kIOReturnIOError = 5 };
enum { kIODirectionIn = 1, kIODirectionOut = 2 };
struct IOLock {};
struct IORWLock {};
// Run once by the next lock call of that kind: what another thread did while this one waited, or sees once it may run.
static std::function<void()> gOnRange, gOnFlushRead, gOnLock, gOnUnlock;
static void runOnce(std::function<void()> &hook) {
  std::function<void()> h;
  h.swap(hook);
  if (h) h();
}
static void IOLockLock(IOLock *) { runOnce(gOnLock); }
static void IOLockUnlock(IOLock *) { runOnce(gOnUnlock); }
static int gRwHeld;
static void IORWLockRead(IORWLock *) { runOnce(gOnFlushRead); ++gRwHeld; }
static void IORWLockWrite(IORWLock *) { ++gRwHeld; }
static void IORWLockUnlock(IORWLock *) { --gRwHeld; }
static uint64_t gClock = 0;
static uint64_t mach_absolute_time() { return ++gClock; }
static bool PE_parse_boot_argn(const char *, void *, unsigned long) { return false; }

struct IOMemoryDescriptor {
  int direction;
  std::vector<uint8_t> data;
  int getDirection() const { return direction; }
  uint64_t readBytes(uint64_t at, void *p, uint64_t n) { memcpy(p, &data[at], n); return n; }
  uint64_t writeBytes(uint64_t at, const void *p, uint64_t n) { memcpy(&data[at], p, n); return n; }
};

// The store window, with one injected failure per kind of command.
static std::vector<uint8_t> gMedium;
static bool gFailRead, gFailWrite, gFailSync;
static unsigned gWrites, gSyncs;
static std::vector<std::string> gLog;

extern "C" {
static uint64_t native_data_persist_loaded, native_data_persist_writes, native_data_persist_syncs, native_data_persist_errors,
    native_data_persist_present, native_data_flushes, native_data_flush_ticks, native_data_flush_blocks, native_data_timer_flushes;
static uint32_t native_data_persist_state, native_data_write_latched;
struct NativeUfsStoreRun { uint64_t rel; uint32_t blocks; void *dst; };

static int native_ufs_store_read(uint64_t b, uint32_t n, void *d) {
  if (gFailRead) return 0;
  memcpy(d, &gMedium[b * 4096], (size_t) n * 4096);
  return 1;
}
int native_ufs_store_readv(const NativeUfsStoreRun *r, uint32_t count) {
  for (uint32_t k = 0; k < count; ++k) if (!native_ufs_store_read(r[k].rel, r[k].blocks, r[k].dst)) return 0;
  return 1;
}
static int native_ufs_store_write(uint64_t b, uint32_t n, const void *s) {
  ++gWrites;
  if (gFailWrite) return 0;
  memcpy(&gMedium[b * 4096], s, (size_t) n * 4096);
  return 1;
}
static int native_ufs_store_write_cached(uint64_t b, uint32_t n, const void *s) { return native_ufs_store_write(b, n, s); }
// Several runs of one request. gFailRun: this one fails, with the ones around it written.
static unsigned gPipe = 1, gWritevs;
static int gFailRun = -1;
static bool gLastCached;
static std::vector<uint32_t> gRunBlocks;
static unsigned native_ufs_store_write_pipe(void) { return gPipe; }
static int native_ufs_store_writev(const NativeUfsStoreRun *r, uint32_t count, int cached) {
  ++gWritevs;
  gLastCached = cached != 0;
  gRunBlocks.clear();
  for (uint32_t k = 0; k < count; ++k) {
    gRunBlocks.push_back(r[k].blocks);
    if ((int) k != gFailRun) memcpy(&gMedium[r[k].rel * 4096], r[k].dst, (size_t) r[k].blocks * 4096);
  }
  return gFailRun < 0 ? 1 : 0;
}
static int native_ufs_store_sync(void) { ++gSyncs; return gFailSync ? 0 : 1; }
static int sm8845_ufs_failure_text(uint64_t since, char *buf, size_t len) {
  assert(since != 0 && since <= gClock);
  snprintf(buf, len, "test reason");
  return 1;
}
__attribute__((format(printf, 1, 2))) static void sm8845_usbcon_printf(const char *fmt, ...) {
  char line[384];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  gLog.push_back(line);
}
}

class NativeRamBlock {
 public:
  static constexpr uint32_t kStagePages = 64;
  static constexpr unsigned kReadExtra = 3;
  static constexpr uint64_t kPages = 256;
  RamSparseDisk sparse = {};
  SeedDisk big = {};
  bool isBig = false;
  persist::Overlay overlay;
  IOLock lock;
  IORWLock rwLock;
  IOLock *bitLock = &lock, *flushMutex = &lock;
  IORWLock *flushRw = &rwLock;
  bool directFailed = false, writeBack = true, unflushed = false;
  std::vector<uint8_t *> pages;
  std::vector<uint8_t> bits, dirty, stage, more[kReadExtra];
  unsigned moreFree = 0;    // extra buffers that nobody else holds

  int stagesHeld = 0, rangesHeld = 0;

  uint8_t *takeStage() { ++stagesHeld; return stage.data(); }
  uint8_t *tryTakeStage() {
    if (!moreFree) return nullptr;
    ++stagesHeld;
    std::vector<uint8_t> &m = more[--moreFree];
    m.assign(kStagePages * 4096, 0);
    return m.data();
  }
  void giveStage(uint8_t *) { --stagesHeld; }
  void takeRange(uint64_t, uint64_t) { runOnce(gOnRange); ++rangesHeld; }
  void giveRange(uint64_t, uint64_t) { --rangesHeld; }
  void armFlush() {}

#include "ram_block_members.inc"

  IOReturn directReadWrite(IOMemoryDescriptor *buffer, uint64_t offset, uint64_t bytes, uint64_t *actual, uint64_t *waited);

  NativeRamBlock()
      : pages(kPages, nullptr), bits(persist::bitmapBlocks(kPages) * persist::kBlock), dirty(persist::bitmapBlocks(kPages)),
        stage(kStagePages * 4096) {
    sparse.bytes = kPages * 4096;
    sparse.pages = pages.data();
    gMedium.assign(persist::windowBlocks(kPages) * 4096, 0);
    gFailRead = gFailWrite = gFailSync = false;
    gWrites = gSyncs = 0;
    gPipe = 1;
    gWritevs = 0;
    gFailRun = -1;
    gLog.clear();
    native_data_write_latched = 0;
    native_data_persist_errors = 0;
    overlay.dirty = dirty.data();
    StoreOps store;
    store.cached = true;
    uint8_t digest[32] = {1};
    assert(overlay.open(store, kPages, digest, false, bits.data(), true, stage.data()) == persist::Open::Fresh);
    memset(stage.data(), 0, persist::kBlock);
    gWrites = gSyncs = 0;
  }

  IOReturn io(int direction, uint64_t offset, uint64_t bytes, uint8_t fill, std::vector<uint8_t> *out = nullptr) {
    IOMemoryDescriptor b = {direction, std::vector<uint8_t>(bytes, fill)};
    uint64_t done = 0, waited = 0;
    const IOReturn rc = directReadWrite(&b, offset, bytes, &done, &waited);
    if (out) *out = b.data;
    assert(stagesHeld == 0 && rangesHeld == 0 && gRwHeld == 0);
    return rc;
  }
  IOReturn write(uint64_t offset, uint64_t bytes, uint8_t fill) { return io(kIODirectionOut, offset, bytes, fill); }
  void expectRead(uint64_t offset, uint64_t bytes, uint8_t want) {
    std::vector<uint8_t> got;
    assert(io(kIODirectionIn, offset, bytes, 0xee, &got) == kIOReturnSuccess);
    for (uint8_t v : got) assert(v == want);
  }
};

#include "ram_block_direct.inc"

// After the first failure: one line, no store command for later writes and flushes, reads as before.
static void expectStopped(NativeRamBlock &d, const char *entry) {
  assert(d.directFailed && native_data_write_latched == 1);
  assert(gLog.size() == 1);
  assert(gLog[0].find(entry) != std::string::npos);
  assert(gLog[0].find("ufs=\"test reason\"") != std::string::npos);
  gFailRead = gFailWrite = gFailSync = false;
  const unsigned writes = gWrites, syncs = gSyncs;
  for (int i = 0; i < 3; ++i) {
    assert(d.write(4096 * 20, 8192, 0x55) == kIOReturnIOError);
    assert(d.write(4096 * 20 + 512, 512, 0x55) == kIOReturnIOError);
    assert(!d.flushStore(false) && !d.flushStore(true));
  }
  assert(gWrites == writes && gSyncs == syncs && gLog.size() == 1);
  d.expectRead(0, 4096 * 4, 0x11);
  assert(native_data_persist_errors == 1);
}

#include "ram_block_open_cases.h"

int main() {
  testOverlayOpen();
  {
    NativeRamBlock d;
    assert(d.write(0, 4096 * 4, 0x11) == kIOReturnSuccess && d.flushStore(false));
    assert(gLog.empty() && !d.directFailed && native_data_write_latched == 0);
    gFailWrite = true;
    assert(d.write(4096 * 8, 4096 * 2, 0x22) == kIOReturnIOError);
    char want[64];
    snprintf(want, sizeof(want), "by=write blk=%llu cnt=2", (unsigned long long) persist::pageBlock(d.overlay.pages, 8));
    expectStopped(d, want);
  }
  {
    NativeRamBlock d;
    assert(d.write(0, 4096 * 4, 0x11) == kIOReturnSuccess);
    gFailSync = true;
    assert(!d.flushStore(false));
    expectStopped(d, "by=flush blk=0 cnt=0");
  }
  {
    // The bitmap write inside a flush: the entry stays "flush", the block names the bitmap.
    NativeRamBlock d;
    assert(d.write(0, 4096 * 4, 0x11) == kIOReturnSuccess);
    gFailWrite = true;
    assert(!d.flushStore(true));
    expectStopped(d, "by=flush blk=1 cnt=1");
  }
  {
    NativeRamBlock d;
    assert(d.write(0, 4096 * 4, 0x11) == kIOReturnSuccess);
    gFailRead = true;
    assert(d.write(4096 + 512, 512, 0x33) == kIOReturnIOError);
    char want[64];
    snprintf(want, sizeof(want), "by=rmw-read blk=%llu cnt=1", (unsigned long long) persist::pageBlock(d.overlay.pages, 1));
    expectStopped(d, want);
  }
  {
    // A failed read of the disk itself does not stop the writes.
    NativeRamBlock d;
    assert(d.write(0, 4096 * 4, 0x11) == kIOReturnSuccess);
    gFailRead = true;
    assert(d.io(kIODirectionIn, 0, 4096, 0) == kIOReturnIOError);
    gFailRead = false;
    assert(!d.directFailed && native_data_write_latched == 0 && gLog.empty());
    assert(d.write(0, 4096 * 4, 0x11) == kIOReturnSuccess && d.flushStore(false));
  }
  for (std::function<void()> *wait : {&gOnRange, &gOnFlushRead}) {
    // The writes stop while this one waits for its pages or for a flush: it sends nothing, so it cannot be overwritten by the
    // command that timed out, and it is not reported as done.
    NativeRamBlock d;
    assert(d.write(0, 4096 * 4, 0x11) == kIOReturnSuccess);
    const unsigned writes = gWrites;
    *wait = [&d] { d.directFailed = true; };
    assert(d.write(0, 4096 * 4, 0x22) == kIOReturnIOError);
    assert(gWrites == writes && native_data_persist_errors == 0);
    d.expectRead(0, 4096 * 4, 0x11);
  }
  {
    // Write through: the bitmap block, shared by writes to different pages, is not sent either once the writes stopped.
    NativeRamBlock d;
    d.writeBack = false;
    d.overlay.dirty = nullptr;
    gOnLock = [&d] { d.directFailed = true; };
    assert(d.write(0, 4096, 0x11) == kIOReturnIOError && gWrites == 1);
  }
  {
    // A failed bitmap write stops the writes before the next one can get the bitmap lock.
    NativeRamBlock d;
    d.writeBack = false;
    d.overlay.dirty = nullptr;
    gOnLock = [] { gFailWrite = true; };
    bool stopped = false;
    gOnUnlock = [&] { stopped = d.directFailed; };
    assert(d.write(0, 4096, 0x11) == kIOReturnIOError && gWrites == 2);
    assert(stopped && gLog.size() == 1 && gLog[0].find("by=write blk=1 cnt=1") != std::string::npos);
  }
  const auto patterned = [](uint64_t at, uint64_t bytes) {
    IOMemoryDescriptor b = {kIODirectionOut, std::vector<uint8_t>(bytes)};
    for (uint64_t i = 0; i < bytes; ++i) b.data[i] = (uint8_t) ((at + i) / 512 * 7 + 1);
    return b;
  };
  {
    // One command at a time: a write borrows no buffer and never takes the new path.
    NativeRamBlock d;
    d.moreFree = 3;
    assert(d.write(0, 4096 * 200, 0x11) == kIOReturnSuccess && gWrites == 4 && gWritevs == 0 && d.moreFree == 3);
  }
  for (bool writeBack : {true, false}) for (unsigned free = 0; free <= 3; ++free) for (uint64_t skip : {0, 512}) {
    // Several: the same bytes on the disk, whatever buffers are free and with partial pages at both ends.
    NativeRamBlock d;
    d.writeBack = writeBack;
    if (!writeBack) d.overlay.dirty = nullptr;
    gPipe = 4;
    d.moreFree = free;
    const uint64_t bytes = 4096 * 200 + 1024 - skip;
    IOMemoryDescriptor b = patterned(4096 * 3 + skip, bytes);
    uint64_t done = 0, waited = 0;
    assert(d.directReadWrite(&b, 4096 * 3 + skip, bytes, &done, &waited) == kIOReturnSuccess && done == bytes);
    assert(d.stagesHeld == 0 && gLog.empty() && (free == 0) == (gWritevs == 0) && (free == 0 || gLastCached == writeBack));
    if (free == 3) assert(gWritevs == 1 && gRunBlocks.size() == 4 && gRunBlocks[0] == 64 && gRunBlocks[3] == (skip ? 7u : 8u));
    std::vector<uint8_t> got;
    assert(d.io(kIODirectionIn, 4096 * 3 + skip, bytes, 0, &got) == kIOReturnSuccess && got == b.data);
    d.expectRead(0, 4096 * 3, 0);
    d.expectRead(4096 * 204, 4096 * 20, 0);
    for (uint64_t p = 0; p < NativeRamBlock::kPages; ++p) assert(d.overlay.has(p) == (p >= 3 && p < 204));
  }
  for (int fail = 0; fail < 4; ++fail) {
    // One of them fails: no page of the request is marked as present, and the writes stop as after any other failure.
    NativeRamBlock d;
    assert(d.write(0, 4096 * 4, 0x11) == kIOReturnSuccess);
    gPipe = 4;
    d.moreFree = 3;
    gFailRun = fail;
    assert(d.write(4096 * 10, 4096 * 200, 0x22) == kIOReturnIOError && d.stagesHeld == 0);
    for (uint64_t p = 10; p < 210; ++p) assert(!d.overlay.has(p));
    gFailRun = -1;
    char want[64];
    snprintf(want, sizeof(want), "by=write blk=%llu cnt=200", (unsigned long long) persist::pageBlock(d.overlay.pages, 10));
    expectStopped(d, want);
    d.expectRead(4096 * 10, 4096 * 200, 0);
    assert(gWritevs == 1);
  }
  puts("PASS: ram_block_latch_host_test (write, several writes at once, SYNC, bitmap and old-page read failures: one line, later writes refused, reads work; a write that waited meanwhile is refused)");
  return 0;
}
