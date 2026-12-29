// SPDX-License-Identifier: BSD-2-Clause-Patent
// The under-OLED tcs3720 as macOS's built-in ambient light sensor.
//
// corebrightnessd takes a HID event service as the ambient light sensor when it is built in and has the usage pair
// (0xff00, 4) or (0x20, 0x41). With one, System Settings > Displays shows "Automatically adjust brightness" and
// CoreBrightness sets the brightness from the sensor's events (kIOHIDEventTypeAmbientLightSensor): without
// "supports-float-lux" it reads the integer level as lux. A zero ReportInterval suppresses events. Screen-off and
// sleep pause the stream independently. Opd2515Sensors passes each reading without the panel's own
// light (Opd2515AuxProto.h). The stream sends a reading only when it changes; like a Mac's own sensor, the service sends
// the latest one every report interval, and copyEvent gives it to CoreBrightness when the user sets a level by hand. Each
// time the light stream starts or stops, copyEvent gives nothing until a new sample is due, as before the first sample
// after boot, so CoreBrightness never takes the level from before the display went off for a current one.
// CBALSNode reads Placement and Orientation as 32-bit numbers; both are 1, as on a Mac's built-in sensor.
//
// The service is a subclass of IOHIDFamily's IOHIDEventService (OriginalHidEventServiceABI.h). Its provider is a plain nub
// that carries the properties the base class publishes: Built-In, Transport, Product, Manufacturer and DeviceUsagePairs.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <kern/thread_call.h>
#include <string.h>
#include "OriginalHidEventServiceABI.h"
#include "Opd2515AuxProto.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void opd2515_als_hid_init_classes() __asm__("__GLOBAL__sub_I_Opd2515AmbientLight.cpp");
extern "C" void opd2515_sensors_set_als_interval(uint32_t us, uint32_t request);
extern "C" int opd2515_sensors_als_tick(void);
extern "C" int opd2515_buttons_is_screen_off(void);
extern "C" void sm8845_usbcon_register_cmd(int (*)(const char *));
extern "C" void sm8845_usbcon_printf(const char *, ...) __printflike(1, 2);

namespace {
constexpr uint32_t kUsagePageAppleVendor = 0xff00;
constexpr uint32_t kUsageAmbientLight = 4;
constexpr uint32_t kHidEventServiceSize = 0xc8;
constexpr uint32_t kEventTypeAmbientLight = 12;  // kIOHIDEventTypeAmbientLightSensor

IOService *gAls;                 // set once registered, never released
thread_call_t gDispatchCall;
thread_call_t gTickCall;
thread_call_t gStreamCall;
IOLock *gSendLock;               // one event at a time, from either thread call
volatile uint32_t gLux;          // the reading the next dispatch sends
volatile uint64_t gLuxAbs;       // when it was taken or fell due
volatile int32_t gRawMilliLux;   // the same reading as the sensor gave it, with the panel's light
volatile uint32_t gPanelPct;     // the panel level the reading was taken at
volatile uint32_t gPending;
volatile uint32_t gDispatched;
volatile uint32_t gInterval;     // the last ReportInterval from macOS, in microseconds
volatile uint32_t gIntervalSets;
volatile uint32_t gTicking;      // the timer is armed
volatile uint32_t gHaveLux;      // gLux is a sample since the light stream last started or stopped
volatile uint32_t gRunning;      // the light stream is enabled and macOS can receive events
volatile uint32_t gApplyingInterval;
volatile uint32_t gStopPending;
volatile uint32_t gStreamWork;
enum : uint32_t { kStreamIdle, kStreamApplying, kStreamRequested };
bool gRegistering;

// Guarded by gSendLock. Lux, raw millilux and panel percent are all below this sentinel.
uint32_t gPublishedLux = ~0u, gPublishedRaw = ~0u, gPublishedPanel = ~0u;

bool alsAvailable() {
    if (__atomic_load_n(&gStopPending, __ATOMIC_ACQUIRE)) return false;
    if (!__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) || !__atomic_load_n(&gHaveLux, __ATOMIC_ACQUIRE)) return false;
    // The screen-off flag precedes sensor suspension and ReportInterval can reach zero while the stream is stopping.
    if (__atomic_load_n(&gIntervalSets, __ATOMIC_RELAXED) && !__atomic_load_n(&gInterval, __ATOMIC_RELAXED)) return false;
    return !opd2515_buttons_is_screen_off();
}

// Writers hold the sensor report lock. Readers never hold it across HID
// allocation or dispatch. An odd sequence marks a sample being replaced.
volatile uint32_t gSampleSequence;
struct SampleChange {
    SampleChange() { __atomic_add_fetch(&gSampleSequence, 1u, __ATOMIC_ACQ_REL); }
    ~SampleChange() { __atomic_add_fetch(&gSampleSequence, 1u, __ATOMIC_RELEASE); }
};

IOHIDEvent *currentEvent(IOHIDEvent *event, uint32_t sequence) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (!event || (alsAvailable() && sequence == __atomic_load_n(&gSampleSequence, __ATOMIC_ACQUIRE))) return event;
    OSObject *object = reinterpret_cast<OSObject *>(event);
    OSSafeReleaseNULL(object);
    return nullptr;
}

void queueLatest() {
    if (!alsAvailable() || !__atomic_load_n(&gAls, __ATOMIC_ACQUIRE) || !gDispatchCall) return;
    if (__atomic_exchange_n(&gPending, 1u, __ATOMIC_ACQ_REL) == 0u) thread_call_enter(gDispatchCall);
}

void armTick() {
    if (__atomic_load_n(&gStopPending, __ATOMIC_ACQUIRE)) return;
    if (!__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) return;
    const uint32_t us = opd2515_aux::ambientLightTickUs(__atomic_load_n(&gInterval, __ATOMIC_RELAXED));
    if (!us || !gTickCall || __atomic_exchange_n(&gTicking, 1u, __ATOMIC_ACQ_REL)) return;
    uint64_t at = 0;
    clock_interval_to_deadline(us, kMicrosecondScale, &at);
    (void)thread_call_enter_delayed(gTickCall, at);
}

// Only this worker submits ReportInterval changes to the sensor transport.
// Even when a restart is already queued, the stop must retire the old sample.
void applyStreamInterval(thread_call_param_t, thread_call_param_t) {
    for (;;) {
        (void)__atomic_exchange_n(&gStreamWork, kStreamApplying, __ATOMIC_ACQ_REL);
        const uint32_t request = __atomic_load_n(&gIntervalSets, __ATOMIC_ACQUIRE);
        const bool stop = __atomic_load_n(&gStopPending, __ATOMIC_ACQUIRE) != 0;
        if (stop) {
            opd2515_sensors_set_als_interval(0u, request);
            __atomic_store_n(&gStopPending, 0u, __ATOMIC_RELEASE);
        }
        const uint32_t us = __atomic_load_n(&gInterval, __ATOMIC_ACQUIRE);
        if (us || !stop) opd2515_sensors_set_als_interval(us, request);
        armTick();
        uint32_t expected = kStreamApplying;
        if (__atomic_compare_exchange_n(&gStreamWork, &expected, kStreamIdle, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    }
}

bool number(OSDictionary *dict, const char *key, uint32_t value) {
    OSNumber *n = OSNumber::withNumber(value, 32);
    const bool ok = n && dict->setObject(key, n);
    OSSafeReleaseNULL(n);
    return ok;
}
bool string(OSDictionary *dict, const char *key, const char *value) {
    OSString *s = OSString::withCString(value);
    const bool ok = s && dict->setObject(key, s);
    OSSafeReleaseNULL(s);
    return ok;
}
OSDictionary *nubProperties() {
    OSDictionary *props = OSDictionary::withCapacity(6);
    OSDictionary *pair = OSDictionary::withCapacity(2);
    OSArray *pairs = OSArray::withCapacity(1);
    const bool ok = props && pair && pairs && number(pair, "DeviceUsagePage", kUsagePageAppleVendor) &&
        number(pair, "DeviceUsage", kUsageAmbientLight) && pairs->setObject(pair) &&
        props->setObject("DeviceUsagePairs", pairs) && props->setObject("Built-In", kOSBooleanTrue) &&
        string(props, "Transport", "I2C") && string(props, "Product", "als") && string(props, "Manufacturer", "ams");
    OSSafeReleaseNULL(pairs);
    OSSafeReleaseNULL(pair);
    if (!ok) OSSafeReleaseNULL(props);
    return props;
}

int report(const char *cmd) {
    if (strcmp(cmd, "als hid") != 0) return 0;
    sm8845_usbcon_printf("[als] ready=%u interval=%u sets=%u lux=%u dispatched=%u\r\n",
                         __atomic_load_n(&gAls, __ATOMIC_ACQUIRE) ? 1u : 0u, __atomic_load_n(&gInterval, __ATOMIC_RELAXED),
                         __atomic_load_n(&gIntervalSets, __ATOMIC_RELAXED), __atomic_load_n(&gLux, __ATOMIC_RELAXED),
                         __atomic_load_n(&gDispatched, __ATOMIC_RELAXED));
    return 1;
}
}

class Opd2515AmbientLight final : public IOHIDEventService {
    OSDeclareDefaultStructors(Opd2515AmbientLight)
public:
    // corebrightnessd requests the reporting interval in microseconds.
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        OSNumber *interval = dict ? OSDynamicCast(OSNumber, dict->getObject("ReportInterval")) : nullptr;
        if (interval) {
            const uint32_t us = interval->unsigned32BitValue();
            __atomic_store_n(&gInterval, us, __ATOMIC_RELEASE);
            if (!us) __atomic_store_n(&gStopPending, 1u, __ATOMIC_RELEASE);
            const uint32_t n = __atomic_add_fetch(&gIntervalSets, 1u, __ATOMIC_RELEASE);
            if (n <= 8u || n % 64u == 0u) sm8845_usbcon_printf("[als] ReportInterval=%u us\r\n", us);
            // One writer publishes the latest interval even for overlapping requests.
            while (!__atomic_exchange_n(&gApplyingInterval, 1u, __ATOMIC_ACQ_REL)) {
                const uint32_t latest = __atomic_load_n(&gInterval, __ATOMIC_ACQUIRE);
                setProperty("ReportInterval", latest, 32);
                (void)__atomic_exchange_n(&gApplyingInterval, 0u, __ATOMIC_ACQ_REL);
                if (latest == __atomic_load_n(&gInterval, __ATOMIC_ACQUIRE)) break;
            }
            if (__atomic_exchange_n(&gStreamWork, kStreamRequested, __ATOMIC_ACQ_REL) == kStreamIdle) {
                thread_call_enter(gStreamCall);
            }
        }
        const IOReturn rc = IOHIDEventService::setProperties(properties);
        return interval ? kIOReturnSuccess : rc;
    }
    // The latest sample with the time it was taken, for a client that asks (IOHIDEventServiceUserClient releases it).
    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) override {
        if (type != kEventTypeAmbientLight) return IOHIDEventService::copyEvent(type, matching, options);
        const uint32_t sequence = __atomic_load_n(&gSampleSequence, __ATOMIC_ACQUIRE);
        if ((sequence & 1u) || !alsAvailable()) return nullptr;
        const uint64_t when = __atomic_load_n(&gLuxAbs, __ATOMIC_ACQUIRE);
        const uint32_t lux = __atomic_load_n(&gLux, __ATOMIC_ACQUIRE);
        return currentEvent(IOHIDEvent::ambientLightSensorEvent(when, lux), sequence);
    }
    void publishNumber(const char *key, uint32_t value, uint32_t &last) {
        if (value != last && setProperty(key, value, 32)) last = value;
    }
    // The latest sample, read under gSendLock so that of two sends the later one carries the newer sample.
    // CurrentLux is what macOS got; SensorMilliLux and PanelPercent show what it was computed from.
    void sendLatest() {
        IOLockLock(gSendLock);
        // A queued callback can outlive the stream that scheduled it.
        const uint32_t sequence = __atomic_load_n(&gSampleSequence, __ATOMIC_ACQUIRE);
        if ((sequence & 1u) || !alsAvailable()) {
            IOLockUnlock(gSendLock);
            return;
        }
        const uint32_t lux = __atomic_load_n(&gLux, __ATOMIC_ACQUIRE);
        const uint32_t raw = static_cast<uint32_t>(__atomic_load_n(&gRawMilliLux, __ATOMIC_RELAXED));
        const uint32_t pct = __atomic_load_n(&gPanelPct, __ATOMIC_RELAXED);
        IOHIDEvent *event = currentEvent(IOHIDEvent::ambientLightSensorEvent(mach_absolute_time(), lux), sequence);
        if (event) {
            dispatchEvent(event);
            publishNumber("CurrentLux", lux, gPublishedLux);
            publishNumber("SensorMilliLux", raw, gPublishedRaw);
            publishNumber("PanelPercent", pct, gPublishedPanel);
        }
        IOLockUnlock(gSendLock);
        if (!event) return;
        OSObject *object = reinterpret_cast<OSObject *>(event);
        OSSafeReleaseNULL(object);
        __atomic_add_fetch(&gDispatched, 1u, __ATOMIC_RELAXED);
    }
};
OSDefineMetaClassAndStructors(Opd2515AmbientLight, IOHIDEventService)

// Readings arrive on the sensor channel's thread; macOS gets them from a thread call, the latest one first.
static void dispatchLatest(thread_call_param_t, thread_call_param_t) {
    auto *als = static_cast<Opd2515AmbientLight *>(__atomic_load_n(&gAls, __ATOMIC_ACQUIRE));
    __atomic_store_n(&gPending, 0u, __ATOMIC_RELEASE);
    if (als) als->sendLatest();
}

// Every report interval while macOS asks for readings: the sample Opd2515Sensors has due (opd2515_als_hid_due), if the
// stream runs.
static void tick(thread_call_param_t, thread_call_param_t) {
    __atomic_store_n(&gTicking, 0u, __ATOMIC_RELEASE);
    auto *als = static_cast<Opd2515AmbientLight *>(__atomic_load_n(&gAls, __ATOMIC_ACQUIRE));
    if (als && __atomic_load_n(&gInterval, __ATOMIC_RELAXED) && opd2515_sensors_als_tick()) als->sendLatest();
    armTick();
}

static void storeLux(uint32_t lux) {
    __atomic_store_n(&gLux, lux, __ATOMIC_RELEASE);
    __atomic_store_n(&gLuxAbs, mach_absolute_time(), __ATOMIC_RELEASE);
    __atomic_store_n(&gHaveLux, 1u, __ATOMIC_RELEASE);
}

extern "C" uint32_t opd2515_als_hid_requests() {
    return __atomic_load_n(&gIntervalSets, __ATOMIC_ACQUIRE);
}

// The three below come from Opd2515Sensors under the lock that guards its light report, so the latest sample here is the
// one that report decided on last.
// An on-change reading may arrive while the start request is in flight. Keep it until the request succeeds.
extern "C" void opd2515_als_hid_running(bool running) {
    {
        SampleChange change;
        __atomic_store_n(&gRunning, running ? 1u : 0u, __ATOMIC_RELEASE);
        if (!running) {
            __atomic_store_n(&gHaveLux, 0u, __ATOMIC_RELEASE);
            return;
        }
    }
    queueLatest();
    armTick();
}

// A sample falls due at a report interval; the timer sends it.
extern "C" void opd2515_als_hid_due(uint32_t lux) {
    SampleChange change;
    storeLux(lux);
}

// A new reading; a thread call sends it.
extern "C" void opd2515_als_hid_report(uint32_t lux, int32_t rawMilliLux, uint32_t panelPct, bool ready) {
    {
        SampleChange change;
        // A zero held until the startup deadline has its own raw value and panel level.
        __atomic_store_n(&gRawMilliLux, rawMilliLux > 0 ? rawMilliLux : 0, __ATOMIC_RELAXED);
        __atomic_store_n(&gPanelPct, panelPct, __ATOMIC_RELAXED);
        if (!ready) return;
        storeLux(lux);
    }
    queueLatest();
}

// Once the backlight service is up. IOHIDFamily is loaded by then: the touch screen is an IOHIDDevice.
extern "C" void opd2515_als_hid_register() {
    if (__atomic_exchange_n(&gRegistering, true, __ATOMIC_ACQ_REL)) return;
    const OSSymbol *name = OSSymbol::withCString("IOHIDEventService");
    const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    const uint32_t size = meta ? meta->getClassSize() : 0u;
    OSSafeReleaseNULL(name);
    if (size != kHidEventServiceSize) {
        sm8845_usbcon_printf("[als] IOHIDEventService size %u\r\n", size);
        return;
    }
    gDispatchCall = thread_call_allocate(dispatchLatest, nullptr);
    gTickCall = thread_call_allocate(tick, nullptr);
    gStreamCall = thread_call_allocate(applyStreamInterval, nullptr);
    gSendLock = IOLockAlloc();
    void *load = gDispatchCall && gTickCall && gStreamCall && gSendLock
        ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
    if (!load) return;
    opd2515_als_hid_init_classes();
    if (OSMetaClass::postModLoad(load) != 0) return;
    sm8845_usbcon_register_cmd(report);

    IOService *parent = IOService::getResourceService();
    OSDictionary *props = nubProperties();
    IOService *nub = new IOService;
    auto *als = new Opd2515AmbientLight;
    bool nubAttached = false, attached = false;
    if (parent && props && nub && als && nub->init(props) && (nubAttached = nub->attach(parent)) && als->init() &&
        als->setProperty("Placement", 1ULL, 32) && als->setProperty("Orientation", 1ULL, 32) &&
        (attached = als->attach(nub)) && als->start(nub)) {
        nub->setName("OPD2515 ALS");
        als->setName("OPD2515 Ambient Light");
        __atomic_store_n(&gAls, static_cast<IOService *>(als), __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[als] ready\r\n");
    } else {
        if (attached) als->detach(nub);
        if (nubAttached) nub->detach(parent);
        OSSafeReleaseNULL(als);
        OSSafeReleaseNULL(nub);
        sm8845_usbcon_printf("[als] failed\r\n");
    }
    OSSafeReleaseNULL(props);
}
