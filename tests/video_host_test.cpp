// Real-source Mac host C++ unit test for OPD2515 Iris4 (vpu40_1v) VideoProto
// Compiled with -fsanitize=address,undefined against production Opd2515VideoProto.h.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <vector>

#include "../board/opd2515/package/qcom_iris/kernel/VtKeep.h"
#include "../board/opd2515/package/qcom_iris/kernel/VtLost.h"
#include "../board/opd2515/package/Opd2515VideoProto.h"
#include "../board/opd2515/package/qcom_iris/kernel/VtEncode.h"
#include "../board/opd2515/package/qcom_iris/kernel/VtPieces.h"
#include "../board/opd2515/package/qcom_iris/kernel/VtReplies.h"
#include "../board/opd2515/package/qcom_iris/kernel/VtRoom.h"
#include "../board/opd2515/package/qcom_iris/kernel/VtSurface.h"
#include "../board/opd2515/package/qcom_iris/kernel/VtTransport.h"
#include "../board/opd2515/package/qcom_iris/kernel/VtWire.h"

using namespace opd2515_video;

static std::vector<uint8_t> bytesOf(const char *h) {
    std::vector<uint8_t> out;
    for (; *h; h += 2) {
        unsigned v = 0;
        assert(std::sscanf(h, "%2x", &v) == 1);
        out.push_back(uint8_t(v));
    }
    return out;
}

// The key of a codec property, as a program sends it. The good ones are Python's plistlib.dumps(name, fmt=FMT_BINARY), the others such a
// list with one thing changed. Each lies in memory of its own size: a read past it is seen.
static void testPropertyName() {
    using Bytes = std::vector<uint8_t>;
    char name[96];
    const auto read = [&name](const Bytes &list, uint32_t room = sizeof name) {
        const std::vector<uint8_t> exact(list);   // no room behind the last byte
        memset(name, 'x', sizeof name);
        return vtwire::plistString(exact.data(), uint32_t(exact.size()), name, room);
    };
    const Bytes brief = bytesOf("62706c69737430305b546872656164436f756e74080000000000000101000000000000000100000000000000000000000000000014");
    const Bytes lengthy = bytesOf("62706c69737430305f102645787065637465644672616d65526174655f45787065637465644672616d65526174655f3630"
                              "080000000000000101000000000000000100000000000000000000000000000031");
    assert(read(brief) && !strcmp(name, "ThreadCount"));
    assert(read(lengthy) && !strcmp(name, "ExpectedFrameRate_ExpectedFrameRate_60"));
    assert(read(brief, 12) && !read(brief, 11) && !read(brief, 0));   // the NUL has to fit
    assert(!read(bytesOf("62706c6973743030d1010251611001080b0d000000000000010100000000000000030000000000000000000000000000000f")));   // {"a": 1}
    assert(!read(bytesOf("62706c69737430306100e908000000000000010100000000000000010000000000000000000000000000000b")));                 // UTF-16

    // `list` with the 8 bytes at `at` from its end replaced: 24 the count of objects, 16 the top one, 8 where the table of offsets is.
    const auto with = [](Bytes list, std::initializer_list<std::pair<size_t, uint64_t>> changes) {
        for (const auto &c : changes) for (unsigned i = 0; i < 8; ++i) list[list.size() - c.first + i] = uint8_t(c.second >> (56 - 8 * i));
        return list;
    };
    // The table's place plus its size wraps to 0: the read went to an address of the sender's choice, 2^46 bytes away here.
    Bytes wraps(48);
    memcpy(wraps.data(), "bplist00", 8);
    wraps[16 + 6] = wraps[16 + 7] = 1;
    assert(!read(with(wraps, {{24, ~0ull - 15}, {16, 1ull << 46}, {8, 16}})));
    for (const uint64_t top : {0ull, 1ull, 1ull << 32, 1ull << 63, ~0ull - 16}) {
        assert(!read(with(brief, {{24, ~0ull - 19}, {16, top}})));             // the table at 20, its end at 0
        assert(!read(with(brief, {{24, ~0ull}, {16, top}, {8, 21}})));         // ... at 20
        assert(!read(with(brief, {{24, ~0ull}, {16, top}, {8, ~0ull}})));
        assert(!read(with(brief, {{8, top}})) || top == 20);                   // the table elsewhere: before the objects, past the end
    }
    for (unsigned size = 0; size < 256; ++size) {   // the size of an offset
        Bytes list = brief;
        list[list.size() - 26] = uint8_t(size);
        assert(read(list) == (size == 1));
        list = with(list, {{24, 1ull << 63}, {16, 1ull << 62}});   // times 2, 4, 8: wraps
        assert(!read(list));
    }
    for (unsigned form = 0; form < 256; ++form) {   // the marker of a long string's length: 0x10 one byte, ... 0x1f 32768 of them
        Bytes list = lengthy;
        list[9] = uint8_t(form);
        assert(read(list) == (form == 0x10));
    }
    for (unsigned length = 0; length < 256; ++length) {   // the length itself: 38 there are, and the table's byte after them
        Bytes list = lengthy;
        list[10] = uint8_t(length);
        assert(read(list) == (length <= 39));
    }
    Bytes far = lengthy;   // a length of 8 bytes that wraps with its place
    far[9] = 0x13;
    for (unsigned i = 10; i < 18; ++i) far[i] = 0xff;
    assert(!read(far));
    for (unsigned at = 0; at < 256; ++at) {   // where the string is: its marker is at 8, and the T after it (0x54) reads as one for 4 characters
        Bytes list = brief;
        list[20] = uint8_t(at);
        assert(read(list) == (at == 8 || at == 9));
    }
    for (const Bytes &whole : {brief, lengthy})
        for (size_t n = 0; n < whole.size(); ++n) {   // cut short, at the end and at the start
            assert(!read(Bytes(whole.begin(), whole.begin() + long(n))));
            assert(!read(Bytes(whole.end() - long(n), whole.end())));
        }
}

static void testHardwareConstants() {
    assert(kVpuBase == 0x02000000ULL);
    assert(kVideoCcBase == 0x020f0000ULL);
    assert(kCarveoutPhys == 0x9c800000ULL);
    assert(kCarveoutSize == 0x00800000ULL);
    assert(kVpuPasId == 9u);
    assert(kVpuIntId == 206u);
    assert(kVpuNumPipes == 1u);
    assert(kVpuSmmuActlr == 0x103u);
    assert(kAlorProtectRegions[0].cpId == 1u && kAlorProtectRegions[0].start == 0x01000000u && kAlorProtectRegions[0].size == 0x24800000u);
    assert(kAlorProtectRegions[1].cpId == 5u && kAlorProtectRegions[1].start == 0x25800000u && kAlorProtectRegions[1].size == 0xda400000u);
    assert(kAlorPresetRegs[0].offset == 0xb0088u && kAlorPresetRegs[0].value == 0u);
    assert(kAlorPresetRegs[7].offset == 0xa013cu && kAlorPresetRegs[7].value == 0x99u);
}

// When the guest's pixel buffers take the stream's own size.
static void testStreamSize() {
    using vtwire::takeStreamSize;
    uint32_t w = 854, h = 480;
    assert(!takeStreamSize(856, 480, false, w, h) && w == 854 && h == 480);     // the coded size rounded up: the same picture
    assert(!takeStreamSize(854, 480, false, w, h) && !takeStreamSize(0, 0, true, w, h) && w == 854);
    assert(takeStreamSize(1920, 1080, true, w, h) && w == 1920 && h == 1080);   // a change inside the stream
    assert(!takeStreamSize(1920, 1088, false, w, h) && h == 1080);
    assert(!takeStreamSize(1920, 1080, true, w, h));                            // a change of something else
    assert(takeStreamSize(1918, 1080, true, w, h) && w == 1918);                // there nothing else says the size
    w = 1920;
    assert(takeStreamSize(640, 360, false, w, h) && w == 640 && h == 360);      // started again after a change, from the old description
}

// Which LAST ends a drain and which one a change, the switch turned while a stream plays.
static void testChangeAtLast() {
    using vtwire::changeAtLast;
    bool change = false;
    assert(!changeAtLast(change, false) && !changeAtLast(change, true));    // no change: a drain's
    change = true;
    assert(changeAtLast(change, true) && !change);
    assert(!changeAtLast(change, true));                                    // the drain behind the change, or its EOS
    change = true;
    assert(!changeAtLast(change, false) && !change);                        // not followed: used up all the same
    assert(!changeAtLast(change, true));                                    // switched on since: the next drain's LAST is a drain's
}

// How many decoder sessions stay open at once. The 4K cases are the numbers of the rule before (2 others: an idle one goes,
// 3 others: any goes); the upper bounds are those of OPPO's driver for this chip (msm_vidc_alor.c: 16 sessions of 1080p, 4 of
// 4K, MAX_MBPF 139264) and IrisMedia.cpp's 8 places.
static void testDeviceRoom() {
    using namespace vtwire;
    const uint64_t hd = pictureBlocks(1920, 1080), uhd = pictureBlocks(3840, 2160), dci = pictureBlocks(4096, 2160);
    assert(hd == 120u * 68u && uhd == 240u * 135u && dci == 256u * 135u);
    for (const uint64_t k4 : {uhd, dci}) {
        assert(deviceRoom(0, 0, k4) == DeviceRoom::Enough);
        assert(deviceRoom(1, k4, k4) == DeviceRoom::Enough);
        assert(deviceRoom(2, 2 * k4, k4) == DeviceRoom::Tight);
        assert(deviceRoom(3, 3 * k4, k4) == DeviceRoom::None);
    }
    // Four 1080p videos at once: nobody has to go. The 8 places of IrisMedia.cpp less one for an encoder are the end.
    for (unsigned others = 0; others <= 4; ++others) assert(deviceRoom(others, others * hd, hd) == DeviceRoom::Enough);
    assert(deviceRoom(5, 5 * hd, hd) == DeviceRoom::Tight);
    assert(deviceRoom(6, 6 * hd, hd) == DeviceRoom::Tight);
    assert(deviceRoom(7, 7 * hd, hd) == DeviceRoom::None);
    // Never stricter than counting alone (two others: tight, three: none), whatever the sizes.
    const uint64_t sizes[] = {25, hd, uhd, pictureBlocks(3840, 2400), dci, pictureBlocks(4096, 2304), pictureBlocks(5120, 2880),
                              pictureBlocks(7680, 4320)};
    for (const uint64_t other : sizes)
        for (const uint64_t own : sizes)
            for (unsigned others = 0; others <= 3; ++others)
                assert(deviceRoom(others, others * other, own) <= (others >= 3 ? DeviceRoom::None : others >= 2 ? DeviceRoom::Tight
                                                                                                                : DeviceRoom::Enough));
    // Whatever stays open fits the device.
    for (const uint64_t size : {uint64_t(25), hd, uhd, dci}) {
        unsigned others = 0;
        while (deviceRoom(others, others * size, size) != DeviceRoom::None) ++others;
        assert(others >= 1 && others < 8 && others * size <= 139264u);
    }
    // One session alone always starts, whatever its size.
    assert(deviceRoom(0, 0, pictureBlocks(7680, 4320)) == DeviceRoom::Enough);
}

// makeRoom's loop: the sessions that go, in turn, until none is asked to.
static std::vector<unsigned> sessionsLetGo(std::vector<vtwire::RoomSession> sessions, uint64_t ownBlocks, vtwire::Refusal refusal) {
    std::vector<unsigned> gone;
    std::vector<bool> open(sessions.size(), true);
    for (;;) {
        vtwire::RoomSurvey<const vtwire::RoomSession> others;
        for (size_t i = 0; i < sessions.size(); ++i) if (open[i]) others.add(&sessions[i], sessions[i]);
        const vtwire::RoomSession *victim = others.victim(ownBlocks, refusal, !gone.empty());
        if (!victim) return gone;
        const unsigned index = unsigned(victim - sessions.data());
        assert(open[index]);
        open[index] = false;
        gone.push_back(index);
    }
}

static void testRoomVictims() {
    using namespace vtwire;
    using Gone = std::vector<unsigned>;
    const uint64_t hd = pictureBlocks(1920, 1080), uhd = pictureBlocks(3840, 2160);
    // All 8 places taken by an encoder (never fed, so the oldest by its time) and 7 decoders that could go, three of them idle.
    std::vector<RoomSession> full = {{hd, 0, true, true, true, false}};
    for (unsigned i = 1; i < 8; ++i) full.push_back({hd, 100u + i, false, i <= 3, true, false});
    // A second encoder needs one place: one decoder goes, whatever the counts say of the seven left.
    assert((sessionsLetGo(full, hd, Refusal::Place) == Gone{1}));
    // Also when it still has frames to hand over.
    full[1].drainable = false;
    assert((sessionsLetGo(full, hd, Refusal::Place) == Gone{1}));
    full[1].drainable = true;
    // A stream the device would not start: the counts go on after the first.
    assert((sessionsLetGo(full, hd, Refusal::Start) == Gone{1, 2, 3}));
    // By the counts alone: one to get below the most, then the idle ones down to where it is not tight any more.
    assert((sessionsLetGo(full, hd, Refusal::None) == Gone{1, 2, 3}));
    // Eight encoders: none can go.
    for (RoomSession &s : full) s.encoder = true;
    for (const Refusal refusal : {Refusal::None, Refusal::Place, Refusal::Start}) assert(sessionsLetGo(full, hd, refusal).empty());

    // Tight: of the idle ones a finished one first, then the least recently fed; none when none is idle.
    std::vector<RoomSession> two = {{uhd, 5, false, true, true, false}, {uhd, 9, false, true, true, true}};
    assert((sessionsLetGo(two, uhd, Refusal::None) == Gone{1}));
    two[1].finished = false;
    assert((sessionsLetGo(two, uhd, Refusal::None) == Gone{0}));
    two[0].drainable = false;
    assert((sessionsLetGo(two, uhd, Refusal::None) == Gone{1}));
    two[1].idle = false;
    assert(sessionsLetGo(two, uhd, Refusal::None).empty());
    // No room: idle or not, but not one with frames to hand over.
    std::vector<RoomSession> three = {{uhd, 1, false, true, false, false}, {uhd, 7, false, false, true, false}, {uhd, 6, false, false, true, false}};
    assert((sessionsLetGo(three, uhd, Refusal::None) == Gone{2}));
}

static void testUcRegionAndQueueWrap() {
    std::vector<uint8_t> uc(kHfiUcRegionBytes, 0x5au);
    initUcRegion(uc.data(), kVpuIovaBase);

    auto *qt = reinterpret_cast<HfiQueueTable *>(uc.data());
    assert(qt->tbl.size == 456u);
    assert(qt->tbl.qhdr0_offset == 0x120u);
    assert(qt->tbl.qhdr_size == 56u);
    assert(qt->tbl.num_q == 3u && qt->tbl.num_active_q == 3u);
    assert(qt->q[0].start_addr == kVpuIovaBase + kHfiQ0Offset);
    assert(qt->q[1].start_addr == kVpuIovaBase + kHfiQ1Offset);
    assert(qt->q[2].start_addr == kVpuIovaBase + kHfiQ2Offset);
    assert(qt->q[0].q_size == kHfiQueueDwords);
    assert(qt->q[0].rx_req == 1u && qt->q[1].rx_req == 1u && qt->q[2].rx_req == 0u);

    uint32_t sfr0 = 0, mmap0 = 0;
    memcpy(&sfr0, uc.data() + kHfiSfrOffset, 4);
    memcpy(&mmap0, uc.data() + kHfiMmapOffset, 4);
    assert(sfr0 == 4096u);
    assert(mmap0 == 1u);

    // Build SYS_INIT & IMAGE_VERSION and verify round-trip through ring including wrap-around
    uint8_t pkt[512];
    uint32_t initLen = buildSysInitPacket(pkt, sizeof(pkt), 1u, 10u);
    assert(initLen == 32u + 8u * 36u);
    assert(hfiQueueWrite(&qt->q[0], uc.data() + kHfiQ0Offset, pkt, initLen));
    assert(qt->q[0].write_idx == initLen / 4u);

    uint8_t rx[512];
    int got = hfiQueueRead(&qt->q[0], uc.data() + kHfiQ0Offset, rx, sizeof(rx));
    assert(got == static_cast<int>(initLen));
    assert(memcmp(pkt, rx, initLen) == 0);
    assert(qt->q[0].read_idx == qt->q[0].write_idx);
    assert(hfiQueueRead(&qt->q[0], uc.data() + kHfiQ0Offset, rx, sizeof(rx)) == 0);

    // Force wrap-around near end of queue
    qt->q[1].read_idx = kHfiQueueDwords - 10u;
    qt->q[1].write_idx = kHfiQueueDwords - 10u;
    uint32_t verLen = buildImageVersionPacket(pkt, sizeof(pkt), 2u, 20u);
    assert(verLen == 64u);
    assert(hfiQueueWrite(&qt->q[1], uc.data() + kHfiQ1Offset, pkt, verLen));
    assert(qt->q[1].write_idx == 6u); // wrapped: (N-10 + 16) % N = 6
    int gotWrap = hfiQueueRead(&qt->q[1], uc.data() + kHfiQ1Offset, rx, sizeof(rx));
    assert(gotWrap == static_cast<int>(verLen));
    assert(memcmp(pkt, rx, verLen) == 0);
    assert(qt->q[1].read_idx == 6u);
}

// --- Surfaces kept ready (VtKeep.h) ---
// The guest here has memory at addresses, which it can change; what was made ready is wired until it is released, once. The device
// writes into what a slot holds: that must be the memory the address leads to, and still wired.
struct GuestMemory {
    static constexpr unsigned Places = 64;
    unsigned at[Places];       // the memory at each address
    int wired[4096];           // how often each memory is
    unsigned releases;
};
static GuestMemory gGuest;
struct ReadyMemory {
    unsigned place, memory;
    vtwire::KeepDiffers differs() const {
        return gGuest.at[place] == memory ? vtwire::KeepDiffers::None : vtwire::KeepDiffers::Object;
    }
    void release() { assert(gGuest.wired[memory] > 0); --gGuest.wired[memory]; ++gGuest.releases; }
};
using Keeper = vtwire::SurfaceKeeper<ReadyMemory>;
struct KeepSession {
    Keeper kept;
    vtwire::KeepCounts counts = {};
    static uint64_t address(unsigned place) { return 0x100000000ull + uint64_t(place) * 0x2000000; }
    static ReadyMemory ready(unsigned place) { ++gGuest.wired[gGuest.at[place]]; return {place, gGuest.at[place]}; }
    // A slot takes the surface (its ID is its address's number here): the table's place, or below 0 when it does without.
    int slot(unsigned place, uint64_t length) {
        int at = kept.take(counts, place + 1, address(place), length);
        if (at == Keeper::Absent) {
            ReadyMemory m = ready(place);
            at = kept.put(counts, place + 1, address(place), length, m);
            if (at < 0) m.release();
        }
        if (at >= 0) assert(kept.at(at).memory == gGuest.at[place] && gGuest.wired[gGuest.at[place]] > 0);
        return at;
    }
};
static void newGuest() {
    gGuest = {};
    for (unsigned i = 0; i < GuestMemory::Places; ++i) gGuest.at[i] = i + 1;
}
static int wiredNow() {
    int n = 0;
    for (const int w : gGuest.wired) { assert(w >= 0 && w <= 1); n += w; }
    return n;
}

static void testKeptSurfaces() {
    constexpr uint64_t MB = 1 << 20, small = 3 * MB;
    // Six slots and a pool of ten surfaces going round: made ready once each, 1000 pictures.
    {
        newGuest();
        KeepSession s;
        int slots[6];
        unsigned next = 0;
        for (int &slot : slots) slot = s.slot(next++ % 10, small);
        for (unsigned picture = 0; picture < 1000; ++picture) {
            s.kept.idle(s.counts, slots[picture % 6]);
            slots[picture % 6] = s.slot(next++ % 10, small);
            assert(slots[picture % 6] >= 0);
        }
        assert(s.counts.misses == 10 && s.counts.hits == 996 && !gGuest.releases && wiredNow() == 10);
        assert(!s.counts.changed && !s.counts.evicted && !s.counts.expired);
        assert(s.kept.idleBytes() == 4 * small && s.counts.idleBytes == 4 * small);
        // The end of the session: every one let go, the slots' too, each once.
        s.kept.releaseAll(s.counts);
        assert(gGuest.releases == 10 && !wiredNow() && !s.kept.idleBytes() && !s.counts.idleBytes);
        s.kept.releaseAll(s.counts);
        assert(gGuest.releases == 10);
    }
    // Other memory at the same address under the same ID; another address or length under the same ID.
    {
        newGuest();
        KeepSession s;
        s.kept.idle(s.counts, s.slot(5, small));
        gGuest.at[5] = 1000;
        int at = s.slot(5, small);
        assert(at >= 0 && s.kept.at(at).memory == 1000 && s.counts.changed == 1 && !s.counts.hits && s.counts.misses == 2);
        assert(!gGuest.wired[6] && gGuest.wired[1000] == 1);
        s.kept.idle(s.counts, at);
        assert(s.slot(5, 2 * small) >= 0 && s.counts.changed == 2 && gGuest.releases == 2);
        s.kept.idle(s.counts, s.slot(7, small));
        assert(s.kept.take(s.counts, 8, KeepSession::address(9), small) == Keeper::Absent && s.counts.changed == 3 && !gGuest.wired[8]);
        assert(!s.counts.hits);
        assert(s.counts.differs[unsigned(vtwire::KeepDiffers::Object)] == 1 && s.counts.differs[unsigned(vtwire::KeepDiffers::Address)] == 2);
        s.kept.releaseAll(s.counts);
        assert(!wiredNow());
    }
    // One a slot holds: not a second time, whatever the guest says, and never let go.
    {
        newGuest();
        KeepSession s;
        const int held = s.slot(3, small);
        assert(s.slot(3, small) == Keeper::InUse && s.kept.put(s.counts, 4, 0, small, {3, 4}) == Keeper::Absent);
        gGuest.at[3] = 1001;
        assert(s.slot(3, small) == Keeper::InUse && !gGuest.releases && gGuest.wired[4] == 1 && s.kept.at(held).memory == 4);
        s.kept.releaseIdle(s.counts);
        assert(!gGuest.releases);
        s.kept.idle(s.counts, held);
        assert(s.slot(3, small) >= 0 && gGuest.releases == 1 && s.counts.changed == 1);   // and then the change shows
        // Every place a slot's: there is none for another, and none is taken from a slot.
        for (unsigned i = 10; i < 10 + vtwire::KeptSurfaces - 1; ++i) assert(s.slot(i, small) >= 0);
        const unsigned released = gGuest.releases;
        assert(s.slot(40, small) == Keeper::Absent && gGuest.releases == released + 1 && !gGuest.wired[41]);   // the one offered
        assert(wiredNow() == int(vtwire::KeptSurfaces) && !s.counts.evicted);
        s.kept.releaseAll(s.counts);
        assert(!wiredNow());
    }
    // The table full of idle ones: the one longest away goes for a new one.
    {
        newGuest();
        KeepSession s;
        for (unsigned i = 0; i < vtwire::KeptSurfaces; ++i) s.kept.idle(s.counts, s.slot(i, small));
        s.kept.idle(s.counts, s.slot(0, small));   // place 1 is the oldest now
        s.kept.idle(s.counts, s.slot(50, small));
        assert(s.counts.evicted == 1 && gGuest.wired[1] == 1 && !gGuest.wired[2] && gGuest.wired[3] == 1 && gGuest.wired[51] == 1);
        s.kept.releaseAll(s.counts);
    }
    // The bytes: idle 8K pictures in 10 bits (99532800 bytes), four at most; what the slots hold does not count.
    {
        newGuest();
        KeepSession s;
        constexpr uint64_t large = 7680ull * 2 * 4320 * 3 / 2;   // P010: two bytes a sample, half as many of colour again
        assert(large == 99532800 && 4 * large <= 384 * MB && 5 * large > 384 * MB);
        int slots[10];
        for (unsigned i = 0; i < 10; ++i) assert((slots[i] = s.slot(i, large)) >= 0);
        for (unsigned i = 0; i < 10; ++i) {
            s.kept.idle(s.counts, slots[i]);
            assert(s.kept.idleBytes() <= 384 * MB && wiredNow() == int(i < 4 ? 10 : 13 - i));
        }
        for (unsigned i = 0; i < 10; ++i) assert(gGuest.wired[i + 1] == (i >= 6));
        // Another session's count towards the 512 MiB of all: with 200 MiB idle elsewhere three of these are too many.
        s.counts.idleBytes = s.counts.idleBytes + 200 * MB;
        s.kept.idle(s.counts, s.slot(9, large));
        assert(wiredNow() == 3 && s.kept.idleBytes() == 3 * large);
        assert(s.counts.idleBytes == 3 * large + 200 * MB);
        s.kept.releaseAll(s.counts);
        assert(s.counts.idleBytes == 200 * MB);
    }
    // A queue taken down: parked, nothing let go while the device may still write, however much it is.
    {
        newGuest();
        KeepSession s;
        int slots[8];
        for (unsigned i = 0; i < 8; ++i) slots[i] = s.slot(i, 100 * MB);
        for (const int slot : slots) s.kept.park(s.counts, slot);
        assert(!gGuest.releases && s.kept.idleBytes() == 800 * MB);
        s.kept.park(s.counts, slots[0]);   // twice is once
        s.kept.park(s.counts, -1);
        assert(s.kept.idleBytes() == 800 * MB);
        s.kept.releaseIdle(s.counts);
        assert(gGuest.releases == 8 && !wiredNow() && !s.counts.idleBytes);
    }
    // One the pool gives no more is let go after a while; the ones that go round stay.
    {
        newGuest();
        KeepSession s;
        s.kept.idle(s.counts, s.slot(20, small));
        for (unsigned i = 0; i < 200; ++i) s.kept.idle(s.counts, s.slot(i % 12, small));
        assert(s.counts.expired == 1 && gGuest.releases == 1 && !gGuest.wired[21] && wiredNow() == 12 && s.counts.misses == 13);
        s.kept.releaseAll(s.counts);
    }
}

// A guest's map and the pages behind it, as XNU has them: entries showing a part of a VM object each; an object's pages, each at a
// physical address of its own. A write through an entry still copy-on-write gives the entry a new object, with a copy.
struct MapModel {
    static constexpr uint64_t PageBytes = 16384;
    struct Entry { uint64_t start, end, offset; unsigned object; bool copyOnWrite; };
    std::vector<Entry> entries;
    unsigned objects = 100;
    bool unwirable = false;
    static uint32_t hash(unsigned object) { return object % 1000; }   // two objects can have the same
    static uint64_t page(unsigned object, uint64_t offset) { return (uint64_t(object) << 32 | (offset & ~(PageBytes - 1))) + (offset & (PageBytes - 1)); }
    Entry *find(uint64_t at) {
        for (Entry &e : entries) if (at >= e.start && at < e.end) return &e;
        return nullptr;
    }
    // vm_map_region_recurse_64: the entry there, else the next.
    bool region(uint64_t at, vtwire::MapRegion &r) const {
        for (const Entry &e : entries) if (at < e.end) { r = {e.start, e.end, e.offset, hash(e.object)}; return true; }
        return false;
    }
    uint64_t write(uint64_t at) {
        Entry *e = find(at);
        if (!e || unwirable) return 0;
        if (e->copyOnWrite) { e->object = objects++; e->copyOnWrite = false; }
        return page(e->object, e->offset + (at - e->start));
    }
};
struct ModelSurface {
    MapModel *guest;
    uint64_t address, length;
    vtwire::MapRegion was;
    std::vector<uint64_t> pages;   // the wired ones, by 4096 bytes
    unsigned object;
    static ModelSurface wire(MapModel &guest, uint64_t address, uint64_t length) {
        ModelSurface s = {&guest, address, length, {}, {}, 0};
        for (uint64_t at = 0; at < length; at += 4096) s.pages.push_back(guest.write(address + at));
        assert(guest.region(address, s.was));
        s.object = guest.find(address)->object;
        return s;
    }
    vtwire::KeepDiffers differs() const {
        return vtwire::compareMemory(address, length, was, [this](uint64_t at, vtwire::MapRegion &r) { return guest->region(at, r); },
                                     [this](uint64_t at) { return guest->write(at); }, [this](uint64_t offset) { return pages[offset / 4096]; });
    }
    // What the device writes to is what the guest reads there.
    bool visible() const {
        for (uint64_t at = 0; at < length; at += 4096) {
            const MapModel::Entry *e = guest->find(address + at);
            if (!e || MapModel::page(e->object, e->offset + (address + at - e->start)) != pages[at / 4096]) return false;
        }
        return true;
    }
    // XNU's own rule for the same memory entry (osfmk/vm/vm_memory_entry.c, mach_make_memory_entry_share, MAP_MEM_NAMED_REUSE):
    // the object, the offset and the size equal, and the first entry's offset 0.
    bool xnuReuses() const {
        const MapModel::Entry *e = guest->find(address);
        return e && e->object == object && e->offset + (address - e->start) == was.offsetAt(address) && was.offsetAt(address) == 0 &&
               e->end - address >= length;
    }
    void release() {}
};

static void testKeptIdentity() {
    using Differs = vtwire::KeepDiffers;
    constexpr uint64_t base = 0x120000000ull, length = 3112960 /* 190 pages of 16384 */, half = 95 * MapModel::PageBytes;
    // A surface whose picture begins behind the object's start, nothing changed. By XNU's rule another one each time (the tablet, 6600
    // of 6600), and it is the same; at offset 0 the two agree.
    for (const uint64_t lead : {uint64_t(0), uint64_t(4096), uint64_t(16384), uint64_t(0x210000)}) {
        MapModel guest;
        guest.entries = {{base, base + 0x800000, 0, 1, false}};
        const ModelSurface s = ModelSurface::wire(guest, base + lead, length);
        assert(s.was.holds(base + lead, length) && s.differs() == Differs::None && s.visible());
        assert(s.xnuReuses() == !lead);
    }
    // The same through the table: a pool of ten in one object going round six slots.
    {
        MapModel guest;
        guest.entries = {{base, base + 10 * 0x400000, 0, 1, false}};
        vtwire::SurfaceKeeper<ModelSurface> kept;
        vtwire::KeepCounts counts = {};
        int slots[6] = {-1, -1, -1, -1, -1, -1};
        for (unsigned n = 0; n < 600; ++n) {
            const uint64_t address = base + (n % 10) * 0x400000 + 4096;
            int &slot = slots[n % 6];
            kept.idle(counts, slot);
            slot = kept.take(counts, n % 10 + 1, address, length);
            if (slot < 0) slot = kept.put(counts, n % 10 + 1, address, length, ModelSurface::wire(guest, address, length));
            assert(slot >= 0 && kept.at(slot).visible());
        }
        assert(counts.misses == 10 && counts.hits == 590 && !counts.changed);
    }
    // What the guest can have done meanwhile, and the reason given; never None unless every wired page still is what it sees.
    const MapModel::Entry whole = {base, base + 0x400000, 0x8000, 1, false};
    struct { std::vector<MapModel::Entry> now; Differs why; } const cases[] = {
        {{whole}, Differs::None},
        {{{base, base + 0x400000, 0x8000, 2, false}}, Differs::Object},
        {{{base, base + 0x400000, 0xc000, 1, false}}, Differs::Offset},
        {{{base, base + 0x400000, 0x8000, 1001, false}}, Differs::Page},   // another object with the same hash
        {{{base, base + 0x400000, 0x8000, 1, true}}, Differs::Object},     // shared copy-on-write since: the guest's is the copy
        {{}, Differs::Gone},
        {{{base + 0x400000, base + 0x800000, 0x8000, 1, false}}, Differs::Gone},   // only one behind it
        {{{base, base + half, 0x8000, 1, false}}, Differs::Gone},                  // its end unmapped
        {{{base, base + half, 0x8000, 1, false}, {base + half + 16384, base + 0x400000, 0x8000 + half + 16384, 1, false}}, Differs::Gone},
        // Split, the same memory; and with another object's in the second part, or the middle.
        {{{base, base + half, 0x8000, 1, false}, {base + half, base + 0x400000, 0x8000 + half, 1, false}}, Differs::None},
        {{{base, base + half, 0x8000, 1, false}, {base + half, base + 0x400000, 0x8000 + half, 2, false}}, Differs::Page},
        {{{base, base + half, 0x8000, 1, false}, {base + half, base + half + 16384, 0, 3, false},
          {base + half + 16384, base + 0x400000, 0x8000 + half + 16384, 1, false}}, Differs::Page},
        {{{base, base + 16384, 0x8000, 1, false}, {base + 16384, base + 32768, 0xc000, 1, false}, {base + 32768, base + 49152, 0x10000, 1, false},
          {base + 49152, base + 65536, 0x14000, 1, false}, {base + 65536, base + 0x400000, 0x18000, 1, false}}, Differs::Split},
    };
    for (const auto &c : cases) {
        MapModel guest;
        guest.entries = {whole};
        const ModelSurface s = ModelSurface::wire(guest, base, length);
        guest.entries = c.now;
        assert(s.differs() == c.why);
        if (c.why == Differs::None) assert(s.visible());
    }
    {
        MapModel guest;
        guest.entries = {whole};
        const ModelSurface s = ModelSurface::wire(guest, base, length);
        guest.unwirable = true;
        assert(s.differs() == Differs::Unwired);
    }
    // Wired from two objects, and all of the first one's later: one page of the entry would prove the wrong thing. Not kept, then.
    {
        MapModel guest;
        guest.entries = {{base, base + half, 0, 1, false}, {base + half, base + 0x400000, 0, 2, false}};
        const ModelSurface s = ModelSurface::wire(guest, base, length);
        assert(!s.was.holds(base, length));
        guest.entries = {{base, base + 0x400000, 0, 1, false}};
        assert(s.differs() == Differs::None && !s.visible());
    }
    const vtwire::MapRegion r = {0x10000, 0x20000, 0, 1};
    assert(r.holds(0x10000, 0x10000) && r.holds(0x1c000, 0x4000) && !r.holds(0x1c000, 0x4001) && !r.holds(0xc000, 0x4000) && !r.holds(0x20000, 0));
}

static void testParseSysResponse() {
    // Construct a mock firmware response with HFI_CMD_INIT + HFI_PROP_IMAGE_VERSION string
    uint8_t resp[256] = {};
    auto *hdr = reinterpret_cast<HfiHeader *>(resp);
    hdr->size = sizeof(HfiHeader);
    hdr->num_packets = 0;

    appendHfiPktU32(resp, sizeof(resp), kHfiCmdInit, kHfiFlagIsResponse, kHfiPayloadU32, 1u, 0u, true);

    const char *verStr = "vfw-4.0:rel0050-PROD_IRIS4_1P";
    const uint32_t slen = static_cast<uint32_t>(strlen(verStr) + 1u);
    const uint32_t aligned = (slen + 3u) & ~3u;
    HfiPacket vp = {};
    vp.size = static_cast<uint32_t>(sizeof(HfiPacket)) + aligned;
    vp.type = kHfiPropImageVersion;
    vp.flags = kHfiFlagIsResponse;
    vp.payload_info = kHfiPayloadString;
    memcpy(resp + hdr->size, &vp, sizeof(vp));
    memcpy(resp + hdr->size + sizeof(vp), verStr, slen);
    hdr->size += vp.size;
    hdr->num_packets += 1u;

    SysRespSummary sum = {};
    parseSysResponse(resp, hdr->size, sum);
    assert(sum.gotInitResp);
    assert(sum.gotImgVer);
    assert(sum.sysErrType == 0u);
    assert(sum.totalPackets == 2u);
    assert(strstr(sum.imgVersion, "vfw-4.0:rel0050-PROD_IRIS4_1P") != nullptr);
}

static void testVtWireBplistAndEncoderProps() {
    using namespace vtwire;
    // Independent authoritative Apple bplist00 vectors (NSPropertyListBinaryFormat_v1_0 / plistlib.FMT_BINARY).
    static const uint8_t kBpBitrate8M[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0x12, 0x00, 0x7a, 0x12, 0x00, 0x08, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0d
    };
    static const uint8_t kBpFps2997[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0x23, 0x40, 0x3d, 0xf8, 0x51, 0xeb, 0x85, 0x1e,
        0xb8, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x11
    };
    static const uint8_t kBpDataRateLimits[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xa2, 0x01, 0x02, 0x12, 0x00, 0x13, 0x12, 0xd0,
        0x23, 0x3f, 0xf0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x0b, 0x10, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x19
    };
    static const uint8_t kBpDataRateHalfSec[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xa2, 0x01, 0x02, 0x12, 0x00, 0x07, 0xa1, 0x20,
        0x23, 0x3f, 0xe0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x0b, 0x10, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x19
    };
    static const uint8_t kBpEmulDict[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd6, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x5f, 0x10, 0x14, 0x41, 0x6c, 0x6c, 0x6f, 0x77, 0x46, 0x72, 0x61,
        0x6d, 0x65, 0x52, 0x65, 0x6f, 0x72, 0x64, 0x65, 0x72, 0x69, 0x6e, 0x67, 0x5e, 0x41, 0x76, 0x65,
        0x72, 0x61, 0x67, 0x65, 0x42, 0x69, 0x74, 0x52, 0x61, 0x74, 0x65, 0x5f, 0x10, 0x11, 0x45, 0x78,
        0x70, 0x65, 0x63, 0x74, 0x65, 0x64, 0x46, 0x72, 0x61, 0x6d, 0x65, 0x52, 0x61, 0x74, 0x65, 0x5f,
        0x10, 0x13, 0x4d, 0x61, 0x78, 0x4b, 0x65, 0x79, 0x46, 0x72, 0x61, 0x6d, 0x65, 0x49, 0x6e, 0x74,
        0x65, 0x72, 0x76, 0x61, 0x6c, 0x5f, 0x10, 0x1b, 0x4d, 0x61, 0x78, 0x4b, 0x65, 0x79, 0x46, 0x72,
        0x61, 0x6d, 0x65, 0x49, 0x6e, 0x74, 0x65, 0x72, 0x76, 0x61, 0x6c, 0x44, 0x75, 0x72, 0x61, 0x74,
        0x69, 0x6f, 0x6e, 0x58, 0x52, 0x65, 0x61, 0x6c, 0x54, 0x69, 0x6d, 0x65, 0x08, 0x12, 0x00, 0x5b,
        0x8d, 0x80, 0x23, 0x40, 0x4e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x78, 0x23, 0x40, 0x04,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x08, 0x15, 0x2c, 0x3b, 0x4f, 0x65, 0x83, 0x8c, 0x8d,
        0x92, 0x9b, 0x9d, 0xa6, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0xa7
    };
    static const uint8_t kBpForceKeyFrameDict[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x5f, 0x10, 0x14, 0x45, 0x6e,
        0x63, 0x6f, 0x64, 0x65, 0x72, 0x46, 0x6f, 0x72, 0x63, 0x65, 0x4b, 0x65, 0x79, 0x66, 0x72, 0x61,
        0x6d, 0x65, 0x09, 0x08, 0x0b, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x23
    };
    static const uint8_t kBpForceKeyFrameFalse[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x5f, 0x10, 0x14, 0x45, 0x6e,
        0x63, 0x6f, 0x64, 0x65, 0x72, 0x46, 0x6f, 0x72, 0x63, 0x65, 0x4b, 0x65, 0x79, 0x66, 0x72, 0x61,
        0x6d, 0x65, 0x08, 0x08, 0x0b, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x23
    };

    // 1. Integer & IEEE-754 float64/float32 decoding without FP instructions
    {
        BplistView bp;
        assert(bp.init(kBpBitrate8M, sizeof(kBpBitrate8M)));
        int64_t v = 0;
        assert(bp.readInt64(bp.top, v) && v == 8000000);
    }
    {
        BplistView bp;
        assert(bp.init(kBpFps2997, sizeof(kBpFps2997)));
        int64_t v = 0, ms = 0;
        assert(bp.readInt64(bp.top, v) && v == 30);
        assert(bp.readScaledNumber(bp.top, 1000, ms) && ms == 29970);
    }
    {
        // IEEE-754 float32 1.5f (0x3fc00000) and NaN/Inf rejection
        int64_t ms = 0;
        assert(BplistView::ieee32ToScaledInt(0x3fc00000u, 1000, ms) && ms == 1500);
        assert(!BplistView::ieee32ToScaledInt(0x7fc00000u, 1000, ms));
        assert(!BplistView::ieee32ToScaledInt(0x7f800000u, 1000, ms));
        assert(!BplistView::ieee64ToScaledInt(0x7ff8000000000000ull, 1, ms));
        assert(!BplistView::ieee64ToScaledInt(0x7ff0000000000000ull, 1, ms));
        assert(BplistView::ieee64ToScaledInt(0x0000000000000000ull, 1000, ms) && ms == 0);
    }

    // 2. DataRateLimits [bytes, seconds] -> bits/s
    {
        BplistView bp;
        assert(bp.init(kBpDataRateLimits, sizeof(kBpDataRateLimits)));
        int64_t bytes = 0, ms = 0;
        assert(bp.readRateLimitPair(bp.top, bytes, ms) && bytes == 1250000 && ms == 1000);
        assert((bytes * 8000) / ms == 10000000);
    }
    {
        BplistView bp;
        assert(bp.init(kBpDataRateHalfSec, sizeof(kBpDataRateHalfSec)));
        int64_t bytes = 0, ms = 0;
        assert(bp.readRateLimitPair(bp.top, bytes, ms) && bytes == 500000 && ms == 500);
        assert((bytes * 8000) / ms == 8000000);
    }

    // 3. emul dictionary (VTSessionSetProperties)
    {
        BplistView bp;
        assert(bp.init(kBpEmulDict, sizeof(kBpEmulDict)));
        int matched = 0;
        assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
            if (!strcmp(k, "AverageBitRate")) { int64_t v = 0; assert(bp.readInt64(vi, v) && v == 6000000); matched++; }
            else if (!strcmp(k, "ExpectedFrameRate")) { int64_t v = 0; assert(bp.readInt64(vi, v) && v == 60); matched++; }
            else if (!strcmp(k, "MaxKeyFrameInterval")) { int64_t v = 0; assert(bp.readInt64(vi, v) && v == 120); matched++; }
            else if (!strcmp(k, "MaxKeyFrameIntervalDuration")) { int64_t v = 0; assert(bp.readScaledNumber(vi, 1000, v) && v == 2500); matched++; }
            else if (!strcmp(k, "AllowFrameReordering")) { bool b = true; assert(bp.readBool(vi, b) && !b); matched++; }
            else if (!strcmp(k, "RealTime")) { bool b = false; assert(bp.readBool(vi, b) && b); matched++; }
        }));
        assert(matched == 6);
    }

    // 4. efrm ,fpr EncoderForceKeyframe (true & false)
    {
        BplistView bp;
        assert(bp.init(kBpForceKeyFrameDict, sizeof(kBpForceKeyFrameDict)));
        bool forced = false;
        assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
            if (!strcmp(k, "EncoderForceKeyframe")) { bool b = false; if (bp.readBool(vi, b) && b) forced = true; }
        }));
        assert(forced);
    }
    {
        BplistView bp;
        assert(bp.init(kBpForceKeyFrameFalse, sizeof(kBpForceKeyFrameFalse)));
        bool forced = false;
        assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
            if (!strcmp(k, "EncoderForceKeyframe")) { bool b = false; if (bp.readBool(vi, b) && b) forced = true; }
        }));
        assert(!forced);
    }

    // 5. Boundary & malformed/0xFF corruption inputs must fail cleanly without OOB reads
    {
        BplistView bp;
        assert(!bp.init(nullptr, 0));
        assert(!bp.init(kBpBitrate8M, 39));
        uint8_t allFF[64];
        memset(allFF, 0xff, sizeof(allFF));
        assert(!bp.init(allFF, sizeof(allFF)));
        memcpy(allFF, "bplist00", 8);
        assert(!bp.init(allFF, sizeof(allFF)));
        // Truncate valid dict by 1 byte -> trailer offset table becomes invalid
        assert(!bp.init(kBpEmulDict, sizeof(kBpEmulDict) - 1));
    }

    // 6. ProfileLevel parser, AutoLevel calculation, and esup wire round-trip (avc1 & hvc1)
    {
        ProfileLevelSpec spec = {};
        assert(parseProfileLevel("H264_High_AutoLevel", false, spec) && spec.profile == 4 && spec.level == -1);
        assert(parseProfileLevel("H264_Main_AutoLevel", false, spec) && spec.profile == 2 && spec.level == -1);
        assert(parseProfileLevel("H264_Baseline_3_1", false, spec) && spec.profile == 0 && spec.level == 9);
        assert(parseProfileLevel("H264_ConstrainedBaseline_AutoLevel", false, spec) && spec.profile == 1 && spec.level == -1);
        assert(parseProfileLevel("H264_ConstrainedHigh_AutoLevel", false, spec) && spec.profile == 17 && spec.level == -1);
        assert(parseProfileLevel("H264_High_5_2", false, spec) && spec.profile == 4 && spec.level == 16);
        assert(parseProfileLevel("HEVC_Main_AutoLevel", true, spec) && spec.profile == 0 && spec.level == -1);
        assert(!parseProfileLevel("HEVC_Main_AutoLevel", false, spec));
        assert(!parseProfileLevel("H264_High_AutoLevel", true, spec));
        assert(!parseProfileLevel("", false, spec));
        assert(!parseProfileLevel(nullptr, false, spec));
        assert(!parseProfileLevel("H264_Bogus_9_9", false, spec));

        // AutoLevel sizing (including OPD2515 native 2520x1680 @ 60fps screen recording)
        assert(autoH264Level(1920, 1080, 30) == 14u);
        assert(autoH264Level(2520, 1680, 30) == 14u);
        assert(autoH264Level(2520, 1680, 60) == 16u);
        assert(autoH264Level(3840, 2160, 60) == 16u);
        assert(autoH264Level(7680, 4320, 60) == 17u);
        assert(autoHevcLevel(2520, 1680, 60) == 7u);
        assert(autoHevcLevel(3840, 2160, 60) == 8u);
        assert(autoHevcLevel(7680, 4320, 60) == 11u);

        auto verifyEsup = [](bool hevc) {
            Plist p;
            const int sup = buildEncoderSupportedProperties(p, hevc);
            assert(p.ok() && sup >= 0);
            uint8_t msg[4096] = {};
            uint8_t uuid[16] = {1, 2, 3, 4};
            Writer w(msg, sizeof(msg));
            w.header(cc("esup"), FlagReply, uuid, 42);
            w.s32(cc(",err"), 0);
            w.plist(cc(",sup"), p, sup);
            assert(w.ok() && w.size() > 64 && w.size() < sizeof(msg));

            Param supParam;
            assert(param(msg, w.size(), cc(",sup"), supParam) && supParam.type == cc("=pls"));
            BplistView bp;
            assert(bp.init(supParam.value, supParam.size));

            bool sawProfile = false, sawVbv = false, sawPrimaries = false, sawEntropy = false, sawHw = false;
            bool sawTemporal = false, sawMinQp = false, sawMaxQp = false, sawDpbReq = false;
            bool sawLowLatency = false, sawFieldCount = false, sawBitDepth = false, sawPriority = false;
            bool sawMaxPixRate = false, sawNumCores = false;
            bool sawTargetProfile = false;
            const char *wantProfile = hevc ? "HEVC_Main_AutoLevel" : "H264_High_AutoLevel";
            uint32_t entries = 0;
            assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
                ++entries;
                if (!strcmp(k, "UsingHardwareAcceleratedVideoEncoder")) sawHw = true;
                else if (!strcmp(k, "VBVMaxBitRate")) sawVbv = true;
                else if (!strcmp(k, "ColorPrimaries")) sawPrimaries = true;
                else if (!strcmp(k, "H264EntropyMode")) sawEntropy = true;
                else if (!strcmp(k, "AllowTemporalCompression")) sawTemporal = true;
                else if (!strcmp(k, "MinAllowedFrameQP")) sawMinQp = true;
                else if (!strcmp(k, "MaxAllowedFrameQP")) sawMaxQp = true;
                else if (!strcmp(k, "DPBRequirements")) sawDpbReq = true;
                else if (!strcmp(k, "EnableLowLatencyRateControl")) sawLowLatency = true;
                else if (!strcmp(k, "FieldCount")) sawFieldCount = true;
                else if (!strcmp(k, "OutputBitDepth")) sawBitDepth = true;
                else if (!strcmp(k, "Priority")) sawPriority = true;
                else if (!strcmp(k, "MaxEncoderPixelRate")) sawMaxPixRate = true;
                else if (!strcmp(k, "NumberOfCores")) sawNumCores = true;
                else if (!strcmp(k, "ProfileLevel")) {
                    sawProfile = true;
                    bool sawEnum = false, sawRw = false, sawList = false;
                    assert(bp.forEachDict(vi, [&](const char *pk, uint64_t pvi) {
                        char sval[64] = "";
                        if (!strcmp(pk, "PropertyType")) {
                            assert(bp.readString(pvi, sval, sizeof sval) && !strcmp(sval, "Enumeration"));
                            sawEnum = true;
                        } else if (!strcmp(pk, "ReadWriteStatus")) {
                            assert(bp.readString(pvi, sval, sizeof sval) && !strcmp(sval, "ReadWrite"));
                            sawRw = true;
                        } else if (!strcmp(pk, "SupportedValueList")) {
                            sawList = true;
                            uint64_t off = 0, cnt = 0, at = 0;
                            assert(bp.objectOffset(pvi, off) && (bp.p[off] & 0xf0u) == 0xa0u);
                            assert(bp.readCount(off, cnt, at));
                            assert(cnt == (hevc ? 1u : 33u));
                            for (uint64_t i = 0; i < cnt; ++i) {
                                uint64_t ref = 0;
                                assert(bp.readBe(at + i * bp.refSize, bp.refSize, ref));
                                char item[64] = "";
                                assert(bp.readString(ref, item, sizeof item));
                                if (!strcmp(item, wantProfile)) sawTargetProfile = true;
                            }
                        }
                    }));
                    assert(sawEnum && sawRw && sawList);
                }
            }));
            assert(sawHw && sawProfile && sawVbv && sawPrimaries && sawTargetProfile);
            assert(sawTemporal && sawMinQp && sawMaxQp && sawDpbReq);
            assert(sawLowLatency && sawFieldCount && sawBitDepth && sawPriority && sawMaxPixRate && sawNumCores);
            assert(sawEntropy == !hevc);
            assert(entries == (hevc ? 34u : 35u));   // every property listed, none cut by the builder's table
        };
        verifyEsup(false);
        verifyEsup(true);

        // 7. VideoProcessing LowLatencyRateControl & VCPRealtimeEncoder passthrough constants
        assert(!strcmp(kAvcEncoderId, "com.apple.videotoolbox.videoencoder.ave.avc"));
        assert(!strcmp(kHevcEncoderId, "com.apple.videotoolbox.videoencoder.ave.hevc"));
        static_assert(sizeof(kArmIoVmappleCompat) == 15, "exact 14-char arm-io,vmapple + NUL");
        assert(strlen(kArmIoVmappleCompat) == 14);
        assert(!strncmp(kArmIoVmappleCompat, "arm-io,vmapple", 14));
        assert(strcmp(kArmIoVmappleCompat, "arm-io,vmapple1") != 0);

        // 8. Standard 1024-byte Filler Data NAL (ITU-T H.264 NAL=12 / HEVC FD_NUT=38)
        {
            static_assert(kFillerNalPayloadBytes == 1024u && kFillerNalTotalBytes == 1028u, "filler size");
            std::vector<uint8_t> h264(16 + kFillerNalTotalBytes, 0xaa);
            // Empty input or insufficient capacity must leave size unchanged
            assert(appendFillerNal(h264.data(), 0, uint32_t(h264.size()), false) == 0);
            assert(appendFillerNal(h264.data(), 16, 16 + kFillerNalTotalBytes - 1, false) == 16);
            // H.264 Filler Data NAL (NAL=12, 0x0c, 1022x 0xff, 0x80)
            uint32_t outLen = appendFillerNal(h264.data(), 16, uint32_t(h264.size()), false);
            assert(outLen == 16u + kFillerNalTotalBytes);
            assert(be32(h264.data() + 16) == 1024u);
            assert(h264[20] == 0x0cu);
            for (uint32_t i = 21; i < 20 + 1023; ++i) assert(h264[i] == 0xffu);
            assert(h264[20 + 1023] == 0x80u);

            // HEVC Filler Data NAL (FD_NUT=38 -> 0x4c, 0x01, 1021x 0xff, 0x80)
            std::vector<uint8_t> hevc(12 + kFillerNalTotalBytes, 0x55);
            outLen = appendFillerNal(hevc.data(), 12, uint32_t(hevc.size()), true);
            assert(outLen == 12u + kFillerNalTotalBytes);
            assert(be32(hevc.data() + 12) == 1024u);
            assert(hevc[16] == 0x4cu && hevc[17] == 0x01u);
            for (uint32_t i = 18; i < 16 + 1023; ++i) assert(hevc[i] == 0xffu);
            assert(hevc[16 + 1023] == 0x80u);
        }

        // 9. Virtual AVE DPB state machine + wire atom serialization (DecodedPictureBuffer + SWRCMetaData 5 keys)
        {
            DpbState st = {};
            st.maxEntries = 3;

            // First IDR without SetDPB -> 1 entry, NumberOfReferenceFrames == 0, frameNumber == 1 (0 means no frame)
            advanceDpb(st, nullptr, true, false, 0, 30);
            assert(st.count == 1);
            assert(st.numberOfReferenceFrames() == 0);
            assert(st.frameNumberFromIdr == 0);
            assert(st.howManyShortTermFromIdr == 0);
            assert(st.entries[0].frameNumber == 1 && st.entries[0].referenceType == 0);

            // A zeroed state (startEncoder memsets it) numbers its first IDR 1 as well
            {
                DpbState zeroed;
                memset(&zeroed, 0, sizeof zeroed);
                zeroed.maxEntries = 3;
                advanceDpb(zeroed, nullptr, true, false, 0, 30);
                assert(zeroed.count == 1 && zeroed.entries[0].frameNumber == 1);
            }

            // Default P-frame without SetDPB -> matches macOS 27.3 VCPRealtimeEncoder single-entry schema
            advanceDpb(st, nullptr, false, false, 1, 30);
            assert(st.count == 1 && st.numberOfReferenceFrames() == 0);
            assert(st.frameNumberFromIdr == 1 && st.howManyShortTermFromIdr == 1);
            assert(st.entries[0].frameNumber == 2 && st.entries[0].frameNumberFromIdr == 1);
            assert(st.entries[0].referenceType == 0 && st.entries[0].ptsValue == 1 && st.entries[0].ptsTimescale == 30);

            // Serialize DecodedPictureBuffer into real FigAtom + single-object bplist00 and verify every key/value!
            std::vector<uint8_t> atomBuf(8192, 0);
            AtomOut ao(atomBuf.data(), uint32_t(atomBuf.size()));
            const uint32_t dictAt = ao.begin(cc("dict"));
            appendDpbAttachment(ao, st, 1280, 720);
            ao.end(dictAt);
            assert(ao.ok() && ao.size() > 512 && ao.size() < 4096);

            auto readStrAtom = [](const Atom &a, char *dst, uint32_t dstCap) -> bool {
                BplistView bp;
                return a.type == cc("strk") && bp.init(a.body, a.size) && bp.readString(bp.top, dst, dstCap);
            };
            auto readIntAtom = [](const Atom &a, int64_t &out) -> bool {
                BplistView bp;
                return a.type == cc("nmbv") && bp.init(a.body, a.size) && bp.readInt64(bp.top, out);
            };

            Atom rootDict;
            assert(find(atomBuf.data(), ao.size(), cc("dict"), rootDict));
            Atom topKv;
            assert(find(rootDict.body, rootDict.size, cc("keyv"), topKv));
            const uint8_t *p = topKv.body, *end = topKv.body + topKv.size;
            Atom kAtom, vAtom;
            assert(next(p, end, kAtom) && next(p, end, vAtom));
            char kName[64] = "";
            assert(readStrAtom(kAtom, kName, sizeof kName) && !strcmp(kName, "DecodedPictureBuffer"));
            assert(vAtom.type == cc("dict"));

            bool sawFnIdr = false, sawLtIdr = false, sawStIdr = false, sawNumRef = false, sawRefs = false;
            bool sawSwrcAck = false, sawSwrcRes = false, sawSwrcCadIdx = false, sawSwrcCadAnc = false, sawSwrcRefFn = false;
            bool sawOrigW = false, sawOrigH = false, sawOrigSid = false;
            bool sawRvraW = false, sawRvraH = false, sawRvraSid = false;
            const uint8_t *dp = vAtom.body, *dend = vAtom.body + vAtom.size;
            Atom kv;
            while (next(dp, dend, kv)) {
                assert(kv.type == cc("keyv"));
                const uint8_t *kp = kv.body, *kend = kv.body + kv.size;
                Atom ka, va;
                assert(next(kp, kend, ka) && next(kp, kend, va));
                assert(readStrAtom(ka, kName, sizeof kName));
                int64_t iv = -999;
                if (!strcmp(kName, "FrameNumberFromIDR")) { assert(readIntAtom(va, iv) && iv == 1); sawFnIdr = true; }
                else if (!strcmp(kName, "LongTermFrameNumberFromIDR")) { assert(readIntAtom(va, iv) && iv == 0); sawLtIdr = true; }
                else if (!strcmp(kName, "HowManyShortTermFromIDR")) { assert(readIntAtom(va, iv) && iv == 1); sawStIdr = true; }
                else if (!strcmp(kName, "NumberOfReferenceFrames")) { assert(readIntAtom(va, iv) && iv == 0); sawNumRef = true; }
                else if (!strcmp(kName, "DPBReferenceFrames")) {
                    assert(va.type == cc("aray"));
                    sawRefs = true;
                    const uint8_t *ap = va.body, *aend = va.body + va.size;
                    Atom item;
                    assert(next(ap, aend, item) && item.type == cc("dict"));
                    const uint8_t *ip = item.body, *iend = item.body + item.size;
                    Atom ikv;
                    while (next(ip, iend, ikv)) {
                        const uint8_t *ikp = ikv.body, *ikend = ikv.body + ikv.size;
                        Atom ika, iva;
                        assert(next(ikp, ikend, ika) && next(ikp, ikend, iva));
                        char ikName[64] = "";
                        assert(readStrAtom(ika, ikName, sizeof ikName));
                        if (!strcmp(ikName, "SWRCMetaData")) {
                            assert(iva.type == cc("dict"));
                            const uint8_t *sp = iva.body, *send = iva.body + iva.size;
                            Atom skv;
                            while (next(sp, send, skv)) {
                                const uint8_t *skp = skv.body, *skend = skv.body + skv.size;
                                Atom ska, sva;
                                assert(next(skp, skend, ska) && next(skp, skend, sva));
                                char skName[64] = "";
                                assert(readStrAtom(ska, skName, sizeof skName) && readIntAtom(sva, iv) && iv == 0);
                                if (!strcmp(skName, "Acknowledged")) sawSwrcAck = true;
                                else if (!strcmp(skName, "Reserved")) sawSwrcRes = true;
                                else if (!strcmp(skName, "CadenceIndex")) sawSwrcCadIdx = true;
                                else if (!strcmp(skName, "CadenceAnchor")) sawSwrcCadAnc = true;
                                else if (!strcmp(skName, "RefFrameNum")) sawSwrcRefFn = true;
                            }
                        } else if (!strcmp(ikName, "OriginalBuffer")) {
                            assert(iva.type == cc("dict"));
                            const uint8_t *op = iva.body, *oend = iva.body + iva.size;
                            Atom okv;
                            while (next(op, oend, okv)) {
                                const uint8_t *okp = okv.body, *okend = okv.body + okv.size;
                                Atom oka, ova;
                                assert(next(okp, okend, oka) && next(okp, okend, ova));
                                char okName[64] = "";
                                assert(readStrAtom(oka, okName, sizeof okName) && readIntAtom(ova, iv));
                                if (!strcmp(okName, "Width")) { assert(iv == 1280); sawOrigW = true; }
                                else if (!strcmp(okName, "Height")) { assert(iv == 720); sawOrigH = true; }
                                else if (!strcmp(okName, "IOSurfaceID")) { assert(iv == 0); sawOrigSid = true; }
                            }
                        } else if (!strcmp(ikName, "RVRABuffer")) {
                            assert(iva.type == cc("dict"));
                            const uint8_t *rp = iva.body, *rend = iva.body + iva.size;
                            Atom rkv;
                            while (next(rp, rend, rkv)) {
                                const uint8_t *rkp = rkv.body, *rkend = rkv.body + rkv.size;
                                Atom rka, rva;
                                assert(next(rkp, rkend, rka) && next(rkp, rkend, rva));
                                char rkName[64] = "";
                                assert(readStrAtom(rka, rkName, sizeof rkName) && readIntAtom(rva, iv) && iv == 0);
                                if (!strcmp(rkName, "Width")) sawRvraW = true;
                                else if (!strcmp(rkName, "Height")) sawRvraH = true;
                                else if (!strcmp(rkName, "IOSurfaceID")) sawRvraSid = true;
                            }
                        }
                    }
                }
            }
            assert(sawFnIdr && sawLtIdr && sawStIdr && sawNumRef && sawRefs);
            assert(sawSwrcAck && sawSwrcRes && sawSwrcCadIdx && sawSwrcCadAnc && sawSwrcRefFn);
            assert(sawOrigW && sawOrigH && sawOrigSid && sawRvraW && sawRvraH && sawRvraSid);

            // Explicit SetDPB roundtrip via real bplist00 + LTR preservation on eviction: the entry echoes the first IDR
            // (FrameNumber 1) as a short-term reference, and it survives both the parse and the advance
            Plist pl;
            int e0k[5] = {pl.string("FrameNumber"), pl.string("FrameNumberFromIDR"), pl.string("ReferenceType"),
                          pl.string("PresentationTimestamp"), pl.string("PTSTimescale")};
            int e0v[5] = {pl.integer(1), pl.integer(0), pl.integer(1), pl.integer(0), pl.integer(30)};
            int e0 = pl.dict(e0k, e0v, 5);
            int arr = pl.array(&e0, 1);
            int dk[5] = {pl.string("FrameNumberFromIDR"), pl.string("LongTermFrameNumberFromIDR"),
                         pl.string("HowManyShortTermFromIDR"), pl.string("NumberOfReferenceFrames"),
                         pl.string("DPBReferenceFrames")};
            int dv[5] = {pl.integer(0), pl.integer(0), pl.integer(1), pl.integer(0), arr};
            int top = pl.dict(dk, dv, 5);
            uint8_t buf[1024];
            uint32_t sz = pl.write(top, buf, sizeof buf);
            assert(sz > 40);
            BplistView bp;
            assert(bp.init(buf, sz));
            DpbState parsed = {};
            assert(parseDpbDict(bp, bp.top, parsed));
            assert(parsed.count == 1 && parsed.entries[0].frameNumber == 1 && parsed.entries[0].referenceType == 1);

            advanceDpb(st, &parsed, false, false, 2, 30);
            assert(st.count == 2 && st.numberOfReferenceFrames() == 1);
            assert(st.entries[0].frameNumber == 1 && st.entries[1].frameNumber == 3);

            // SetDPB promotes Frame 2 to LTR (type 2), eviction respects maxEntries=3 and keeps LTR
            DpbState ltrIn = {};
            ltrIn.frameNumberFromIdr = 1;
            ltrIn.longTermFromIdr = 1;
            ltrIn.howManyShortTermFromIdr = 1;
            ltrIn.count = 3;
            ltrIn.entries[0] = {2, 1, 2, 1, 30};
            ltrIn.entries[1] = {3, 2, 1, 2, 30};
            ltrIn.entries[2] = {4, 3, 1, 3, 30};
            advanceDpb(st, &ltrIn, false, false, 4, 30);
            assert(st.count == 3);
            assert(st.entries[0].frameNumber == 2 && st.entries[0].referenceType == 2);
            assert(st.entries[1].frameNumber == 4 && st.entries[2].frameNumber == 5);

            // Mid-stream IDR resets count to 1 while keeping strictly increasing frameNumber
            advanceDpb(st, nullptr, true, false, 5, 30);
            assert(st.count == 1 && st.numberOfReferenceFrames() == 0);
            assert(st.entries[0].frameNumber == 6 && st.entries[0].frameNumberFromIdr == 0);
        }
    }
}

static std::vector<uint8_t> hex(const char *h) {
    std::vector<uint8_t> out;
    for (; *h; h += 2) {
        unsigned v = 0;
        assert(std::sscanf(h, "%2x", &v) == 1);
        out.push_back(uint8_t(v));
    }
    return out;
}

// The hvcC made of an encoder's parameter sets, against the one ffmpeg 9.1 writes into an mp4 for the same stream of x265's: Main 10
// (HDR10, 1920x1080p60), Main, and Main 10 in the high tier with three temporal layers. ffmpeg leaves array_completeness 0, because
// x265 repeats the sets in the stream, and adds an array for the SEI: both apart from what is compared.
static void testHvcC() {
    using namespace vtwire;
    const struct { const char *record; uint8_t profile, depth, level; } cases[] = {
        {"0102200000009000000000007bf000fcfdfafa00000f04a00001001840010c01ffff02200000030090000003000003007b959809a10001002f"
         "42010102200000030090000003000003007ba003c08010e4d96566924caf016a12201208000003000800000301e040a2000100074401c172b46240"
         "27000200094e01900403e8019080001e4e01891833c286c41d4c0bb884d03e803d13404200989680000003000180", 2, 10, 123},
        {"0101600000009000000000007bf000fcfdf8f800000f03a00001001840010c01ffff01600000030090000003000003007b959809a10001002d"
         "42010101600000030090000003000003007ba003c08010e596566924caf016a020202080000003008000001e04a2000100074401c172b46240", 1, 8, 123},
        {"01222000000090000000000096f000fcfdfafa00001b03a00001001e40010c04ffff22200000030090000003000003009600009594aca5650240"
         "a1000100314201042220000003009000000300000300960000a00280802d13659594aca565924caf016808000003000800000300f040"
         "a2000100074401c172b46240", 0x22, 10, 150},
    };
    for (const auto &c : cases) {
        const std::vector<uint8_t> want = hex(c.record);
        std::vector<uint8_t> nal[3];
        size_t at = 23;
        for (auto &n : nal) {
            const size_t size = size_t(want[at + 3]) << 8 | want[at + 4];
            n.assign(want.begin() + long(at + 5), want.begin() + long(at + 5 + size));
            at += 5 + size;
        }
        uint8_t got[512];
        const uint32_t size = hevcConfigurationRecord(nal[0].data(), uint32_t(nal[0].size()), nal[1].data(), uint32_t(nal[1].size()),
                                                      nal[2].data(), uint32_t(nal[2].size()), got, sizeof got);
        assert(size == at);
        assert(got[1] == c.profile && got[12] == c.level && (got[17] & 7) + 8 == c.depth && (got[18] & 7) + 8 == c.depth);
        for (size_t i = 0, array = 23; i < at; ++i) {
            if (i == 22) { assert(got[i] == 3); continue; }   // VPS, SPS and PPS
            if (i == array) {
                assert(got[i] == (want[i] | 0x80));
                array += 5 + (size_t(want[i + 3]) << 8 | want[i + 4]);
            } else assert(got[i] == want[i]);
        }
        assert(!hevcConfigurationRecord(nal[0].data(), uint32_t(nal[0].size()), nal[1].data(), uint32_t(nal[1].size()), nal[2].data(),
                                        uint32_t(nal[2].size()), got, size - 1));
        for (size_t n = 0; n < 30; ++n) {   // cut off: no read outside, no record
            const std::vector<uint8_t> part(nal[1].begin(), nal[1].begin() + long(n));
            HevcFormat f;
            assert(!hevcFormat(part.data(), uint32_t(n), f) || n > 20);
        }
    }
    // A chroma format that is one only in its low byte: 257, Exp-Golomb 00000000100000010, after sps_seq_parameter_set_id 0.
    std::vector<uint8_t> odd = {0x42, 1, 1, 1, 0x60, 0, 0, 1, 0, 1, 0, 1, 0, 1, 93, 0x80, 0x40, 0x9f, 0xff, 0xff};
    HevcFormat f;
    assert(!hevcFormat(odd.data(), uint32_t(odd.size()), f));
}

// The frame rate an encoder's rate control is told. The times are CMTimes as CoreMedia defines them (value / timescale seconds);
// the rates expected are the clips' own.
static void testEncoderFrameRate() {
    using namespace vtwire;
    auto time = [](int64_t value, int32_t scale, uint32_t flags, uint8_t *big) {
        put64(big, uint64_t(value));
        put32(big + 8, uint32_t(scale));
        put32(big + 12, flags);
        put64(big + 16, 0);
    };
    uint8_t t[24];
    int64_t us = 0;
    time(1001, 30000, 1, t);
    assert(cmTimeUs(t, us) && us == 33366);
    time(123456789012345678ll, 1000000000, 1, t);   // a host time in nanoseconds
    assert(cmTimeUs(t, us) && us == 123456789012345ll);
    time(-3, 600, 3, t);
    assert(cmTimeUs(t, us) && us == -5000);
    time(1, 60, 0, t);              assert(!cmTimeUs(t, us));   // invalid
    time(0, 0, 1, t);               assert(!cmTimeUs(t, us));
    time(0, 0, 0x11, t);            assert(!cmTimeUs(t, us));   // indefinite
    time(0, 0, 5, t);               assert(!cmTimeUs(t, us));   // plus infinity
    time(INT64_MAX, 1, 1, t);       assert(!cmTimeUs(t, us));

    const struct { int64_t numerator; int32_t scale; double fps; } clips[] = {
        {1, 60, 60}, {1001, 60000, 60000.0 / 1001}, {1001, 24000, 24000.0 / 1001}, {20, 600, 30}, {1, 120, 120}, {1, 240, 240}, {1, 1, 1}};
    for (const auto &c : clips) {
        FrameRateMeter m;
        for (int i = 0; i < 300; ++i) {
            time(i * c.numerator, c.scale, 1, t);
            assert(cmTimeUs(t, us));
            m.add(us);
            if (i < 2) assert(!m.q16);
            else assert(m.q16 > c.fps * 65536 * 0.999 && m.q16 < c.fps * 65536 * 1.001);
        }
    }
    // Milliseconds: 60 a second as 0 17 33 50 67 ...; near enough to 60 not to be told again.
    FrameRateMeter m;
    for (int i = 0; i < 100; ++i) {
        m.add((i * 1000 + 30) / 60 * 1000);
        if (i > 8) assert(!frameRateMoved(60u << 16, m.q16));
    }
    // A pause, then a jump back: neither is a rate, and the steady rate before is kept until the new one is known.
    const uint32_t before = m.q16;
    m.add(1000000000);             assert(m.q16 == before);
    m.add(1000033333);             assert(m.q16 == before);
    m.add(1000066667);             assert(m.q16 > 29u << 16 && m.q16 < 31u << 16);
    m.add(5);                      assert(m.q16 > 29u << 16 && m.q16 < 31u << 16);

    // 60 expected, before the first pictures; a clip of 60 in an app that said 30, or nothing; a screen that stands still.
    assert(encoderFrameRate(60u << 16, 0, false) == 60u << 16);
    assert(encoderFrameRate(0, 0, false) == 30u << 16);
    assert(encoderFrameRate(30u << 16, 60u << 16, false) == 60u << 16);
    assert(encoderFrameRate(0, 60u << 16, true) == 60u << 16);
    assert(encoderFrameRate(60u << 16, 24u << 16, false) == 24u << 16);
    assert(encoderFrameRate(60u << 16, 1u << 16, true) == 60u << 16);
    assert(frameRateMoved(0, 30u << 16) && frameRateMoved(30u << 16, 60u << 16) && frameRateMoved(60u << 16, 50u << 16));
    assert(!frameRateMoved(60u << 16, 3928228u));   // 59.94
}

// A context bank with write-1-to-clear FSR.
struct FakeBank {
    uint32_t fsr = 0x400u, farLo = 0u, farHi = 0u, fsynr0 = 0u;
    int clears = 0;
    void fault(uint32_t at) {
        if (fsr & 2u) { fsr |= 1u << 31; return; } // the first one stays latched
        fsr |= 2u; farLo = at; farHi = 1u; fsynr0 = 0x11u;
    }
    bool take(CbFaultRecord &r, uint64_t now) {
        return takeCbFault(r, [this](uint32_t off) {
            // the first fault's address is gone once FSR is clear
            assert(off == kCbFsr || (fsr & 2u) != 0u);
            return off == kCbFsr ? fsr : off == kCbFar ? farLo : off == kCbFar + 4u ? farHi : fsynr0;
        }, [this](uint32_t off, uint32_t v) { assert(off == kCbFsr); fsr &= ~(v & kCbFsrFaultBits); ++clears; }, now);
    }
};

static void testCbFaultRecord() {
    FakeBank b;
    CbFaultRecord r = {};
    assert(!b.take(r, 1000u) && b.clears == 0 && r.count == 0u);
    assert(reportedCbFsr(r, b.fsr, 1000u) == 0x400u);

    b.fault(0x1000u);
    b.fault(0x2000u);
    assert(b.take(r, 5u)); // the first record prints, however early
    assert(r.count == 1u && r.fsr == 0x80000402u && r.far == 0x100001000ULL && r.fsynr0 == 0x11u);
    assert(b.fsr == 0x400u && b.clears == 1);

    // seen for a while after the clear, then only in the count
    assert(reportedCbFsr(r, b.fsr, 6u) == 0x80000402u);
    assert(reportedCbFsr(r, b.fsr, 5u + kCbFaultCurrentMs - 1u) == 0x80000402u);
    assert(reportedCbFsr(r, b.fsr, 5u + kCbFaultCurrentMs) == 0x400u && r.count == 1u);
    assert(reportedCbFsr(r, 0x402u, 1000000u) == 0x402u);
    assert(reportedCbFsr(r, kCbFsrUnavailable, 6u) == kCbFsrUnavailable);

    // the next fault has its own address; the lines are limited, the count is not
    b.fault(0x3000u);
    assert(!b.take(r, 5u + kCbFaultPrintMs - 1u) && r.count == 2u && r.far == 0x100003000ULL);
    b.fault(0x4000u);
    assert(b.take(r, 5u + kCbFaultPrintMs) && r.count == 3u);

    // a bank that does not answer is left alone
    b.fsr = kCbFsrUnavailable;
    assert(!b.take(r, 9000u) && r.count == 3u && b.clears == 3);
}

// The avcC tells whether an H.264 stream may be interlaced. The parameter sets were written by x264 and FFmpeg; the expected
// values are the encoder's settings, and what FFmpeg's trace_headers filter reads as frame_mbs_only_flag.
static void testAvcInterlaced() {
    using namespace vtwire;
    struct { const char *sps; bool interlaced; } cases[] = {
        {"6764002aacd940780227e59a808080a0000003002000000f01e30632c0", false},      // High 1080p60
        {"6742c02ad900780227e59a808080a0000003002000000f01e30649", false},          // Constrained Baseline 1080p60
        {"67641034acb80f0044fcb350101014000003000400000300f010", false},            // High Intra 1080p30
        {"6764000cacd9452e9a808080a0000003002000000781e28532c0", false},            // 80x80
        {"67640029ac720440d83de6e6a0202028000003000800000301e078c18c23", false},    // 854x480, 16 reference frames
        {"67640029acd94078044fdcd4040405000003000100000300321f162d96", true},       // 1080i50, MBAFF
        {"67640029acd940780447dcd4040405000003000100000300320f183196", true},       // progressive pictures in an interlaced stream
        // Written bit by bit from 7.3.2.1.1, for the parts neither encoder uses: 4:4:4 with separate planes, scaling lists and
        // picture order count type 1; 4:2:2 with a scaling matrix without lists.
        {"677ac00a0e1263280e701ed821c2242308a11610013e07ec21042458000003000800000300050880640083a38980", false},
        {"6764101fb4b003458b078d80", false},
        // delta_scale far outside its range (7.4.2.1.1.1: -128 to 127): no signed overflow.
        {"67640028ad8000000300fffffffefffe03c078022640", false},
    };
    std::vector<std::vector<uint8_t>> sets;
    for (const auto &c : cases) {
        std::vector<uint8_t> sps;
        for (const char *h = c.sps; *h; h += 2) {
            unsigned v = 0;
            assert(std::sscanf(h, "%2x", &v) == 1);
            sps.push_back(uint8_t(v));
        }
        bool known = false;
        assert(avcFrameMbsOnly(sps.data(), uint32_t(sps.size()), known) == !c.interlaced && known);
        std::vector<uint8_t> avcC = {1, sps[1], sps[2], sps[3], 0xff, 0xe1, uint8_t(sps.size() >> 8), uint8_t(sps.size())};
        avcC.insert(avcC.end(), sps.begin(), sps.end());
        assert(avcInterlaced(avcC.data(), uint32_t(avcC.size())) == c.interlaced);
        sets.push_back(sps);
        // Cut off anywhere: no read outside, and never taken for interlaced.
        for (size_t n = 0; n < avcC.size(); ++n) {
            const std::vector<uint8_t> part(avcC.begin(), avcC.begin() + long(n));
            assert(!avcInterlaced(part.data(), uint32_t(n)));
        }
    }
    const std::vector<uint8_t> zeros(64, 0);
    assert(!avcInterlaced(zeros.data(), uint32_t(zeros.size())));
    std::vector<uint8_t> bad = {0x67, 100, 0, 40};
    bad.resize(40, 0);
    bool known = true;
    avcFrameMbsOnly(bad.data(), uint32_t(bad.size()), known);
    assert(!known);
    // Records with several sets: each of them counts, and one that is complete but cannot be read does not.
    const auto record = [](std::initializer_list<std::vector<uint8_t>> all) {
        std::vector<uint8_t> avcC = {1, 100, 0, 40, 0xff, uint8_t(0xe0 | all.size())};
        for (const auto &sps : all) {
            avcC.push_back(uint8_t(sps.size() >> 8));
            avcC.push_back(uint8_t(sps.size()));
            avcC.insert(avcC.end(), sps.begin(), sps.end());
        }
        return avcInterlaced(avcC.data(), uint32_t(avcC.size()));
    };
    assert(!record({sets[0], sets[3]}) && record({sets[0], sets[5]}) && record({sets[5], sets[0]}));
    assert(!record({bad}) && !record({bad, sets[0]}) && record({bad, sets[5]}));
}

// An export gives frames as fast as they are taken: every one is held or answered at once, never more in the encoder than
// VtHost.cpp's ring of 64 holds, and each held one is answered once, in order.
static void testEncodeGate() {
    using namespace vtwire;
    for (const unsigned threads : {1u, 4u}) {
        EncodeGate gate;
        unsigned given = 0, out = 0, answered = 0, waiting = 0, most = 0;
        for (uint64_t now = 1; out < 700; ++now) {
            while (given < 700 && waiting < threads) {
                ++given;
                most = given - out > most ? given - out : most;
                if (gate.hold(given, int64_t(given), now, given - out)) ++waiting;
                else { assert(given - out <= EncodeInFlight); ++answered; }
            }
            ++out;   // the encoder hands over one
            HeldEncode held;
            while (gate.release(given - out, held)) {
                assert(held.request > out && int64_t(held.request) == held.frame);
                --waiting;
                ++answered;
            }
        }
        assert(answered == 700 && !waiting && !gate.count() && most == EncodeInFlight + threads);
    }
    // An encoder that hangs: one wait, then no more held till frames come out again.
    EncodeGate gate;
    HeldEncode held;
    assert(gate.since() == UINT64_MAX && !gate.take(held) && !gate.releasable(0));
    assert(!gate.hold(1, 1, 5, EncodeInFlight) && gate.hold(2, 2, 6, EncodeInFlight + 1) && gate.hold(3, 3, 7, EncodeInFlight + 2));
    assert(gate.since() == 6 && !gate.release(EncodeInFlight + 1, held));
    gate.stall();
    assert(gate.take(held) && held.request == 2 && gate.take(held) && held.request == 3 && !gate.take(held));
    for (unsigned n = EncodeInFlight + 3; n <= 64; ++n) assert(!gate.hold(n, n, 8, n));
    assert(!gate.release(EncodeInFlight, held) && gate.hold(65, 65, 9, EncodeInFlight + 1));
    // No more than MaxHeldEncodes; reset forgets them and a stall.
    for (unsigned i = 1; i < MaxHeldEncodes; ++i) assert(gate.hold(65 + i, 0, 9, 40));
    assert(gate.count() == MaxHeldEncodes && !gate.hold(99, 0, 9, 40));
    gate.stall();
    gate.reset();
    assert(!gate.count() && gate.hold(1, 1, 1, EncodeInFlight + 1));
}

// The pixel buffers the guest is asked for must hold the device's whole buffer, or every picture is copied. The numbers for 854x480
// are CoreVideo's of macOS 27.3 (tests/surface_macos_test.mm asks it for every size).
static void testSurfaceAttributes() {
    using namespace vtwire;
    assert(pictureAllocation(854, 480, false) == 647168u);
    assert(pictureAllocation(1920, 1080, false) == 1920u * 1088u * 3u / 2u);   // whole pages as it is
    assert(pictureAllocation(3840, 2160, true) == 7680u * 2176u * 3u / 2u);
    assert(pictureAllocation(854, 480, true) == ((1792u * 480u * 3u / 2u + 4095u) & ~4095u));
    // The luma a page into the surface: what CoreVideo allocates by itself, and what it is asked for.
    const SurfaceLayout own = {0x100000000, 651008, {4096, 4096 + 896 * 480}, {896, 896}};
    assert(!deviceLayout(own, 896, 480, 647168));
    SurfaceLayout asked = own;
    asked.size = 647168 + SurfacePage;
    assert(deviceLayout(asked, 896, 480, 647168) && !deviceLayout(asked, 896, 512, 647168) && !deviceLayout(asked, 1024, 480, 647168));
    asked.base += 2048;
    assert(!deviceLayout(asked, 896, 480, 647168));

    const auto written = [](const SurfaceWish &wish) {
        Plist *p = new Plist();
        std::vector<uint8_t> out(1024);   // VtHost.cpp's message, which the header shares
        out.resize(p->write(surfaceAttributes(*p, wish), out.data(), uint32_t(out.size()) - 128));
        delete p;
        assert(out.size() > 8 && !memcmp(out.data(), "bplist00", 8));
        return out;
    };
    const auto integer = [](const std::vector<uint8_t> &plist, const char *dict, const char *name) {
        BplistView view;
        assert(view.init(plist.data(), uint32_t(plist.size())));
        uint64_t in = view.top;
        int64_t value = -1;
        if (dict) view.forEachDict(view.top, [&](const char *key, uint64_t at) { if (!strcmp(key, dict)) in = at; });
        view.forEachDict(in, [&](const char *key, uint64_t at) { if (!strcmp(key, name)) assert(view.readInt64(at, value)); });
        return value;
    };
    // The longest one fits its message.
    const auto direct = written({854, 470, 10, cc("xf20"), true, true, "SMPTE_240M_1995", "ITU_R_709_2", "SMPTE_ST_2084_PQ"});
    assert(integer(direct, "IOSurfaceProperties", "IOSurfaceAllocSize") == int64_t(pictureAllocation(854, 480, true) + SurfacePage));
    assert(integer(direct, nullptr, "BytesPerRowAlignment") == 256 && integer(direct, nullptr, "PlaneAlignment") == 4096);
    assert(integer(direct, nullptr, "ExtendedPixelsBottom") == 10 && integer(direct, nullptr, "Height") == 470);
    const auto copied = written({854, 480, 0, cc("420v"), false, false, nullptr, nullptr, nullptr});
    assert(integer(copied, "IOSurfaceProperties", "IOSurfaceAllocSize") == -1 && integer(copied, nullptr, "PlaneAlignment") == 256);
    assert(integer(copied, nullptr, "BytesPerRowAlignment") == 128 && integer(copied, nullptr, "ExtendedPixelsBottom") == -1);
}

// A decoder's and an encoder's messages at once, from two processes: each is handled with its own surfaces.
static void testMessageSurfaces() {
    using namespace vttransport;
    const uint64_t ids[7] = {40, 41, 0, 42, 43, 44, 45}, full[7] = {1, 2, 3, 4, 5, 6, 7};
    assert(messageSurfaces(ids, 0).count == 0 && messageSurfaces(ids, 1).count == 1 && messageSurfaces(ids, 7).count == 2);
    assert(messageSurfaces(full, 7).count == MaxSurfaces && messageSurfaces(full, 7).id[4] == 5);

    static Record log[LogEntries];
    static volatile uint32_t messages;
    uint8_t message[HeaderBytes + 3] = {};
    message[11] = 7;
    message[HeaderBytes + 2] = 9;
    messages = 33;
    takeMessage(log, &messages, 12, message, sizeof message, ids, 2);
    assert(messages == 34 && log[1].seq == 33 && log[1].pid == 12 && log[1].type == 7 && log[1].surface_count == 2);
    assert(log[1].surfaces[1] == 41 && log[1].payload[2] == 9 && !log[1].payload[3]);

    messages = 0;
    constexpr uint32_t Rounds = 200000;
    uint32_t wrong[2] = {};
    const auto send = [&](unsigned side) {
        uint8_t own[HeaderBytes] = {};
        for (uint32_t i = 0; i < Rounds; ++i) {
            const uint64_t given[2] = {1 + side * Rounds + i, 0};
            const Surfaces taken = takeMessage(log, &messages, side, own, sizeof own, given, 2);
            if (taken.count != 1 || taken.id[0] != given[0]) ++wrong[side];
        }
    };
    std::thread decoder(send, 0), encoder(send, 1);
    decoder.join();
    encoder.join();
    assert(!wrong[0] && !wrong[1] && messages == 2 * Rounds);
}

// The surfaces a session keeps looked up: found again past any number of others, let go oldest first, never one in use.
static void testKnownSurfaces() {
    struct View { uint64_t base; };
    using Known = vtwire::KnownSurfaces<View>;
    const auto none = [](uint32_t) { return false; };
    Known known;
    assert(!known.find(1) && !known.victim(none));
    for (uint32_t id = 1; id <= Known::Keep; ++id) {
        assert(!known.victim(none) && known.add(id, {id * 100ull}));
    }
    assert(known.find(1)->base == 100);                                   // used again: 2 is the oldest
    assert(known.victim(none) == 2);
    assert(known.victim([](uint32_t id) { return id == 2; }) == 3);
    known.remove(2);
    assert(!known.find(2) && known.count == Known::Keep - 1 && known.find(48)->base == 4800 && known.find(47)->base == 4700);
    assert(known.add(2, {777}) && known.find(2)->base == 777);            // the ID another surface's now
    assert(known.victim(none) == 3);

    // An encoder's full ring, every frame a surface of its own: one always goes.
    Known ring;
    for (uint32_t id = 1; id <= 1000; ++id) {
        const uint32_t old = ring.victim([&](uint32_t other) { return other + 64 >= id; });
        if (old) ring.remove(old);
        assert(ring.add(id, {id}) && ring.find(id > 64 ? id - 64 : 1));
    }
    assert(ring.count <= 65);
}

// The pieces' memory: every block given back with the size it was asked for, and allocations that fail on demand.
struct PieceHeap {
    static inline int64_t held = 0;
    static inline int failAfter = -1;   // the allocations that still succeed; -1: all
    static void *allocate(uint32_t bytes) {
        if (!failAfter) return nullptr;
        if (failAfter > 0) --failAfter;
        held += bytes;
        return new uint8_t[bytes];
    }
    static void release(void *memory, uint32_t bytes) {
        held -= bytes;
        delete[] static_cast<uint8_t *>(memory);
    }
};
using Pieces = vtwire::MessagePieces<PieceHeap>;
using Message = std::vector<uint8_t>;

static void addPara(Message &m, const char (&key)[5], const char (&type)[5], const uint8_t *value, size_t n) {
    uint8_t head[16];
    vtwire::put32(head, uint32_t(16 + n));
    vtwire::put32(head + 4, vtwire::cc("para"));
    vtwire::put32(head + 8, vtwire::cc(key));
    vtwire::put32(head + 12, vtwire::cc(type));
    m.insert(m.end(), head, head + 16);
    m.insert(m.end(), value, value + n);
}

static Message dfrmHeader(uint32_t flags, uint64_t request) {
    Message m(vtwire::HeaderBytes);
    vtwire::put32(m.data(), vtwire::HeaderBytes);
    vtwire::put32(m.data() + 4, vtwire::cc("vtpv"));
    vtwire::put32(m.data() + 8, vtwire::cc("dfrm"));
    vtwire::put32(m.data() + 12, flags);
    vtwire::put64(m.data() + 32, request);
    return m;
}

// A frame's dfrm as ParavirtualizedVideoDecoder_DecodeFrameWithOptions sends it: no message over `limit` bytes. `options`: the
// size of a ,fop before the sample buffer.
static std::vector<Message> guestFrame(int64_t frame, const Message &sample, uint64_t request, size_t limit = 2u << 20,
                                       size_t options = 0) {
    std::vector<Message> sent;
    Message m = dfrmHeader(1, 0);
    uint8_t value[8];
    vtwire::put64(value, uint64_t(frame));
    addPara(m, ",frm", "=s64", value, 8);
    vtwire::put32(value, 1);
    addPara(m, ",dfl", "=u32", value, 4);
    if (options) addPara(m, ",fop", "=pls", Message(options, 0x55).data(), options);
    for (size_t at = 0;;) {
        if (m.size() + 17 <= limit) {
            const size_t left = sample.size() - at, room = limit - m.size() - 16, n = left < room ? left : room;
            addPara(m, ",sbf", "=sbf", sample.data() + at, n);
            at += n;
        }
        const bool last = at == sample.size();
        vtwire::put32(m.data() + 12, last ? 1 : 0x10);
        if (last) vtwire::put64(m.data() + 32, request);
        sent.push_back(m);
        if (last) return sent;
        m = dfrmHeader(1, 0);
    }
}

static Message sampleOf(size_t n, uint8_t seed) {
    Message sample(n);
    for (size_t i = 0; i < n; ++i) sample[i] = uint8_t(i * 31 + (i >> 11) + seed);
    return sample;
}

// From memory of the message's exact size, gone after the call, as the transport's buffer holds another message by the next.
static Pieces::Result take(Pieces &pieces, const Message &m, uint32_t room = vtwire::roomForPieces(0)) {
    const Message copy(m);
    vtwire::Header h;
    assert(vtwire::header(copy.data(), uint32_t(copy.size()), h));
    return pieces.take(copy.data(), uint32_t(copy.size()), h, [room] { return room; });
}

// Every piece but the last held, and the whole the message the guest would send without a limit.
static void expectJoined(Pieces &pieces, int64_t frame, const Message &sample, const std::vector<Message> &sent, uint64_t request,
                         size_t options = 0) {
    for (size_t i = 0; i + 1 < sent.size(); ++i) assert(take(pieces, sent[i]) == Pieces::Result::Held);
    assert(take(pieces, sent.back()) == Pieces::Result::Joined);
    const Message whole = guestFrame(frame, sample, request, SIZE_MAX, options)[0];
    assert(pieces.size() == whole.size() && !memcmp(pieces.bytes(), whole.data(), whole.size()));
    pieces.clear();
    assert(PieceHeap::held == 0);
}

static void testMessagePieces() {
    using Result = Pieces::Result;
    constexpr size_t Limit = 2u << 20, First = Limit - 48 - 24 - 20 - 16;   // the sample bytes of a first piece
    {
        Pieces pieces;
        const struct { size_t size, count; } cases[] = {{First, 1}, {First + 1, 2}, {2341131, 2}, {2533512, 2}, {3520278, 2},
                                                        {First + Limit - 64, 2}, {First + Limit - 63, 3}, {7077888, 4}};
        for (const auto &c : cases) {
            const Message sample = sampleOf(c.size, 7);
            const auto sent = guestFrame(5, sample, 99);
            assert(sent.size() == c.count);
            for (const Message &m : sent) assert(m.size() <= Limit);
            if (c.count == 1) {
                assert(take(pieces, sent[0]) == Result::Whole && PieceHeap::held == 0);
                continue;
            }
            expectJoined(pieces, 5, sample, sent, 99);
        }
        // Parameters that leave the first piece's sample buffer one byte, and none.
        const Message sample = sampleOf(3000, 9);
        for (const size_t options : {1024 - 48 - 24 - 20 - 16 - 17, 1024 - 48 - 24 - 20 - 16 - 16})
            expectJoined(pieces, 6, sample, guestFrame(6, sample, 3, 1024, options), 3, options);
    }
    {
        // Two sessions' pieces in turns.
        Pieces a, b;
        const Message one = sampleOf(5000, 1), two = sampleOf(4000, 2);
        const auto first = guestFrame(1, one, 11, 1024), second = guestFrame(1, two, 12, 1024);
        for (size_t i = 0; i + 1 < first.size(); ++i) {
            assert(take(a, first[i]) == Result::Held);
            if (i + 1 < second.size()) assert(take(b, second[i]) == Result::Held);
        }
        assert(take(b, second.back()) == Result::Joined && take(a, first.back()) == Result::Joined);
        const Message wholeA = guestFrame(1, one, 11, SIZE_MAX)[0], wholeB = guestFrame(1, two, 12, SIZE_MAX)[0];
        assert(a.size() == wholeA.size() && !memcmp(a.bytes(), wholeA.data(), wholeA.size()));
        assert(b.size() == wholeB.size() && !memcmp(b.bytes(), wholeB.data(), wholeB.size()));
    }
    assert(PieceHeap::held == 0);   // a session gone with a joined message
    {
        // A frame the guest gave up sending: the next one, whole or in pieces, takes its place.
        Pieces pieces;
        const Message sample = sampleOf(3000, 3);
        const auto left = guestFrame(1, sample, 1, 1024), next = guestFrame(2, sample, 2, 1024);
        assert(take(pieces, left[0]) == Result::Held && take(pieces, left[1]) == Result::Held);
        assert(take(pieces, guestFrame(2, sampleOf(100, 0), 2)[0]) == Result::Whole && PieceHeap::held == 0);
        assert(take(pieces, left[0]) == Result::Held);
        expectJoined(pieces, 2, sample, next, 2);
        // Pieces of one whose first never came: no frame to name.
        assert(take(pieces, next[1]) == Result::Held && PieceHeap::held == 0);
        assert(take(pieces, next.back()) == Result::Whole && PieceHeap::held == 0);
        assert(take(pieces, next[0]) == Result::Held && PieceHeap::held > 0);
        pieces.clear();                                                                     // dinv
        assert(PieceHeap::held == 0 && take(pieces, next[1]) == Result::Held && PieceHeap::held == 0);
        assert(take(pieces, next[0]) == Result::Held && PieceHeap::held > 0);
    }
    assert(PieceHeap::held == 0);   // a session gone in the middle of one
    {
        // No memory, at the first piece and at each growth: the last piece still says which frame failed, and the next frame is well.
        Pieces pieces;
        const Message sample = sampleOf(20000, 4);
        const auto sent = guestFrame(-8, sample, 21, 1024);
        for (int allowed = 0; allowed < 4; ++allowed) {
            PieceHeap::failAfter = allowed;
            for (size_t i = 0; i + 1 < sent.size(); ++i) assert(take(pieces, sent[i]) == Result::Held);
            assert(PieceHeap::held == 0 && take(pieces, sent.back()) == Result::Failed);
            assert(pieces.frame() == -8 && pieces.error() == -12904 && pieces.decodeFlags() == 1);
            pieces.clear();
            PieceHeap::failAfter = -1;
            expectJoined(pieces, -8, sample, sent, 21);
        }
    }
    {
        // Over the limit: let go at once, not at the last piece.
        Pieces pieces;
        const auto exact = guestFrame(3, Message(vtwire::MaxJoinedBytes - 48 - 24 - 20 - 16, 1), 31);
        for (size_t i = 0; i + 1 < exact.size(); ++i) assert(take(pieces, exact[i]) == Result::Held);
        assert(PieceHeap::held <= vtwire::MaxJoinedBytes);
        assert(take(pieces, exact.back()) == Result::Joined && pieces.size() == vtwire::MaxJoinedBytes);
        const auto over = guestFrame(4, Message(vtwire::MaxJoinedBytes - 48 - 24 - 20 - 15, 1), 32);
        for (size_t i = 0; i + 1 < over.size(); ++i) assert(take(pieces, over[i]) == Result::Held);
        assert(take(pieces, over.back()) == Result::Failed && pieces.frame() == 4 && pieces.error() == -12902 && PieceHeap::held == 0);
    }
    {
        // Malformed: a piece without a sample buffer, one of another type, a first one with something behind its sample buffer.
        Pieces pieces;
        const auto sent = guestFrame(9, sampleOf(3000, 5), 41, 1024);
        Message wrong = dfrmHeader(0x10, 0);
        addPara(wrong, ",sbf", "=dat", sent[0].data(), 8);
        for (const Message &bad : {dfrmHeader(0x10, 0), wrong}) {
            assert(take(pieces, sent[0]) == Result::Held && take(pieces, bad) == Result::Held && PieceHeap::held == 0);
            assert(take(pieces, sent.back()) == Result::Failed && pieces.frame() == 9 && pieces.error() == -12902);
        }
        Message behind = sent[0], cut = sent[0];
        addPara(behind, ",dfl", "=u32", sent[0].data(), 4);
        cut.insert(cut.end(), {0, 0, 0});
        for (const Message &bad : {behind, cut}) {
            assert(take(pieces, bad) == Result::Held && PieceHeap::held == 0);
            assert(take(pieces, sent.back()) == Result::Failed && pieces.frame() == 9);
        }
    }
    {
        // What the client's sessions keep together is limited, and a session that may keep nothing keeps nothing: the frame fails
        // with its ,dfl still known, and the sessions that kept theirs go on.
        assert(vtwire::roomForPieces(0) == vtwire::MaxJoinedBytes && vtwire::roomForPieces(vtwire::MaxHeldBytes) == 0);
        assert(vtwire::roomForPieces(vtwire::MaxHeldBytes - 5) == 5 && vtwire::roomForPieces(~0ull) == 0);
        const Message sample = sampleOf(12u << 20, 6);
        const auto sent = guestFrame(7, sample, 51);
        std::vector<Pieces> sessions(12);
        const auto room = [&](const Pieces &own) {
            uint64_t others = 0;
            for (const Pieces &p : sessions) if (&p != &own) others += p.held();
            return vtwire::roomForPieces(others);
        };
        for (size_t i = 0; i + 1 < sent.size(); ++i)
            for (Pieces &p : sessions) {
                assert(take(p, sent[i], room(p)) == Result::Held);
                assert(PieceHeap::held <= vtwire::MaxHeldBytes);
            }
        unsigned joined = 0, failed = 0;
        for (Pieces &p : sessions) {
            const Result result = take(p, sent.back(), room(p));
            if (result == Result::Joined) ++joined;
            else {
                assert(result == Result::Failed && p.error() == -12904 && p.frame() == 7 && p.decodeFlags() == 1);
                ++failed;
            }
            p.clear();
            assert(p.held() == 0);
        }
        assert(joined && failed && PieceHeap::held == 0);

        Pieces none;
        for (size_t i = 0; i + 1 < sent.size(); ++i) assert(take(none, sent[i], 0) == Result::Held && none.held() == 0);
        assert(take(none, sent.back(), 0) == Result::Failed && none.error() == -12904 && none.decodeFlags() == 1);
        // A synchronous frame after an asynchronous one: without ,dfl, 0.
        none.clear();
        Message bare = dfrmHeader(0x10, 0);
        uint8_t frame[8];
        vtwire::put64(frame, 8);
        addPara(bare, ",frm", "=s64", frame, 8);
        assert(take(none, bare, 0) == Result::Held && take(none, sent.back(), 0) == Result::Failed);
        assert(none.frame() == 8 && none.decodeFlags() == 0);
    }
    assert(PieceHeap::held == 0);
}

static void testFrameReplies() {
    uint64_t request = 0;
    {
        // A frame that failed, in display order (nothing held it before): answered only by its own Demt's answer.
        vtwire::FrameReplies r;
        assert(!r.waits(5) && r.holdFailed(5, 50) && r.waits(5) && r.count() == 1);
        r.sent(5, 900);
        assert(!r.takeDemt(901, request) && !r.takeDemt(0, request) && r.takeDemt(900, request) && request == 50 && !r.count());
        assert(!r.takeDemt(900, request) && !r.takeFrame(5, request));
        // In decode order it is held already: not twice.
        assert(r.hold(6, 60, false) && r.holdFailed(6, 60) && r.count() == 1);
        assert(r.takeFrame(6, request) && request == 60 && !r.count());
    }
    {
        // Every place for the player's pace taken: a failed frame still waits, up to its own places, and no other does.
        vtwire::FrameReplies r;
        for (unsigned i = 0; i < vtwire::MaxSyncReplies; ++i) assert(r.hold(i, 100 + i, i & 1));
        assert(!r.hold(20, 120, false) && !r.hold(20, 120, true));
        for (unsigned i = 0; i < vtwire::MaxSyncReplies; ++i) {
            assert(r.holdFailed(20 + i, 120 + i));
            r.sent(20 + i, 920 + i);
        }
        assert(!r.holdFailed(40, 140) && !r.waits(40) && r.holdFailed(20, 120) && !r.hold(41, 141, false));
        for (unsigned i = vtwire::MaxSyncReplies; i--;) assert(r.takeDemt(920 + i, request) && request == 120 + i);
        // The asynchronous ones, the first first, tied to no frame.
        assert(!r.waits(1) && !r.takeFrame(1, request) && r.waits(0));
        for (unsigned i = 1; i < vtwire::MaxSyncReplies; i += 2) assert(r.takeOldestAsync(request) && request == 100 + i);
        assert(!r.takeOldestAsync(request) && r.count() == vtwire::MaxSyncReplies / 2);
        while (r.count()) assert(r.takeFrame(r.firstFrame(), request));
    }
}

// What VtHost.cpp adds to the table: whether to keep now, and the reference to a surface, which goes only after its memory.
struct WatchedMemory {
    const vtwire::SurfaceKeeper<WatchedMemory> *kept;
    uint32_t id;
    vtwire::KeepDiffers differs() const { return vtwire::KeepDiffers::None; }
    void release() { assert(kept->holds(id)); }   // still held while it is let go
};
static void testKeptReferences() {
    assert(vtwire::keepsNow(1, 0) && !vtwire::keepsNow(0, 0) && !vtwire::keepsNow(1, 1) && !vtwire::keepsNow(1, 2) && !vtwire::keepsNow(0, 1));
    vtwire::SurfaceKeeper<WatchedMemory> kept;
    vtwire::KeepCounts counts = {};
    const auto put = [&](uint32_t id) { return kept.put(counts, id, id * 0x100000ull, 4096, {&kept, id}); };
    assert(!kept.holds(0) && !kept.holds(7));
    const int a = put(7), b = put(8);
    assert(a >= 0 && b >= 0 && kept.holds(7) && kept.holds(8) && !kept.holds(0));
    kept.idle(counts, a);
    assert(kept.holds(7));
    kept.releaseIdle(counts, true);
    assert(!kept.holds(7) && kept.holds(8) && counts.tight == 1 && !counts.expired && kept.idleBytes() == 0);
    kept.park(counts, b);
    kept.releaseIdle(counts);
    assert(!kept.holds(8) && counts.expired == 1);
    for (uint32_t id = 1; id <= vtwire::KeptSurfaces; ++id) kept.idle(counts, put(id));
    kept.idle(counts, put(100));
    unsigned held = 0;
    for (uint32_t id = 1; id <= 100; ++id) held += kept.holds(id);
    assert(held == vtwire::KeptSurfaces && kept.holds(100) && counts.evicted == 1);
    kept.releaseAll(counts);
    for (uint32_t id = 1; id <= 100; ++id) assert(!kept.holds(id));
}

static void testLostFrames() {
    using namespace vtwire;
    // selfContained (VP9, AV1), a sync sample lost: whether a frame that is none is dropped after it.
    for (const bool selfContained : {false, true})
        for (const bool sync : {false, true}) {
            LostFrame lost;
            assert(!lost.waiting() && !lost.drops(false));
            lost.refused(selfContained, sync);
            assert(lost.drops(false) == (selfContained || sync) && !lost.drops(true));
            lost.queued(false);
            lost.refused(false, false);   // another one lost ends nothing
            assert(lost.waiting() == (selfContained || sync));
            lost.queued(true);
            assert(!lost.waiting() && !lost.drops(false));
            lost.refused(true, true);
            lost.clear();
            assert(!lost.waiting());
        }
    struct { Message sample; uint32_t lengthBytes; bool hevc, cut, sync; } const cases[] = {
        {{0, 0, 0, 2, 0x65, 1}, 4, false, false, true},
        {{0, 0, 0, 2, 0x41, 1}, 4, false, false, false},
        {{0, 0, 0, 2, 0x09, 1, 0, 0, 0, 2, 0x06, 5, 0, 0, 0, 2, 0x65, 1}, 4, false, false, true},   // behind a delimiter and an SEI
        {{0, 2, 0x67, 1, 0, 2, 0x41, 1}, 2, false, false, false},
        {{0, 0, 0, 3, 0x26, 1, 1}, 4, true, false, true},                                          // HEVC IDR_W_RADL (19)
        {{0, 0, 0, 3, 0x2a, 1, 1}, 4, true, false, true},                                          // CRA (21)
        {{0, 0, 0, 3, 0x02, 1, 1}, 4, true, false, false},
        {{0, 0, 0, 3, 0x40, 1, 1, 0, 0, 0, 3, 0x26, 1, 1}, 4, true, false, true},                  // behind a VPS (32)
        {{0, 1, 0, 0, 0x65, 1}, 4, false, true, true},                                             // cut in its slice
        {{0, 1, 0, 0, 0x65, 1}, 4, false, false, false},
        {{0, 1, 0, 0, 0x41, 1}, 4, false, true, false},
        {{0, 1, 0, 0, 0x06, 1}, 4, false, true, false},                                            // before its slice: cannot tell
        {{0, 0, 0, 0, 0x65}, 4, false, true, false},
        {{0, 0, 0, 2}, 4, false, true, false},
        {{}, 4, false, true, false},
    };
    for (const auto &c : cases)
        assert(syncNalUnits(c.sample.data(), c.sample.data() + c.sample.size(), c.lengthBytes, c.hevc, c.cut) == c.sync);
    // The front of the sample in a first piece: the atoms name the length of the whole.
    Message m = dfrmHeader(1, 0), sbuf;
    const uint8_t sizes[] = {0, 1, 0, 0, 's', 'b', 'u', 'f', 0, 0, 0, 12, 's', 't', 'i', 'a', 1, 2, 3, 4, 0, 0, 0xf0, 0, 's', 'd', 'a', 't', 9, 8, 7};
    sbuf.assign(sizes, sizes + sizeof sizes);
    addPara(m, ",sbf", "=sbf", sbuf.data(), sbuf.size());
    const uint8_t *data = nullptr, *end = nullptr;
    assert(frontOfSample(m.data(), uint32_t(m.size()), data, end) && end - data == 3 && data[0] == 9 && end == m.data() + m.size());
    // Cut anywhere before the sample's bytes: none found, and no read outside.
    for (size_t n = 0; n < sizeof sizes - 3; ++n) {
        Message part = dfrmHeader(1, 0);
        addPara(part, ",sbf", "=sbf", sbuf.data(), n);
        part.shrink_to_fit();
        assert(!frontOfSample(part.data(), uint32_t(part.size()), data, end));
    }
}

int main() {
    testPropertyName();
    testMessagePieces();
    testFrameReplies();
    testMessageSurfaces();
    testKnownSurfaces();
    testHvcC();
    testSurfaceAttributes();
    testEncodeGate();
    testCbFaultRecord();
    testHardwareConstants();
    testDeviceRoom();
    testStreamSize();
    testChangeAtLast();
    testRoomVictims();
    testUcRegionAndQueueWrap();
    testKeptSurfaces();
    testKeptIdentity();
    testKeptReferences();
    testLostFrames();
    testParseSysResponse();
    testVtWireBplistAndEncoderProps();
    testEncoderFrameRate();
    testAvcInterlaced();
    std::printf("PASS: video_host_test (Iris4 alor regs + HFI Gen2 queues/wrap + SysInit/ImgVer + SMMU fault record + VtWire bplist00 ASan+UBSan 100%% OK)\n");
    return 0;
}
