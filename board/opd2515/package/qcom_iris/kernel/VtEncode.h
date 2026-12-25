// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// The portable half of VideoToolbox's encoder sessions (VtHost.cpp).
#pragma once
#include <stdint.h>

namespace vtwire {

// A program that encodes a file gives frames much faster than the encoder takes them, and an error here ends its export.
// With more than EncodeInFlight frames in the encoder an efrm's reply is held: VideoToolbox waits for it (10 s at most, its
// codec reply timeout) and gives no other frame on that thread. One held for EncodeStallMs is answered anyway.
constexpr unsigned EncodeInFlight = 16, MaxHeldEncodes = 16;
constexpr uint32_t EncodeStallMs = 2000;

struct HeldEncode {
    uint64_t request;
    int64_t frame;
    uint64_t at;
};

// The efrms not yet answered, the oldest first. The caller locks.
class EncodeGate {
public:
    unsigned count() const { return count_; }
    // When the oldest was held; UINT64_MAX with none.
    uint64_t since() const { return count_ ? held_[0].at : UINT64_MAX; }
    // An efrm whose frame is the `inEncoder`th in the encoder: whether its reply is held.
    bool hold(uint64_t request, int64_t frame, uint64_t now, unsigned inEncoder) {
        if (stalled_ || inEncoder <= EncodeInFlight || count_ == MaxHeldEncodes) return false;
        held_[count_++] = {request, frame, now};
        return true;
    }
    bool releasable(unsigned inEncoder) const { return count_ && inEncoder <= EncodeInFlight; }
    // The oldest, if the encoder has room for its caller's next frame.
    bool release(unsigned inEncoder, HeldEncode &held) {
        if (inEncoder <= EncodeInFlight) stalled_ = false;
        return releasable(inEncoder) && take(held);
    }
    // The oldest, whatever the encoder has.
    bool take(HeldEncode &held) {
        if (!count_) return false;
        held = held_[0];
        --count_;
        for (unsigned i = 0; i < count_; ++i) held_[i] = held_[i + 1];
        return true;
    }
    // Nothing has come out for EncodeStallMs: no reply is held till the encoder has room again, so that an encoder that hangs
    // costs the program one such wait and not one for every frame.
    void stall() { stalled_ = true; }
    void reset() { count_ = 0; stalled_ = false; }

private:
    HeldEncode held_[MaxHeldEncodes] = {};
    unsigned count_ = 0;
    bool stalled_ = false;
};

}  // namespace vtwire
