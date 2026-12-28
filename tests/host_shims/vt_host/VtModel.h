// SPDX-License-Identifier: BSD-2-Clause-Patent
// The two sides of qcom_iris/kernel/VtHost.cpp for its host tests: a decoder device (IrisMedia.h) and the guest, a model of what is known of
// VideoToolbox: it waits for every frame it gave until that one is handed over (Demt), and takes none any more once a close is answered.
// The stream is HEVC Main 10 in five temporal layers, 240 pictures a second, one sync sample at each start.
#pragma once
#undef NDEBUG
#include <assert.h>
#include <atomic>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include "VtHostKernel.h"
#include "VtWire.h"
#include "IrisMedia.h"
#include "QcomIrisAv1.h"

struct QcomIrisBuffer;
using namespace vtwire;

extern "C" {
void *vt_host_client_open(void *transport, bool (*send)(void *, const uint8_t *, uint32_t), task_t task, int pid);
void vt_host_client_close(void *host);
int vt_host_message(void *host, const uint8_t *m, uint32_t n, const uint32_t *surfaces, unsigned surfaceCount);
int proc_selfpid(void) { return 1; }
unsigned int memorystatus_vm_pressure_level = 0;
ipc_space_t get_task_ipcspace(task_t) { return nullptr; }
vm_map_t get_task_map(task_t) { return nullptr; }
kern_return_t vm_map_region_recurse_64(vm_map_t, uint64_t *, uint64_t *, natural_t *, vm_region_submap_info_64_t, mach_msg_type_number_t *) { return KERN_FAILURE; }
kern_return_t mach_port_deallocate(ipc_space_t, mach_port_name_t) { return KERN_SUCCESS; }
}

// --- The device (IrisMedia.h) ---------------------------------------------------------------------------------------------------------
// It reads the header out of a stream's first buffer, then asks for the CAPTURE queue. Every picture comes back flagged as not decoded: the
// guest's surfaces are not part of these tests.
namespace {
enum : uint32_t { GFmt = 4, SFmt = 5, Querybuf = 9, SCtrl = 28, EnumFramesizes = 74, DecoderCmd = 96, Capture = 9, Output = 10 };
enum : int { Enomem = 12, Einval = 22 };
struct Buffer { uint32_t index, type, bytesused, flags, field, pad; int64_t sec; uint32_t more[14], used, length, rest[14]; };
static_assert(sizeof(Buffer) == 88 + 64);
struct Stream {
    uint32_t width = 0, height = 0, inside = 0;
    bool read = false, wentOn = false, stuck = false, draining = false, stopped = false;
    std::vector<Buffer> kept, inputs;
};
std::recursive_mutex gDevice;
std::map<uint32_t, Stream> gOpen;
std::vector<std::pair<int64_t, unsigned>> gFed;   // the frames the device was given, with their temporal layers
bool gHolds;                              // it takes the pictures and gives none back
bool gDisplayOrder;                       // it has no display delay control
bool gStopHangs;                          // a drain it begins and never ends
bool gStopWaits;                          // one it begins ends with endStops
unsigned gStops;                          // drains asked for
unsigned gCutShort;                       // sessions closed during one
unsigned gBackTakes;                      // microseconds to take a buffer for a picture back
bool gKeepsInputs;                        // the buffers of the compressed pictures are not given back (sendInputs)
unsigned gSlow;                           // milliseconds for a picture, one after the other, on threads of the device's own
bool gKeepsBack;                          // the last two pictures stay inside till a drain, as in display order
unsigned gOpenings;                       // sessions opened
constexpr uint32_t InputBytes = 4096;     // a buffer for a compressed picture
void (*gSink)(void *, const uint8_t *, uint32_t);
void *gSinkContext;

void tell(uint32_t kind, uint32_t session, const void *body, uint32_t size) {
    uint8_t e[8 + sizeof(Buffer)] = {};
    memcpy(e, &kind, 4);
    memcpy(e + 4, &session, 4);
    if (size) memcpy(e + 8, body, size);
    gSink(gSinkContext, e, 8 + size);
}
void giveBack(uint32_t session, Buffer b, uint32_t flags) {
    b.type = Capture; b.index = 0; b.flags = flags; b.used = 0;
    tell(1, session, &b, sizeof b);
}
void sendInputs() {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    gKeepsInputs = false;
    for (auto &open : gOpen) {
        for (Buffer &b : open.second.inputs) tell(1, open.first, &b, sizeof b);
        open.second.inputs.clear();
    }
}
// The end of a drain: the pictures kept back, and an empty buffer marked as the last.
void endStop(uint32_t session, Stream &s) {
    s.draining = false;
    for (const Buffer &b : s.kept) giveBack(session, b, 0x40);
    s.kept.clear();
    giveBack(session, {}, 0x100000);
    const uint32_t eos = 2;
    tell(2, session, &eos, 4);
}
void endStops() {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    for (auto &open : gOpen) if (open.second.draining) endStop(open.first, open.second);
}
// The frame the device was given last, -1 for none.
int64_t lastFed() { std::lock_guard<std::recursive_mutex> l(gDevice); return gFed.empty() ? -1 : gFed.back().first; }
// Whether the device was given each frame of [from, to) once, in order, and nothing else since `at` (gFed's size then).
size_t fed() { std::lock_guard<std::recursive_mutex> l(gDevice); return gFed.size(); }
bool fedOnce(size_t at, int64_t from, int64_t to) {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    if (gFed.size() - at != size_t(to - from)) return false;
    for (int64_t n = from; n < to; ++n) if (gFed[at + size_t(n - from)].first != n) return false;
    return true;
}
unsigned stops() { std::lock_guard<std::recursive_mutex> l(gDevice); return gStops; }
size_t openSessions() { std::lock_guard<std::recursive_mutex> l(gDevice); return gOpen.size(); }
}
volatile uint32_t qcom_iris_av1_switches[QcomIrisAv1Switches] = QCOM_IRIS_AV1_DEFAULTS;
struct qcom_iris_av1_record qcom_iris_av1_records[QCOM_IRIS_AV1_RECORDS];
volatile uint32_t qcom_iris_av1_record_count;
unsigned iris_media_devices(void) { return 2; }
bool iris_media_is_up(unsigned) { return true; }
const char *iris_media_card(unsigned device) { return device ? "iris encoder" : "iris decoder"; }
void iris_media_set_sink(unsigned device, void (*sink)(void *, const uint8_t *, uint32_t), void *context) {
    if (!device) { gSink = sink; gSinkContext = context; }   // the encoder is given no picture here
}
int iris_media_open(unsigned, uint32_t *session) {
    static uint32_t next;
    std::lock_guard<std::recursive_mutex> l(gDevice);
    gOpen[*session = ++next] = {};
    ++gOpenings;
    return 0;
}
int iris_media_close(unsigned, uint32_t session) {
    usleep(20000);   // the firmware's answer, with the device's lock let go
    std::lock_guard<std::recursive_mutex> l(gDevice);
    const auto open = gOpen.find(session);
    if (open == gOpen.end()) return Einval;
    gCutShort += open->second.draining;
    gOpen.erase(open);
    return 0;
}
int iris_media_ioctl(unsigned, uint32_t session, uint32_t code, void *payload, uint32_t, uint32_t) {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    Stream &s = gOpen.at(session);
    uint32_t *w = static_cast<uint32_t *>(payload);
    if (code == SFmt) {
        s.width = w[2];
        s.height = w[3];
    } else if (code == GFmt) {
        if (!s.read) return Einval;   // IrisMedia.cpp: not before the firmware has told the pictures' size
        w[2] = s.width; w[3] = s.height; w[4] = cc("010P");
    } else if (code == Querybuf) {
        static_cast<Buffer *>(payload)->length = InputBytes;
    } else if (code == SCtrl && gDisplayOrder) {
        return Einval;
    } else if (code == DecoderCmd && w[0] == 1 && ++gStops && gStopHangs) {
        s.draining = true;
    } else if (code == DecoderCmd && gKeepsBack) {
        s.wentOn = !w[0];
        s.stopped = s.draining = w[0];
        if (w[0] && !gStopWaits && !s.stuck) endStop(session, s);
    } else if (code == EnumFramesizes) {
        return Einval;   // it does not say
    }
    return 0;
}
static int queued(uint32_t session, void *buffer, IOMemoryDescriptor *memory) {
    Buffer b = *static_cast<Buffer *>(buffer);
    if (b.type == Capture && gBackTakes) usleep(gBackTakes);
    std::lock_guard<std::recursive_mutex> l(gDevice);
    Stream &s = gOpen.at(session);
    if (b.type != Output) return 0;
    const uint8_t *bytes = static_cast<const uint8_t *>(static_cast<IOBufferMemoryDescriptor *>(memory)->getBytesNoCopy());
    gFed.push_back({b.sec, (bytes[5] & 7u) - 1u});   // the NAL unit's header, after its start code
    if (!s.read) { const uint32_t change = 5; tell(2, session, &change, 4); s.read = true; }
    if (gKeepsInputs) s.inputs.push_back(b);
    else tell(1, session, &b, sizeof b);
    if (gKeepsBack) {   // the tablet's firmware: told to go on after a drain, it has too few buffers left for a stream that begins anew
        s.stuck |= s.stopped || (s.wentOn && bytes[4] >> 1 == 19);   // not told to go on: nothing comes any more
        s.wentOn = false;
        s.kept.push_back(b);
        for (; !s.stuck && s.kept.size() > 2; s.kept.erase(s.kept.begin())) giveBack(session, s.kept[0], 0x40);
        return 0;
    }
    if (gSlow) {
        std::thread([session, b, us = ++s.inside * gSlow * 1000] {
            usleep(us);
            std::lock_guard<std::recursive_mutex> l(gDevice);
            if (gOpen.count(session)) { --gOpen[session].inside; giveBack(session, b, 0x40); }
        }).detach();
        return 0;
    }
    if (!gHolds) giveBack(session, b, 0x40);
    return 0;
}
int iris_media_qbuf(unsigned, uint32_t session, void *buffer, IOMemoryDescriptor *memory) { return queued(session, buffer, memory); }
// The same for a VtHost.cpp that keeps the surfaces' mappings and lends them.
int iris_media_qbuf(unsigned, uint32_t session, void *buffer, IOMemoryDescriptor *memory, const QcomIrisBuffer *) { return queued(session, buffer, memory); }
int iris_media_map(unsigned, IOMemoryDescriptor *, uint64_t, QcomIrisBuffer **) { return Enomem; }
void iris_media_unmap(QcomIrisBuffer *) {}

// --- The guest --------------------------------------------------------------------------------------------------------------------------
namespace {
std::vector<uint8_t> atom(uint32_t type, std::vector<uint8_t> body) {
    std::vector<uint8_t> a(8);
    put32(a.data(), uint32_t(body.size() + 8));
    put32(a.data() + 4, type);
    a.insert(a.end(), body.begin(), body.end());
    return a;
}

struct Guest {
    void *host;
    std::mutex lock;
    std::map<uint64_t, int32_t> answers;   // request -> error
    std::map<uint64_t, size_t> handedBefore;   // request -> how many frames were handed over when it was answered
    size_t sent = 0, startBytes = 0;       // the last message's bytes, the last dsta's
    std::map<int64_t, std::vector<int32_t>> handedOver;   // frame -> the errors of its Demts
    bool saysTimes = true;                                     // false: the samples say no time (ffmpeg)
    uint64_t request = 0;
    std::vector<uint8_t> sets;   // the hvcC's arrays of parameter sets, one
    std::atomic<bool> busy{false}, closed{false};   // busy: Demts wait in `later` till work(); closed: the dinv is answered
    std::atomic<int64_t> busyFrom{INT64_MIN};       // those of the frames from this one on
    std::vector<std::vector<uint8_t>> later;
    std::atomic<bool> stalls{false}, stalled{false};   // the first answer to a dinv does not get across till `stalls` ends
    std::recursive_mutex turn;                      // one message to the host at a time (VtParavirt.cpp)
    explicit Guest(int pid = 1) : host(vt_host_client_open(this, take, nullptr, pid)) { assert(host); }
    ~Guest() { vt_host_client_close(host); }

    static bool take(void *self, const uint8_t *m, uint32_t n) {
        Guest &g = *static_cast<Guest *>(self);
        Header h;
        int32_t error = 0;
        int64_t frame = -1;
        assert(header(m, n, h));
        if (h.type == cc("dinv") && g.stalls && !g.stalled.exchange(true)) while (g.stalls) usleep(1000);
        paramS32(m, n, cc(",err"), error);
        if (g.busy && h.type == cc("Demt") && paramS64(m, n, cc(",frm"), frame) && frame >= g.busyFrom) {   // its own thread takes it later
            std::lock_guard<std::mutex> l(g.lock);
            g.later.emplace_back(m, m + n);
            return true;
        }
        if (h.type == cc("Demt")) {
            assert(paramS64(m, n, cc(",frm"), frame));
            if (g.closed) return true;   // no picture is taken any more
            std::lock_guard<std::mutex> l(g.lock);
            g.handedOver[frame].push_back(error);
        } else if (h.type == cc("dsta") || h.type == cc("dfrm") || h.type == cc("dfin") || h.type == cc("dinv") || h.type == cc("esta") || h.type == cc("einv")) {
            std::lock_guard<std::mutex> l(g.lock);
            assert(!g.answers.count(h.request));
            g.answers[h.request] = error;
            g.handedBefore[h.request] = g.handedOver.size();
            if (g.busy && h.type == cc("dinv")) g.closed = true;
        }
        if (h.type == cc("Demt") || h.type == cc("Dbuf")) {   // answered; no pixel buffer: the pictures go into buffers of the host's own
            uint8_t answer[HeaderBytes + 32];
            Writer w(answer, sizeof answer);
            w.header(h.type, FlagGuestReply, h.uuid, h.request);
            w.s32(cc(",err"), h.type == cc("Dbuf") ? -12904 : 0);
            vt_host_message(g.host, answer, w.size(), nullptr, 0);
        }
        return true;
    }
    void work() {
        std::vector<std::vector<uint8_t>> all;
        { std::lock_guard<std::mutex> l(lock); all.swap(later); }
        busy = false;
        for (const auto &m : all) take(this, m.data(), uint32_t(m.size()));
    }
    bool waiting(size_t demts) {
        for (unsigned ms = 0; ms < 1500; ++ms, usleep(1000)) { std::lock_guard<std::mutex> l(lock); if (later.size() == demts) return true; }
        return false;
    }
    uint64_t send(uint8_t id, uint32_t type, const std::vector<std::pair<uint32_t, std::vector<uint8_t>>> &params) {
        uint8_t uuid[16] = {id}, head[HeaderBytes];
        Writer w(head, sizeof head);
        w.header(type, FlagRequest, uuid, ++request);
        std::vector<uint8_t> m(head, head + sizeof head);
        for (const auto &p : params) {
            std::vector<uint8_t> body(8);
            put32(body.data(), p.first);
            put32(body.data() + 4, p.first == cc(",frm") ? cc("=s64") : cc("=s32"));
            body.insert(body.end(), p.second.begin(), p.second.end());
            const std::vector<uint8_t> a = atom(cc("para"), body);
            m.insert(m.end(), a.begin(), a.end());
        }
        sent = m.size();
        std::lock_guard<std::recursive_mutex> l(turn);
        vt_host_message(host, m.data(), uint32_t(m.size()), nullptr, 0);
        return request;
    }
    // A session of `id`; what VideoToolbox is told: 0, or it decodes in software.
    int32_t start(uint8_t id, uint32_t width, uint32_t height, uint32_t coded = cc("hvc1")) {
        std::vector<uint8_t> hvcC(23), codec(4), d(78);
        hvcC[16] = 0xfd; hvcC[17] = hvcC[18] = 0xfa;   // 4:2:0, 10 bits
        hvcC[21] = 5 << 3 | 3;                         // five temporal layers, lengths of 4 bytes
        hvcC[22] = !sets.empty();
        hvcC.insert(hvcC.end(), sets.begin(), sets.end());
        d[24] = uint8_t(width >> 8); d[25] = uint8_t(width); d[26] = uint8_t(height >> 8); d[27] = uint8_t(height);
        const std::vector<uint8_t> extension = coded == cc("av01") ? atom(cc("av1C"), {0x81, 0, 0x4c, 0}) : atom(cc("hvcC"), hvcC);
        d.insert(d.end(), extension.begin(), extension.end());
        put32(codec.data(), coded);
        send(id, cc("+dec"), {{cc(",cod"), codec}});
        const uint64_t r = send(id, cc("dsta"), {{cc(",fds"), atom(coded, d)}});
        startBytes = sent;
        std::lock_guard<std::mutex> l(lock);
        return answers.at(r);
    }
    // Picture `n` of the wallpaper, in decode order's simplest form: each group of 16 (4.17 ms apart) with its layers 0, 1, 2, 3, 4.
    static unsigned layer(int64_t n) { const unsigned at = n % 16; return !at ? 0 : at == 8 ? 1 : !(at % 4) ? 2 : !(at % 2) ? 3 : 4; }
    uint64_t give(uint8_t id, int64_t frame, int64_t n, bool sync, bool asynchronous = true, uint32_t bytes = 16, int64_t time = INT64_MIN) {
        std::vector<uint8_t> number(8), flags(4), nal(bytes), times(72);
        put64(number.data(), uint64_t(frame));
        put32(flags.data(), asynchronous);   // kVTDecodeFrame_EnableAsynchronousDecompression
        put32(nal.data(), bytes - 4);
        nal[4] = uint8_t((sync ? 19 : 1) << 1);
        nal[5] = uint8_t(layer(n) + 1);
        const int64_t value = time == INT64_MIN ? n : time;   // in 1/240 s
        const int32_t scale = 240;
        const uint32_t valid = saysTimes;
        memcpy(times.data() + 24, &value, 8);
        memcpy(times.data() + 32, &scale, 4);
        memcpy(times.data() + 36, &valid, 4);
        std::vector<uint8_t> body = atom(cc("stia"), times), data = atom(cc("sdat"), nal);
        body.insert(body.end(), data.begin(), data.end());
        return send(id, cc("dfrm"), {{cc(",frm"), number}, {cc(",dfl"), flags}, {cc(",sbf"), atom(cc("sbuf"), body)}});
    }
    void end(uint8_t id) { send(id, cc("dinv"), {}); send(id, cc("-dec"), {}); }
    // Whether each frame of [from, to) was handed over within two seconds, once, with `error` or as one of a layer that is left out.
    bool handed(int64_t from, int64_t to, int32_t error) {
        for (unsigned ms = 0; ms < 2000; ++ms, usleep(1000)) {
            std::lock_guard<std::mutex> l(lock);
            int64_t n = from;
            while (n < to && handedOver.count(n) && handedOver[n].size() == 1 && (handedOver[n][0] == error || (layer(n) > 1 && !handedOver[n][0]))) ++n;
            if (n == to) return true;
        }
        return false;
    }
    bool answered(uint64_t r, int32_t error) { std::lock_guard<std::mutex> l(lock); return answers.count(r) && answers[r] == error; }
    bool soon(uint64_t r, int32_t error) {
        for (unsigned ms = 0; ms < 2000; ++ms, usleep(1000)) if (answered(r, error)) return true;
        return false;
    }
};

bool closed(size_t left) {
    for (unsigned ms = 0; ms < 2000; ++ms, usleep(1000)) if (openSessions() == left) return true;
    return false;
}

void ahead(uint64_t ms) { opdHostClockAhead += ms * 1000000; }
}
