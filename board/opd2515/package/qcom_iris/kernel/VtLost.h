// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// A frame given to a decoder session that never reaches the device (VtHost.cpp answerFailed): what the frames after it may still
// refer to. After refuseFrame of Songyt1110, OPPO-Pad-Mini-macOS-Release PR #166, 30eb4ad (BSD-2-Clause-Patent).
// Portable: tests/video_host_test.cpp.
#pragma once
#include <stdint.h>
#include "VtWire.h"

namespace vtwire {

// Whether the frames are dropped up to the next sync sample. VP9 and AV1 cannot tell that a reference is missing, and behind a lost
// sync sample every frame refers to pictures of another part of the stream. After another H.264 or HEVC frame the ones behind it go on:
// the next sync sample can be minutes away, and the picture would stand still till then.
class LostFrame {
public:
    void refused(bool selfContained, bool sync) { waiting_ = waiting_ || selfContained || sync; }   // selfContained: VP9, AV1
    bool drops(bool sync) const { return waiting_ && !sync; }
    void queued(bool sync) { if (sync) waiting_ = false; }
    void clear() { waiting_ = false; }
    bool waiting() const { return waiting_; }

private:
    bool waiting_ = false;
};

// Whether H.264 or HEVC NAL units behind lengths of `lengthBytes` are a sync sample: its first slice an IDR (5) or an IRAP picture's
// (16-23). `cut`: [p, end) is only the front of the sample, and the unit found may go on behind it.
inline bool syncNalUnits(const uint8_t *p, const uint8_t *end, uint32_t lengthBytes, bool hevc, bool cut = false) {
    while (uint64_t(end - p) > lengthBytes) {
        uint32_t length = 0;
        for (uint32_t i = 0; i < lengthBytes; ++i) length = length << 8 | p[i];
        p += lengthBytes;
        const bool whole = length <= uint64_t(end - p);
        if (!length || (!whole && !cut)) return false;
        if (hevc) {
            const unsigned type = (p[0] >> 1) & 0x3f;
            if (type < 32) return type >= 16 && type <= 23;
        } else {
            const unsigned type = p[0] & 0x1f;
            if (type >= 1 && type <= 5) return type == 5;
        }
        if (!whole) return false;
        p += length;
    }
    return false;
}

// The sample's bytes in the first piece of a dfrm (VtPieces.h), up to its end: the atoms there give the length of the whole.
inline bool frontOfSample(const uint8_t *m, uint32_t n, const uint8_t *&data, const uint8_t *&end) {
    Param sbf;
    if (!param(m, n, cc(",sbf"), sbf) || sbf.size < 16 || be32(sbf.value + 4) != cc("sbuf")) return false;
    const uint8_t *at = sbf.value + 8;
    end = sbf.value + sbf.size;
    while (end - at >= 8) {
        if (be32(at + 4) == cc("sdat")) { data = at + 8; return true; }
        Atom atom;
        if (!next(at, end, atom)) return false;
    }
    return false;
}

}  // namespace vtwire
