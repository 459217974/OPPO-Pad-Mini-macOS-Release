// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// The pixel buffers a decoder session asks the guest for, so that they can be the device's own CAPTURE buffers (VtHost.cpp
// pixelBufferAttributes and surfaceFits). Portable: tests/video_host_test.cpp, and tests/surface_macos_test.mm with CoreVideo.
#pragma once
#include <stdint.h>
#include "VtWire.h"

namespace vtwire {

constexpr uint32_t SurfacePage = 4096;

// The bytes of a row, and of one linear picture as the device wants them (IrisBuffers.c iris_yuv_buffer_size_nv12 and _p010):
// rows of 128 bytes (P010: 256), 32 of them, the chroma half as many, and then whole pages.
constexpr uint32_t pictureStride(uint32_t width, bool tenBit) { return tenBit ? (width * 2 + 255) & ~255u : (width + 127) & ~127u; }
constexpr uint64_t pictureAllocation(uint32_t width, uint32_t height, bool tenBit) {
    const uint64_t rows = (uint64_t(height) + 31) & ~31ull;
    return (pictureStride(width, tenBit) * (rows + rows / 2) + SurfacePage - 1) & ~uint64_t(SurfacePage - 1);
}

struct SurfaceWish {
    uint32_t width, height, extendBottom;   // extendBottom: the rows the device pads the luma with
    uint32_t format;                        // CoreVideo's FourCC
    bool tenBit;
    bool device;                            // laid out as the device's own buffer
    const char *matrix, *primaries, *transfer;   // null: not known
};

// The attributes' dictionary (Dpba). For the device's layout the memory must reach to the end of its buffer, whole pages from the
// first plane on: CoreVideo ends it soon after the last row (854x480: 256 bytes short), allocates IOSurfaceAllocSize if that is more,
// and puts the first plane PlaneAlignment into the surface, which the size therefore has to include.
// After snwct and yzddmr6, OnePlus Pad 2 Pro port, d49f153ec and a4cc9c7ee (BSD-2-Clause-Patent).
inline int surfaceAttributes(Plist &p, const SurfaceWish &w) {
    int keys[7], values[7];
    uint32_t n = 0;
    if (w.matrix) { keys[n] = p.string("IOSurfaceYCbCrMatrix"); values[n++] = p.string(w.matrix); }
    if (w.primaries) { keys[n] = p.string("IOSurfaceColorPrimaries"); values[n++] = p.string(w.primaries); }
    if (w.transfer) { keys[n] = p.string("IOSurfaceTransferFunction"); values[n++] = p.string(w.transfer); }
    if (w.device) {
        keys[n] = p.string("IOSurfaceAllocSize");
        values[n++] = p.integer(int64_t(pictureAllocation(w.width, w.height + w.extendBottom, w.tenBit) + SurfacePage));
    }
    const int surface = p.dict(n ? keys : nullptr, n ? values : nullptr, n);
    const int format = p.integer(int64_t(w.format));
    n = 0;
    keys[n] = p.string("Width"); values[n++] = p.integer(w.width);
    keys[n] = p.string("Height"); values[n++] = p.integer(w.height);
    keys[n] = p.string("PixelFormatType"); values[n++] = p.array(&format, 1);
    keys[n] = p.string("BytesPerRowAlignment"); values[n++] = p.integer(!w.tenBit ? 128 : w.device ? 256 : 64);
    keys[n] = p.string("PlaneAlignment"); values[n++] = p.integer(w.device ? SurfacePage : 256);
    keys[n] = p.string("IOSurfaceProperties"); values[n++] = surface;
    if (w.extendBottom) { keys[n] = p.string("ExtendedPixelsBottom"); values[n++] = p.integer(w.extendBottom); }
    return p.dict(keys, values, n);
}

// Whether a surface lies as the device's buffer does: one run of `length` bytes from the luma's first byte, the chroma `stride` x
// `rows` after it, both planes `stride` a row, page aligned.
struct SurfaceLayout { uint64_t base, size, offset[2], bytesPerRow[2]; };
constexpr bool deviceLayout(const SurfaceLayout &s, uint32_t stride, uint32_t rows, uint64_t length) {
    return s.bytesPerRow[0] == stride && s.bytesPerRow[1] == stride && s.offset[1] == s.offset[0] + uint64_t(stride) * rows &&
           s.offset[0] + length <= s.size && !((s.base + s.offset[0]) & (SurfacePage - 1)) && !(length & (SurfacePage - 1));
}

// The surfaces a session looked up, by ID. The session's IOSurfaceRootUserClient holds each until it is told to let go: the ID is no
// other surface's as long, the view (a mapping of that client's) stays, and a second lookup of the same ID there fails. So an entry
// leaves only with the client's hold on it: from Keep entries on, the one unused longest, unless a frame still needs it (at most
// 64 waiting encoder frames or 32 CAPTURE slots do, so below Room one always goes).
template <class View> struct KnownSurfaces {
    static constexpr unsigned Keep = 48, Room = 80;
    struct Entry { uint32_t id; uint64_t used; View view; };
    Entry entries[Room];
    unsigned count = 0;
    uint64_t clock = 0;

    const View *find(uint32_t id) {
        for (unsigned i = 0; i < count; ++i)
            if (entries[i].id == id) { entries[i].used = ++clock; return &entries[i].view; }
        return nullptr;
    }
    // The ID to let go before one more is looked up; 0: none.
    template <class InUse> uint32_t victim(InUse inUse) const {
        if (count < Keep) return 0;
        const Entry *oldest = nullptr;
        for (unsigned i = 0; i < count; ++i)
            if ((!oldest || entries[i].used < oldest->used) && !inUse(entries[i].id)) oldest = &entries[i];
        return oldest ? oldest->id : 0;
    }
    void remove(uint32_t id) {
        for (unsigned i = 0; i < count; ++i)
            if (entries[i].id == id) { entries[i] = entries[--count]; return; }
    }
    bool add(uint32_t id, const View &view) {
        if (count == Room) return false;
        entries[count++] = {id, ++clock, view};
        return true;
    }
};

}  // namespace vtwire
