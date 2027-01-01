// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Host test of a decoder session of the VideoToolbox host: the whole of VtHost.cpp, its worker thread too, between a player process and
// a decoder device that are models. The models hold what would take the player or the device down: a surface let go while a page of
// it is wired, a page unwired or a mapping gone while the device has the buffer, a picture written where the player does not look.
#undef NDEBUG
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "../board/opd2515/package/qcom_iris/kernel/VtHost.cpp"

struct OpdTask { int unused; };
static OpdTask gPlayer;
task_t kernel_task = nullptr;
int gFailAllocations = 0;
unsigned int memorystatus_vm_pressure_level = 0;
int proc_selfpid(void) { return 1; }
ipc_space_t get_task_ipcspace(task_t) { return nullptr; }
vm_map_t get_task_map(task_t task) { return task; }
kern_return_t mach_port_deallocate(ipc_space_t, mach_port_name_t) { return 0; }

// --- The player's surfaces: 512 x 512 NV12, and from Large on 512 x 1024. `memory` is what is behind the address of each. ---
constexpr uint64_t SurfaceBase = 0x100000000, SurfaceSpan = 0x200000;
constexpr uint32_t Surfaces = 200, Large = 100, Stride = 512;
static std::recursive_mutex gMemoryLock;
static uint32_t gMemory[Surfaces];
static std::set<uint32_t> gLookedUp;          // by the host's client: there for the host at its address
static std::map<uint64_t, int> gWired, gDeviceHas;
static uint32_t gScattered = Surfaces;       // from this one on several entries of the map show a surface
static uint32_t rowsOf(uint32_t id) { return id >= Large ? 1024 : 512; }
static uint64_t bytesOf(uint32_t id) { return uint64_t(Stride) * rowsOf(id) * 3 / 2; }

uint64_t guestPage(task_t, uint64_t address) {
    std::lock_guard<std::recursive_mutex> hold(gMemoryLock);
    const uint32_t id = uint32_t((address - SurfaceBase) / SurfaceSpan);
    if (address < SurfaceBase || !gLookedUp.count(id)) return 0;
    return uint64_t(gMemory[id]) << 32 | ((address - SurfaceBase) % SurfaceSpan & ~uint64_t(4095));
}
void guestWired(uint64_t page, bool wired) {
    std::lock_guard<std::recursive_mutex> hold(gMemoryLock);
    int &n = gWired[page];
    n += wired ? 1 : -1;
    assert(n >= 0 && (n || !gDeviceHas[page]));
    if (!n) gWired.erase(page);
}
void guestFlushed(uint64_t, uint64_t) {}
static size_t wiredPages() { std::lock_guard<std::recursive_mutex> hold(gMemoryLock); return gWired.size(); }
static void expectUnwired(uint32_t id) {
    for (uint64_t at = 0; at < bytesOf(id); at += 4096) assert(!gWired.count(guestPage(&gPlayer, SurfaceBase + id * SurfaceSpan + at)));
}
// One entry of the map for each surface, behind the start of a VM object of its own.
kern_return_t vm_map_region_recurse_64(vm_map_t, uint64_t *address, uint64_t *size, natural_t *, vm_region_submap_info_64_t info,
                                       mach_msg_type_number_t *) {
    std::lock_guard<std::recursive_mutex> hold(gMemoryLock);
    const uint32_t id = uint32_t((*address - SurfaceBase) / SurfaceSpan);
    *address = SurfaceBase + id * SurfaceSpan;
    *size = id >= gScattered ? 16384 : SurfaceSpan;
    vm_region_submap_short_info_data_64_t out = {4096, gMemory[id], 0};
    memcpy(info, &out, sizeof out);
    return 0;
}

class SurfaceClient : public IOUserClient2022 {
public:
    ~SurfaceClient() override { drop(); }
    IOReturn clientClose() override { drop(); return 0; }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArgumentsOpaque *opaque) override {
        IOExternalMethodArguments *a = reinterpret_cast<IOExternalMethodArguments *>(opaque);
        std::lock_guard<std::recursive_mutex> hold(gMemoryLock);
        if (selector == SurfaceLookup) {
            const uint32_t id = uint32_t(a->scalarInput[0]);
            assert(gLookedUp.insert(id).second);
            uint8_t *out = static_cast<uint8_t *>(a->structureOutput);
            auto u64 = [&](uint32_t at, uint64_t v) { memcpy(out + at, &v, 8); };
            auto u32 = [&](uint32_t at, uint32_t v) { memcpy(out + at, &v, 4); };
            u64(0, SurfaceBase + id * SurfaceSpan); u32(0x18, id); u64(0x20, bytesOf(id)); u32(0x48, cc("420v")); u32(0x58, 2);
            u64(0x88, Stride); u64(0x90, rowsOf(id)); u64(0xa0, 0); u64(0xa8, Stride);
            u64(0x120, Stride / 2); u64(0x128, rowsOf(id) / 2); u64(0x138, uint64_t(Stride) * rowsOf(id)); u64(0x140, Stride);
        } else if (selector == SurfaceRelease) {
            const uint32_t id = uint32_t(a->scalarInput[0]);
            expectUnwired(id);
            assert(gLookedUp.erase(id) == 1);
        }
        return 0;
    }
private:
    void drop() {
        std::lock_guard<std::recursive_mutex> hold(gMemoryLock);
        for (const uint32_t id : gLookedUp) expectUnwired(id);
        gLookedUp.clear();
    }
};
IOUserClient *openTestSurfaceClient(task_t) { return new SurfaceClient; }

// --- The device: a picture for every frame, as soon as it has a CAPTURE buffer. ---
// A sample's last byte: LastPlain, or LastLarger for the first of a stream that goes on at 512 x 1024.
constexpr uint8_t LastPlain = 0, LastLarger = 1;
struct QcomIrisBuffer { IOMemoryDescriptor *memory; };
struct Device {
    std::recursive_mutex lock;
    bool open = false, outputOn = false, captureOn = false, larger = false, toldSize = false, stalled = false;
    uint32_t session = 0;
    struct Slot { IOMemoryDescriptor *memory; const QcomIrisBuffer *map; bool queued; } capture[32] = {};
    struct Frame { uint32_t index; int64_t frame; uint8_t last; };
    std::deque<Frame> frames;
    std::vector<int64_t> decoded;
    unsigned maps = 0, unmaps = 0, lent = 0, opens = 0;
    bool failStop = false, errorOnStreamoff = false;
    int failMaps = 0, failStreamoff = 0;
} gDevice;
static void (*gSink)(void *, const uint8_t *, uint32_t);
static uint32_t captureRows() { return gDevice.larger ? 1024 : 512; }
static uint32_t captureBytes() { return Stride * captureRows() * 3 / 2; }

static void hold(Device::Slot &slot, bool on) {
    if (slot.queued == on) return;
    slot.queued = on;
    std::lock_guard<std::recursive_mutex> guard(gMemoryLock);
    for (uint64_t at = 0; at < slot.memory->getLength(); at += 4096)
        if (const uint64_t page = slot.memory->getPhysicalSegment(at, nullptr)) gDeviceHas[page] += on ? 1 : -1;
}
static std::vector<uint8_t> bufferEvent(uint32_t type, uint32_t index, uint32_t bytes, uint32_t flags, int64_t frame) {
    std::vector<uint8_t> e(8 + sizeof(V4l2Buffer));
    V4l2Buffer b = {};
    b.index = index; b.type = type; b.flags = flags; b.sec = frame; b.plane.bytesused = bytes;
    const uint32_t kind = MediaEvtDqbuf;
    memcpy(e.data(), &kind, 4); memcpy(e.data() + 4, &gDevice.session, 4); memcpy(e.data() + 8, &b, sizeof b);
    return e;
}
static std::vector<uint8_t> event(uint32_t type) {
    const uint32_t words[3] = {MediaEvtEvent, gDevice.session, type};
    const uint8_t *p = reinterpret_cast<const uint8_t *>(words);
    return std::vector<uint8_t>(p, p + sizeof words);
}
static void pump() {
    std::vector<std::vector<uint8_t>> events;
    {
        std::lock_guard<std::recursive_mutex> guard(gDevice.lock);
        Device &d = gDevice;
        while (d.open && d.outputOn && !d.stalled && !d.frames.empty()) {
            const Device::Frame f = d.frames.front();
            const bool change = f.last == LastLarger && !d.larger;
            if (!d.captureOn || change) {
                if (d.toldSize) break;
                unsigned last = 0;
                if (change) while (last < 32 && !d.capture[last].queued) ++last;
                if (last == 32) break;
                d.toldSize = true;
                events.push_back(event(EventSourceChange));
                if (!change) break;
                hold(d.capture[last], false);
                events.push_back(bufferEvent(TypeCaptureMplane, last, 0, BufFlagLast, 0));
                break;
            }
            unsigned at = 0;
            while (at < 32 && !d.capture[at].queued) ++at;
            if (at == 32) break;
            // Written: where the player's address leads to now.
            IOMemoryDescriptor *memory = d.capture[at].memory;
            assert(memory->wired());
            for (uint64_t o = 0; memory->address() && o < captureBytes(); o += 4096)
                assert(memory->getPhysicalSegment(o, nullptr) == guestPage(&gPlayer, memory->address() + o));
            hold(d.capture[at], false);
            d.decoded.push_back(f.frame);
            d.frames.pop_front();
            events.push_back(bufferEvent(TypeOutputMplane, f.index, 0, 0, 0));
            events.push_back(bufferEvent(TypeCaptureMplane, at, captureBytes(), 0, f.frame));
        }
    }
    for (const auto &e : events) gSink(nullptr, e.data(), uint32_t(e.size()));
}

unsigned iris_media_devices(void) { return 1; }
bool iris_media_is_up(unsigned) { return true; }
const char *iris_media_card(unsigned) { return "test decoder"; }
void iris_media_set_sink(unsigned, void (*sink)(void *, const uint8_t *, uint32_t), void *) { gSink = sink; }
int iris_media_open(unsigned, uint32_t *session) {
    std::lock_guard<std::recursive_mutex> guard(gDevice.lock);
    assert(!gDevice.open);
    gDevice.open = true;
    gDevice.larger = gDevice.toldSize = false;
    ++gDevice.opens;
    *session = ++gDevice.session;
    return 0;
}
int iris_media_close(unsigned, uint32_t) {
    std::lock_guard<std::recursive_mutex> guard(gDevice.lock);
    for (Device::Slot &slot : gDevice.capture) { hold(slot, false); slot = {}; }
    gDevice.frames.clear();
    gDevice.open = gDevice.outputOn = gDevice.captureOn = false;
    return 0;
}
int iris_media_ioctl(unsigned, uint32_t, uint32_t code, void *payload, uint32_t, uint32_t) {
    {
        std::lock_guard<std::recursive_mutex> guard(gDevice.lock);
        Device &d = gDevice;
        uint32_t *words = static_cast<uint32_t *>(payload);
        if (code == IocDecoderCmd && words[0] == DecCmdStop && d.failStop) {
            d.failStop = false;
            return 5;
        }
        if (code == IocEnumFramesizes) return 25;
        if (code == IocGFmt) {
            V4l2Format *f = static_cast<V4l2Format *>(payload);
            f->width = Stride; f->height = captureRows(); f->pixelformat = cc("21VN");
            f->planes[0].bytesperline = Stride; f->planes[0].sizeimage = captureBytes();
        } else if (code == IocGSelection) {
            words[5] = Stride; words[6] = captureRows();
        } else if (code == IocGCtrl) {
            words[1] = 6;
        } else if (code == IocQuerybuf) {
            V4l2Buffer *b = static_cast<V4l2Buffer *>(payload);
            b->plane.length = b->type == TypeCaptureMplane ? captureBytes() : OutputBytes;
        } else if (code == IocReqbufs && words[1] == TypeCaptureMplane && !words[0]) {
            assert(!d.captureOn);
            for (Device::Slot &slot : d.capture) { assert(!slot.queued); slot = {}; }
        } else if (code == IocStreamon) {
            if (words[0] == TypeOutputMplane) d.outputOn = true;
            else { d.captureOn = true; d.toldSize = false; }
        } else if (code == IocStreamoff && words[0] == TypeCaptureMplane) {
            if (d.errorOnStreamoff) {
                d.errorOnStreamoff = false;
                const uint32_t error[] = {MediaEvtError, d.session};
                gSink(nullptr, reinterpret_cast<const uint8_t *>(error), sizeof error);
            }
            if (d.failStreamoff) { --d.failStreamoff; return 5; }
            for (Device::Slot &slot : d.capture) hold(slot, false);
            d.captureOn = false;
            if (d.toldSize) d.larger = true;
        } else if (code == IocStreamoff) {
            d.outputOn = false;
        }
    }
    if (code == IocStreamon) pump();
    return 0;
}
int iris_media_qbuf(unsigned, uint32_t, void *buffer, IOMemoryDescriptor *memory, const QcomIrisBuffer *map) {
    {
        std::lock_guard<std::recursive_mutex> guard(gDevice.lock);
        const V4l2Buffer *b = static_cast<const V4l2Buffer *>(buffer);
        if (b->type == TypeOutputMplane) {
            const uint8_t *bytes = static_cast<const uint8_t *>(static_cast<IOBufferMemoryDescriptor *>(memory)->getBytesNoCopy());
            gDevice.frames.push_back({b->index, b->sec, bytes[b->plane.bytesused - 1]});
        } else {
            Device::Slot &slot = gDevice.capture[b->index];
            assert(!slot.queued && memory->wired() && (!map || map->memory == memory));
            slot = {memory, map, false};
            hold(slot, true);
            if (map) ++gDevice.lent;
        }
    }
    pump();
    return 0;
}
int iris_media_map(unsigned, IOMemoryDescriptor *memory, uint64_t length, QcomIrisBuffer **map) {
    std::lock_guard<std::recursive_mutex> guard(gDevice.lock);
    assert(memory->wired() && memory->getLength() >= length);
    if (gDevice.failMaps) { --gDevice.failMaps; return 12; }
    ++gDevice.maps;
    *map = new QcomIrisBuffer{memory};
    return 0;
}
void iris_media_unmap(QcomIrisBuffer *map) {
    if (!map) return;
    std::lock_guard<std::recursive_mutex> guard(gDevice.lock);
    assert(map->memory->wired());
    for (const Device::Slot &slot : gDevice.capture) assert(!slot.queued || slot.map != map);
    ++gDevice.unmaps;
    delete map;
}
extern "C" {
volatile uint32_t qcom_iris_av1_switches[QcomIrisAv1Switches] = QCOM_IRIS_AV1_DEFAULTS;
struct qcom_iris_av1_record qcom_iris_av1_records[QCOM_IRIS_AV1_RECORDS];
volatile uint32_t qcom_iris_av1_record_count;
}

// --- The player: a thread that answers the host, a pool of surfaces, the frames that came back. ---
using Bytes = std::vector<uint8_t>;
static void add32(Bytes &m, uint32_t v) { uint8_t b[4]; put32(b, v); m.insert(m.end(), b, b + 4); }
static void addParam(Bytes &m, const char (&key)[5], const char (&type)[5], const Bytes &value) {
    add32(m, uint32_t(16 + value.size())); add32(m, cc("para")); add32(m, cc(key)); add32(m, cc(type));
    m.insert(m.end(), value.begin(), value.end());
}
static Bytes atom(const char (&type)[5], const Bytes &body) {
    Bytes a;
    add32(a, uint32_t(8 + body.size())); add32(a, cc(type));
    a.insert(a.end(), body.begin(), body.end());
    return a;
}
static Bytes number(uint64_t v, unsigned bytes) {
    Bytes b;
    while (bytes--) b.push_back(uint8_t(v >> 8 * bytes));
    return b;
}
struct Answer { int32_t error; bool dropped; };
struct Player {
    void *host = nullptr;
    uint8_t uuid[16] = {7};
    std::mutex lock;
    std::condition_variable wake;
    std::deque<Bytes> messages;
    std::map<int64_t, Answer> back;
    std::deque<uint32_t> pool, shown;
    std::map<uint32_t, int32_t> replies;   // by type, the last one's error
    unsigned hold = 3;                     // surfaces on screen, or on their way to it
    int failDbuf = -1;                     // so many Dbufs answered, then one refused; -1: none
    uint32_t smallest = 0;                 // surfaces below are of a pool that is no more
    bool stop = false;
    uint64_t request = 0;
    int64_t given = 0;
    Bytes description;
    std::thread thread;

    Bytes start(uint32_t type, uint32_t flags, uint64_t id) const {
        Bytes m(HeaderBytes);
        put32(m.data(), HeaderBytes); put32(m.data() + 4, cc("vtpv")); put32(m.data() + 8, type); put32(m.data() + 12, flags);
        memcpy(m.data() + 16, uuid, 16);
        put64(m.data() + 32, id);
        return m;
    }
    void send(const Bytes &m, const uint32_t *surface = nullptr) { vt_host_message(host, m.data(), uint32_t(m.size()), surface, surface ? 1 : 0); }
    void giveBack(uint32_t id) { if (id >= smallest) pool.push_back(id); }   // the lock held
    void answer(const Bytes &m) {
        Header h;
        assert(header(m.data(), uint32_t(m.size()), h));
        Param uuids;
        if (h.type == cc("Dbuf")) {
            uint32_t id = 0;
            {
                std::lock_guard<std::mutex> guard(lock);
                if (failDbuf && !pool.empty()) { id = pool.front(); pool.pop_front(); }
                if (failDbuf >= 0) --failDbuf;
            }
            Bytes r = start(h.type, FlagGuestReply, h.request);
            addParam(r, ",err", "=s32", number(id ? 0 : uint32_t(-1), 4));
            Bytes name(16);
            put32(name.data(), id);
            addParam(r, ",uui", "=uui", name);
            send(r, id ? &id : nullptr);
        } else if (h.type == cc("Dfub")) {
            std::lock_guard<std::mutex> guard(lock);
            assert(param(m.data(), uint32_t(m.size()), cc(",uu+"), uuids));
            for (uint32_t at = 0; at < uuids.size; at += 16) giveBack(be32(uuids.value + at));
        } else if (h.type == cc("Dpba")) {
            // Another picture size: a new pool, of surfaces that large, the old one's gone or going as they come back.
            std::lock_guard<std::recursive_mutex> device(gDevice.lock);
            std::lock_guard<std::mutex> guard(lock);
            if (gDevice.larger) {
                pool.clear();
                for (uint32_t i = 0; i < 12; ++i) pool.push_back(Large + i);
                smallest = Large;
            }
        } else if (h.type == cc("Demt")) {
            int64_t frame = -1;
            int32_t error = 0, info = 0;
            assert(paramS64(m.data(), uint32_t(m.size()), cc(",frm"), frame));
            paramS32(m.data(), uint32_t(m.size()), cc(",err"), error);
            paramS32(m.data(), uint32_t(m.size()), cc(",inf"), info);
            {
                std::lock_guard<std::mutex> guard(lock);
                assert(back.emplace(frame, Answer{error, (info & 2) != 0}).second);   // each frame once
                if (param(m.data(), uint32_t(m.size()), cc(",uui"), uuids)) shown.push_back(be32(uuids.value));
                while (shown.size() > hold) { giveBack(shown.front()); shown.pop_front(); }
            }
            wake.notify_all();
            send(start(h.type, FlagGuestReply, h.request));
        } else if (h.flags & FlagReply) {
            int32_t error = 0;
            paramS32(m.data(), uint32_t(m.size()), cc(",err"), error);
            std::lock_guard<std::mutex> guard(lock);
            replies[h.type] = error;
            wake.notify_all();
        }
    }
    void run() {
        for (;;) {
            Bytes m;
            {
                std::unique_lock<std::mutex> guard(lock);
                wake.wait(guard, [&] { return stop || !messages.empty(); });
                if (messages.empty()) return;
                m = messages.front();
                messages.pop_front();
            }
            answer(m);
        }
    }
    static bool take(void *self, const uint8_t *bytes, uint32_t size) {
        Player *p = static_cast<Player *>(self);
        std::lock_guard<std::mutex> guard(p->lock);
        p->messages.emplace_back(bytes, bytes + size);
        p->wake.notify_all();
        return true;
    }
    int32_t ask(const Bytes &m, uint32_t type) {
        { std::lock_guard<std::mutex> guard(lock); replies.erase(type); }
        send(m);
        std::unique_lock<std::mutex> guard(lock);
        assert(wake.wait_for(guard, std::chrono::seconds(10), [&] { return replies.count(type) != 0; }));
        return replies[type];
    }
    explicit Player(const char (&codec)[5], uint32_t surfaces = 12, uint32_t first = 1) {
        gDevice.decoded.clear();
        gDevice.maps = gDevice.unmaps = gDevice.lent = gDevice.opens = 0;
        for (uint32_t i = 0; i < Surfaces; ++i) gMemory[i] = i + 1;
        for (uint32_t i = 0; i < surfaces; ++i) pool.push_back(first + i);
        vt_host_kept = KeepCounts();
        host = vt_host_client_open(this, take, &gPlayer, 1);
        thread = std::thread([this] { run(); });
        Bytes m = start(cc("+dec"), FlagRequest, ++request);
        addParam(m, ",cod", "=s32", number(cc(codec), 4));
        assert(!ask(m, cc("+dec")));
        description.resize(86);
        put32(description.data() + 4, cc(codec));
        description[32] = Stride >> 8; description[34] = 512 >> 8;
        if (cc(codec) == cc("avc1")) {
            const Bytes sps = {0x67, 0x64, 0x00, 0x2a, 0xac, 0xd9, 0x40, 0x78, 0x02, 0x27, 0xe5, 0x9a, 0x80, 0x80, 0x80, 0xa0, 0x00, 0x00, 0x03,
                               0x00, 0x20, 0x00, 0x00, 0x0f, 0x01, 0xe3, 0x06, 0x32, 0xc0};
            Bytes record = {1, 100, 0, 42, 0xff, 0xe1, 0, uint8_t(sps.size())};
            record.insert(record.end(), sps.begin(), sps.end());
            record.insert(record.end(), {1, 0, 4, 0x68, 0xeb, 0xe3, 0xcb});
            const Bytes a = atom("avcC", record);
            description.insert(description.end(), a.begin(), a.end());
        }
        put32(description.data(), uint32_t(description.size()));
        begin();
    }
    void begin() {
        Bytes m = start(cc("dsta"), FlagRequest, ++request);
        addParam(m, ",fds", "=fds", description);
        assert(!ask(m, cc("dsta")));
    }
    Bytes frameMessage(int64_t frame, const Bytes &sample) {
        Bytes m = start(cc("dfrm"), FlagRequest, ++request);
        addParam(m, ",frm", "=s64", number(uint64_t(frame), 8));
        addParam(m, ",dfl", "=u32", number(1, 4));
        addParam(m, ",sbf", "=sbf", atom("sbuf", atom("sdat", sample)));
        return m;
    }
    int64_t give(const Bytes &sample) {
        send(frameMessage(++given, sample));
        settle(3);
        return given;
    }
    void settle(size_t out = 0) {
        std::unique_lock<std::mutex> guard(lock);
        if (wake.wait_for(guard, std::chrono::seconds(10), [&] { return size_t(given) - back.size() <= out; })) return;
        fprintf(stderr, "given %lld back %zu, error stage %u value %d\n", (long long)given, back.size(), vt_host_error_stage, vt_host_error_value);
        assert(false);
    }
    Session *session() { return static_cast<Client *>(host)->sessions; }
    void end() {
        ask(start(cc("dinv"), FlagRequest, ++request), cc("dinv"));
        assert(!session()->open && !wiredPages() && !vt_host_kept.idleBytes && gDevice.maps == gDevice.unmaps);
        vt_host_client_close(host);
        { std::lock_guard<std::mutex> guard(lock); stop = true; }
        wake.notify_all();
        thread.join();
        assert(gLookedUp.empty());
        for (const auto &page : gDeviceHas) assert(!page.second);
    }
    Answer of(int64_t frame) { std::lock_guard<std::mutex> guard(lock); return back.at(frame); }
};
static bool decoded(int64_t frame) {
    std::lock_guard<std::recursive_mutex> guard(gDevice.lock);
    for (const int64_t f : gDevice.decoded) if (f == frame) return true;
    return false;
}
static Bytes vp9(bool key, uint8_t last = LastPlain) { return {uint8_t(key ? 0x82 : 0x86), 0x49, 0x83, 0x42, last}; }
static Bytes av1(bool key) { return key ? Bytes{0x0a, 1, 0, 0x32, 1, LastPlain} : Bytes{0x32, 1, LastPlain}; }
static Bytes avc(bool key) { return {0, 0, 0, 3, uint8_t(key ? 0x65 : 0x41), 0x88, LastPlain}; }

// --- A frame that does not get to the device (kern.opd2515.vt_lost_frame) ---
static void testLostFrame() {
    enum class Codec { Vp9, Av1, Avc };
    const auto open = [](Codec codec) { return codec == Codec::Vp9 ? new Player("vp09") : codec == Codec::Av1 ? new Player("av01") : new Player("avc1"); };
    const auto sampleFor = [](Codec codec, bool key) { return codec == Codec::Vp9 ? vp9(key) : codec == Codec::Av1 ? av1(key) : avc(key); };
    for (const uint32_t on : {0u, 1u})
        for (const Codec codec : {Codec::Vp9, Codec::Av1, Codec::Avc})
            for (const bool lostKey : {false, true}) {
                vt_host_lost_frame = on;
                const auto sample = [&](bool key) { return sampleFor(codec, key); };
                Player *p = open(codec);
                p->give(sample(true));
                p->give(sample(false));
                p->settle();
                gFailAllocations = 1;
                const int64_t lost = p->give(sample(lostKey));
                p->settle();
                assert(!gFailAllocations && p->of(lost).error == -12904 && !decoded(lost));
                const bool waits = on && (codec != Codec::Avc || lostKey);
                assert(p->session()->replayCount == (on ? 0u : 2u));   // without the switch a start again would skip the lost one
                for (int i = 0; i < 5; ++i) {
                    const int64_t frame = p->give(sample(false));
                    p->settle();
                    assert(!p->of(frame).error && p->of(frame).dropped == waits && decoded(frame) == !waits);
                }
                const int64_t key = p->give(sample(true)), after = p->give(sample(false));
                p->settle();
                assert(decoded(key) && decoded(after) && !p->of(after).dropped && p->session()->replayCount == 2);
                p->end();
                delete p;
            }
    // The first frame of all: AV1's first counts as a sync sample whatever it is, but not after a lost one.
    for (const Codec codec : {Codec::Vp9, Codec::Av1, Codec::Avc}) {
        vt_host_lost_frame = 1;
        Player *p = open(codec);
        gFailAllocations = 1;
        p->give(sampleFor(codec, true));
        const int64_t next = p->give(sampleFor(codec, false)), key = p->give(sampleFor(codec, true));
        p->settle();
        assert(p->of(1).error && p->of(next).dropped && !decoded(next) && decoded(key));
        p->end();
        delete p;
    }
    // Switched off while the frames are dropped: the next one is decoded, and none is dropped for the old loss once it is on again.
    for (const Codec codec : {Codec::Vp9, Codec::Av1}) {
        vt_host_lost_frame = 1;
        Player *p = open(codec);
        gFailAllocations = 1;
        p->give(sampleFor(codec, true));
        const int64_t dropped = p->give(sampleFor(codec, false));
        vt_host_lost_frame = 0;
        const int64_t off = p->give(sampleFor(codec, false));
        vt_host_lost_frame = 1;
        const int64_t on = p->give(sampleFor(codec, false));
        p->settle();
        assert(p->of(dropped).dropped && decoded(off) && !p->of(off).dropped && decoded(on) && !p->of(on).dropped);
        assert((p->session()->replayCount != 0) == (codec == Codec::Av1));   // its first frame is a sync sample, as without the switch
        p->end();
        delete p;
    }
    // Started again by the player: what was lost before is no matter.
    {
        vt_host_lost_frame = 1;
        Player p("av01");
        p.give(av1(true));
        p.settle();
        gFailAllocations = 1;
        p.give(av1(false));
        const int64_t dropped = p.give(av1(false));
        p.settle();
        p.begin();
        const int64_t next = p.give(av1(false));
        p.settle();
        assert(p.of(dropped).dropped && decoded(next) && !p.of(next).dropped);
        p.end();
    }
    // In pieces, the second one without room: the first alone tells that it was a sync sample.
    for (const bool lostKey : {false, true}) {
        vt_host_lost_frame = 1;
        Player p("avc1");
        p.give(avc(true));
        p.settle();
        Bytes sample = {0, 1, 0, 0, uint8_t(lostKey ? 0x65 : 0x41)};
        sample.resize(4 + 0x10000);
        Bytes m = p.frameMessage(++p.given, sample);
        m.resize(m.size() - 0x8000);
        put32(m.data() + m.size() - (16 + 8 + 8 + sample.size() - 0x8000), uint32_t(16 + 16 + sample.size() - 0x8000));
        put32(m.data() + 12, FlagPiece);
        p.send(m);
        assert(p.session()->pieces.held() && p.session()->pieceSync == lostKey);
        Bytes rest = p.start(cc("dfrm"), FlagRequest, ++p.request);
        addParam(rest, ",sbf", "=sbf", Bytes(1u << 25));   // more than the session may keep
        p.send(rest);
        p.settle();
        assert(p.of(p.given).error);
        const int64_t next = p.give(avc(false));
        p.settle();
        assert(p.of(next).dropped == lostKey && decoded(next) == !lostKey);
        p.end();
    }
    vt_host_lost_frame = 0;
}

// --- The pool surfaces kept ready (kern.opd2515.vt_keep) ---
static void frames(Player &p, int n, uint8_t last = LastPlain) {
    for (int i = 0; i < n; ++i) p.give(vp9(false, last));
    p.settle();
}
static void waitIdleGone(unsigned ms) {
    for (unsigned waited = 0; vt_host_kept.idleBytes && waited < ms; waited += 5) IOSleep(5);
    assert(!vt_host_kept.idleBytes);
}
static void testKeep() {
    // Off: nothing of the table's; on: made ready once each, and every picture where the player looks (the device model's check).
    for (const uint32_t on : {0u, 1u}) {
        vt_host_keep = on;
        Player p("vp09");
        p.give(vp9(true));
        frames(p, 300);
        for (int64_t f = 1; f <= p.given; ++f) assert(!p.of(f).error && !p.of(f).dropped);
        if (on) assert(gDevice.maps == 12 && vt_host_kept.misses == 12 && vt_host_kept.hits > 280 && gDevice.lent > 300);
        else assert(!gDevice.maps && !gDevice.lent && !vt_host_kept.hits && !vt_host_kept.misses);
        p.end();
    }
    // Switched while it runs, and memory short: the idle ones go with the next picture, or without one within a second.
    {
        vt_host_keep = 0;
        Player p("vp09");
        p.give(vp9(true));
        for (int round = 0; round < 6; ++round) {
            vt_host_keep = 1;
            frames(p, 40);
            assert(vt_host_kept.idleBytes);
            if (round & 1) memorystatus_vm_pressure_level = 1; else vt_host_keep = 0;
            const uint32_t hits = vt_host_kept.hits;
            if (round < 4) {
                frames(p, 20);
                IOSleep(5);   // the worker's last take
                assert(!vt_host_kept.idleBytes && vt_host_kept.hits <= hits + 1);
            } else {
                waitIdleGone(1200);
            }
            assert(vt_host_kept.tight);
            memorystatus_vm_pressure_level = 0;
        }
        assert(gDevice.opens == 1);
        p.end();
    }
    // Paused: the idle ones go after a second, what the slots have stays, and it goes on.
    {
        vt_host_keep = 1;
        Player p("vp09");
        p.give(vp9(true));
        frames(p, 40);
        assert(vt_host_kept.idleBytes);
        IOSleep(500);
        assert(vt_host_kept.idleBytes);
        waitIdleGone(700);
        for (unsigned waited = 0; wiredPages() != 6 * bytesOf(1) / 4096 && waited < 1000; ++waited) IOSleep(1);   // the last one's release
        assert(p.session()->open && gDevice.opens == 1 && wiredPages() == 6 * bytesOf(1) / 4096);
        frames(p, 40);
        assert(vt_host_kept.idleBytes && gDevice.opens == 1);
        p.end();
    }
    // Many frames given at once, which the device takes longer over than a second: no pause, the idle ones stay from picture to picture.
    {
        Player p("vp09");
        p.give(vp9(true));
        frames(p, 40);
        { std::lock_guard<std::recursive_mutex> guard(gDevice.lock); gDevice.stalled = true; }
        for (int i = 0; i < 3; ++i) p.give(vp9(false));
        waitIdleGone(1300);
        { std::lock_guard<std::recursive_mutex> guard(gDevice.lock); gDevice.stalled = false; }
        pump();
        p.settle();
        IOSleep(100);
        assert(vt_host_kept.idleBytes);
        waitIdleGone(1200);
        p.end();
    }
    // Other memory behind a surface that the player has: never the old one (the device model's check).
    {
        Player p("vp09");
        p.give(vp9(true));
        for (uint32_t i = 0; i < 60; ++i) {
            frames(p, 3);
            std::lock_guard<std::mutex> guard(p.lock);
            std::lock_guard<std::recursive_mutex> hold(gMemoryLock);
            gMemory[p.shown.back()] = 1000 + i;
        }
        frames(p, 12);
        assert(vt_host_kept.changed > 20 && vt_host_kept.hits > 60);
        p.end();
    }
    // More surfaces than the host knows at once: a kept one's reference goes after its memory (the surface client's check).
    {
        Player p("vp09", 90);
        p.give(vp9(true));
        frames(p, 400);
        assert(gLookedUp.size() <= 50 && vt_host_kept.expired + vt_host_kept.evicted > 300);
        for (int64_t f = 1; f <= p.given; ++f) assert(!p.of(f).error && !p.of(f).dropped);
        p.end();
    }
    // One kept that does not come again, and after it only surfaces that cannot be: the table has no need of its place.
    {
        gScattered = 10;
        Player p("vp09", 90, 9);
        p.give(vp9(true));
        frames(p, 80);
        assert(vt_host_kept.scattered > 70 && !vt_host_kept.evicted && vt_host_kept.expired == 1);
        p.end();
        gScattered = Surfaces;
    }
    // The device out of addresses: the idle ones go for it, and if that is not enough the picture's surface is made ready for it alone.
    {
        Player p("vp09");
        p.give(vp9(true));
        frames(p, 4);
        gDevice.failMaps = 1;
        frames(p, 20);
        gDevice.failMaps = 100;
        { std::lock_guard<std::mutex> guard(p.lock); for (const uint32_t id : p.pool) gMemory[id] += 500; }
        frames(p, 40);
        assert(vt_host_kept.refused);
        gDevice.failMaps = 0;
        frames(p, 40);
        for (int64_t f = 1; f <= p.given; ++f) assert(!p.of(f).error && !p.of(f).dropped);
        p.end();
    }
    // Another picture size inside the stream: none of the old pool's is left once the new CAPTURE queue is there. A device that does
    // not stop: every one stays wired and mapped until the device session is closed.
    for (const int refused : {0, 1}) {
        Player p("vp09");
        p.give(vp9(true));
        frames(p, 40);
        gDevice.failStreamoff = refused;
        const uint32_t errors = vt_host_errors;
        p.give(vp9(true, LastLarger));
        frames(p, 30, LastLarger);
        if (refused) {
            assert(!gDevice.failStreamoff && p.of(p.given).dropped);   // up to the next key frame
        } else {
            assert(!p.of(p.given).dropped && gDevice.opens == 1 && vt_host_errors == errors);
            std::lock_guard<std::recursive_mutex> hold(gMemoryLock);
            for (uint32_t id = 1; id <= 12; ++id) if (gLookedUp.count(id)) expectUnwired(id);
        }
        p.end();
    }
    // The pool gives out before every slot has one: a session that copies, and nothing kept.
    {
        Player p("vp09");
        p.failDbuf = 3;
        p.give(vp9(true));
        p.settle();
        assert(!p.session()->direct && !vt_host_kept.idleBytes && gDevice.maps == 3 && gDevice.unmaps == 3 && !gDevice.lent);
        p.end();
    }
    // Ended at any moment.
    for (int n = 0; n < 40; ++n) {
        Player p("vp09");
        p.give(vp9(true));
        for (int i = 0; i < n; ++i) p.give(vp9(false));
        p.end();
    }
    vt_host_keep = 1;
}

static void testFailedStopDeadline() {
    // The worker asks twice, once to leave the wait and once to release the device.
    auto *s = new Session();
    s->lock = IOLockAlloc();
    s->evict = s->captureStreaming = true;
    s->decodeOrder = false;
    s->pendingFrames = 1;
    gDevice.failStop = true;
    const unsigned errors = vt_host_errors;
    IOLockLock(s->lock);
    assert(evictNow(s) && !s->draining && !gDevice.failStop);
    assert(s->eventHead == s->eventTail && evictNow(s));
    assert(vt_host_errors == errors + 1 && vt_host_error_stage == 57);
    IOLockUnlock(s->lock);
    IOLockFree(s->lock);
    delete s;
}

static void testRetiredDecoder() {
    Player p("vp09", 32);
    auto picture = [&] {
        const auto frame = p.give(vp9(true));
        p.settle();
        assert(decoded(frame) && !p.of(frame).error && !p.of(frame).dropped);
    };
    picture();
    enum class Close { Finish, Evict, Invalidate };
    for (Close reason : {Close::Finish, Close::Evict, Close::Invalidate}) {
        {
            std::lock_guard<std::recursive_mutex> guard(gDevice.lock);
            gDevice.errorOnStreamoff = true;
        }
        Session *s = p.session();
        if (reason != Close::Evict) {
            const uint32_t command = reason == Close::Finish ? cc("dfin") : cc("dinv");
            assert(!p.ask(p.start(command, FlagRequest, ++p.request), command));
        }
        IOLockLock(s->lock);
        if (reason == Close::Evict) {
            s->evict = true;
            IOLockWakeup(s->lock, &s->events, false);
        }
        const uint64_t deadline = mach_absolute_time() + millisecondsToAbsolute(3000);
        while (s->workerRunning && mach_absolute_time() < deadline)
            IOLockSleepDeadline(s->lock, &s->workerRunning, deadline, THREAD_UNINT);
        assert(!s->workerRunning && !s->open && s->eventHead == s->eventTail);
        IOLockUnlock(s->lock);
        assert(!gDevice.errorOnStreamoff && !wiredPages() && gDevice.maps == gDevice.unmaps);
        if (reason == Close::Invalidate) p.begin();
        picture();
    }
    assert(gDevice.opens == 4);
    p.end();
}

int main() {
    assert(vt_host_keep == 1);  // kern.opd2515.vt_keep is on from boot, so the other tests run as the tablet does
    testLostFrame();
    testKeep();
    testFailedStopDeadline();
    testRetiredDecoder();
    puts("vt_host_host_test: PASS");
}
