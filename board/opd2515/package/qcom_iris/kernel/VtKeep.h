// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Which of the guest's pool surfaces a decoder session keeps wired and mapped for the device after their pictures were handed over
// (VtHost.cpp takeSurface). The pool gives the same few out again and again, and without the table each picture's is wired, mapped and
// unmapped. After Songyt1110, OPPO-Pad-Mini-macOS-Release PR #166, d6fc979. Portable: tests/video_host_test.cpp.
#pragma once
#include <stdint.h>

namespace vtwire {

// What shows that a kept surface's address no longer leads to the memory that was wired. None: it does.
enum class KeepDiffers : uint32_t {
    None,
    Address,   // the surface ID has another address or length
    Gone,      // nothing mapped there, or a hole in it
    Split,     // more entries of the guest's map than are looked at
    Unwired,   // the page there now could not be wired
    Object,    // another page, of another VM object
    Offset,    // another page, elsewhere in the same object
    Page,      // another page, the object and offset seeming the same, or in a later entry
    Count
};

// Of all sessions together (`video keep`). A take is a hit or a miss; `changed` (another memory behind the same surface ID; by
// reason in `differs`) and `refused` (not to be kept; `scattered` of them for lying in several entries of the guest's map) are misses
// too. evicted: let go for the room; expired: for not having come back; tight: for memory being short, or the switch off.
// objectOffset: where in its VM object the last one begins.
struct KeepCounts {
    volatile uint32_t hits, misses, changed, refused, scattered, evicted, expired, tight;
    volatile uint32_t differs[unsigned(KeepDiffers::Count)];
    volatile uint64_t idleBytes, objectOffset;
};

// An entry of the guest's map: its addresses, what they show (`object` a hash, good for telling a reason, not for a proof) and from
// where in it.
struct MapRegion {
    uint64_t start, end, offset;
    uint32_t object;
    uint64_t offsetAt(uint64_t address) const { return offset + (address - start); }
    bool holds(uint64_t address, uint64_t length) const { return start <= address && address < end && end - address >= length; }
};
constexpr unsigned KeptRegions = 4;

// Whether the guest's [address, address + length) still is the memory that was wired. The pages are the proof: a wired page stays in
// its VM object, at its offset, and is in no other; and an entry of a map shows one object without a gap. So one page of an entry
// that is the wired one proves the whole entry, all the wired pages being of one object: `was`, the entry at `address` when they were
// wired, must have held them all (MapRegion::holds).
// region(at, MapRegion &): the entry at an address or, none being there, the next. pageNow(at): the physical address `at` leads to,
// for writing (a page still shared copy-on-write is then another one); 0: none. pageKept(at - address): the wired one's.
// IOMemoryDescriptor::withPersistentMemoryDescriptor is not the proof it seems: XNU takes a memory entry for the same only if its
// range begins at offset 0 of the object (mach_make_memory_entry_share), whatever else is equal.
template <class Region, class PageNow, class PageKept>
KeepDiffers compareMemory(uint64_t address, uint64_t length, const MapRegion &was, Region region, PageNow pageNow, PageKept pageKept) {
    uint64_t at = address;
    for (unsigned n = 0; n < KeptRegions; ++n) {
        const uint64_t now = pageNow(at);   // first: it can give the entry another object (copy-on-write)
        MapRegion r = {};
        if (!region(at, r) || r.start > at || r.end <= at) return KeepDiffers::Gone;
        if (!now) return KeepDiffers::Unwired;
        if (now != pageKept(at - address)) {
            if (n) return KeepDiffers::Page;
            return r.object != was.object ? KeepDiffers::Object
                 : r.offsetAt(at) != was.offsetAt(at) ? KeepDiffers::Offset : KeepDiffers::Page;
        }
        if (r.end - address >= length) return KeepDiffers::None;
        at = r.end;
    }
    return KeepDiffers::Split;
}

// A kept surface is wired memory. The six in the CAPTURE slots are so without the table too (3840x2160 in 10 bits: 24 MiB each,
// 7680x4320: 95 MiB); the idle ones, which the guest has or its pool, only with it. Up to four are on their way through the guest
// with three pictures in flight, so there is room for four of the largest: 384 MiB, or sixteen of 4K in 10 bits. All sessions
// together keep 512 MiB idle at most (of the device's 2.9 GiB of addresses, too).
constexpr unsigned KeptSurfaces = 24;
constexpr uint64_t KeptIdleBytes = 384ull << 20, KeptIdleBytesAll = 512ull << 20;
// Idle for so many takes: the pool has let it go, or the player holds it. Twice the places, so that one in use always comes back sooner.
constexpr uint32_t KeptAge = 2 * KeptSurfaces;

// Whether surfaces are kept now: the switch, and the system's memory pressure (memorystatus_vm_pressure_level, 0 normal). Without
// either the idle ones go, and a slot's when it is done with it.
constexpr bool keepsNow(uint32_t wanted, uint32_t pressure) { return wanted && !pressure; }

// Memory: KeepDiffers differs() const, whether the guest's address still leads to this very memory; void release(). Not thread safe:
// the session's worker's alone, or whoever tears the session down once that has ended; but holds(), any thread's.
template <class Memory> class SurfaceKeeper {
public:
    enum : int { Absent = -1, InUse = -2 };

    // The place of surface `id`, now a slot's: at the same address, as long, and the same memory. One that is not is let go here,
    // the device having none but a slot's. InUse: another slot has it, and this one must do without the table.
    int take(KeepCounts &counts, uint32_t id, uint64_t address, uint64_t length) {
        ++clock_;
        int found = Absent;
        for (unsigned i = 0; i < KeptSurfaces; ++i) {
            Entry &e = entries_[i];
            if (!e.used) continue;
            if (e.id == id) {
                if (e.busy) { found = InUse; continue; }
                const KeepDiffers why = e.address == address && e.length == length ? e.memory.differs() : KeepDiffers::Address;
                if (why == KeepDiffers::None) { found = int(i); continue; }
                drop(counts, e);
                add(counts.changed);
                add(counts.differs[unsigned(why)]);
            } else if (!e.busy && clock_ - e.at > KeptAge) {
                drop(counts, e);
                add(counts.expired);
            }
        }
        if (found < 0) { add(counts.misses); return found; }
        Entry &e = entries_[found];
        e.busy = true;
        settle(counts, e.length, false);
        add(counts.hits);
        return found;
    }

    // A surface just made ready, a slot's from the start. Absent: every place is a slot's, or the ID has one; the caller's to release.
    int put(KeepCounts &counts, uint32_t id, uint64_t address, uint64_t length, const Memory &memory) {
        int at = Absent;
        for (unsigned i = 0; i < KeptSurfaces; ++i) {
            if (entries_[i].used && entries_[i].id == id) return Absent;
            if (!entries_[i].used && at < 0) at = int(i);
        }
        if (at < 0) at = evictOldest(counts);
        if (at < 0) return at;
        entries_[at] = {memory, address, length, id, clock_, true, true};
        __atomic_store_n(&ids_[at], id, __ATOMIC_RELEASE);
        return at;
    }

    // Whether surface `id` is still wired for this table: the reference that keeps the surface alive must not go before. A surface
    // counts from put() until its memory's release() has returned.
    bool holds(uint32_t id) const {
        for (const uint32_t &held : ids_) if (id && __atomic_load_n(&held, __ATOMIC_ACQUIRE) == id) return true;
        return false;
    }

    const Memory &at(int place) const { return entries_[place].memory; }

    // The slot is done with it. `park` alone lets nothing go: for a queue being taken down, which the device may still write to.
    void park(KeepCounts &counts, int place) {
        if (place < 0 || unsigned(place) >= KeptSurfaces || !entries_[place].busy) return;
        entries_[place].busy = false;
        entries_[place].at = clock_;
        settle(counts, entries_[place].length, true);
    }
    void idle(KeepCounts &counts, int place) {
        park(counts, place);
        while ((idleBytes_ > KeptIdleBytes || __atomic_load_n(&counts.idleBytes, __ATOMIC_RELAXED) > KeptIdleBytesAll) &&
               evictOldest(counts) >= 0) {}
    }

    uint64_t idleBytes() const { return idleBytes_; }

    // The idle ones: a session that is given nothing or room needed for another's mapping (counted as expired), or none kept now.
    void releaseIdle(KeepCounts &counts, bool tight = false) {
        for (Entry &e : entries_) if (e.used && !e.busy) { drop(counts, e); add(tight ? counts.tight : counts.expired); }
    }
    // Every one, the device's queue being gone.
    void releaseAll(KeepCounts &counts) {
        for (Entry &e : entries_) if (e.used) drop(counts, e);
    }

private:
    struct Entry {
        Memory memory;
        uint64_t address, length;
        uint32_t id, at;   // at: the clock when it was last a slot's
        bool used, busy;
    };
    static void add(volatile uint32_t &count) { __atomic_fetch_add(&count, 1u, __ATOMIC_RELAXED); }
    void settle(KeepCounts &counts, uint64_t bytes, bool idle) {
        idleBytes_ += idle ? bytes : 0 - bytes;
        __atomic_fetch_add(&counts.idleBytes, idle ? bytes : 0 - bytes, __ATOMIC_RELAXED);
    }
    void drop(KeepCounts &counts, Entry &e) {
        if (!e.busy) settle(counts, e.length, false);
        e.memory.release();
        __atomic_store_n(&ids_[&e - entries_], 0u, __ATOMIC_RELEASE);
        e = Entry();
    }
    int evictOldest(KeepCounts &counts) {
        int oldest = Absent;
        for (unsigned i = 0; i < KeptSurfaces; ++i)
            if (entries_[i].used && !entries_[i].busy && (oldest < 0 || clock_ - entries_[i].at > clock_ - entries_[oldest].at)) oldest = int(i);
        if (oldest < 0) return oldest;
        drop(counts, entries_[oldest]);
        add(counts.evicted);
        return oldest;
    }

    Entry entries_[KeptSurfaces] = {};
    uint32_t ids_[KeptSurfaces] = {};   // of the used ones, for holds()
    uint64_t idleBytes_ = 0;
    uint32_t clock_ = 0;
};

}  // namespace vtwire
