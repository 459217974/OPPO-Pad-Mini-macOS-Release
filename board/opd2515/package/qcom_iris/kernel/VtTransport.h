// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// One message of the guest's as VtParavirt.cpp takes it: its IOSurface IDs and its record. Portable: tests/video_host_test.cpp.
#pragma once
#include <stdint.h>
#include <string.h>

namespace vttransport {

constexpr uint32_t HeaderBytes = 48;   // the 'vtpv' atom
constexpr uint32_t MaxSurfaces = 5;
constexpr uint32_t LogEntries = 32;

inline uint32_t big32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline uint64_t big64(const uint8_t *p) { return uint64_t(big32(p)) << 32 | big32(p + 4); }

// Who sent a message, its header, its IOSurfaces and its first payload bytes (after the header).
struct Record {
    uint32_t seq, pid, length, surface_count;
    uint32_t type, flags;
    uint64_t request;
    uint8_t uuid[16];
    uint32_t surfaces[MaxSurfaces];
    uint32_t reserved;
    uint8_t payload[64];
};

struct Surfaces {
    uint32_t id[MaxSurfaces];
    unsigned count;
};

// The IDs that go with a message, up to the first 0: out of the call's own arguments. The records are every process's (a decoder's
// and an encoder's messages come at once, each under its own client's lock), so nothing a message is handled by is read from there.
inline Surfaces messageSurfaces(const uint64_t *ids, unsigned count) {
    Surfaces s = {};
    while (s.count < count && s.count < MaxSurfaces && ids[s.count]) {
        s.id[s.count] = uint32_t(ids[s.count]);
        ++s.count;
    }
    return s;
}

// A message (at least HeaderBytes) taken: recorded, in a slot no other message takes until LogEntries more have come, and its surfaces.
inline Surfaces takeMessage(Record *log, volatile uint32_t *messages, uint32_t pid, const uint8_t *bytes, uint32_t length,
                            const uint64_t *ids, unsigned count) {
    const Surfaces surfaces = messageSurfaces(ids, count);
    const uint32_t seq = __atomic_fetch_add(messages, 1, __ATOMIC_RELAXED);
    Record &r = log[seq % LogEntries];
    r.seq = seq;
    r.pid = pid;
    r.length = length;
    r.type = big32(bytes + 8);
    r.flags = big32(bytes + 12);
    memcpy(r.uuid, bytes + 16, sizeof r.uuid);
    r.request = big64(bytes + 32);
    r.surface_count = surfaces.count;
    memcpy(r.surfaces, surfaces.id, sizeof r.surfaces);
    memset(r.payload, 0, sizeof r.payload);
    memcpy(r.payload, bytes + HeaderBytes, length - HeaderBytes < sizeof r.payload ? length - HeaderBytes : sizeof r.payload);
    return surfaces;
}

}  // namespace vttransport
