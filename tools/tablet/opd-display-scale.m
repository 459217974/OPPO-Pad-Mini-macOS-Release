// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-dependency macOS 27.3 HiDPI Display Scale Switcher for OPD2515 (8.8" 1680x2520 @ 120Hz).
// Build: clang -arch arm64 -O2 -fobjc-arc -framework Cocoa opd-display-scale.m -o opd-display-scale
// Usage: opd-display-scale [list | 2.0 | 2.5 | 2.625 | <w_pt> <h_pt>] [--persist]

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef bool (*SLSIsDisplayModeVRRFn)(CGDirectDisplayID display, int modeNumber);
// SkyLight's IsVRR for a mode (the ProMotion mode); SkyLight's mode number is the mode's IODisplayModeID.
static bool displayModeIsVRR(CGDirectDisplayID d, CGDisplayModeRef mode) {
    static SLSIsDisplayModeVRRFn fn = NULL;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) fn = (SLSIsDisplayModeVRRFn)dlsym(h, "SLSIsDisplayModeVRR");
    }
    return fn && mode && fn(d, CGDisplayModeGetIODisplayModeID(mode));
}

static void printCurrent(CGDirectDisplayID d) {
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t w = CGDisplayModeGetWidth(cur), h = CGDisplayModeGetHeight(cur);
    size_t pw = CGDisplayModeGetPixelWidth(cur), ph = CGDisplayModeGetPixelHeight(cur);
    double eff = w ? (1680.0 / (double)(w < h ? w : h)) : 0.0;
    printf("current: %zux%zu pt (%zux%zu px @ %.1f Hz%s, eff=%.2fx)\n",
           w, h, pw, ph, CGDisplayModeGetRefreshRate(cur), displayModeIsVRR(d, cur) ? " ProMotion" : "", eff);
    CGDisplayModeRelease(cur);
}

static CGDirectDisplayID resolveBuiltinDisplayID(void) {
    CGDirectDisplayID ids[16] = {0};
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(16, ids, &count) == kCGErrorSuccess && count > 0) {
        for (uint32_t i = 0; i < count; i++) {
            if (CGDisplayIsBuiltin(ids[i])) return ids[i];
        }
    }
    return CGMainDisplayID();
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        CGDirectDisplayID d = resolveBuiltinDisplayID();
        if (argc < 2 || strcmp(argv[1], "status") == 0) {
            printCurrent(d);
            printf("display: vendor=0x%x product=0x%x\n", CGDisplayVendorNumber(d), CGDisplayModelNumber(d));
            return 0;
        }
        NSDictionary *opts = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
        CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
        if (!modes) return 1;

        if (strcmp(argv[1], "list") == 0) {
            printCurrent(d);
            for (CFIndex i = 0; i < CFArrayGetCount(modes); i++) {
                CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
                size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
                size_t pw = CGDisplayModeGetPixelWidth(m), ph = CGDisplayModeGetPixelHeight(m);
                if (pw == w * 2 && (w * 3 == h * 2 || h * 3 == w * 2)) {
                    double eff = 1680.0 / (double)(w < h ? w : h);
                    printf("  HiDPI %4zux%-4zu pt (%4zux%-4zu px @ %.0fHz, eff=%.2fx)\n",
                           w, h, pw, ph, CGDisplayModeGetRefreshRate(m), eff);
                }
            }
            CFRelease(modes);
            return 0;
        }

        CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
        BOOL landscape = cur && (CGDisplayModeGetWidth(cur) > CGDisplayModeGetHeight(cur));
        double curHz = cur ? CGDisplayModeGetRefreshRate(cur) : 0.0;
        bool curVrr = displayModeIsVRR(d, cur);
        if (cur) CGDisplayModeRelease(cur);

        size_t tw = 0, th = 0;
        CGConfigureOption cfgOpt = kCGConfigureForSession;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--persist") == 0) cfgOpt = kCGConfigurePermanently;
        }
        if (strcmp(argv[1], "2.0") == 0 || strcmp(argv[1], "2") == 0) {
            tw = landscape ? 1260 : 840; th = landscape ? 840 : 1260;
        } else if (strcmp(argv[1], "2.5") == 0 || strcmp(argv[1], "sweet") == 0) {
            tw = landscape ? 1008 : 672; th = landscape ? 672 : 1008;
        } else if (strcmp(argv[1], "2.625") == 0 || strcmp(argv[1], "large") == 0) {
            tw = landscape ? 960 : 640; th = landscape ? 640 : 960;
        } else if (argc >= 3) {
            tw = (size_t)atoi(argv[1]);
            th = (size_t)atoi(argv[2]);
        } else {
            fprintf(stderr, "Usage: %s [status|list|2.0|2.5|2.625|<w> <h>] [--persist]\n", argv[0]);
            CFRelease(modes);
            return 2;
        }

        CGDisplayModeRef best = NULL;
        double bestHzDiff = 1e9;
        double bestHz = -1.0;
        bool bestVrr = false;
        for (CFIndex i = 0; i < CFArrayGetCount(modes); i++) {
            CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
            size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
            size_t pw = CGDisplayModeGetPixelWidth(m);
            if (w == tw && h == th && pw == w * 2) {
                double hz = CGDisplayModeGetRefreshRate(m);
                double hzDiff = (curHz > 0.0) ? fabs(hz - curHz) : 0.0;
                bool vrr = displayModeIsVRR(d, m);
                BOOL better = NO;
                if (!best) {
                    better = YES;
                } else if (vrr != bestVrr) {
                    better = (vrr == curVrr); // ProMotion stays ProMotion, a fixed rate stays fixed
                } else if (curHz > 0.0) {
                    if (hzDiff < bestHzDiff - 0.01 ||
                        (fabs(hzDiff - bestHzDiff) <= 0.01 && hz > bestHz)) {
                        better = YES;
                    }
                } else if (hz > bestHz) {
                    better = YES;
                }
                if (better) {
                    best = m;
                    bestHzDiff = hzDiff;
                    bestHz = hz;
                    bestVrr = vrr;
                }
            }
        }
        if (!best) {
            fprintf(stderr, "HiDPI mode %zux%zu not found\n", tw, th);
            CFRelease(modes);
            return 3;
        }
        CGDisplayConfigRef cfg = NULL;
        CGBeginDisplayConfiguration(&cfg);
        CGConfigureDisplayWithDisplayMode(cfg, d, best, NULL);
        CGError err = CGCompleteDisplayConfiguration(cfg, cfgOpt);
        printf("set %zux%zu -> err=%d\n", tw, th, err);
        printCurrent(d);
        CFRelease(modes);
        return err == kCGErrorSuccess ? 0 : 4;
    }
}
