// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Gate C host test (ASan+UBSan) of the user client of qcom_iris/kernel/VtParavirt.cpp: the whole file, its kernel in
// tests/host_shims_vtpv, the host's side (VtHost.cpp) a model that keeps the IOSurface IDs each connection's messages hand it.
// Two processes send a message at once (an export's decoder and encoder): each connection holds only its own lock, so both
// calls are inside message() together. The test holds them at the capture lock, after each has recorded its message and before
// either has handed it to the host. Each host must get the IDs of its own call, and each message must have a record of its own.
// One message is also held there while another connection sends LogEntries messages, so that its record is written over: the
// held one must still reach its host with its own IDs. Then the edges of the ID list, one message at a time.
#undef NDEBUG
#include <atomic>
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <thread>

#include "../board/opd2515/package/qcom_iris/kernel/VtParavirt.cpp"

static OpdTask gOpener, gKernel;
task_t kernel_task = &gKernel;
sysctl_oid_list sysctl__kern_children;
kmod_info_t g_kernel_kmod_info;
static thread_local int tPid = 1;
extern "C" int proc_selfpid(void) { return tPid; }

static int gFailures;
#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            std::printf("FAIL: %s:%d: %s: ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                       \
            std::printf("\n");                                              \
            ++gFailures;                                                    \
        }                                                                   \
    } while (0)

// --- The host's side: one per connection; it keeps the surfaces of the last message it was handed. ---
struct Host {
    std::atomic<int> messages{0};
    uint32_t surfaces[MaxSurfaces];
    unsigned surfaceCount;
};
extern "C" void *vt_host_client_open(void *, bool (*)(void *, const uint8_t *, uint32_t), task_t, int) { return new Host; }
extern "C" bool vt_host_available(void) { return true; }
extern "C" void vt_host_client_close(void *) {}
extern "C" int vt_host_message(void *p, const uint8_t *, uint32_t, const uint32_t *surfaces, unsigned count) {
    Host *h = static_cast<Host *>(p);
    h->surfaceCount = count;
    for (unsigned i = 0; i < count && i < MaxSurfaces; ++i) h->surfaces[i] = surfaces[i];
    ++h->messages;
    return 0;
}

using Client = AppleVideoToolboxParavirtualizationUserClient;
static Client *openClient() {
    Client *c = new Client;
    assert(c->initWithTask(&gOpener, nullptr, 0, nullptr) && c->start(nullptr));
    return c;
}
static IOReturn call(Client *c, uint32_t selector, std::initializer_list<uint64_t> in, uint32_t outCount = 3) {
    uint64_t scalars[8] = {}, out[3] = {};
    unsigned n = 0;
    for (uint64_t v : in) scalars[n++] = v;
    IOExternalMethodArguments a = {};
    a.selector = selector;
    a.scalarInput = scalars;
    a.scalarInputCount = n;
    a.scalarOutput = out;
    a.scalarOutputCount = outCount;
    return c->externalMethod(selector, &a, nullptr, nullptr, nullptr);
}
static void waitForWaiters(IOLock *l, int n) {
    while (__atomic_load_n(&l->waiting, __ATOMIC_SEQ_CST) < n) std::this_thread::yield();
}
static void startCapture() {
    capture = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, 0, CaptureEntries * CaptureBytes, 0);
    captureLock = IOLockAlloc();
}
static void stopCapture() {
    OSSafeReleaseNULL(capture);
    IOLockFree(captureLock);
    captureLock = nullptr;
}

static void testConcurrentMessagesKeepTheirSurfaces() {
    startCapture();
    Client *decoder = openClient(), *encoder = openClient();
    assert(call(decoder, 0, {FirstSendBytes}) == kIOReturnSuccess && call(encoder, 0, {FirstSendBytes}) == kIOReturnSuccess);
    constexpr uint32_t DecoderSurface = 0xd1, EncoderSurface = 0xe2;
    const uint32_t before = vt_paravirt_messages;

    IOLockLock(captureLock);
    std::thread first([decoder] {
        tPid = 101;
        assert(call(decoder, 3, {HeaderBytes, DecoderSurface}, 1) == kIOReturnSuccess);
    });
    waitForWaiters(captureLock, 1);
    std::thread second([encoder] {
        tPid = 202;
        assert(call(encoder, 3, {HeaderBytes, EncoderSurface}, 1) == kIOReturnSuccess);
    });
    waitForWaiters(captureLock, 2);
    IOLockUnlock(captureLock);
    first.join();
    second.join();

    Host *d = static_cast<Host *>(decoder->host), *e = static_cast<Host *>(encoder->host);
    CHECK(d->messages == 1 && d->surfaceCount == 1 && d->surfaces[0] == DecoderSurface,
          "the decoder's host got %u surface(s), the first 0x%x (sent 0x%x)", d->surfaceCount, d->surfaces[0], DecoderSurface);
    CHECK(e->messages == 1 && e->surfaceCount == 1 && e->surfaces[0] == EncoderSurface,
          "the encoder's host got %u surface(s), the first 0x%x (sent 0x%x)", e->surfaceCount, e->surfaces[0], EncoderSurface);
    CHECK(vt_paravirt_messages == before + 2, "%u messages counted, 2 sent", vt_paravirt_messages - before);
    const vt_paravirt_record &r0 = vt_paravirt_log[before % LogEntries], &r1 = vt_paravirt_log[(before + 1) % LogEntries];
    CHECK(r0.seq == before && r1.seq == before + 1, "records seq %u and %u, expected %u and %u", r0.seq, r1.seq, before, before + 1);
    CHECK(r0.pid != r1.pid && r0.surfaces[0] == (r0.pid == 101 ? DecoderSurface : EncoderSurface) &&
              r1.surfaces[0] == (r1.pid == 101 ? DecoderSurface : EncoderSurface),
          "records (pid %u, surface 0x%x) and (pid %u, surface 0x%x)", r0.pid, r0.surfaces[0], r1.pid, r1.surfaces[0]);

    decoder->release();
    encoder->release();
    delete d;
    delete e;
    stopCapture();
}

// The thread whose proc_selfpid() is gParkPid waits before it takes the capture lock, till gGo; the other threads pass.
static std::atomic<int> gParkPid{0};
static std::atomic<bool> gParked{false}, gGo{false};
static void parkAtCapture(IOLock *l) {
    if (l != captureLock || tPid != gParkPid) return;
    gParked = true;
    while (!gGo) std::this_thread::yield();
}

// A message held after its record while another connection's LogEntries messages write that record over.
static void testHeldMessageOutlivesItsRecord() {
    startCapture();
    Client *held = openClient(), *other = openClient();
    assert(call(held, 0, {FirstSendBytes}) == kIOReturnSuccess && call(other, 0, {FirstSendBytes}) == kIOReturnSuccess);
    constexpr uint32_t HeldA = 0xa1, HeldB = 0xa2, OtherSurface = 0xb1;
    const uint32_t before = vt_paravirt_messages;

    gParkPid = 303;
    gParked = gGo = false;
    gIOLockWillTake = parkAtCapture;
    std::thread first([held] {
        tPid = 303;
        assert(call(held, 3, {HeaderBytes, HeldA, HeldB}, 1) == kIOReturnSuccess);
    });
    while (!gParked) std::this_thread::yield();
    tPid = 404;
    for (unsigned i = 0; i < LogEntries; ++i) assert(call(other, 3, {HeaderBytes, OtherSurface}, 1) == kIOReturnSuccess);
    const vt_paravirt_record &slot = vt_paravirt_log[before % LogEntries];
    CHECK(slot.seq == before + LogEntries && slot.pid == 404 && slot.surface_count == 1 && slot.surfaces[0] == OtherSurface &&
              slot.surfaces[1] == 0,
          "the held message's record: seq %u pid %u, %u surface(s) 0x%x 0x%x", slot.seq, slot.pid, slot.surface_count,
          slot.surfaces[0], slot.surfaces[1]);
    gGo = true;
    first.join();
    gIOLockWillTake = nullptr;
    tPid = 1;

    Host *h = static_cast<Host *>(held->host), *o = static_cast<Host *>(other->host);
    CHECK(h->messages == 1 && h->surfaceCount == 2 && h->surfaces[0] == HeldA && h->surfaces[1] == HeldB,
          "the held message's host got %u surface(s), 0x%x 0x%x (sent 0x%x 0x%x)", h->surfaceCount, h->surfaces[0],
          h->surfaceCount > 1 ? h->surfaces[1] : 0, HeldA, HeldB);
    CHECK(o->messages == int(LogEntries) && o->surfaceCount == 1 && o->surfaces[0] == OtherSurface,
          "the other host got %d message(s), the last with %u surface(s) 0x%x", o->messages.load(), o->surfaceCount, o->surfaces[0]);
    CHECK(vt_paravirt_messages == before + LogEntries + 1, "%u messages counted, %u sent", vt_paravirt_messages - before,
          LogEntries + 1);

    held->release();
    other->release();
    delete h;
    delete o;
    stopCapture();
}

// The edges of a message's ID list: none, MaxSurfaces, a 0 that ends the list, and more arguments than a message takes.
static void testSurfaceListEdges() {
    struct Case {
        const char *name;
        std::initializer_list<uint64_t> in;
        IOReturn result;
        unsigned count;
        uint32_t ids[MaxSurfaces];
    };
    const Case cases[] = {
        {"no surface", {HeaderBytes}, kIOReturnSuccess, 0, {}},
        {"MaxSurfaces", {HeaderBytes, 1, 2, 3, 4, 5}, kIOReturnSuccess, 5, {1, 2, 3, 4, 5}},
        {"a 0 ends the list", {HeaderBytes, 7, 0, 9}, kIOReturnSuccess, 1, {7}},
        {"more than MaxSurfaces", {HeaderBytes, 1, 2, 3, 4, 5, 6}, kIOReturnBadArgument, 0, {}},
    };
    Client *c = openClient();
    assert(call(c, 0, {FirstSendBytes}) == kIOReturnSuccess);
    Host *h = static_cast<Host *>(c->host);
    for (const Case &t : cases) {
        const uint32_t before = vt_paravirt_messages;
        const int handed = h->messages;
        h->surfaceCount = ~0u;
        const IOReturn result = call(c, 3, t.in, 1);
        CHECK(result == t.result, "%s: result 0x%x, expected 0x%x", t.name, unsigned(result), unsigned(t.result));
        if (t.result != kIOReturnSuccess) {
            CHECK(h->messages == handed && vt_paravirt_messages == before, "%s: refused, yet handed to the host or counted", t.name);
            continue;
        }
        const vt_paravirt_record &r = vt_paravirt_log[before % LogEntries];
        CHECK(h->messages == handed + 1 && h->surfaceCount == t.count, "%s: the host got %u surface(s), expected %u", t.name,
              h->surfaceCount, t.count);
        CHECK(r.seq == before && r.surface_count == t.count, "%s: record seq %u with %u surface(s)", t.name, r.seq, r.surface_count);
        for (unsigned i = 0; i < MaxSurfaces; ++i) {
            if (i < t.count) CHECK(h->surfaces[i] == t.ids[i], "%s: host surface %u is 0x%x, expected 0x%x", t.name, i, h->surfaces[i], t.ids[i]);
            CHECK(r.surfaces[i] == t.ids[i], "%s: record surface %u is 0x%x, expected 0x%x", t.name, i, r.surfaces[i], t.ids[i]);
        }
    }
    c->release();
    delete h;
}

int main() {
    testConcurrentMessagesKeepTheirSurfaces();
    testHeldMessageOutlivesItsRecord();
    testSurfaceListEdges();
    if (gFailures) {
        std::printf("FAIL: vt_paravirt_host_test (%d check(s) failed)\n", gFailures);
        return 1;
    }
    std::printf("PASS: vt_paravirt_host_test (messages at once and a held message whose record is written over keep their own "
                "IOSurface IDs; each message its own record; ID list edges)\n");
    return 0;
}
