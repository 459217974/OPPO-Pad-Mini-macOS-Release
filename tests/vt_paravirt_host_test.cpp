// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Host test of the user client of qcom_iris/kernel/VtParavirt.cpp: the whole file, with the host's side (VtHost.cpp) a model. The
// connection is closed while a call of another process is inside (the process that opened it ended, iokit_task_terminate): the host
// is not closed under that call, and the calls after the close neither reach the host nor map memory into the process that is gone.
#undef NDEBUG
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>

#include "../board/opd2515/package/qcom_iris/kernel/VtParavirt.cpp"

static OpdTask gOpener, gKernel;
task_t kernel_task = &gKernel;
sysctl_oid_list sysctl__kern_children;
kmod_info_t g_kernel_kmod_info;
extern "C" int proc_selfpid(void) { return 1; }

// --- The host's side: one per connection. A message waits `holdMs` inside, so that a close can come meanwhile. ---
struct Host {
    void *transport;
    bool (*send)(void *, const uint8_t *, uint32_t);
    std::atomic<int> inside{0};
    std::atomic<bool> open{true};
    std::atomic<int> messages{0};
};
static std::atomic<bool> gEntered{false};
static std::atomic<int> gHoldMs{0};
static std::atomic<bool> gSendInside{false};
static std::atomic<int> gSendResult{-1};
extern "C" void *vt_host_client_open(void *transport, bool (*send)(void *, const uint8_t *, uint32_t), task_t, int) {
    Host *h = new Host;
    h->transport = transport;
    h->send = send;
    return h;
}
extern "C" bool vt_host_available(void) { return true; }
extern "C" void vt_host_client_close(void *p) {
    if (!p) return;
    Host *h = static_cast<Host *>(p);
    assert(h->inside == 0);   // closed under a call: its sessions freed while it uses them
    h->open = false;
}
extern "C" int vt_host_message(void *p, const uint8_t *, uint32_t, const uint32_t *, unsigned) {
    Host *h = static_cast<Host *>(p);
    assert(h->open);
    ++h->inside;
    ++h->messages;
    gEntered = true;
    if (gSendInside) {
        const uint8_t reply[64] = {};
        gSendResult = h->send(h->transport, reply, sizeof reply) ? 1 : 0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(gHoldMs.load()));
    assert(h->open);
    --h->inside;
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

// A message inside, the connection closed meanwhile: the close waits for it; then no call gets through.
static void testCloseUnderCall() {
    Client *c = openClient();
    Host *h = static_cast<Host *>(c->host);
    assert(call(c, 0, {0x4000}) == kIOReturnSuccess && gOpener.mappings == 2);
    gEntered = false;
    gHoldMs = 50;
    std::thread other([c] { assert(call(c, 3, {HeaderBytes}, 1) == kIOReturnSuccess); });
    while (!gEntered) std::this_thread::yield();
    assert(c->clientClose() == kIOReturnSuccess);
    other.join();
    assert(!h->open && h->messages == 1 && !c->host);

    const uint32_t late = vt_paravirt_late;
    assert(call(c, 0, {1 << 20}) == kIOReturnNotAttached);   // would map a larger send buffer into the opener
    assert(gOpener.mappings == 2);
    assert(call(c, 3, {HeaderBytes}, 1) == kIOReturnNotAttached && h->messages == 1);
    assert(c->registerNotificationPort(1, 0, 0) == kIOReturnNotAttached);
    assert(vt_paravirt_late == late + 3);
    assert(call(c, 4, {}) == kIOReturnSuccess);   // "the queue was drained" takes no part in the close
    c->release();
    assert(gOpener.mappings == 0);
    delete h;
}

// A call inside waits for room in the queue: the close ends the wait, long before the 200 ms a full queue is waited for.
static void testCloseEndsWaitForRoom() {
    Client *c = openClient();
    Host *h = static_cast<Host *>(c->host);
    assert(call(c, 0, {0x4000}) == kIOReturnSuccess);
    c->queue->room = 0;
    gEntered = false;
    gHoldMs = 0;
    gSendInside = true;
    gSendResult = -1;
    std::thread other([c] { assert(call(c, 3, {HeaderBytes}, 1) == kIOReturnSuccess); });
    while (!gEntered) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto start = std::chrono::steady_clock::now();
    assert(c->clientClose() == kIOReturnSuccess);
    const auto took = std::chrono::steady_clock::now() - start;
    other.join();
    gSendInside = false;
    assert(gSendResult == 0 && took < std::chrono::milliseconds(150));
    c->release();
    delete h;
}

// A reply can arrive between the last dequeue and selector 4. A full port can lose the first announcement.
static void testUnreadAtDrain() {
    Client *c = openClient();
    Host *h = static_cast<Host *>(c->host);
    assert(call(c, 4, {}) == kIOReturnSuccess);
    IOMemoryDescriptor::failMap = true;
    assert(call(c, 0, {0x4000}) == kIOReturnNoMemory && !c->queue && gOpener.mappings == 0);
    IOMemoryDescriptor::failMap = false;
    assert(c->registerNotificationPort(1, 0, 0) == kIOReturnSuccess);
    auto *q = c->queue;
    assert(q && call(c, 4, {}) == kIOReturnSuccess && q->notifications == 0u);
    q->positions.tail = 64u;
    assert(call(c, 4, {}) == kIOReturnSuccess && q->notifications == 1u);
    q->positions.head = 64u;
    assert(call(c, 4, {}) == kIOReturnSuccess && q->notifications == 1u);
    q->positions.tail = 16u; // wrapped, still unread
    assert(call(c, 4, {}) == kIOReturnSuccess && q->notifications == 2u);
    assert(c->clientClose() == kIOReturnSuccess);
    assert(call(c, 4, {}) == kIOReturnSuccess && q->notifications == 2u);
    c->release();
    assert(gOpener.mappings == 0);
    delete h;
}

int main() {
    testUnreadAtDrain();
    testCloseUnderCall();
    testCloseEndsWaitForRoom();
    std::printf("PASS: vt_paravirt_host_test (a close under a call of another process waits for it; late calls refused, nothing mapped)\n");
    return 0;
}
