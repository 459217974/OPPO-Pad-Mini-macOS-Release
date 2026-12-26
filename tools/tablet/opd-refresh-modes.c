// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only report of what System Settings > Displays > Refresh Rate is built from, for the built-in panel:
//   1. the framebuffer's DisplayAttributes: SupportsVariableRefreshRate and the variable range (16.16 Hz);
//   2. every display mode as SkyLight lists it, with the VRR and ProMotion flags that MonitorPanel reads;
//   3. kern.opd2515.auto_refresh_status, where variable=1 means the driver runs the panel as ProMotion.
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

int main(int argc, char **argv) {
    const bool all = argc > 1 && strcmp(argv[1], "all") == 0;
    printAttributes();

    void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW);
    CountFn count = sl ? (CountFn)dlsym(sl, "SLSGetNumberOfDisplayModes") : NULL;
    DescFn desc = sl ? (DescFn)dlsym(sl, "SLSGetDisplayModeDescriptionOfLength") : NULL;
    CurrentFn current = sl ? (CurrentFn)dlsym(sl, "SLSGetCurrentDisplayMode") : NULL;
    FlagFn vrr = sl ? (FlagFn)dlsym(sl, "SLSIsDisplayModeVRR") : NULL;
    FlagFn promotion = sl ? (FlagFn)dlsym(sl, "SLSIsDisplayModeProMotion") : NULL;
    MinRateFn minRate = sl ? (MinRateFn)dlsym(sl, "SLSGetDisplayModeMinRefreshRate") : NULL;
    QueryFn query = sl ? (QueryFn)dlsym(sl, "SLSDisplayStatusQuery") : NULL;
    if (!count || !desc || !current || !vrr || !promotion || !minRate || !query) {
        fprintf(stderr, "SkyLight functions missing\n");
        return 1;
    }

    CGDirectDisplayID ids[8] = {0};
    uint32_t n = 0;
    CGGetOnlineDisplayList(8, ids, &n);
    for (uint32_t k = 0; k < n; ++k) {
        const uint32_t d = ids[k];
        if (!CGDisplayIsBuiltin(d)) continue;
        int32_t modes = 0, cur = -1;
        count(d, &modes);
        current(d, &cur);
        ModeDesc now = {0};
        if (cur >= 0) desc(d, cur, &now, (int32_t)sizeof(now));
        printf("display %u (built-in, status 5 = %d): %d modes, current #%d %dx%d @ %.3f Hz%s\n", d, query(d, 5), modes, cur,
               now.width, now.height, now.fixPtRefreshRate / 65536.0, cur >= 0 && vrr(d, cur) ? " ProMotion/VRR" : "");
        int32_t nVrr = 0, nProMotion = 0;
        for (int32_t i = 0; i < modes; ++i) {
            ModeDesc m = {0};
            if (desc(d, i, &m, (int32_t)sizeof(m)) != 0) continue;
            const bool isVrr = vrr(d, i), isPro = promotion(d, i);
            nVrr += isVrr;
            nProMotion += isPro;
            if (!all && (m.width != now.width || m.height != now.height)) continue;
            float lo = 0.0f;
            minRate(d, i, &lo);
            printf("  #%-3d %4dx%-4d px %4dx%-4d %8.3f Hz flags=0x%08x vrr=%d promotion=%d min=%.3f Hz%s\n", i, m.width, m.height,
                   m.pixelsWide, m.pixelsHigh, m.fixPtRefreshRate / 65536.0, (uint32_t)m.ioModeInfoFlags, isVrr, isPro, lo,
                   i == cur ? "  <- current" : "");
        }
        printf("  VRR modes: %d, ProMotion modes: %d\n", nVrr, nProMotion);
    }

    char status[512] = {0};
    size_t len = sizeof(status) - 1;
    if (sysctlbyname("kern.opd2515.auto_refresh_status", status, &len, NULL, 0) == 0) {
        printf("kern.opd2515.auto_refresh_status: %s\n", status);
    }
    return 0;
}
