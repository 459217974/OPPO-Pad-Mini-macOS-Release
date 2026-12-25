// SPDX-License-Identifier: BSD-2-Clause-Patent
// The pixel buffers VtHost.cpp asks the guest for (VtSurface.h), made by the CoreVideo of the Mac this runs on: the surfaces a
// pool allocates from exactly that property list must be usable as the device's own buffers.
#include <cassert>
#include <cstdio>
#include <initializer_list>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#include "../board/opd2515/package/qcom_iris/kernel/VtSurface.h"

using namespace vtwire;

static bool fits(uint32_t width, uint32_t height, bool tenBit) {
    const uint32_t rows = (height + 31) & ~31u;
    const SurfaceWish wish = {width, height, rows - height, tenBit ? cc("x420") : cc("420v"), tenBit, true, "ITU_R_709_2", nullptr, nullptr};
    static uint8_t bytes[1024];
    Plist *p = new Plist();
    const uint32_t n = p->write(surfaceAttributes(*p, wish), bytes, sizeof bytes);
    delete p;
    assert(n);
    NSDictionary *attributes = [NSPropertyListSerialization propertyListWithData:[NSData dataWithBytes:bytes length:n] options:0 format:nil error:nil];
    assert([attributes isKindOfClass:NSDictionary.class]);
    CVPixelBufferPoolRef pool = nullptr;
    CVPixelBufferRef buffer = nullptr;
    assert(CVPixelBufferPoolCreate(nullptr, nullptr, (__bridge CFDictionaryRef)attributes, &pool) == kCVReturnSuccess);
    assert(CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &buffer) == kCVReturnSuccess);
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(buffer);
    assert(surface && IOSurfaceGetPlaneCount(surface) == 2);
    SurfaceLayout s = {uint64_t(uintptr_t(IOSurfaceGetBaseAddress(surface))), IOSurfaceGetAllocSize(surface), {}, {}};
    for (size_t i = 0; i < 2; ++i) {
        s.offset[i] = uint64_t(uintptr_t(IOSurfaceGetBaseAddressOfPlane(surface, i))) - s.base;
        s.bytesPerRow[i] = IOSurfaceGetBytesPerRowOfPlane(surface, i);
    }
    const bool ok = deviceLayout(s, pictureStride(width, tenBit), rows, pictureAllocation(width, height, tenBit));
    if (!ok)
        std::printf("%ux%u %s: planes at %llu %llu, rows of %llu %llu, %llu bytes\n", width, height, tenBit ? "10-bit" : "8-bit", s.offset[0],
                    s.offset[1], s.bytesPerRow[0], s.bytesPerRow[1], s.size);
    CVPixelBufferRelease(buffer);
    CVPixelBufferPoolRelease(pool);
    return ok;
}

int main() {
    unsigned sizes = 0;
    for (const bool tenBit : {false, true})
        for (uint32_t width = 96; width <= 4096; width += width < 1300 ? 14 : 122)
            for (const uint32_t height : {96u, 240u, 360u, 426u, 480u, 540u, 720u, 1080u, 1440u, 2160u}) {
                @autoreleasepool { assert(fits(width, height, tenBit)); }
                ++sizes;
            }
    @autoreleasepool { assert(fits(854, 480, false) && fits(854, 480, true)); }
    std::printf("PASS: surface_macos_test (%u picture sizes: CoreVideo's surfaces hold the device's buffer)\n", sizes);
    return 0;
}
