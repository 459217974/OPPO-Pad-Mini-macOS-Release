// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the UFS driver of the kernel (bsd/dev/sm8845_ufs.c) against a simulated controller and memory chip.
// tests/test_ufs_driver.py builds the driver from the patches, with its register accesses going to sim_rd32() and sim_wr32().
//
// The chip keeps two copies: `flash`, which survives everything, and `cache`, which a reset may drop. Every scenario checks
// what the driver reports as written against `flash`, so data that was lost without an error fails the test.
// Hangs run at 200x wall time. Scripted synchronous resets advance on polls and explicit delays.
#undef NDEBUG
#include "ufs_sim_kernel.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdlib>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "Opd2515UfsQueue.h"

extern "C" {
void sm8845_ufs_init(void);
void sm8845_ufs_irq_handler(void *ctx);
void sm8845_ufs_enable_irq(int on);
uint32_t sm8845_ufs_get_inflight(void);
int sm8845_ufs_auto_hibern8_set(uint32_t ms);
int sm8845_ufs_auto_hibern8_hold(bool hold);
void sm8845_ufs_set_io_boost_hook(void (*fn)(void));
int sm8845_ufs_esp_set_lease(uint32_t seconds);
int sm8845_ufs_esp_write_blocks(uint64_t rel_lba, uint32_t count, const void *src, int fua);
int sm8845_ufs_esp_sync(void);
void sm8845_ufs_get_io_stats(OpdUfsIoStats *out);
int sm8845_ufs_failure_text(uint64_t since, char *buf, size_t len);
int sm8845_ufs_inject_busy(uint32_t count);
int sm8845_ufs_inject_reset(bool timeout);
int sm8845_ufs_spin_set(uint32_t us);
uint32_t sm8845_ufs_spin_get(void);
int sm8845_ufs_write_booster_set(int on);
int sm8845_ufs_write_booster_get(void);
int sm8845_ufs_wait_ready(uint32_t timeout_ms, uint64_t *out_blocks, uint32_t *out_block_size);
int sm8845_ufs_read_blocks(uint64_t lba, uint32_t count, void *dst);
int sm8845_ufs_read_blocks_lun(uint32_t lun, uint64_t lba, uint32_t count, void *dst);
int sm8845_ufs_read_runs(const OpdUfsRun *runs, uint32_t count);
int sm8845_ufs_write_runs(const OpdUfsRun *runs, uint32_t count, int fua);
int sm8845_ufs_set_data_window(uint64_t first_lba, uint64_t blocks, int rw);
int sm8845_ufs_write_blocks(uint64_t lba, uint32_t count, const void *src, int fua);
int sm8845_ufs_sync(void);
void sm8845_ufs_dump_diag(void);
void sm8845_usbcon_printf(const char *fmt, ...);
sim_vm_offset_t ml_io_map_unmappable(sim_vm_offset_t pa, size_t size, unsigned int flags);
uint64_t kvtophys(sim_vm_offset_t va);
int ml_set_interrupts_enabled(int on);
int thread_terminate(void *th);
}

namespace {

// ---- Kernel ------------------------------------------------------------------------------------------------------------

std::map<std::string, uint32_t> gArgs;
std::string gLog;
std::mutex gLogM;
bool gVerbose = false;
uint32_t gSpinUs = 0; // kern.opd2515.ufs_spin_us of the running scenario

std::mutex gTimeM;
uint64_t gTimeNs = 1000000000ull;
std::chrono::steady_clock::time_point gTimeAt = std::chrono::steady_clock::now();
int gFast = 0;
bool gSteppedReset = false; // protected by gTimeM
thread_local bool tSteppedReset = false;

uint64_t timeLocked() {
    const auto now = std::chrono::steady_clock::now();
    if (gSteppedReset) {
        if (tSteppedReset) gTimeNs += 1000u; // one microsecond per poll, including busy waits
    } else {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - gTimeAt);
        gTimeNs += uint64_t(elapsed.count()) * (gFast > 0 ? 200u : 1u);
    }
    gTimeAt = now;
    return gTimeNs;
}
// The scripted controller answers synchronously on the reset thread. Its polls and
// delays advance the shared clock. Host preemption does not consume a simulated timeout.
void stepResetClock(bool enabled) {
    std::lock_guard<std::mutex> l(gTimeM);
    assert(gSteppedReset == tSteppedReset);
    timeLocked();
    gSteppedReset = tSteppedReset = enabled;
}

void fast(int by) {
    std::lock_guard<std::mutex> l(gTimeM);
    timeLocked();
    gFast += by;
    assert(gFast >= 0);
}

struct Waiter {
    const void *ev = nullptr;
    uint64_t until = 0;
    bool woken = false;
};
std::mutex gWaitM;
std::condition_variable gWaitCv;
std::list<Waiter *> gWaiters;
thread_local Waiter tWaiter;
thread_local int tSpin = 0;
thread_local uint64_t tFrozen = 0; // this thread sees no time go by
thread_local char tSelf;

void logLine(const char *fmt, va_list ap) {
    char line[1024];
    vsnprintf(line, sizeof(line), fmt, ap);
    std::lock_guard<std::mutex> l(gLogM);
    gLog += line;
    if (gVerbose) fputs(line, stderr);
}
bool logged(const char *what) {
    std::lock_guard<std::mutex> l(gLogM);
    return gLog.find(what) != std::string::npos;
}

// ---- Controller and chip -----------------------------------------------------------------------------------------------

constexpr sim_vm_offset_t kHc = 0x10000000u;
constexpr uint64_t kLun0Blocks = 20000000ull, kUnixnu = 100000ull, kUnixnuLast = 18000000ull, kEsp = 20000ull;
constexpr uint64_t kData = kUnixnu + (20ull << 30) / 4096 + 64, kDataBlocks = 1000000ull;
typedef std::vector<uint8_t> Block;

struct Cmd {
    uint32_t slot;
    uint8_t lun, op;
    bool fua;
    uint64_t lba;
    uint32_t blocks;
    std::vector<uint8_t> data; // what a write moves, taken when the device gets the command
};
enum class Act { Run, Hang, Busy, Ocs, Medium };

struct Sim {
    std::mutex m;
    std::condition_variable cv, irqCv, spinCv;
    bool holdSpinRead = false, spinHeld = false;
    // controller
    std::map<uint32_t, uint32_t> reg;
    uint32_t is = 0, ie = 0, dbr = 0, hcs = 0x0f, hce = 1, rsr = 1, ahit = 0;
    uint64_t utrl = 0;
    std::map<uint32_t, uint32_t> attr, peer;
    std::deque<Cmd> queue;
    std::vector<Cmd> hung;
    std::vector<uint32_t> heldNops; // slots of the NOPs that came during a pause
    uint32_t peak = 0;
    // device
    std::map<uint64_t, Block> flash, cache;
    std::map<uint64_t, Block> lun4;
    uint8_t ua[6] = {};
    bool initFlag = false, initStalled = false;
    uint8_t wbFlag[3] = {};  // write booster: enable, flush, flush during hibernate (flags 0x0e..0x10); a device reset clears them
    bool wbRefused = false;
    std::vector<Cmd> kept; // writes that the device still holds after a reset
    // counters
    unsigned hceOff = 0, linkStarts = 0, writes = 0, reads = 0, syncs = 0, bellsClosed = 0;
    std::map<uint64_t, unsigned> writesOf;
    std::vector<uint8_t> resetOps;
    // behaviour
    std::function<Act(const Cmd &)> act;
    bool deviceResets = true, dropsCache = true;
    bool paused = false; // the device takes commands and answers none
    bool pauseInInit = false;
    int linkFails = 0, hceSticks = 0, initBusyReads = 0;
    bool stallNextInit = false;
    bool scriptedReset = false;
    bool shuffle = false;
    std::mt19937 rng{12345};
    std::map<uint64_t, Block> *store(uint8_t lun) { return lun == 4 ? &lun4 : &flash; }
};
Sim g;

uint32_t be32(const uint8_t *p) { return opd_ufs_be32(p); }

uint8_t *utrd(uint32_t slot) { return reinterpret_cast<uint8_t *>(g.utrl) + slot * 32u; }
uint8_t *ucd(uint32_t slot) {
    uint64_t pa;
    memcpy(&pa, utrd(slot) + 16, 8);
    return reinterpret_cast<uint8_t *>(pa);
}

// All of the following run with g.m held.
void answer(uint32_t slot, uint8_t ocs, uint8_t trans, uint8_t scsi, uint8_t sk = 0, uint8_t asc = 0) {
    uint8_t *r = ucd(slot) + OPD_UFS_UCD_RESP_OFF;
    if (ocs == 0) {
        r[0] = trans;
        r[7] = scsi;
        if (sk != 0) {
            r[33] = 18;
            r[34] = 0x70;
            r[36] = sk;
            r[46] = asc;
        }
    }
    uint32_t dw2 = ocs;
    memcpy(utrd(slot) + 8, &dw2, 4);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    g.dbr &= ~(1u << slot);
    g.is |= 1u;
    g.irqCv.notify_all();
}

template <class F> void eachSegment(uint32_t slot, uint32_t bytes, F f) {
    const uint8_t *prdt = ucd(slot) + OPD_UFS_UCD_PRDT_OFF;
    for (uint32_t at = 0; at < bytes; prdt += 16) {
        uint64_t pa;
        uint32_t n;
        memcpy(&pa, prdt, 8);
        memcpy(&n, prdt + 12, 4);
        f(reinterpret_cast<uint8_t *>(pa), at, n + 1);
        at += n + 1;
    }
}

void applyWrite(const Cmd &c) {
    for (uint32_t i = 0; i < c.blocks; ++i) {
        Block b(c.data.begin() + i * 4096, c.data.begin() + (i + 1) * 4096);
        if (c.fua) {
            g.cache.erase(c.lba + i);
            g.flash[c.lba + i] = std::move(b);
        } else {
            g.cache[c.lba + i] = std::move(b);
        }
    }
}

void execute(const Cmd &c, Act a) {
    if (c.lun < 6 && g.ua[c.lun] != 0) {
        const uint8_t asc = g.ua[c.lun];
        g.ua[c.lun] = 0;
        return answer(c.slot, 0, 0x21, 2, 6, asc);
    }
    if (a == Act::Busy) return answer(c.slot, 0, 0x21, 8);
    if (a == Act::Ocs) return answer(c.slot, 7, 0, 0);
    if (a == Act::Medium) return answer(c.slot, 0, 0x21, 2, 3, 0x11);
    switch (c.op) {
    case 0x00:
        break;
    case 0x1b:
        break;
    case 0x12:
        eachSegment(c.slot, 36, [](uint8_t *p, uint32_t, uint32_t n) { memset(p, 'S', n); });
        break;
    case 0x9e:
        eachSegment(c.slot, 32, [&](uint8_t *p, uint32_t, uint32_t n) {
            const uint64_t last = (c.lun == 0 ? kLun0Blocks : 4096ull) - 1;
            memset(p, 0, n);
            for (int i = 0; i < 8; ++i) p[i] = uint8_t(last >> (56 - 8 * i));
            p[10] = 0x10;
        });
        break;
    case 0x88:
        ++g.reads;
        eachSegment(c.slot, c.blocks * 4096, [&](uint8_t *p, uint32_t at, uint32_t n) {
            const uint64_t lba = c.lba + at / 4096;
            const std::map<uint64_t, Block> &s = *g.store(c.lun);
            const auto hot = g.cache.find(lba);
            const auto cold = s.find(lba);
            if (c.lun == 0 && hot != g.cache.end()) memcpy(p, hot->second.data(), n);
            else if (cold != s.end()) memcpy(p, cold->second.data(), n);
            else memset(p, 0, n);
        });
        break;
    case 0x8a:
        assert(c.lun == 0);
        ++g.writes;
        ++g.writesOf[c.lba];
        applyWrite(c);
        break;
    case 0x35:
        ++g.syncs;
        for (auto &b : g.cache) g.flash[b.first] = b.second;
        g.cache.clear();
        break;
    default:
        assert(!"unexpected SCSI command");
    }
    answer(c.slot, 0, 0x21, 0);
}

void deviceReset() {
    if (!g.deviceResets) {
        for (Cmd &c : g.hung) if (c.op == 0x8a) g.kept.push_back(c);
    } else {
        if (g.dropsCache) g.cache.clear();
        for (uint8_t &u : g.ua) u = 0x29;
        for (uint8_t &f : g.wbFlag) f = 0;
    }
    g.hung.clear();
}

void bell(uint32_t slot) {
    assert(g.rsr == 1 && (g.hcs & 3u) == 3u);
    assert(((g.dbr >> slot) & 1u) == 0u);
    const uint8_t *u = ucd(slot);
    const bool reset = slot == (gArgs.count("ufs-qd") ? gArgs["ufs-qd"] : 16u);
    g.dbr |= 1u << slot;
    g.peak = std::max(g.peak, opd_ufs_popcount32(g.dbr));
    if (!reset && tSteppedReset) stepResetClock(false); // asynchronous commands use the running clock
    if (reset) {
        assert(opd_ufs_reset_permitted(u, opd_ufs_utrd_dw0(false, false)));
        g.resetOps.push_back(u[0] == 0x16 ? uint8_t(0x80 | u[12]) : u[0] == 0 ? 0xff : u[16]);
    }
    if (u[0] == 0x00 && g.paused) return g.heldNops.push_back(slot);
    if (u[0] == 0x00) return answer(slot, 0, 0x20, 0);
    if (u[0] == 0x16 && u[13] >= 0x0e && u[13] <= 0x10) {
        uint8_t *r = ucd(slot) + OPD_UFS_UCD_RESP_OFF;
        uint8_t &f = g.wbFlag[u[13] - 0x0e];
        r[6] = g.wbRefused && (u[12] == 0x06 || u[12] == 0x07) ? 0xff : 0x00;   // query response: general failure
        if (r[6] != 0) return answer(slot, 0, 0x36, 0);
        if (u[12] == 0x06 || u[12] == 0x07) f = u[12] == 0x06;
        r[23] = f;
        return answer(slot, 0, 0x36, 0);
    }
    if (u[0] == 0x16) {
        uint8_t *r = ucd(slot) + OPD_UFS_UCD_RESP_OFF;
        if (u[12] == 0x06) {
            g.initFlag = true;
            g.initStalled = g.stallNextInit;
            g.stallNextInit = false;
        }
        r[23] = u[12] == 0x03 ? (u[13] == 0x02 ? 0x11 : 0x05) : (g.initFlag ? 1 : 0);
        if (u[12] == 0x05 && !g.initStalled) {
            if (g.initBusyReads > 0 && g.pauseInInit) {
                // Model a 10 ms host deschedule during the finite busy interval, without sleeping.
                std::lock_guard<std::mutex> l(gTimeM);
                gTimeAt -= std::chrono::milliseconds(10);
                g.pauseInInit = false;
            }
            if (g.initBusyReads > 0) --g.initBusyReads;
            else g.initFlag = false;
        }
        return answer(slot, 0, 0x36, 0);
    }
    Cmd c = {};
    c.slot = slot;
    c.lun = u[2];
    c.op = u[16];
    if (c.op == 0x88 || c.op == 0x8a) {
        c.fua = (u[17] & 8u) != 0u;
        c.lba = opd_ufs_be64(u + 18);
        c.blocks = be32(u + 26);
    }
    if (c.op == 0x8a) {
        c.data.resize(c.blocks * 4096);
        eachSegment(slot, c.blocks * 4096, [&](uint8_t *p, uint32_t at, uint32_t n) { memcpy(&c.data[at], p, n); });
    }
    if (reset) return execute(c, Act::Run);
    g.queue.push_back(std::move(c));
    g.cv.notify_all();
}

void uicCommand(uint32_t command) {
    const uint32_t id = g.reg[0x94] >> 16;
    uint32_t rc = 0;
    assert(g.hce == 1);
    if (command == 0x01) g.reg[0x9c] = g.attr[id];
    else if (command == 0x02) {
        g.attr[id] = g.reg[0x9c];
        if (id == 0x1571) {
            g.is |= 1u << 4;
            g.hcs = (g.hcs & ~0x700u) | 0x100u;
        }
    } else if (command == 0x03) g.reg[0x9c] = g.peer[id];
    else if (command == 0x04) g.peer[id] = g.reg[0x9c];
    else if (command == 0x16) {
        ++g.linkStarts;
        if (g.linkFails > 0) {
            --g.linkFails;
            rc = 1;
        } else {
            g.hcs |= 1u;
            deviceReset();
        }
    } else if (command == 0x18) g.is |= 1u << 5;
    else assert(!"unexpected UIC command");
    g.reg[0x98] = rc;
    g.is |= 1u << 10;
}

void setHce(uint32_t v) {
    if (v == 0) {
        assert(sm8845_ufs_get_inflight() != 0u); // what the memory clock and the sleep path look at
        if (g.scriptedReset && !tSteppedReset) stepResetClock(true);
        ++g.hceOff;
        if (g.hceSticks > 0) {
            --g.hceSticks;
            return;
        }
        g.hce = 0;
        g.queue.clear();
        g.heldNops.clear();
        g.dbr = g.rsr = g.ie = g.is = g.ahit = 0;
        g.holdSpinRead = false;
        g.spinCv.notify_all();
        g.hcs = 0;
        g.reg[0xd8] = g.reg[0x284c] = 0;
        g.attr[0x1568] = g.attr[0x1583] = 1;
        g.attr[0x1571] = 0x55;
    } else {
        g.hce = 1;
        g.hcs |= 8u;
    }
}

void deviceThread() {
    std::unique_lock<std::mutex> l(g.m);
    for (;;) {
        g.cv.wait(l, [] { return !g.queue.empty() && !g.paused; });
        l.unlock();
        std::this_thread::sleep_for(std::chrono::microseconds(30));
        l.lock();
        if (g.queue.empty() || g.paused) continue;
        const size_t at = g.shuffle ? g.rng() % g.queue.size() : 0;
        Cmd c = std::move(g.queue[at]);
        g.queue.erase(g.queue.begin() + long(at));
        const Act a = g.act ? g.act(c) : Act::Run;
        if (a == Act::Hang) g.hung.push_back(std::move(c));
        else execute(c, a);
    }
}

void irqThread() {
    std::unique_lock<std::mutex> l(g.m);
    for (;;) {
        g.irqCv.wait(l, [] { return (g.is & g.ie & 1u) != 0u; });
        l.unlock();
        sm8845_ufs_irq_handler(nullptr);
        l.lock();
    }
}

// ---- Set-up ------------------------------------------------------------------------------------------------------------

uint32_t crc32(const uint8_t *p, size_t n) {
    uint32_t c = 0xffffffffu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
    }
    return ~c;
}
void le(uint8_t *p, uint64_t v, int n) { for (int i = 0; i < n; ++i) p[i] = uint8_t(v >> (8 * i)); }

void makeDisk() {
    static const uint8_t kGuid[16] = {0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7};
    Block ents(4096), hdr(4096), vbr(4096);
    auto entry = [&](int i, const char *name, uint64_t first, uint64_t last) {
        uint8_t *e = &ents[size_t(i) * 128];
        memcpy(e, kGuid, 16);
        le(e + 32, first, 8);
        le(e + 40, last, 8);
        for (int k = 0; name[k]; ++k) e[56 + 2 * k] = uint8_t(name[k]);
    };
    entry(0, "unixnu", kUnixnu, kUnixnuLast);
    entry(1, "unixnu_esp", kEsp, kEsp + 65535);
    memcpy(&hdr[0], "EFI PART", 8);
    le(&hdr[12], 92, 4);
    le(&hdr[72], 2, 8);
    le(&hdr[80], 32, 4);
    le(&hdr[84], 128, 4);
    le(&hdr[88], crc32(ents.data(), 4096), 4);
    le(&hdr[16], crc32(hdr.data(), 92), 4);
    vbr[0] = 0xeb;
    vbr[2] = 0x90;
    le(&vbr[11], 4096, 2);
    vbr[13] = 1;
    le(&vbr[14], 32, 2);
    vbr[16] = 2;
    le(&vbr[32], 65536, 4);
    le(&vbr[36], 64, 4);
    memcpy(&vbr[82], "FAT32   ", 8);
    vbr[510] = 0x55;
    vbr[511] = 0xaa;
    g.flash[1] = hdr;
    g.flash[2] = ents;
    g.flash[kEsp] = vbr;
    g.lun4[7] = Block(4096, 0x47);
}

void start(std::map<std::string, uint32_t> args) {
    gArgs = std::move(args);
    gArgs["ufsprobe"] = 1;
    gArgs["data-persist"] = 2;
    makeDisk();
    g.attr[0x1568] = g.attr[0x1583] = 5;
    g.attr[0x1571] = 0x11;
    g.attr[0x15a8] = 9;
    g.peer[0x15a8] = 10;
    g.reg[0xd8] = 0x1234;
    g.reg[0x284c] = 0x77;
    g.utrl = 0;
    std::thread(deviceThread).detach();
    std::thread(irqThread).detach();
    sm8845_ufs_init();
    assert(sm8845_ufs_wait_ready(20000, nullptr, nullptr) == 0);
    assert(sm8845_ufs_spin_get() == 0 && sm8845_ufs_spin_set(gSpinUs) == 0);
    sm8845_ufs_enable_irq(1);
    assert(sm8845_ufs_set_data_window(kData, kDataBlocks, 1) == 0);
}

void setAct(std::function<Act(const Cmd &)> f) {
    std::lock_guard<std::mutex> l(g.m);
    g.act = std::move(f);
}
// The next `times` commands `op` at `lba` hang.
void hang(uint8_t op, uint64_t lba, int times = 1) {
    fast(1);
    auto left = std::make_shared<int>(times);
    setAct([=](const Cmd &c) {
        if (c.op != op || (op != 0x35 && c.lba != lba) || *left == 0) return Act::Run;
        --*left;
        return Act::Hang;
    });
}
void unhang() {
    setAct(nullptr);
    fast(-1);
}

// The device stops answering for a while, as it does when it cleans up, and then goes on where it was.
void pauseDevice(bool on) {
    std::lock_guard<std::mutex> l(g.m);
    g.paused = on;
    if (on) return;
    for (uint32_t slot : g.heldNops) answer(slot, 0, 0x20, 0);
    g.heldNops.clear();
    g.cv.notify_all();
}

OpdUfsIoStats stats() {
    OpdUfsIoStats s = {};
    sm8845_ufs_get_io_stats(&s);
    return s;
}
std::string failure(uint64_t since) {
    char b[200];
    sm8845_ufs_failure_text(since, b, sizeof(b));
    return b;
}
bool put(uint64_t rel, uint8_t v, bool fua, uint32_t blocks = 1) {
    Block b(blocks * 4096u, v);
    return sm8845_ufs_write_blocks(kData + rel, blocks, b.data(), fua) == 0;
}
int get(uint64_t rel) {
    Block b(4096, 0xee);
    if (sm8845_ufs_read_blocks(kData + rel, 1, b.data()) != 0) return -1;
    for (uint8_t v : b) assert(v == b[0]);
    return b[0];
}
int onFlash(uint64_t rel) {
    std::lock_guard<std::mutex> l(g.m);
    const auto f = g.flash.find(kData + rel);
    return f == g.flash.end() ? 0 : f->second[0];
}
unsigned sentWrites(uint64_t rel) {
    std::lock_guard<std::mutex> l(g.m);
    return g.writesOf[kData + rel];
}
void expectIdle() {
    std::lock_guard<std::mutex> l(g.m);
    assert(g.dbr == 0);
}

// ---- Scenarios: controller reset ---------------------------------------------------------------------------------------

void defaultsNeverReset() {
    start({});
    assert(sm8845_ufs_inject_reset(false) == -45 && sm8845_ufs_inject_reset(true) == -45);
    assert(put(0, 1, true) && put(1, 2, false) && sm8845_ufs_sync() == 0 && get(0) == 1 && onFlash(1) == 2);
    // The pieces of a large request go out together, four at a time.
    std::vector<uint8_t> buf(256 * 4096, 0x5a);
    OpdUfsRun r[4];
    for (uint32_t i = 0; i < 4; ++i) r[i] = {kData + 1000 + 64 * i, 64, &buf[i * 64 * 4096]};
    g.peak = 0;
    assert(sm8845_ufs_write_runs(r, 4, 1) == 0 && sm8845_ufs_read_runs(r, 4) == 0 && g.peak == 4);
    hang(0x8a, kData + 5);
    const uint64_t t0 = sim_time_ns();
    assert(!put(5, 3, true));
    const uint64_t took = sim_time_ns() - t0;
    assert(took >= 30000000000ull && failure(t0).find("reason=timeout") != std::string::npos);
    unhang();
    assert(get(0) == 1 && stats().resets == 0 && stats().timeouts == 1 && g.hceOff == 0 && g.linkStarts == 0);
}

void lostWriteIsSentAgain() {
    start({{"ufs-reset", 1}});
    assert(sm8845_ufs_auto_hibern8_set(10) == 0);
    const uint32_t ahit = g.ahit;
    assert(ahit != 0 && put(0, 1, true));
    hang(0x8a, kData + 5);
    assert(put(5, 3, true)); // nothing was in the cache, and the device dropped the first command
    unhang();
    assert(onFlash(5) == 3 && sentWrites(5) == 1 && stats().resets == 1 && stats().cache_lost == 0 && stats().dead == 0);
    assert(g.ahit == ahit && g.ie == 1 && g.reg[0xd8] == 0x1234 && g.reg[0x284c] == 0x77);
    assert(g.attr[0x1568] == 5 && g.attr[0x1583] == 5 && g.attr[0x1571] == 0x11 && g.attr[0x15a8] == 9 && g.attr[0x15d4] == 1);
    const std::vector<uint8_t> want = {0xff, 0x86, 0x85, 0x85, 0x83, 0, 0};
    assert(std::equal(want.begin(), want.end(), g.resetOps.begin()));
    // The UNIT ATTENTION of the other LUNs went to the reset too, not to the next firmware read.
    Block b(4096);
    assert(sm8845_ufs_read_blocks_lun(4, 7, 1, b.data()) == 0 && b[9] == 0x47);
    assert(put(6, 4, false) && sm8845_ufs_sync() == 0 && onFlash(6) == 4 && get(5) == 3);
    // An auto-hibernate setting changed around a reset is what the reset leaves behind.
    assert(sm8845_ufs_auto_hibern8_hold(true) == 0 && sm8845_ufs_inject_reset(false) == 0 && g.ahit == 0);
    assert(sm8845_ufs_auto_hibern8_hold(false) == 0 && g.ahit == ahit);
}

void lostCacheStopsTheWrites() {
    start({{"ufs-reset", 1}});
    assert(put(0, 1, true) && put(1, 2, false));
    hang(0x88, kData);
    assert(get(0) == 1); // the read comes back, the write of block 1 does not
    unhang();
    assert(stats().cache_lost == 1 && stats().resets == 1 && onFlash(1) == 0);
    const uint64_t t0 = sim_time_ns();
    assert(sm8845_ufs_sync() != 0 && failure(t0).find("cache-lost") != std::string::npos);
    assert(!put(2, 9, false) && !put(2, 9, true) && sentWrites(2) == 0 && get(0) == 1);
}

void lostSync() {
    start({{"ufs-reset", 1}});
    // The device kept its cache and says nothing about a reset: the SYNC may run again.
    g.deviceResets = false;
    assert(put(1, 2, false));
    hang(0x35, 0);
    assert(sm8845_ufs_sync() == 0 && onFlash(1) == 2);
    unhang();
    assert(stats().resets == 1 && stats().cache_lost == 0);
    // It reports a reset: the SYNC must not turn into a success.
    g.deviceResets = true;
    assert(put(3, 4, false));
    hang(0x35, 0);
    assert(sm8845_ufs_sync() != 0 && onFlash(3) == 0);
    unhang();
    assert(stats().cache_lost == 1 && sm8845_ufs_sync() != 0);
}

void writeTheDeviceMayStillHold() {
    start({{"ufs-reset", 1}});
    g.deviceResets = false;
    assert(put(5, 1, true));
    hang(0x8a, kData + 5);
    const uint64_t t0 = sim_time_ns();
    assert(!put(5, 2, true) && failure(t0).find("reason=reset-open") != std::string::npos);
    unhang();
    // Sent once only: a second one could be followed by newer data, which the first would then overwrite.
    assert(sentWrites(5) == 1 && onFlash(5) == 1 && g.kept.size() == 1);
    assert(get(5) == 1 && stats().dead == 0);
}

void resetFailsThreeTimes() {
    start({{"ufs-reset", 1}});
    assert(put(0, 1, true));
    g.hceSticks = 1;        // first attempt cannot stop the controller
    g.linkFails = 3;        // second attempt exhausts the link retries
    g.scriptedReset = true;
    g.stallNextInit = true; // third attempt cannot clear fDeviceInit
    g.initBusyReads = 2;    // fourth attempt sees a finite busy interval
    hang(0x8a, kData + 5);
    assert(put(5, 3, true));
    unhang();
    assert(logged("reset try 1: does not stop") && logged("reset try 2: no link") && logged("reset try 3: fDeviceInit stays set"));
    assert(!g.initFlag && !g.initStalled && g.initBusyReads == 0);
    assert(!tSteppedReset);
    // The successful NOP and set are followed by three busy replies, a clear one and the attribute read.
    const std::vector<uint8_t> ready = {0xff, 0x86, 0x85, 0x85, 0x85, 0x85, 0x83};
    assert(std::search(g.resetOps.begin(), g.resetOps.end(), ready.begin(), ready.end()) != g.resetOps.end());
    assert(onFlash(5) == 3 && stats().resets == 1 && stats().resets_failed == 0 && g.hceOff == 4 && logged("does not stop"));
}

void resetNeverWorks() {
    start({{"ufs-reset", 1}});
    assert(put(0, 1, true));
    g.linkFails = 1000;
    hang(0x8a, kData + 5);
    std::vector<std::thread> t;
    std::atomic<int> bad{0};
    for (int i = 0; i < 4; ++i) t.emplace_back([&, i] { for (int k = 0; k < 400; ++k) if (get(uint64_t(i)) < 0) { ++bad; break; } else usleep(1000); });
    assert(!put(5, 3, true));
    for (std::thread &x : t) x.join();
    assert(bad == 4 && stats().dead == 1 && stats().resets_failed == 1 && g.hceOff == OPD_UFS_RESET_TRIES);
    assert(!put(6, 1, true) && sm8845_ufs_sync() != 0 && get(0) == -1 && sm8845_ufs_inject_reset(false) == -19);
    unhang();
}

void fourthStallGivesUp() {
    start({{"ufs-reset", 1}});
    assert(put(0, 1, true));
    hang(0x88, kData + 9, 1000);
    const uint64_t t0 = sim_time_ns();
    assert(get(9) == -1);
    unhang();
    assert(stats().dead == 1 && stats().resets == OPD_UFS_DEAD_STALLS - 1 && failure(t0).find("tries=4") != std::string::npos);
}

void testTimeout() {
    start({{"ufs-reset", 1}});
    for (int i = 0; i < 10; ++i) { // more than the stalls that give the controller up: a test does not count
        assert(sm8845_ufs_inject_reset(true) == 0 && put(5, uint8_t(i), true) && onFlash(5) == i);
    }
    assert(stats().resets == 10 && stats().dead == 0);
}

// The NOP that turns auto-hibernate off ends after 1 s. A device that pauses for longer keeps its cache and what it was sent.
void nopMeetsAPause(uint32_t reset) {
    start({{"ufs-reset", reset}});
    assert(sm8845_ufs_auto_hibern8_set(10) == 0);
    const uint32_t ahit = g.ahit;
    assert(put(1, 2, false));
    pauseDevice(true);
    fast(1);
    const uint64_t t0 = sim_time_ns();
    std::thread writer([] { assert(put(2, 3, false)); });
    assert(sm8845_ufs_auto_hibern8_hold(true) == -5 && g.ahit == ahit); // no hibernation this time, the timer stays on
    assert(sim_time_ns() - t0 < 5000000000ull);
    while (sim_time_ns() - t0 < 5000000000ull) usleep(100);
    pauseDevice(false);
    writer.join();
    fast(-1);
    assert(stats().resets == 0 && g.hceOff == 0 && stats().timeouts == 1 && stats().cache_lost == 0 && stats().dead == 0);
    assert(put(3, 4, false) && sm8845_ufs_sync() == 0 && onFlash(1) == 2 && onFlash(2) == 3 && onFlash(3) == 4);
    assert(sm8845_ufs_auto_hibern8_hold(true) == -5); // slot 0 is out of service
    if (reset == 0) return;
    // A write that waited its 30 s still resets the controller, and that brings slot 0 back.
    hang(0x8a, kData + 5);
    assert(put(5, 6, true));
    unhang();
    assert(stats().resets == 1 && onFlash(5) == 6 && sm8845_ufs_auto_hibern8_hold(true) == 0 && g.ahit == 0);
}

bool espPut(uint64_t rel, uint8_t v) {
    Block b(4096, v);
    return sm8845_ufs_esp_write_blocks(rel, 1, b.data(), 0) == 0;
}
int espOnFlash(uint64_t rel) {
    std::lock_guard<std::mutex> l(g.m);
    const auto f = g.flash.find(kEsp + rel);
    return f == g.flash.end() ? 0 : f->second[0];
}
void failOneSync() {
    auto left = std::make_shared<int>(1);
    setAct([=](const Cmd &c) { return c.op == 0x35 && (*left)-- > 0 ? Act::Ocs : Act::Run; });
}

void espCacheLoss() {
    start({{"ufs-reset", 1}});
    assert(sm8845_ufs_esp_set_lease(180) == 0);
    assert(espPut(100, 0x33) && sm8845_ufs_esp_sync() == 0 && sm8845_ufs_inject_reset(false) == 0);
    assert(espPut(101, 0x33) && sm8845_ufs_inject_reset(false) == 0);
    assert(sm8845_ufs_esp_sync() != 0 && !espPut(102, 0x33));
    // Data had nothing in the cache.
    assert(stats().cache_lost == 0 && put(0, 1, false) && sm8845_ufs_sync() == 0);
    // A longer lease is still the same one. After a new one the files can be written again.
    assert(sm8845_ufs_esp_set_lease(180) == 0 && !espPut(101, 0x33) && sm8845_ufs_esp_sync() != 0);
    assert(sm8845_ufs_esp_set_lease(0) == 0 && sm8845_ufs_esp_set_lease(2) == 0);
    assert(espPut(101, 0x34) && espPut(102, 0x35) && sm8845_ufs_esp_sync() == 0 && espOnFlash(101) == 0x34 && espOnFlash(102) == 0x35);
    // The same when the old lease ran out, and the next loss is seen again.
    assert(espPut(103, 0x36) && sm8845_ufs_inject_reset(false) == 0 && !espPut(103, 0x36));
    fast(1);
    usleep(20000);
    fast(-1);
    assert(sm8845_ufs_esp_set_lease(180) == 0 && espPut(103, 0x37) && sm8845_ufs_esp_sync() == 0 && espOnFlash(103) == 0x37);
    assert(espPut(104, 0x38) && sm8845_ufs_inject_reset(false) == 0 && sm8845_ufs_esp_sync() != 0);
}

// Without ufs-reset=1 an ESP write or SYNC that fails is reported, and the ones after it are sent.
void espFailureByDefault() {
    start({});
    assert(sm8845_ufs_esp_set_lease(180) == 0 && espPut(100, 0x33));
    failOneSync();
    assert(sm8845_ufs_esp_sync() != 0);
    assert(espPut(100, 0x34) && sm8845_ufs_esp_sync() == 0 && espOnFlash(100) == 0x34);
    assert(espPut(101, 0x35));
    {
        std::lock_guard<std::mutex> l(g.m);
        g.cache.clear();
        g.ua[0] = 0x29;
    }
    assert(sm8845_ufs_esp_sync() != 0);
    assert(espPut(101, 0x36) && sm8845_ufs_esp_sync() == 0 && espOnFlash(101) == 0x36);
    assert(put(0, 1, false) && sm8845_ufs_sync() == 0 && stats().cache_lost == 0);
}

// Reads and writes of many threads with resets in between. With FUA nothing may be lost and nothing may fail. Every thread gets
// on between two resets, since a command that is lost OPD_UFS_RESEND_MAX + 1 times fails.
void manyResets(uint32_t pipe, uint32_t qd) {
    start({{"ufs-reset", 1}, {"ufs-read-pipe", pipe}, {"ufs-write-pipe", pipe}, {"ufs-qd", qd}});
    {
        std::lock_guard<std::mutex> l(g.m);
        g.shuffle = true;
    }
    std::atomic<bool> stop{false};
    unsigned done[6] = {};
    std::vector<std::thread> t;
    for (uint32_t n = 0; n < 6; ++n) {
        t.emplace_back([&, n] {
            std::mt19937 rng(n);
            std::vector<uint8_t> buf(4 * 64 * 4096), got(buf.size());
            for (unsigned i = 0; !stop || i < 20; ++i) {
                const uint64_t rel = 10000 + n * 1000;
                const uint32_t runs = 1 + rng() % 4;
                for (size_t k = 0; k < buf.size(); k += 512) memset(&buf[k], int(rng() & 0xff), 512);
                OpdUfsRun w[4], r[4];
                for (uint32_t k = 0; k < runs; ++k) {
                    const uint32_t blocks = k + 1 == runs ? 1 + rng() % 64 : 64;
                    w[k] = {kData + rel + 64 * k, blocks, &buf[k * 64 * 4096]};
                    r[k] = {kData + rel + 64 * k, blocks, &got[k * 64 * 4096]};
                }
                assert(sm8845_ufs_write_runs(w, runs, 1) == 0);
                assert(sm8845_ufs_read_runs(r, runs) == 0);
                for (uint32_t k = 0; k < runs; ++k) {
                    assert(memcmp(w[k].buf, r[k].buf, w[k].blocks * 4096u) == 0);
                    std::lock_guard<std::mutex> l(g.m);
                    for (uint32_t b = 0; b < w[k].blocks; ++b) {
                        assert(memcmp(g.flash[w[k].lba + b].data(), static_cast<uint8_t *>(w[k].buf) + b * 4096u, 4096) == 0);
                    }
                }
                std::lock_guard<std::mutex> l(g.m);
                ++done[n];
                g.cv.notify_all();
            }
        });
    }
    for (int i = 0; i < 25; ++i) {
        std::unique_lock<std::mutex> l(g.m);
        unsigned seen[6];
        for (int n = 0; n < 6; ++n) seen[n] = done[n];
        const bool progress = g.cv.wait_for(l, std::chrono::seconds(5), [&] {
            for (int n = 0; n < 6; ++n) if (done[n] == seen[n]) return false;
            return true;
        });
        if (!progress) fprintf(stderr, "manyResets(%u,%u) spin=%u round=%d timed out waiting for worker progress\n", pipe, qd, gSpinUs, i + 1);
        assert(progress);
        // Vary the command boundary independently of host scheduling.
        // Keep one data command in flight. Reset NOPs and all other commands may complete normally.
        assert(g.hung.empty());
        g.act = [skip = unsigned(i % 5)](const Cmd &c) mutable {
            if ((c.op != 0x88 && c.op != 0x8a) || !g.hung.empty()) return Act::Run;
            if (skip) {
                --skip;
                return Act::Run;
            }
            g.cv.notify_all(); // deviceThread appends to g.hung before releasing g.m
            return Act::Hang;
        };
        const bool pending = g.cv.wait_for(l, std::chrono::seconds(5), [] { return !g.hung.empty(); });
        g.act = nullptr;
        l.unlock();
        if (!pending) fprintf(stderr, "manyResets(%u,%u) spin=%u round=%d timed out waiting for a data command\n", pipe, qd, gSpinUs, i + 1);
        assert(pending);
        assert(sm8845_ufs_inject_reset(false) == 0);
    }
    stop = true;
    for (std::thread &x : t) x.join();
    const auto io = stats();
    fprintf(stderr, "manyResets(%u,%u) spin=%u resets=%u cache_lost=%u dead=%u failures=%u retries=%u\n",
            pipe, qd, gSpinUs, io.resets, io.cache_lost, io.dead, io.failures, io.retries);
    assert(io.resets == 25 && io.cache_lost == 0 && io.dead == 0 && io.failures == 0 && io.retries >= 25);
    expectIdle();
}

// Write back: whatever a SYNC reported as done is on the medium, wherever a reset came in between.
void resetsWithACache() {
    start({{"ufs-reset", 1}, {"ufs-write-pipe", 4}});
    std::atomic<bool> stop{false};
    std::atomic<unsigned> reads{0};
    std::thread reader([&] { for (; !stop; ++reads) assert(get(3) == 0); });
    std::thread resets([&] {
        std::mt19937 rng(7);
        while (!stop) {
            const unsigned seen = reads;
            usleep(2000 + rng() % 9000);
            while (!stop && reads == seen) usleep(100);
            assert(sm8845_ufs_inject_reset(false) == 0);
        }
    });
    std::map<uint64_t, uint8_t> pending, durable;
    std::vector<uint8_t> buf(3 * 64 * 4096);
    for (unsigned i = 1; i < 20000; ++i) {
        const uint64_t rel = 100 + 200 * (i % 5);
        memset(buf.data(), int(i & 0xff), buf.size());
        OpdUfsRun w = {kData + rel, 192, buf.data()};
        if (sm8845_ufs_write_runs(&w, 1, 0) != 0) break;
        pending[rel] = uint8_t(i);
        if (i % 3 == 0) {
            if (sm8845_ufs_sync() != 0) break;
            for (auto &p : pending) durable[p.first] = p.second;
            pending.clear();
        }
        if (i == 19999) assert(!"no reset met a write in the cache");
    }
    assert(stats().cache_lost == 1);
    assert(!put(5, 1, true) && sm8845_ufs_sync() != 0);
    stop = true;
    reader.join();
    resets.join();
    for (auto &d : durable) {
        // A block written again since then may hold the newer data; nothing else.
        const auto newer = pending.find(d.first);
        for (uint32_t b = 0; b < 192; ++b) {
            const int got = onFlash(d.first + b);
            assert(got == d.second || (newer != pending.end() && got == newer->second));
        }
    }
}

// ---- Scenarios: several commands of one request --------------------------------------------------------------------------

struct Big {
    std::vector<uint8_t> buf;
    OpdUfsRun r[4];
    explicit Big(uint8_t base, uint64_t rel = 1000) : buf(256 * 4096) {
        for (uint32_t b = 0; b < 256; ++b) memset(&buf[b * 4096], base + int(b % 64), 4096);
        for (uint32_t i = 0; i < 4; ++i) r[i] = {kData + rel + 100 * i, 64, &buf[i * 64 * 4096]};
    }
    bool write(bool fua) { return sm8845_ufs_write_runs(r, 4, fua) == 0; }
    bool read() { return sm8845_ufs_read_runs(r, 4) == 0; }
};

// Runs a request against a device that answers only once `n` commands are in flight. More than `n` never are.
bool withInFlight(uint32_t n, const std::function<bool()> &request) {
    g.peak = 0;
    pauseDevice(true);
    bool ok = false;
    std::thread t([&] { ok = request(); });
    for (uint32_t now = 0; now < n; usleep(100)) {
        std::lock_guard<std::mutex> l(g.m);
        now = opd_ufs_popcount32(g.dbr);
    }
    usleep(2000);
    pauseDevice(false);
    t.join();
    return ok && g.peak == n;
}

void pipedRequests() {
    start({{"ufs-read-pipe", 4}, {"ufs-write-pipe", 3}});
    static std::atomic<unsigned> boosts;
    sm8845_ufs_set_io_boost_hook([] { ++boosts; });
    g.shuffle = true;
    Big a(1), got(200);
    assert(withInFlight(3, [&] { return a.write(true); }));
    const unsigned before = boosts;
    assert(withInFlight(4, [&] { return got.read(); }) && got.buf == a.buf && boosts == before + 1);
    assert(sm8845_ufs_get_inflight() == 0);
    // A single run longer than one command, with a short last piece
    std::vector<uint8_t> one(150 * 4096, 0x61), back(one.size());
    OpdUfsRun w = {kData + 5000, 150, one.data()}, r = {kData + 5000, 150, back.data()};
    assert(sm8845_ufs_write_runs(&w, 1, 0) == 0 && sm8845_ufs_read_runs(&r, 1) == 0 && back == one && onFlash(5000) == 0);
    assert(sm8845_ufs_sync() == 0 && onFlash(5149) == 0x61);
    // Runs outside of the window or without memory: nothing is sent.
    const unsigned writes = g.writes;
    OpdUfsRun out[2] = {{kData, 64, one.data()}, {kData + kDataBlocks - 1, 2, one.data()}};
    assert(sm8845_ufs_write_runs(&out[1], 1, 1) != 0);
    out[0] = {kUnixnu, 200, one.data()};
    assert(sm8845_ufs_write_runs(out, 1, 1) != 0 && g.writes == writes);
    // The test answers still reach a piped write.
    assert(sm8845_ufs_inject_busy(2) == 0 && a.write(true) && stats().injected == 2 && stats().failures == 2);
}

void pieceMeetsABusyDevice() {
    start({{"ufs-read-pipe", 4}, {"ufs-write-pipe", 4}});
    Big a(1), got(200);
    std::map<uint64_t, int> busy;
    setAct([&busy](const Cmd &c) { return c.blocks == 64 && busy[c.lba * 2 + (c.op == 0x8a)]++ < 2 ? Act::Busy : Act::Run; });
    assert(a.write(true) && got.read() && got.buf == a.buf);
    assert(stats().failures == 0 && stats().retries == 16);
    for (uint32_t i = 0; i < 4; ++i) assert(sentWrites(1000 + 100 * i) == 1);
    // It stays busy: the request fails, and with it only the repeats that one command has by itself.
    unsigned asked = 0;
    setAct([&asked](const Cmd &c) { return c.op == 0x8a && c.lba == kData + 1100 ? (++asked, Act::Busy) : Act::Run; });
    assert(!a.write(true) && asked == 1 + OPD_UFS_RETRY_MAX && stats().failures == 1);
    setAct(nullptr);
    expectIdle();
}

void pieceFails() {
    start({{"ufs-read-pipe", 4}, {"ufs-write-pipe", 4}});
    // The second of eight pieces fails; those already sent end before the request does, and no further one is sent.
    std::vector<uint8_t> buf(512 * 4096, 0x21);
    OpdUfsRun w = {kData + 3000, 512, buf.data()};
    setAct([](const Cmd &c) {
        if (c.lba == kData + 3064) return Act::Medium;
        g.m.unlock();
        usleep(c.lba >= kData + 3128 ? 20000 : 0);
        g.m.lock();
        return Act::Run;
    });
    const uint64_t t0 = sim_time_ns();
    assert(sm8845_ufs_write_runs(&w, 1, 1) != 0);
    expectIdle();
    assert(failure(t0).find("lba=" + std::to_string(kData + 3064)) != std::string::npos && stats().failures == 1);
    assert(sentWrites(3000) == 1 && sentWrites(3128) == 1 && sentWrites(3192) == 1 && sentWrites(3320) == 0 && sentWrites(3448) == 0);
    assert(sm8845_ufs_read_runs(&w, 1) != 0);
    expectIdle();
    setAct([](const Cmd &c) { return c.lba == kData + 3000 ? Act::Ocs : Act::Run; });
    assert(sm8845_ufs_write_runs(&w, 1, 1) != 0);
    expectIdle();
    setAct(nullptr);
    assert(sm8845_ufs_write_runs(&w, 1, 1) == 0); // the driver itself goes on; stopping is up to NativeRamBlock
}

void pieceTimesOut() {
    start({{"ufs-read-pipe", 4}, {"ufs-write-pipe", 4}});
    Big a(1);
    hang(0x8a, kData + 1100);
    const uint64_t t0 = sim_time_ns();
    assert(!a.write(true) && sim_time_ns() - t0 >= 30000000000ull && failure(t0).find("reason=timeout") != std::string::npos);
    {
        std::lock_guard<std::mutex> l(g.m);
        assert(opd_ufs_popcount32(g.dbr) == 1 && g.hung.size() == 1); // only the one the device never answers
    }
    unhang();
    assert(stats().timeouts == 1 && stats().dead == 0 && a.read());
}

void pieceTimesOutWithReset() {
    start({{"ufs-reset", 1}, {"ufs-read-pipe", 4}, {"ufs-write-pipe", 4}});
    Big a(1), got(200);
    hang(0x8a, kData + 1000);
    assert(a.write(true));
    unhang();
    hang(0x88, kData + 1300);
    assert(got.read() && got.buf == a.buf);
    unhang();
    assert(stats().resets == 2 && stats().failures == 0);
    // With writes in the cache the same request fails, and so does everything after it.
    hang(0x8a, kData + 1100);
    assert(!a.write(false));
    unhang();
    assert(stats().cache_lost == 1 && !a.write(true) && got.read());
    expectIdle();
}

void pieceGetsAUnitAttention() {
    start({{"ufs-read-pipe", 4}, {"ufs-write-pipe", 4}});
    Big a(1);
    assert(a.write(false));
    {
        // The device resets by itself; whichever piece comes next gets told.
        std::lock_guard<std::mutex> l(g.m);
        g.cache.clear();
        g.ua[0] = 0x29;
    }
    assert(!a.read() && stats().cache_lost == 1 && !a.write(true) && sm8845_ufs_sync() != 0);
    expectIdle();
}

// More requests than slots, all of them met by a busy device: none may wait for a slot that another one keeps.
void fewSlots() {
    start({{"ufs-qd", 3}, {"ufs-read-pipe", 4}, {"ufs-write-pipe", 9}});
    std::mt19937 rng(3);
    std::map<uint64_t, int> inARow; // at most two: a piece that stays busy fails
    setAct([&](const Cmd &c) {
        int &n = inARow[c.lba * 2 + (c.op == 0x8a)];
        n = c.blocks == 64 && n < 2 && rng() % 3 == 0 ? n + 1 : 0;
        return n != 0 ? Act::Busy : Act::Run;
    });
    std::vector<std::thread> t;
    for (uint32_t n = 0; n < 8; ++n) {
        t.emplace_back([n] {
            for (int i = 0; i < 6; ++i) {
                Big a(uint8_t(n * 8 + uint32_t(i)), 10000 + 1000 * n), got(0, 10000 + 1000 * n);
                assert(a.write(true) && got.read() && got.buf == a.buf);
            }
        });
    }
    for (std::thread &x : t) x.join();
    expectIdle();
}

// ---- Scenarios: waiting awake without the queue lock ---------------------------------------------------------------------

struct Spins { unsigned us = 0, tried = 0, hits = 0; };
Spins spins() {
    {
        std::lock_guard<std::mutex> l(gLogM);
        gLog.clear();
    }
    sm8845_ufs_dump_diag();
    std::lock_guard<std::mutex> l(gLogM);
    Spins s;
    const size_t at = gLog.find("[ufs] spin:");
    if (at != std::string::npos) assert(sscanf(gLog.c_str() + at, "[ufs] spin: %u us, %u requests, %u answered", &s.us, &s.tried, &s.hits) == 3);
    return s;
}
unsigned inFlight() {
    std::lock_guard<std::mutex> l(g.m);
    return opd_ufs_popcount32(g.dbr);
}
// A read on a thread for which no time goes by: a spin of it ends for another reason than its time limit, or never.
std::thread frozenRead(uint64_t rel, int want) {
    return std::thread([=] {
        tFrozen = sim_time_ns();
        assert(get(rel) == want);
    });
}

void spinSettings() {
    start({});
    assert(put(0, 1, false) && get(0) == 1 && spins().tried == 0);
    assert(sm8845_ufs_spin_set(201) == -22 && sm8845_ufs_spin_get() == 0);
    assert(sm8845_ufs_spin_set(200) == 0 && sm8845_ufs_spin_get() == 200);
    assert(put(1, 2, false) && put(2, 3, true) && get(1) == 2 && spins().tried == 3 && spins().us == 200);
    // More than 32 KB, a SYNC and the pieces of a large request do not spin.
    assert(put(10, 4, false, 9) && sm8845_ufs_sync() == 0 && onFlash(18) == 4 && spins().tried == 3);
    std::vector<uint8_t> buf(65 * 4096);
    OpdUfsRun r = {kData, 65, buf.data()};
    assert(sm8845_ufs_read_runs(&r, 1) == 0 && buf[4096] == 2 && spins().tried == 3);
    assert(put(10, 5, false, 8) && spins().tried == 4);
    assert(sm8845_ufs_spin_set(0) == 0 && get(0) == 1 && spins().tried == 4);
}

void spinSeesTheAnswer() {
    start({});
    assert(put(0, 1, true) && sm8845_ufs_spin_set(200) == 0);
    for (int i = 0; i < 20; ++i) frozenRead(0, 1).join(); // no end by time, so each one was seen
    const Spins s = spins();
    assert(s.tried == 20 && s.hits == 20);
}

void spinEndsAndSleeps() {
    start({});
    assert(put(0, 1, true) && sm8845_ufs_spin_set(200) == 0);
    pauseDevice(true);
    std::thread t([] { assert(get(0) == 1); });
    usleep(100000);
    pauseDevice(false);
    t.join();
    assert(spins().tried == 1 && spins().hits == 0 && stats().failures == 0);
    // Three in flight: the first two stop too.
    pauseDevice(true);
    std::vector<std::thread> r;
    for (int i = 0; i < 3; ++i) r.push_back(frozenRead(0, 1));
    while (inFlight() != 3) usleep(100);
    usleep(100000);
    pauseDevice(false);
    for (std::thread &x : r) x.join();
    assert(spins().hits == 0 && stats().failures == 0);
}

bool waitFor(const std::function<bool()> &f) {
    for (int i = 0; i < 20000; ++i) {
        if (f()) return true;
        usleep(100);
    }
    return f();
}

void spinReset(bool overlap) {
    start({{"ufs-reset", 1}});
    assert(put(0, 1, true) && sm8845_ufs_spin_set(200) == 0);
    hang(0x88, kData);
    {
        std::lock_guard<std::mutex> l(g.m);
        g.holdSpinRead = overlap;
        g.hceSticks = 1;
    }
    std::thread t = frozenRead(0, 1); // it spins until the reset takes its command, and is then sent again
    assert(waitFor([=] {
        std::lock_guard<std::mutex> l(g.m);
        return !g.hung.empty() && (!overlap || g.spinHeld);
    }));
    assert(sm8845_ufs_inject_reset(false) == 0);
    t.join();
    unhang();
    assert(spins().tried == 2 && spins().hits == 1); // the first one ended without an answer
    assert(stats().resets == 1 && stats().failures == 0 && stats().cache_lost == 0 && put(0, 2, true) && onFlash(0) == 2);
}

void spinEndsWithAReset() { spinReset(false); }
void spinReadsAcrossReset() { spinReset(true); }

// The write booster is on once the disk is ready, comes back after a controller reset that reset the device, and can be switched.
void writeBooster() {
    start({{"ufs-reset", 1}});
    assert(waitFor([] { return sm8845_ufs_write_booster_get() == 1; }));
    {
        std::lock_guard<std::mutex> l(g.m);
        assert(g.wbFlag[0] == 1 && g.wbFlag[1] == 1 && g.wbFlag[2] == 1);
    }
    assert(sm8845_ufs_inject_reset(false) == 0 && stats().resets == 1);
    {
        std::lock_guard<std::mutex> l(g.m);
        assert(g.wbFlag[0] == 1 && g.wbFlag[1] == 1 && g.wbFlag[2] == 1);
    }
    assert(put(0, 1, true) && get(0) == 1);
    assert(sm8845_ufs_write_booster_set(0) == 0 && sm8845_ufs_write_booster_get() == 0);
    assert(sm8845_ufs_inject_reset(false) == 0);
    {
        std::lock_guard<std::mutex> l(g.m);
        assert(g.wbFlag[0] == 0 && g.wbFlag[1] == 0 && g.wbFlag[2] == 0);   // off stays off
        g.wbRefused = true;
    }
    assert(sm8845_ufs_write_booster_set(1) != 0 && sm8845_ufs_write_booster_get() == -1);
    {
        std::lock_guard<std::mutex> l(g.m);
        g.wbRefused = false;
    }
    assert(sm8845_ufs_write_booster_set(1) == 0 && sm8845_ufs_write_booster_get() == 1);
    // A refusal during a reset is written down, and the reset still succeeds.
    {
        std::lock_guard<std::mutex> l(g.m);
        g.wbRefused = true;
    }
    assert(sm8845_ufs_inject_reset(false) == 0 && logged("write booster flag 0xe refused") && put(1, 2, true) && get(1) == 2);
}

void writeBoosterLeftAlone() {
    start({{"opd-ufs-wb", 0}});
    usleep(200000);
    std::lock_guard<std::mutex> l(g.m);
    assert(sm8845_ufs_write_booster_get() == 0 && g.wbFlag[0] == 0);
}

struct Scenario { const char *name; void (*fn)(); };
const Scenario kScenarios[] = {
    {"defaults", defaultsNeverReset},
    {"lost write is sent again", lostWriteIsSentAgain},
    {"lost cache stops the writes", lostCacheStopsTheWrites},
    {"lost SYNC", lostSync},
    {"write the device may still hold", writeTheDeviceMayStillHold},
    {"reset fails three times", resetFailsThreeTimes},
    {"reset across host pause", [] {
        g.pauseInInit = true;
        resetFailsThreeTimes();
        assert(!g.pauseInInit);
    }},
    {"reset never works", resetNeverWorks},
    {"fourth stall gives up", fourthStallGivesUp},
    {"test timeout", testTimeout},
    {"NOP meets a pause", [] { nopMeetsAPause(1); }},
    {"NOP meets a pause, no resets", [] { nopMeetsAPause(0); }},
    {"ESP cache loss", espCacheLoss},
    {"ESP failure by default", espFailureByDefault},
    {"many resets", [] { manyResets(1, 16); }},
    {"many resets, piped", [] { manyResets(4, 16); }},
    {"many resets, piped, few slots", [] { manyResets(4, 5); }},
    {"resets with a cache", resetsWithACache},
    {"piped requests", pipedRequests},
    {"piece meets a busy device", pieceMeetsABusyDevice},
    {"piece fails", pieceFails},
    {"piece times out", pieceTimesOut},
    {"piece times out with reset", pieceTimesOutWithReset},
    {"piece gets a UNIT ATTENTION", pieceGetsAUnitAttention},
    {"few slots", fewSlots},
    {"spin settings", spinSettings},
    {"spin sees the answer", spinSeesTheAnswer},
    {"spin ends and sleeps", spinEndsAndSleeps},
    {"spin ends with a reset", spinEndsWithAReset},
    {"spin reads across reset", spinReadsAcrossReset},
    {"write booster", writeBooster},
    {"write booster left alone", writeBoosterLeftAlone},
};

} // namespace

// ---- Kernel interface --------------------------------------------------------------------------------------------------

extern "C" {
void sim_mtx_lock(pthread_mutex_t *m) { assert(tSpin == 0); pthread_mutex_lock(m); }
void sim_mtx_unlock(pthread_mutex_t *m) { pthread_mutex_unlock(m); }
void sim_spin_lock(pthread_mutex_t *m) { pthread_mutex_lock(m); ++tSpin; }
void sim_spin_unlock(pthread_mutex_t *m) { --tSpin; pthread_mutex_unlock(m); }
uint64_t sim_time_ns(void) { if (tFrozen != 0) return tFrozen; std::lock_guard<std::mutex> l(gTimeM); return timeLocked(); }
void sim_assert_wait(const void *ev, uint64_t ns) {
    const uint64_t until = sim_time_ns() + ns;
    std::lock_guard<std::mutex> l(gWaitM);
    assert(tWaiter.ev == nullptr);
    tWaiter = {ev, until, false};
    gWaiters.push_back(&tWaiter);
}
void sim_block(void) {
    assert(tSpin == 0);
    std::unique_lock<std::mutex> l(gWaitM);
    while (!tWaiter.woken && sim_time_ns() < tWaiter.until) gWaitCv.wait_for(l, std::chrono::microseconds(500));
    gWaiters.remove(&tWaiter);
    tWaiter.ev = nullptr;
}
void sim_wakeup(const void *ev, int one) {
    std::lock_guard<std::mutex> l(gWaitM);
    for (Waiter *w : gWaiters) {
        if (w->ev != ev || w->woken) continue;
        w->woken = true;
        if (one) break;
    }
    gWaitCv.notify_all();
}
void sim_delay(uint64_t ns) {
    assert(tSpin == 0);
    if (tSteppedReset) {
        std::lock_guard<std::mutex> l(gTimeM);
        gTimeNs += ns;
        return;
    }
    for (const uint64_t until = sim_time_ns() + ns; sim_time_ns() < until;) usleep(ns > 1000000 ? 200 : 1);
}
void *sim_self(void) { return &tSelf; }
int sim_thread_start(void (*fn)(void *, int), void *arg, void **out) {
    std::thread([=] { fn(arg, 0); }).detach();
    *out = nullptr;
    return 0;
}
int thread_terminate(void *) { pthread_exit(nullptr); }
int sim_alloc(sim_vm_offset_t *out, size_t size) {
    void *p = nullptr;
    if (posix_memalign(&p, 4096, size) != 0) return 1;
    memset(p, 0, size);
    *out = reinterpret_cast<sim_vm_offset_t>(p);
    return 0;
}
void sim_free(sim_vm_offset_t va) { free(reinterpret_cast<void *>(va)); }
int sim_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    logLine(fmt, ap);
    va_end(ap);
    return 0;
}
void sm8845_usbcon_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    logLine(fmt, ap);
    va_end(ap);
}
int PE_parse_boot_argn(const char *name, void *out, int size) {
    const auto a = gArgs.find(name);
    if (a == gArgs.end()) return 0;
    assert(size == 4);
    memcpy(out, &a->second, 4);
    return 1;
}
sim_vm_offset_t ml_io_map_unmappable(sim_vm_offset_t pa, size_t, unsigned int) { return pa == 0x01d84000u ? kHc : pa; }
uint64_t kvtophys(sim_vm_offset_t va) { return va; }
int ml_set_interrupts_enabled(int) { return 1; }

uint32_t sim_rd32(sim_vm_offset_t a) {
    if (a < kHc || a >= kHc + 0x3000u) return __atomic_load_n(reinterpret_cast<uint32_t *>(a), __ATOMIC_SEQ_CST);
    std::unique_lock<std::mutex> l(g.m);
    switch (const uint32_t off = uint32_t(a - kHc)) {
    case 0x00: return (1u << 23) | 31u;
    case 0x08: return 0x400u;
    case 0x18: return g.ahit;
    case 0x20: return g.is;
    case 0x24: return g.ie;
    case 0x30: return g.hcs;
    case 0x34: return g.hce;
    case 0x58:
        // A reset can clear the doorbell after the spinner tests the reset flag but before its register read completes.
        if (g.holdSpinRead && tFrozen && !tSpin) {
            g.spinHeld = true;
            g.spinCv.wait(l, [] { return !g.holdSpinRead; });
        }
        return g.dbr;
    case 0x60: return g.rsr;
    default: return g.reg[off];
    }
}

void sim_wr32(sim_vm_offset_t a, uint32_t v) {
    if (a < kHc || a >= kHc + 0x3000u) return __atomic_store_n(reinterpret_cast<uint32_t *>(a), v, __ATOMIC_SEQ_CST);
    std::lock_guard<std::mutex> l(g.m);
    switch (const uint32_t off = uint32_t(a - kHc)) {
    case 0x18: g.ahit = v; break;
    case 0x20: g.is &= ~v; break;
    case 0x24: g.ie = v; g.irqCv.notify_all(); break;
    case 0x34: setHce(v); break;
    case 0x50: g.utrl = (g.utrl & ~0xffffffffull) | v; break;
    case 0x54: g.utrl = (g.utrl & 0xffffffffull) | (uint64_t(v) << 32); break;
    case 0x58: bell(uint32_t(__builtin_ctz(v))); break;
    case 0x5c: g.dbr &= v; break;
    case 0x60:
        g.rsr = v;
        g.hcs = v != 0u ? (g.hcs | 2u) : (g.hcs & ~2u);
        break;
    case 0x90: uicCommand(v); break;
    default: g.reg[off] = v;
    }
}
}

int main(int argc, char **argv) {
    gVerbose = getenv("UFS_SIM_VERBOSE") != nullptr;
    unsigned ran = 0;
    // All of them once more with small requests that wait awake: the outcome must not depend on how an answer is found.
    for (const uint32_t us : {0u, 200u}) {
        for (const Scenario &s : kScenarios) {
            if (argc > 1 && strcmp(argv[1], s.name) != 0) continue;
            if (us != 0 && strncmp(s.name, "spin", 4) == 0) continue; // they set it themselves
            fflush(nullptr);
            const pid_t child = fork(); // the driver keeps its state in static variables
            if (child == 0) {
                alarm(60);
                gSpinUs = us;
                s.fn();
                _exit(0);
            }
            int status = 0;
            assert(child > 0 && waitpid(child, &status, 0) == child);
            if (status != 0) {
                fprintf(stderr, "FAIL: ufs_driver_host_test: %s, spin %u us (status %#x)\n", s.name, us, unsigned(status));
                return 1;
            }
            ++ran;
        }
    }
    assert(ran != 0);
    std::printf("PASS: ufs_driver_host_test (%u scenarios of the driver against a simulated controller)\n", ran);
    return 0;
}
