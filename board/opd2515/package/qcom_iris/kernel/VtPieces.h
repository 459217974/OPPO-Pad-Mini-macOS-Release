// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// A frame to decode that comes in several messages, joined into the one it would have been (VtHost.cpp, dfrm).
// Portable: tests/video_host_test.cpp.
//
// The guest (ParavirtualizedVideoDecoder_DecodeFrameWithOptions, macOS 27.3) makes no dfrm longer than 2 MiB, header and
// parameters included. A sample buffer that does not fit goes in pieces, all of them dfrm:
//   the first: ,frm ,dfl (,fop) and, last, a ,sbf para with as much of the serialized sample buffer as fits;
//   each one after it: a ,sbf para with the next bytes, and no other parameter.
// Every piece but the last has the flags 0x10 with the request bit off and request ID 0, is sent one way and is not answered.
// The last has the ordinary flags (1) and the request ID, and is the only one answered. No piece names an IOSurface, a request it
// belongs to or its place in the order: the session's UUID is all there is, and Apple's host too keeps one unfinished message per
// session. A piece with ,frm therefore starts a frame, and an unfinished one before it (the guest gave up sending it, and ended
// that frame itself) goes. The encoder's messages (efrm) are never sent in pieces: their pictures are IOSurfaces.
#pragma once
#include <stdint.h>
#include <string.h>
#include "VtWire.h"

namespace vtwire {

constexpr uint32_t FlagPiece = 0x10;
// One frame's: above any the device takes (its largest OUTPUT buffer is 13.5 MiB, VP9's and AV1's; iris_dec_bitstream_buffer_size),
// with room for the sample buffer's other atoms.
constexpr uint32_t MaxJoinedBytes = 16u << 20;
constexpr uint32_t MaxHeldBytes = 64u << 20;     // of all sessions of a client, as a single message's limit (VtParavirt.cpp)

// What one session's message may take while the client's others keep `others` bytes.
constexpr uint32_t roomForPieces(uint64_t others) {
    const uint64_t left = others < MaxHeldBytes ? MaxHeldBytes - others : 0;
    return left < MaxJoinedBytes ? uint32_t(left) : MaxJoinedBytes;
}

// Memory: static void *allocate(uint32_t bytes), null when there is none, and static void release(void *, uint32_t bytes).
// The caller locks.
template <typename Memory> class MessagePieces {
public:
    enum class Result : uint8_t {
        Whole,    // not in pieces: to be handled as it came
        Held,     // a piece, kept; not to be answered
        Joined,   // the last piece: bytes() is the whole message, with the last piece's flags and request ID, until clear()
        Failed,   // the last piece of one that could not be joined: frame() is to end with error()
    };

    MessagePieces() = default;
    MessagePieces(const MessagePieces &) = delete;
    MessagePieces &operator=(const MessagePieces &) = delete;
    ~MessagePieces() { clear(); }

    // room(): the bytes that may be kept now, asked for only when there is a piece to keep.
    template <typename Room> Result take(const uint8_t *m, uint32_t n, const Header &h, Room &&room) {
        const bool more = h.flags & FlagPiece;
        int64_t frame;
        if (paramS64(m, n, cc(",frm"), frame)) {
            clear();
            if (!more) return Result::Whole;
            open_ = true;
            frame_ = frame;
            paramS32(m, n, cc(",dfl"), decodeFlags_);
            room_ = room();
            begin(m, n);
            return Result::Held;
        }
        if (!open_) return more ? Result::Held : Result::Whole;
        if (!error_) {
            room_ = room();
            append(m, n);
        }
        if (more) return Result::Held;
        open_ = false;
        if (error_) return Result::Failed;
        put32(bytes_ + 12, h.flags);
        put64(bytes_ + 32, h.request);
        return Result::Joined;
    }

    // What is kept, let go.
    void clear() {
        drop();
        open_ = false;
        error_ = 0;
        frame_ = 0;
        decodeFlags_ = 0;
    }

    const uint8_t *bytes() const { return bytes_; }
    uint32_t size() const { return size_; }
    uint32_t held() const { return capacity_; }
    int64_t frame() const { return frame_; }
    int32_t decodeFlags() const { return decodeFlags_; }   // the frame's ,dfl, which only the first piece has
    int32_t error() const { return error_; }

private:
    void drop() {
        if (bytes_) Memory::release(bytes_, capacity_);
        bytes_ = nullptr;
        size_ = capacity_ = sample_ = 0;
    }
    // The memory goes at once; the frame is remembered for the last piece.
    void fail(int32_t error) { drop(); error_ = error; }

    // Room for `extra` more bytes.
    bool reserve(uint32_t extra) {
        const uint64_t need = uint64_t(size_) + extra;
        if (need > MaxJoinedBytes) { fail(-12902); return false; }      // kVTParameterErr
        if (need <= capacity_) return true;
        if (need > room_) { fail(-12904); return false; }               // kVTAllocationFailedErr
        uint64_t capacity = uint64_t(capacity_) * 2;
        if (capacity < need) capacity = need;
        if (capacity > MaxJoinedBytes) capacity = MaxJoinedBytes;
        if (capacity > room_) capacity = room_;
        uint8_t *larger = static_cast<uint8_t *>(Memory::allocate(uint32_t(capacity)));
        if (!larger) { fail(-12904); return false; }
        if (size_) memcpy(larger, bytes_, size_);
        if (bytes_) Memory::release(bytes_, capacity_);
        bytes_ = larger;
        capacity_ = uint32_t(capacity);
        return true;
    }

    // The first piece as it is. The guest can still write to `m`: everything found in it is found in the copy.
    void begin(const uint8_t *m, uint32_t n) {
        if (!reserve(n)) return;
        memcpy(bytes_, m, n);
        size_ = n;
        const uint8_t *at = bytes_, *end = bytes_ + n;
        Atom atom;
        while (next(at, end, atom))
            if (atom.type == cc("para") && atom.size >= 8 && be32(atom.body) == cc(",sbf")) sample_ = uint32_t(atom.body - 8 - bytes_);
        // The bytes to come go at the message's end, which has to be the sample buffer's.
        if (at != end || (sample_ && be32(bytes_ + sample_) != size_ - sample_)) fail(-12902);
    }

    void append(const uint8_t *m, uint32_t n) {
        Param p;
        if (!param(m, n, cc(",sbf"), p) || p.type != cc("=sbf")) { fail(-12902); return; }
        const uint32_t head = sample_ ? 0 : 16;   // the first piece's other parameters left the sample buffer no room
        if (!reserve(p.size + head)) return;
        if (head) {
            sample_ = size_;
            put32(bytes_ + size_ + 4, cc("para"));
            put32(bytes_ + size_ + 8, cc(",sbf"));
            put32(bytes_ + size_ + 12, cc("=sbf"));
            size_ += head;
        }
        memcpy(bytes_ + size_, p.value, p.size);
        size_ += p.size;
        put32(bytes_ + sample_, size_ - sample_);
    }

    uint8_t *bytes_ = nullptr;
    uint32_t size_ = 0, capacity_ = 0;
    uint32_t room_ = 0;     // capacity_'s limit for the piece being taken
    uint32_t sample_ = 0;   // where the ,sbf para is; 0: none yet
    int64_t frame_ = 0;
    int32_t error_ = 0;
    int32_t decodeFlags_ = 0;
    bool open_ = false;     // a first piece came, the last has not
};

}  // namespace vtwire
