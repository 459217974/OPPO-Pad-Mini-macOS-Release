// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// How many decoder sessions the device keeps at once (VtHost.cpp makeRoom).
#pragma once
#include <stdint.h>

namespace vtwire {

// Tight: a session that has been idle may lose its place. None: the least recently fed one that owes nothing does.
enum class DeviceRoom : uint8_t { Enough, Tight, None };

constexpr uint64_t pictureBlocks(uint32_t width, uint32_t height) { return uint64_t((width + 15) / 16) * ((height + 15) / 16); }

// A session's memory grows with its picture, so the pictures count too: two others are tight and three too many only when
// all pictures, the new one included, are larger than two or three of 4096x2160. The limit is the memory of the program
// that shows them; the hardware takes more (OPPO's msm_vidc_alor.c: 16 sessions, 4 of 4K, MAX_MBPF 139264). IrisMedia.cpp
// has 8 places for all sessions; one stays free for an encoder.
constexpr uint64_t kBlocks4k = pictureBlocks(4096, 2160);
constexpr unsigned kTightSessions = 5, kMostSessions = 7;

// `others` sessions of `otherBlocks` together are open, one of `ownBlocks` is to come.
constexpr DeviceRoom deviceRoom(unsigned others, uint64_t otherBlocks, uint64_t ownBlocks) {
    const uint64_t blocks = otherBlocks + ownBlocks;
    if (others >= kMostSessions || (others >= 3 && blocks > 3 * kBlocks4k)) return DeviceRoom::None;
    if (others >= kTightSessions || (others >= 2 && blocks > 2 * kBlocks4k)) return DeviceRoom::Tight;
    return DeviceRoom::Enough;
}

}  // namespace vtwire
