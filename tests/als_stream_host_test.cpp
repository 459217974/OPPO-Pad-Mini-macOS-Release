// SPDX-License-Identifier: BSD-2-Clause-Patent
// tests/test_als_stream.py extracts the driver functions. Run queued work only at explicit boundaries.
#include "Opd2515AuxProto.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

using thread_call_param_t = void *;
using thread_call_t = void (*)(void *, void *);
static thread_call_t pending;
static bool setting, screenOff;
static unsigned inlineLocks, inlineSends, sends, failures;
struct IOLock { bool held = false; void (*before)() = nullptr; };
void IOLockLock(IOLock *lock) {
    if (setting) ++inlineLocks;
    if (auto fn = std::exchange(lock->before, nullptr)) fn();
    assert(!lock->held);
    lock->held = true;
}
void IOLockUnlock(IOLock *lock) { assert(lock->held); lock->held = false; }
thread_call_t thread_call_allocate(thread_call_t fn, void *) { return fn; }
bool thread_call_enter(thread_call_t fn) { assert(fn && !pending); pending = fn; return false; }
bool thread_call_enter_delayed(thread_call_t, uint64_t) { std::abort(); }
constexpr unsigned kMicrosecondScale = 1000;
void clock_interval_to_deadline(unsigned, unsigned, uint64_t *) { std::abort(); }
uint64_t nowMs() { return 1000; }
uint64_t mach_absolute_time() { return 1'000'000'000; }
void sm8845_usbcon_printf(const char *, ...) {}
int opd2515_buttons_is_screen_off() { return screenOff; }
static void (*duringReading)();
int opd2515_dpu_get_backlight_pct() {
    if (auto fn = std::exchange(duringReading, nullptr)) fn();
    return 40;
}

using IOReturn = int;
constexpr int kIOReturnSuccess = 0;
struct OSObject {};
struct OSNumber : OSObject {
    uint32_t value;
    uint32_t unsigned32BitValue() const { return value; }
};
struct OSDictionary : OSObject {
    OSNumber interval;
    OSObject *getObject(const char *key) { assert(!std::strcmp(key, "ReportInterval")); return &interval; }
};
#define OSDynamicCast(type, object) static_cast<type *>(object)
struct IOService {};
struct IOHIDEventService : IOService {
    virtual IOReturn setProperties(OSObject *) { return kIOReturnSuccess; }
    bool setProperty(const char *, uint32_t, int) { return true; }
};

enum { kKindLight, kKindPadWiseRgb, kKindWiseRgb, kKindAccel, kKindDevOrient, kKindHall, kKindCount };
const char *kKindNames[kKindCount] = {"light"};
struct Sensors {
    struct Slot { bool found, active; } slots[kKindCount]{};
    int activeAlsKind = kKindLight;
    uint32_t alsIntervalUs = 200000, sleeping = 0, snsAccelHz = 0;
    uint64_t resumeMs = 0;
    bool wasAccelActiveBeforeSleep = false, wasDoActiveBeforeSleep = false;
    unsigned orientFilter = 0;
    opd2515_aux::AmbientLightReport alsReport{};
} sensors, *gSns = &sensors;
void orientFilterResume(unsigned &) {}
void snsProbeAllSuids() {}
bool snsSetStream(unsigned kind, bool enable, unsigned) {
    if (setting) ++inlineSends;
    if (!sensors.slots[kind].found) return false;
    ++sends;
    sensors.slots[kind].active = enable;
    return true;
}

#include "als_stream.inc"

static void submit(uint32_t us) {
    static Light light;
    OSDictionary dict;
    dict.interval.value = us;
    const bool outer = std::exchange(setting, true);
    assert(light.setProperties(&dict) == kIOReturnSuccess);
    setting = outer;
}
static void drain() {
    unsigned count = 0;
    while (auto fn = std::exchange(pending, nullptr)) {
        assert(++count < 8);
        fn(nullptr, nullptr);
    }
}
static void change(uint32_t us) { submit(us); drain(); }
static void check(bool ok, const char *label) {
    if (!ok) { std::fprintf(stderr, "FAIL %s\n", label); ++failures; }
}

int main() {
    IOLock stream, report;
    gAlsLock = &stream;
    gAlsReportLock = &report;
    sensors.slots[kKindLight].found = true;
    allocateWorker();
    submit(200000);
    check(!inlineLocks && !inlineSends && !sends, "interval setter must not enter the transport");
    drain();
    check(gRunning && sends == 1, "start");
    reading(22000);
    check(alsAvailable() && gLux > 0, "first sample");
    submit(0);
    submit(200000);
    check(!alsAvailable(), "pending restart retires the sample");
    drain();
    duringReading = [] { change(0); change(200000); };
    reading(108130);
    check(!alsAvailable(), "sample spanning two streams");
    reading(22000);
    check(alsAvailable() && gLux > 0, "fresh sample");

    submit(100000);
    snsStopAll();
    drain();
    check(!gRunning && !sensors.slots[kKindLight].active, "queued work after manual stop");
    change(100000);
    check(gRunning, "fresh request after manual stop");
    snsStopAll();
    snsStartDefault(10);
    check(gRunning, "explicit start");
    snsStopAll();
    screenOff = true;
    opd2515_sensors_set_sleep(1);
    check(!gRunning, "screen off");
    screenOff = false;
    opd2515_sensors_set_sleep(0);
    check(gRunning && !alsAvailable(), "wake without stale sample");
    // Let a newer request reach the driver before stop, then close it again before the worker takes the lock.
    change(0);
    const unsigned before = sends;
    stream.before = [] { submit(200000); snsStopAll(); submit(0); };
    submit(100000);
    drain();
    check(!stream.before && !gRunning && sends == before, "stale worker started the transport");
    check(!inlineLocks && !inlineSends, "inline lock or transport call");
    check(!stream.held && !report.held && !pending, "drained");
    return failures ? 1 : 0;
}
