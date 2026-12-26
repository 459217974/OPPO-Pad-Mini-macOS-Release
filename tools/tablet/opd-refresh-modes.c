// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only report of what System Settings > Displays > Refresh Rate is built from, for the built-in panel:
//   1. the framebuffer's DisplayAttributes: SupportsVariableRefreshRate and the variable range (16.16 Hz);
//   2. every display mode as SkyLight lists it, with the VRR and ProMotion flags that MonitorPanel reads;
//   3. the modes CGDisplayCopyAllDisplayModes returns at the current size, with SkyLight's VRR flag by IODisplayModeID (what
//      opd-display-scale, opd-display-rotate, the control center and the lock screen choose from);
//   4. kern.opd2515.auto_refresh_status: variable=1 means the driver runs the panel as ProMotion, reported=1 that the
//      driver holds opd-unlockd's kern.opd2515.promotion=1;
//   5. whether the current mode, the framebuffer's DPTimingModeId and the driver's state agree: the timing has the current
//      mode's rate (the ProMotion mode sends 1000, and so does the fixed 120 Hz mode when it is listed), and variable equals
//      the mode's VRR flag;
//   6. MobileGestalt SupportsPerseus (APT), which the kernel's IODeviceTree:/arm-io/disp0 "supports-apt" answers. With it
//      QuartzCore builds the 120 Hz timing as the ProMotion mode only, as on a MacBook Pro; without it a fixed 120 Hz mode
//      is listed next to ProMotion.
// Changes nothing: no mode is set, no preference is written.
// Build: clang -O2 -framework CoreFoundation -framework IOKit -framework CoreGraphics opd-refresh-modes.c -o opd-refresh-modes
// Usage: opd-refresh-modes [all]   (default: only the modes at the current size; "all": every size)

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

// Layout of CGSDisplayModeDescription as MonitorPanel declares it (ivar type encoding of MPDisplayMode._desc).
typedef struct {
    int32_t displayModeNumber, flags, width, height, depth, rowBytes, bitsPerPixel, bitsPerSample, samplesPerPixel;
    int32_t refreshRate, horizontalResolution, verticalResolution;
    char encoding[129];
    int32_t version, length, fixPtRefreshRate, ioModeInfoFlags, ioDisplayModeNumber, pixelsWide, pixelsHigh;
    float resolution;
} ModeDesc;

typedef int32_t (*CountFn)(uint32_t, int32_t *);
typedef int32_t (*DescFn)(uint32_t, int32_t, ModeDesc *, int32_t);
typedef int32_t (*CurrentFn)(uint32_t, int32_t *);
typedef bool (*FlagFn)(uint32_t, int32_t);
typedef int32_t (*MinRateFn)(uint32_t, int32_t, float *);
typedef int32_t (*QueryFn)(uint32_t, int32_t);

static int64_t gBuiltinTiming = -1;

// The panel rate of a built-in timing ID (board/opd2515/package/Opd2515DisplayProto.h kFpsModes). 1000 is sent by the
// ProMotion mode and, without APT, by the fixed 120 Hz mode as well.
static int timingHz(int64_t timing) {
    switch (timing) {
    case 1000: return 120;
    case 1001: return 144;
    case 1002: return 90;
    case 1003: return 60;
    default: return 0;
    }
}

static int statusField(const char *status, const char *key) {
    char pat[32];
    snprintf(pat, sizeof(pat), " %s=", key);
    const char *p = strstr(status, pat);
    if (!p && strncmp(status, pat + 1, strlen(pat) - 1) == 0) p = status - 1;
    return p ? atoi(p + strlen(pat)) : -1;
}

// WindowServer's saved CurrentInfo of the first display configuration (Hz, IsVRR), as loginwindow and wake restore it.
static void printSavedCurrentInfo(void) {
    CFStringRef domain = CFSTR("com.apple.windowserver.displays");
    const CFStringRef sets[2] = {CFSTR("DisplayAnyUserSets"), CFSTR("DisplaySets")};
    for (int k = 0; k < 2; ++k) {
        CFPropertyListRef root = CFPreferencesCopyValue(sets[k], domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
        if (!root) continue;
        if (CFGetTypeID(root) == CFDictionaryGetTypeID()) {
            CFArrayRef configs = CFDictionaryGetValue((CFDictionaryRef)root, CFSTR("Configs"));
            if (configs && CFGetTypeID(configs) == CFArrayGetTypeID() && CFArrayGetCount(configs) > 0) {
                CFDictionaryRef cfg = CFArrayGetValueAtIndex(configs, 0);
                CFArrayRef dcs = CFGetTypeID(cfg) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(cfg, CFSTR("DisplayConfig")) : NULL;
                for (CFIndex i = 0; dcs && CFGetTypeID(dcs) == CFArrayGetTypeID() && i < CFArrayGetCount(dcs); ++i) {
                    CFDictionaryRef dc = CFArrayGetValueAtIndex(dcs, i);
                    CFDictionaryRef ci = CFGetTypeID(dc) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(dc, CFSTR("CurrentInfo")) : NULL;
                    if (!ci || CFGetTypeID(ci) != CFDictionaryGetTypeID()) continue;
                    double hz = 0;
                    CFNumberRef n = CFDictionaryGetValue(ci, CFSTR("Hz"));
                    if (n && CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue(n, kCFNumberDoubleType, &hz);
                    CFBooleanRef v = CFDictionaryGetValue(ci, CFSTR("IsVRR"));
                    const bool isVrr = v && CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue(v);
                    char sets8[64] = {0};
                    CFStringGetCString(sets[k], sets8, sizeof(sets8), kCFStringEncodingUTF8);
                    printf("saved %s config 0 display %ld: Hz=%.0f IsVRR=%d\n", sets8, (long)i, hz, isVrr);
                }
            }
        }
        CFRelease(root);
    }
}

// A 16.16 rate in Hz, or "absent".
static const char *fixed16(CFTypeRef n, char *buf, size_t cap) {
    int64_t v = 0;
    if (!n || CFGetTypeID(n) != CFNumberGetTypeID() || !CFNumberGetValue((CFNumberRef)n, kCFNumberSInt64Type, &v)) return "absent";
    snprintf(buf, cap, "%.3f Hz", (double)v / 65536.0);
    return buf;
}

static void printAttributes(void) {
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOMobileFramebuffer"), &it) != KERN_SUCCESS) return;
    for (io_object_t s; (s = IOIteratorNext(it)); IOObjectRelease(s)) {
        io_name_t cls = {0};
        IOObjectGetClass(s, cls);
        CFTypeRef ext = IORegistryEntryCreateCFProperty(s, CFSTR("external"), kCFAllocatorDefault, 0);
        const bool external = ext && CFGetTypeID(ext) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)ext);
        if (ext) CFRelease(ext);
        CFTypeRef attrs = IORegistryEntryCreateCFProperty(s, CFSTR("DisplayAttributes"), kCFAllocatorDefault, 0);
        CFTypeRef timing = IORegistryEntryCreateCFProperty(s, CFSTR("DPTimingModeId"), kCFAllocatorDefault, 0);
        int64_t timingId = -1;
        if (timing && CFGetTypeID(timing) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)timing, kCFNumberSInt64Type, &timingId);
        printf("framebuffer %s%s: DPTimingModeId=%lld\n", cls, external ? " (external)" : "", (long long)timingId);
        if (!external) gBuiltinTiming = timingId;
        if (attrs && CFGetTypeID(attrs) == CFDictionaryGetTypeID()) {
            CFDictionaryRef d = (CFDictionaryRef)attrs;
            CFTypeRef sup = CFDictionaryGetValue(d, CFSTR("SupportsVariableRefreshRate"));
            char lo[32], hi[32];
            printf("  SupportsVariableRefreshRate=%s MinimumVariableRefreshRate=%s MaximumVariableRefreshRate=%s\n",
                   !sup ? "absent" : (CFGetTypeID(sup) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)sup) ? "Yes" : "No"),
                   fixed16(CFDictionaryGetValue(d, CFSTR("MinimumVariableRefreshRate")), lo, sizeof(lo)),
                   fixed16(CFDictionaryGetValue(d, CFSTR("MaximumVariableRefreshRate")), hi, sizeof(hi)));
        } else {
            printf("  no DisplayAttributes\n");
        }
        if (attrs) CFRelease(attrs);
        if (timing) CFRelease(timing);
    }
    IOObjectRelease(it);
}

typedef bool (*MGBoolFn)(CFStringRef);

static void printApt(void) {
    void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
    MGBoolFn answer = mg ? (MGBoolFn)dlsym(mg, "MGGetBoolAnswer") : NULL;
    if (answer) printf("MobileGestalt SupportsPerseus (APT) = %d\n", answer(CFSTR("SupportsPerseus")) ? 1 : 0);
}

// SkyLight's display-mode functions, resolved once.
static struct {
    CountFn count;
    DescFn desc;
    CurrentFn current;
    FlagFn vrr, promotion;
    MinRateFn minRate;
    QueryFn query;
} gSL;

// The built-in panel's current mode as the consistency check compares it.
static struct {
    int32_t hz;
    bool vrr, have;
} gCur;

static bool loadSkyLight(void) {
    void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW);
    if (!sl) return false;
    gSL.count = (CountFn)dlsym(sl, "SLSGetNumberOfDisplayModes");
    gSL.desc = (DescFn)dlsym(sl, "SLSGetDisplayModeDescriptionOfLength");
    gSL.current = (CurrentFn)dlsym(sl, "SLSGetCurrentDisplayMode");
    gSL.vrr = (FlagFn)dlsym(sl, "SLSIsDisplayModeVRR");
    gSL.promotion = (FlagFn)dlsym(sl, "SLSIsDisplayModeProMotion");
    gSL.minRate = (MinRateFn)dlsym(sl, "SLSGetDisplayModeMinRefreshRate");
    gSL.query = (QueryFn)dlsym(sl, "SLSDisplayStatusQuery");
    return gSL.count && gSL.desc && gSL.current && gSL.vrr && gSL.promotion && gSL.minRate && gSL.query;
}

// SkyLight's mode list of display d: every mode is counted, the ones at the current size (all: every one) are printed.
__attribute__((noinline)) static void printSkyLightModes(uint32_t d, int32_t modes, int32_t cur, const ModeDesc *now, bool all) {
    int32_t nVrr = 0, nProMotion = 0;
    for (int32_t i = 0; i < modes; ++i) {
        ModeDesc m = {0};
        if (gSL.desc(d, i, &m, (int32_t)sizeof(m)) != 0) continue;
        const bool isVrr = gSL.vrr(d, i), isPro = gSL.promotion(d, i);
        nVrr += isVrr;
        nProMotion += isPro;
        if (!all && (m.width != now->width || m.height != now->height)) continue;
        float lo = 0.0f;
        gSL.minRate(d, i, &lo);
        printf("  #%-3d %4dx%-4d px %4dx%-4d %8.3f Hz flags=0x%08x vrr=%d promotion=%d min=%.3f Hz%s\n", i, m.width, m.height,
               m.pixelsWide, m.pixelsHigh, m.fixPtRefreshRate / 65536.0, (uint32_t)m.ioModeInfoFlags, isVrr, isPro, lo,
               i == cur ? "  <- current" : "");
    }
    printf("  VRR modes: %d, ProMotion modes: %d\n", nVrr, nProMotion);
}

// CGDisplayCopyAllDisplayModes of display d: modes with SkyLight's VRR flag are counted over every size, the ones at the
// current size are printed.
__attribute__((noinline)) static void printCgModes(uint32_t d, int32_t cur, const ModeDesc *now) {
    const void *keys[1] = {kCGDisplayShowDuplicateLowResolutionModes};
    const void *vals[1] = {kCFBooleanTrue};
    CFDictionaryRef opts = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    CFArrayRef cg = CGDisplayCopyAllDisplayModes(d, opts);
    if (opts) CFRelease(opts);
    int32_t cgVrr = 0;
    printf("  CGDisplayCopyAllDisplayModes at the current size:\n");
    for (CFIndex i = 0; cg && i < CFArrayGetCount(cg); ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(cg, i);
        const int32_t io = CGDisplayModeGetIODisplayModeID(m);
        const bool isVrr = gSL.vrr(d, io);
        cgVrr += isVrr;
        if ((int32_t)CGDisplayModeGetWidth(m) != now->width || (int32_t)CGDisplayModeGetHeight(m) != now->height ||
            (int32_t)CGDisplayModeGetPixelWidth(m) != now->pixelsWide) continue;
        printf("    %zux%zu pt %8.3f Hz io=%d vrr=%d%s\n", CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m),
               CGDisplayModeGetRefreshRate(m), io, isVrr, io == cur ? "  <- current" : "");
    }
    printf("  CG modes with VRR: %d\n", cgVrr);
    if (cg) CFRelease(cg);
}

__attribute__((noinline)) static void printBuiltinDisplay(uint32_t d, bool all) {
    int32_t modes = 0, cur = -1;
    gSL.count(d, &modes);
    gSL.current(d, &cur);
    ModeDesc now = {0};
    if (cur >= 0) gSL.desc(d, cur, &now, (int32_t)sizeof(now));
    gCur.have = cur >= 0;
    gCur.vrr = cur >= 0 && gSL.vrr(d, cur);
    gCur.hz = (int32_t)(now.fixPtRefreshRate / 65536.0 + 0.5);
    printf("display %u (built-in, status 5 = %d): %d modes, current #%d %dx%d @ %.3f Hz%s\n", d, gSL.query(d, 5), modes, cur,
           now.width, now.height, now.fixPtRefreshRate / 65536.0, gCur.vrr ? " ProMotion/VRR" : "");
    printSkyLightModes(d, modes, cur, &now, all);
    printCgModes(d, cur, &now);
}

// kern.opd2515.auto_refresh_status against the current mode and the framebuffer's timing.
__attribute__((noinline)) static void printConsistency(void) {
    static char status[512];
    size_t len = sizeof(status) - 1;
    if (sysctlbyname("kern.opd2515.auto_refresh_status", status, &len, NULL, 0) != 0) return;
    status[len < sizeof(status) ? len : sizeof(status) - 1] = '\0';
    printf("kern.opd2515.auto_refresh_status: %s\n", status);
    const int variable = statusField(status, "variable"), selected = statusField(status, "selected");
    const int reported = statusField(status, "reported");
    const bool timingOk = timingHz(gBuiltinTiming) == gCur.hz;
    const bool driverOk = selected == gCur.hz && variable == (gCur.vrr ? 1 : 0);
    printf("consistency: current %d Hz %s, DPTimingModeId=%lld (%d Hz), driver selected=%d variable=%d reported=%d -> %s\n",
           gCur.hz, gCur.vrr ? "ProMotion" : "fixed", (long long)gBuiltinTiming, timingHz(gBuiltinTiming), selected, variable,
           reported, gCur.have && timingOk && driverOk ? "consistent" : "MISMATCH");
}

int main(int argc, char **argv) {
    const bool all = argc > 1 && strcmp(argv[1], "all") == 0;
    printApt();
    printAttributes();
    if (!loadSkyLight()) {
        fprintf(stderr, "SkyLight functions missing\n");
        return 1;
    }
    CGDirectDisplayID ids[8] = {0};
    uint32_t n = 0;
    CGGetOnlineDisplayList(8, ids, &n);
    for (uint32_t k = 0; k < n; ++k) {
        if (CGDisplayIsBuiltin(ids[k])) printBuiltinDisplay(ids[k], all);
    }
    printSavedCurrentInfo();
    printConsistency();
    return 0;
}
