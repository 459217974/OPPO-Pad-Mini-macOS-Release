// SPDX-License-Identifier: BSD-2-Clause-Patent
// The under-OLED tcs3720 as macOS's built-in ambient light sensor.
//
// corebrightnessd takes a HID event service as the ambient light sensor when it is built in and has the usage pair
// (0xff00, 4) or (0x20, 0x41). With one, System Settings > Displays shows "Automatically adjust brightness" and
// CoreBrightness sets the brightness from the sensor's events (kIOHIDEventTypeAmbientLightSensor): without
// "supports-float-lux" it reads the integer level as lux. It also sets the service's ReportInterval, 0 while the display
// is off, and the light stream runs only while that is not 0. Opd2515Sensors passes each reading without the panel's own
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
extern "C" void opd2515_sensors_set_als_interval(uint32_t us);
extern "C" int opd2515_sensors_als_tick(void);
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
bool gRegistering;

void armTick() {
    const uint32_t us = opd2515_aux::ambientLightTickUs(__atomic_load_n(&gInterval, __ATOMIC_RELAXED));
    if (!us || !gTickCall || __atomic_exchange_n(&gTicking, 1u, __ATOMIC_ACQ_REL)) return;
    uint64_t at = 0;
    clock_interval_to_deadline(us, kMicrosecondScale, &at);
    (void)thread_call_enter_delayed(gTickCall, at);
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
    // corebrightnessd sets ReportInterval (microseconds): 0 while the display is off.
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        OSNumber *interval = dict ? OSDynamicCast(OSNumber, dict->getObject("ReportInterval")) : nullptr;
        if (interval) {
            const uint32_t us = interval->unsigned32BitValue();
            __atomic_store_n(&gInterval, us, __ATOMIC_RELAXED);
            const uint32_t n = __atomic_add_fetch(&gIntervalSets, 1u, __ATOMIC_RELAXED);
            if (n <= 8u || n % 64u == 0u) sm8845_usbcon_printf("[als] ReportInterval=%u us\r\n", us);
            setProperty("ReportInterval", us, 32);
            opd2515_sensors_set_als_interval(us);
            armTick();
        }
        const IOReturn rc = IOHIDEventService::setProperties(properties);
        return interval ? kIOReturnSuccess : rc;
    }
    // The latest sample with the time it was taken, for a client that asks (IOHIDEventServiceUserClient releases it).
    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) override {
        if (type != kEventTypeAmbientLight || !__atomic_load_n(&gHaveLux, __ATOMIC_ACQUIRE))
            return IOHIDEventService::copyEvent(type, matching, options);
        return IOHIDEvent::ambientLightSensorEvent(__atomic_load_n(&gLuxAbs, __ATOMIC_ACQUIRE),
                                                   __atomic_load_n(&gLux, __ATOMIC_ACQUIRE));
    }
    // The latest sample, read under gSendLock so that of two sends the later one carries the newer sample.
    // CurrentLux is what macOS got; SensorMilliLux and PanelPercent show what it was computed from.
    void sendLatest() {
        IOLockLock(gSendLock);
        const uint32_t lux = __atomic_load_n(&gLux, __ATOMIC_ACQUIRE);
        IOHIDEvent *event = IOHIDEvent::ambientLightSensorEvent(mach_absolute_time(), lux);
        if (event) dispatchEvent(event);
        IOLockUnlock(gSendLock);
        if (!event) return;
        OSObject *object = reinterpret_cast<OSObject *>(event);
        OSSafeReleaseNULL(object);
        setProperty("CurrentLux", lux, 32);
        setProperty("SensorMilliLux", static_cast<uint32_t>(__atomic_load_n(&gRawMilliLux, __ATOMIC_RELAXED)), 32);
        setProperty("PanelPercent", __atomic_load_n(&gPanelPct, __ATOMIC_RELAXED), 32);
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

// The three below come from Opd2515Sensors under the lock that guards its light report, so the latest sample here is the
// one that report decided on last.
// The light stream started or stopped: until the next sample, there is none.
extern "C" void opd2515_als_hid_restart() { __atomic_store_n(&gHaveLux, 0u, __ATOMIC_RELEASE); }

// A sample falls due at a report interval; the timer sends it.
extern "C" void opd2515_als_hid_due(uint32_t lux) { storeLux(lux); }

// A new reading; a thread call sends it.
extern "C" void opd2515_als_hid_report(uint32_t lux, int32_t rawMilliLux, uint32_t panelPct) {
    __atomic_store_n(&gRawMilliLux, rawMilliLux > 0 ? rawMilliLux : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gPanelPct, panelPct, __ATOMIC_RELAXED);
    storeLux(lux);
    if (!__atomic_load_n(&gAls, __ATOMIC_ACQUIRE) || !gDispatchCall) return;
    if (__atomic_exchange_n(&gPending, 1u, __ATOMIC_ACQ_REL) == 0u) thread_call_enter(gDispatchCall);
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
    gSendLock = IOLockAlloc();
    void *load = gDispatchCall && gTickCall && gSendLock ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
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
