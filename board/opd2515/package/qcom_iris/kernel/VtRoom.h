// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// How many decoder sessions the device keeps at once, and which goes for a new one (VtHost.cpp makeRoom).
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

// What the device refused the new session: nothing; a place (iris_media_open, all 8 taken), which one session gives; or the
// start of its stream, for want of what the pictures take together, so the counts hold for the rest once one has gone.
enum class Refusal : uint8_t { None, Place, Start };

// An open session as makeRoom sees it. idle: given nothing for EvictIdleMs. drainable: every frame fed, at most EvictFrames to
// come out (drained before it goes). finished: its stream ended (dfin), and its player is not one that only waits for its pictures.
struct RoomSession {
    uint64_t blocks, lastInputAt;
    bool encoder, idle, drainable, finished;
};

// The other open sessions, added one by one; victim() is the one to go next, null for none.
template <typename Handle> struct RoomSurvey {
    unsigned open = 0;
    uint64_t blocks = 0;
    Handle *oldest = nullptr, *oldestIdle = nullptr, *oldestDone = nullptr;

    constexpr void add(Handle *handle, const RoomSession &s) {
        ++open;
        blocks += s.blocks;
        // An encoder takes a place and memory, but cannot start again at a sync sample: it is never the one to go.
        if (s.encoder) return;
        if (!oldest || s.lastInputAt < oldestAt) { oldest = handle; oldestAt = s.lastInputAt; }
        if (!s.drainable) return;
        if (!oldestDone || s.lastInputAt < doneAt) { oldestDone = handle; doneAt = s.lastInputAt; }
        // Of the idle ones, one whose stream finished first, then the least recently fed. Not one with more to come out: the
        // player reads a clip in at once and shows it over seconds -- the clip on screen, cut (11-04: its frames failed, the
        // player killed).
        if (s.idle && (!oldestIdle || (s.finished && !idleFinished) || (s.finished == idleFinished && s.lastInputAt < idleAt))) {
            oldestIdle = handle;
            idleAt = s.lastInputAt;
            idleFinished = s.finished;
        }
    }

    // `gone`: one has gone for this new session already.
    constexpr Handle *victim(uint64_t ownBlocks, Refusal refusal, bool gone) const {
        if (refusal != Refusal::None && !gone) return oldest;
        if (refusal == Refusal::Place) return nullptr;
        const DeviceRoom room = deviceRoom(open, blocks, ownBlocks);
        return room == DeviceRoom::None ? oldestDone : room == DeviceRoom::Tight ? oldestIdle : nullptr;
    }

private:
    uint64_t oldestAt = 0, doneAt = 0, idleAt = 0;
    bool idleFinished = false;
};

}  // namespace vtwire
