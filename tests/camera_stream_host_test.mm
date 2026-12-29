// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <IOKit/IOKitLib.h>
#ifdef NDEBUG
#error Camera stream assertions must be enabled
#endif
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <set>

static unsigned skipDescriptions, descriptionCalls, poolCalls;
static unsigned skipPools;
static std::set<CVPixelBufferPoolRef> live;
static CVPixelBufferPoolRef selected;
static OSStatus describe(CFAllocatorRef allocator, CMVideoCodecType format, int32_t width,
                         int32_t height, CFDictionaryRef ext, CMVideoFormatDescriptionRef *out) {
    if (skipDescriptions & (1u << descriptionCalls++)) {
        *out = nullptr;
        return -50;
    }
    return CMVideoFormatDescriptionCreate(allocator, format, width, height, ext, out);
}
static CVReturn makePool(CFAllocatorRef allocator, CFDictionaryRef attrs, CFDictionaryRef images,
                         CVPixelBufferPoolRef *out) {
    const unsigned call = poolCalls++;
    if (call < 32 && (skipPools & (1u << call))) {
        *out = nullptr;
        return kCVReturnAllocationFailed;
    }
    const CVReturn rc = CVPixelBufferPoolCreate(allocator, attrs, images, out);
    if (rc == kCVReturnSuccess && *out) {
        selected = *out;
        assert(live.insert(selected).second);
    }
    return rc;
}

static void releasePool(CVPixelBufferPoolRef pool) {
    assert(live.erase(pool) == 1);
    CVPixelBufferPoolRelease(pool);
}

// Stream negotiation uses only the local frameworks. A device lookup fails the test.
#define IOServiceGetMatchingService(...) (std::abort(), IO_OBJECT_NULL)
#define CMVideoFormatDescriptionCreate describe
#define CVPixelBufferPoolCreate makePool
#define CVPixelBufferPoolRelease releasePool
#define main extensionMain
#include "../tools/tablet/OPDCamera/OPDCameraExtension.mm"
#undef main
#undef CVPixelBufferPoolRelease
#undef CVPixelBufferPoolCreate
#undef CMVideoFormatDescriptionCreate
#undef IOServiceGetMatchingService

static OPDCameraStreamSource *makeStream(CamId cam, unsigned missing) {
    skipDescriptions = missing;
    descriptionCalls = poolCalls = 0;
    selected = nullptr;
    return [[OPDCameraStreamSource alloc] initWithCamId:cam
                                          localizedName:@"Format test"
                                               streamID:[NSUUID UUID]
                                                  width:(cam == kCamFront ? kFrontBinW : kRearBinW) / 2
                                                 height:(cam == kCamFront ? kFrontBinH : kRearBinH) / 2];
}
static NSUInteger active(OPDCameraStreamSource *s) {
    CMIOExtensionStreamProperties *props =
        [s streamPropertiesForProperties:[s availableProperties] error:nil];
    assert(props.activeFormatIndex != nil);
    return props.activeFormatIndex.unsignedIntegerValue;
}
static BOOL selectIndex(OPDCameraStreamSource *s, NSUInteger index, NSError **error) {
    auto *props = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    props.activeFormatIndex = @(index);
    return [s setStreamProperties:props error:error];
}

static void verify(OPDCameraStreamSource *s, NSUInteger index) {
    assert(s.stream && active(s) == index && live.size() == 1 && live.count(selected));
    const auto format = s.formats[index].formatDescription;
    const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(format);
    assert(d.width == int32_t(s.outW) && d.height == int32_t(s.outH));
    assert(CMFormatDescriptionGetMediaSubType(format) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    const auto matrix = CMFormatDescriptionGetExtension(format, kCVImageBufferYCbCrMatrixKey);
    assert(matrix && CFEqual(matrix, formatIsBt709(d.height) ? kCVImageBufferYCbCrMatrix_ITU_R_709_2
                                                            : kCVImageBufferYCbCrMatrix_ITU_R_601_4));
    CVPixelBufferRef image = nullptr;
    assert(CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, selected, &image) == kCVReturnSuccess && image);
    assert(CVPixelBufferGetWidth(image) == s.outW && CVPixelBufferGetHeight(image) == s.outH);
    CVPixelBufferRelease(image);
}

static void exercise(CamId cam, unsigned missing) {
    skipPools = 0;
    OPDCameraStreamSource *s = makeStream(cam, missing);
    const NSUInteger count = 3 - __builtin_popcount(missing);
    assert(descriptionCalls == 3 && s.formats.count == count);
    if (!count) {
        assert(!s && !poolCalls);
        return;
    }
    verify(s, 0);
    NSError *error = nil;
    assert(!selectIndex(s, count, &error) && error);
    assert(!selectIndex(s, NSUIntegerMax, nullptr));
    assert(poolCalls == 1);
    verify(s, 0);
    for (NSUInteger i = 1; i <= count; ++i) {
        const NSUInteger next = i % count;
        const auto previous = active(s);
        const auto pool = selected;
        poolCalls = 0;
        skipPools = 1;
        assert(selectIndex(s, previous, nullptr) && !poolCalls);
        if (next == previous) continue;
        error = nil;
        assert(!selectIndex(s, next, &error) && error && error.code == kCVReturnAllocationFailed);
        assert(selected == pool && poolCalls == 1);
        verify(s, previous);
        error = nil;
        assert(selectIndex(s, next, &error) && !error && poolCalls == 2);
        verify(s, next);
    }
}

int main() {
    gLog = OS_LOG_DEFAULT;
    for (CamId cam : {kCamFront, kCamRear}) {
        for (unsigned missing = 0; missing < 8; ++missing) {
            @autoreleasepool { exercise(cam, missing); }
            assert(live.empty());
        }
        for (unsigned failures = 1; failures <= 3; ++failures) {
            @autoreleasepool {
                skipPools = (1u << failures) - 1;
                OPDCameraStreamSource *s = makeStream(cam, 0);
                if (failures == 3) assert(!s && poolCalls == 3);
                else verify(s, failures);
            }
            assert(live.empty());
        }
    }
    std::puts("camera_stream_host_test: PASS (16 descriptor masks, 6 pool fallback cases)");
    return 0;
}
