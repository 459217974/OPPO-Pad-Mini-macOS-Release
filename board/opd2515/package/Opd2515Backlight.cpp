// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS 27.3 (26C5035r) CoreBrightness service for the built-in XN254.
// The original family supplies the class and C++ lifetime. Hardware access
// stays in our existing DSI driver, never the Apple platform's PWM path.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSerialize.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include <string.h>
#include "Opd2515Backlight.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void opd2515_bl_init_classes() __asm__("__GLOBAL__sub_I_Opd2515Backlight.cpp");
extern "C" int opd2515_dpu_get_backlight_pct();
extern "C" void opd2515_dpu_set_backlight_pct(int);
extern "C" void opd2515_dpu_native_fade_pct(int);
extern "C" int opd2515_sensors_als_enabled();
extern "C" volatile uint64_t opd2515_ui_touch_abs;
extern "C" int opd2515_buttons_is_screen_off();
extern "C" volatile uint32_t native_legacy_retirement_calls;
extern "C" void sm8845_usbcon_register_cmd(int (*)(const char *));
extern "C" void sm8845_usbcon_printf(const char *, ...) __printflike(1, 2);

class AppleARMBacklight : public IOService {
    OSDeclareDefaultStructors(AppleARMBacklight)
    unsigned char platformState[0x368 - sizeof(IOService)];
public:
    virtual void handlePCCUpdate(int, int);
};
static_assert(sizeof(AppleARMBacklight) == 0x368, "26C5035r backlight layout");

namespace {
using namespace opd2515_bl;
bool blob(IOService *service, const char *name, const void *bytes, unsigned length) {
    OSData *data = OSData::withBytes(bytes, length);
    const bool ok = data && service->setProperty(name, data);
    OSSafeReleaseNULL(data);
    return ok;
}
bool number(OSDictionary *dict, const char *name, uint32_t val) {
    OSNumber *n = OSNumber::withNumber(val, 32);
    const bool ok = n && dict->setObject(name, n);
    OSSafeReleaseNULL(n);
    return ok;
}
bool range(OSDictionary *params, const char *name, uint32_t min, uint32_t max, uint32_t value) {
    OSDictionary *entry = OSDictionary::withCapacity(3);
    const bool ok = entry && number(entry, "min", min) && number(entry, "max", max) &&
                    number(entry, "value", value) && params->setObject(name, entry);
    OSSafeReleaseNULL(entry);
    return ok;
}
bool publish(IOService *service, int pct) {
    OSDictionary *p = OSDictionary::withCapacity(3);
    const bool ok = p && range(p, "brightness", 0, kSliderMax, slider(pct)) &&
        range(p, "rawBrightness", 0, kMaxDbv, dbv(pct)) &&
        range(p, "BrightnessMilliNits", milliNits(kMinPct), milliNits(100), milliNits(pct)) &&
        service->setProperty("IODisplayParameters", p);
    OSSafeReleaseNULL(p);
    return ok;
}
IOService *gBacklight;
uint32_t gRequests;
uint32_t gMetadata;
bool gScheduled;
IOLock *gNativeLock; // guards gNative; taken after gDsiLock, never before it
NativeLevel gNative;
IOService *gHidSystem; // set before registration, never released

uint64_t absToMs(uint64_t abs) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / NSEC_PER_MSEC;
}
// IOHIDSystem computes HIDIdleTime (ns) when the property is serialized.
bool hidIdleMs(uint64_t &out) {
    if (!gHidSystem) return false;
    OSObject *prop = gHidSystem->copyProperty("HIDIdleTime");
    OSSerialize *s = prop ? OSSerialize::withCapacity(128) : nullptr;
    uint64_t ns = 0;
    const bool ok = s && prop->serialize(s) && parseSerializedInteger(s->text(), ns);
    OSSafeReleaseNULL(s);
    OSSafeReleaseNULL(prop);
    if (ok) out = ns / NSEC_PER_MSEC;
    return ok;
}
// Time since the last input from any device. Without IOHIDSystem, external keyboards
// and mice are invisible, so it returns 0 and every change counts as the user's.
uint64_t inputIdleMs() {
    uint64_t idle = 0;
    if (!hidIdleMs(idle)) return 0;
    const uint64_t touch = __atomic_load_n(&opd2515_ui_touch_abs, __ATOMIC_ACQUIRE);
    const uint64_t now = mach_absolute_time();
    if (touch != 0) {
        const uint64_t touchMs = now > touch ? absToMs(now - touch) : 0;
        if (touchMs < idle) idle = touchMs;
    }
    return idle;
}
int report(const char *cmd) {
    if (strcmp(cmd, "bl status") != 0) return 0;
    sm8845_usbcon_printf("[bl] ready=%u retire=%u requests=%u metadata=%u target=%d\r\n",
        __atomic_load_n(&gBacklight, __ATOMIC_ACQUIRE) ? 1u : 0u, native_legacy_retirement_calls,
        __atomic_load_n(&gRequests, __ATOMIC_RELAXED), __atomic_load_n(&gMetadata, __ATOMIC_RELAXED),
        opd2515_dpu_get_backlight_pct());
    return 1;
}
}

class Opd2515Backlight final : public AppleARMBacklight {
    OSDeclareDefaultStructors(Opd2515Backlight)
public:
    void handlePCCUpdate(int, int) override {}
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        // Signed 16.16 nits at 17 equally spaced slider positions. Nonzero
        // steps stay visible, even if zero arrives before login or during wake.
        static constexpr uint32_t table[] = {
            0,30u<<16,36u<<16,44u<<16,54u<<16,66u<<16,80u<<16,98u<<16,120u<<16,
            147u<<16,179u<<16,219u<<16,268u<<16,328u<<16,401u<<16,491u<<16,kMaxNits<<16
        };
        const uint8_t force = 1;
        const uint32_t peak = kMaxNits << 16;
        OSDictionary *cal = OSDictionary::withCapacity(6);
        const bool ready = cal && number(cal,"lMinProduct",table[1]) && number(cal,"lMinPanel",table[1]) &&
            number(cal,"lMidProduct",table[8]) && number(cal,"lMidPanel",table[8]) &&
            number(cal,"lMaxProduct",peak) && number(cal,"lMaxPanel",peak) &&
            setProperty("backlight-calibration-parameters",cal) &&
            blob(this,"backlight-marketing-table",table,sizeof(table)) &&
            blob(this,"LmaxProduct",&peak,sizeof(peak)) &&
            setProperty("LminProduct",30ULL,32) && setProperty("LmidProduct",120ULL,32) &&
            blob(this,"force-brightness-control",&force,sizeof(force)) &&
            setProperty("Built-In",kOSBooleanTrue) && publish(this,opd2515_dpu_get_backlight_pct()) &&
            setProperty("backlight-control",kOSBooleanTrue);
        OSSafeReleaseNULL(cal);
        if (!ready) IOService::stop(provider);
        return ready;
    }

    IOReturn setProperties(OSObject *obj) override {
        OSDictionary *d = OSDynamicCast(OSDictionary, obj);
        if (!d) return kIOReturnBadArgument;
        OSNumber *nits = OSDynamicCast(OSNumber, d->getObject("brightness-nits"));
        OSNumber *level = OSDynamicCast(OSNumber, d->getObject("brightness"));
        // Accept ancillary fade/transition messages without mirroring arbitrary
        // user properties into the registry or touching panel hardware.
        if (!nits && !level) {
            __atomic_add_fetch(&gMetadata, 1u, __ATOMIC_RELAXED);
            return kIOReturnSuccess;
        }
        const uint32_t raw = (nits ? nits : level)->unsigned32BitValue();
        // A zero sent during display sleep must not replace the wake target.
        if (opd2515_buttons_is_screen_off()) return kIOReturnSuccess;
        const uint32_t pct = nits ? pctFromFixedNits(static_cast<int32_t>(raw)) : pctFromSlider(raw);
        const uint32_t count = __atomic_add_fetch(&gRequests, 1u, __ATOMIC_RELAXED);
        if (count <= 4 || count % 64 == 0)
            sm8845_usbcon_printf("[bl] native request=%u nits=%u pct=%u\r\n",count,nits?1u:0u,pct);
        const uint64_t idle = inputIdleMs();
        IOLockLock(gNativeLock);
        if (!opd2515_sensors_als_enabled()) {
            nativeFollow(gNative, pct);
            opd2515_dpu_set_backlight_pct(static_cast<int>(pct));
        } else {
            const NativeResult r = nativeRequest(gNative, pct, static_cast<uint32_t>(opd2515_dpu_get_backlight_pct()),
                                                 absToMs(mach_absolute_time()), idle);
            if (r.manual) opd2515_dpu_set_backlight_pct(static_cast<int>(r.pct));
            else opd2515_dpu_native_fade_pct(static_cast<int>(r.pct));
        }
        IOLockUnlock(gNativeLock);
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(Opd2515Backlight, AppleARMBacklight)

extern "C" void opd2515_backlight_publish(int pct) {
    IOService *bl = __atomic_load_n(&gBacklight, __ATOMIC_ACQUIRE);
    if (bl) (void)publish(bl,pct);
}
extern "C" bool opd2515_backlight_holds_sensor() {
    if (!gNativeLock) return false;
    IOLockLock(gNativeLock);
    bool held = gNative.phase == NativePhase::Dimmed;
    IOLockUnlock(gNativeLock);
    if (!held) return false;
    const uint64_t idle = inputIdleMs();
    IOLockLock(gNativeLock);
    held = nativeHoldsSensor(gNative, absToMs(mach_absolute_time()), idle);
    IOLockUnlock(gNativeLock);
    return held;
}
extern "C" int opd2515_backlight_wake(int pct) {
    if (!gNativeLock) return pct;
    IOLockLock(gNativeLock);
    pct = static_cast<int>(nativeWake(gNative, static_cast<uint32_t>(pct), absToMs(mach_absolute_time())));
    IOLockUnlock(gNativeLock);
    return pct;
}
extern "C" void opd2515_backlight_stepped() {
    if (!gNativeLock) return;
    IOLockLock(gNativeLock);
    nativeStep(gNative, absToMs(mach_absolute_time()));
    IOLockUnlock(gNativeLock);
}
extern "C" void opd2515_backlight_sensor_switched() {
    if (!gNativeLock) return;
    IOLockLock(gNativeLock);
    nativeSensorSwitched(gNative);
    IOLockUnlock(gNativeLock);
}
static void registerBacklight(IOService *fb) {
    if (AppleARMBacklight::metaClass->getClassSize() != sizeof(AppleARMBacklight)) return;
    void *load = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!load) return;
    opd2515_bl_init_classes();
    if (OSMetaClass::postModLoad(load) != 0) return;
    IOService *parent = IOService::getResourceService();
    auto *bl = new Opd2515Backlight;
    OSDictionary *match = OSDictionary::withCapacity(1);
    OSDictionary *props = OSDictionary::withCapacity(1);
    bool attached = false;
    if (parent && bl && props && match && props->setObject("backlight-control",kOSBooleanTrue) &&
        match->setObject("IOPropertyMatch",props) && bl->init() &&
        (attached = bl->attach(parent)) && bl->start(parent)) {
        bl->setName("OPD2515 OLED Backlight");
        fb->setProperty("BacklightMatching",match);
        __atomic_store_n(&gBacklight,static_cast<IOService *>(bl),__ATOMIC_RELEASE);
        bl->registerService();
        sm8845_usbcon_printf("[bl] OPD2515 AppleARMBacklight ready\r\n");
    } else {
        if (attached) bl->detach(parent);
        OSSafeReleaseNULL(bl);
        sm8845_usbcon_printf("[bl] registration failed\r\n");
    }
    OSSafeReleaseNULL(props);
    OSSafeReleaseNULL(match);
}

// A backlight capability can change the synchronous display-server startup
// path. Leave the initial framebuffer untouched until it has presented frames.
static void backlightWorker(void *arg, wait_result_t) {
    auto *fb = static_cast<IOService *>(arg);
    for (unsigned i = 0; i < 240 && !native_legacy_retirement_calls; ++i) IOSleep(500);
    if (native_legacy_retirement_calls) {
        sm8845_usbcon_printf("[bl] scanout active, deferring registration\r\n");
        IOSleep(45000);
        for (unsigned i = 0; i < 120 && opd2515_buttons_is_screen_off(); ++i) IOSleep(500);
        if (!opd2515_buttons_is_screen_off() && !fb->isInactive()) {
            sm8845_usbcon_printf("[bl] registering at retire=%u\r\n", native_legacy_retirement_calls);
            OSDictionary *match = IOService::serviceMatching("IOHIDSystem");
            gHidSystem = match ? IOService::copyMatchingService(match) : nullptr;
            OSSafeReleaseNULL(match);
            uint64_t idle = 0;
            sm8845_usbcon_printf("[bl] HIDIdleTime %s\r\n", hidIdleMs(idle) ? "ready" : "unavailable");
            registerBacklight(fb);
        }
    }
    fb->release();
    thread_terminate(current_thread());
}

extern "C" void opd2515_backlight_attach(IOService *fb) {
    if (!fb || __atomic_exchange_n(&gScheduled, true, __ATOMIC_ACQ_REL)) return;
    gNativeLock = IOLockAlloc();
    if (!gNativeLock) return;
    sm8845_usbcon_register_cmd(report);
    fb->retain();
    thread_t thread = nullptr;
    if (kernel_thread_start(backlightWorker, fb, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        fb->release();
        sm8845_usbcon_printf("[bl] cannot start registration worker\r\n");
    }
}
