// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Freestanding SHA-256, HMAC-SHA-256 and PBKDF2 for the OPD2515 account credentials. No heap, no tables indexed
// by secret data, no FP/NEON. Every frame stays below the 512-byte driver budget.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace opd2515_sec {

inline void wipe(void *data, size_t n) {
    __builtin_memset(data, 0, n);
    __asm__ volatile("" : : "r"(data) : "memory");
}

inline bool equalConstantTime(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t difference = 0;
    for (size_t i = 0; i < n; ++i) difference |= static_cast<uint8_t>(a[i] ^ b[i]);
    return difference == 0;
}

inline uint32_t loadLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 |
           static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[3]) << 24;
}

inline void storeLe32(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}

class Sha256 {
    uint32_t h_[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    uint8_t buffer_[64] = {};
    uint64_t total_ = 0;
    uint32_t fill_ = 0;

    static uint32_t rotate(uint32_t v, unsigned n) { return v >> n | v << (32 - n); }

    __attribute__((noinline)) void block(const uint8_t *p) {
        static constexpr uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
        uint32_t w[16], s[8];
        for (unsigned i = 0; i < 16; ++i) {
            w[i] = static_cast<uint32_t>(p[4 * i]) << 24 | static_cast<uint32_t>(p[4 * i + 1]) << 16 |
                   static_cast<uint32_t>(p[4 * i + 2]) << 8 | p[4 * i + 3];
        }
        for (unsigned i = 0; i < 8; ++i) s[i] = h_[i];
        for (unsigned i = 0; i < 64; ++i) {
            if (i >= 16) {
                const uint32_t a = w[(i + 1) & 15], b = w[(i + 14) & 15];
                w[i & 15] += (rotate(a, 7) ^ rotate(a, 18) ^ (a >> 3)) + w[(i + 9) & 15] +
                             (rotate(b, 17) ^ rotate(b, 19) ^ (b >> 10));
            }
            const uint32_t t1 = s[7] + (rotate(s[4], 6) ^ rotate(s[4], 11) ^ rotate(s[4], 25)) +
                                ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i & 15];
            const uint32_t t2 = (rotate(s[0], 2) ^ rotate(s[0], 13) ^ rotate(s[0], 22)) +
                                ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            s[7] = s[6]; s[6] = s[5]; s[5] = s[4]; s[4] = s[3] + t1;
            s[3] = s[2]; s[2] = s[1]; s[1] = s[0]; s[0] = t1 + t2;
        }
        for (unsigned i = 0; i < 8; ++i) h_[i] += s[i];
    }

public:
    ~Sha256() { wipe(this, sizeof(*this)); }

    void update(const void *data, size_t n) {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        total_ += n;
        while (n) {
            if (!fill_ && n >= 64) {
                block(p);
                p += 64;
                n -= 64;
                continue;
            }
            buffer_[fill_++] = *p++;
            --n;
            if (fill_ == 64) {
                block(buffer_);
                fill_ = 0;
            }
        }
    }

    void final(uint8_t out[32]) {
        const uint64_t bits = total_ * 8;
        const uint8_t one = 0x80, zero = 0;
        update(&one, 1);
        while (fill_ != 56) update(&zero, 1);
        uint8_t length[8];
        for (unsigned i = 0; i < 8; ++i) length[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
        update(length, 8);
        for (unsigned i = 0; i < 32; ++i) out[i] = static_cast<uint8_t>(h_[i / 4] >> (24 - 8 * (i % 4)));
    }
};

// Keeps the two padded key blocks absorbed, so a PBKDF2 round costs two compressions.
class HmacSha256 {
    Sha256 inner_, outer_;

public:
    __attribute__((noinline)) HmacSha256(const uint8_t *key, size_t n) {
        uint8_t pad[64] = {};
        if (n > sizeof(pad)) {
            Sha256 hash;
            hash.update(key, n);
            hash.final(pad);
        } else {
            for (size_t i = 0; i < n; ++i) pad[i] = key[i];
        }
        for (uint8_t &b : pad) b ^= 0x36;
        inner_.update(pad, sizeof(pad));
        for (uint8_t &b : pad) b ^= 0x36 ^ 0x5c;
        outer_.update(pad, sizeof(pad));
        wipe(pad, sizeof(pad));
    }
    void update(const void *data, size_t n) { inner_.update(data, n); }
    __attribute__((noinline)) void final(uint8_t out[32]) {
        uint8_t digest[32];
        inner_.final(digest);
        outer_.update(digest, sizeof(digest));
        outer_.final(out);
        wipe(digest, sizeof(digest));
    }
};

// Subkey = HMAC-SHA256(key, label).
template <size_t N>
inline void deriveKey(const uint8_t key[32], const char (&label)[N], uint8_t out[32]) {
    HmacSha256 mac(key, 32);
    mac.update(label, N - 1);
    mac.final(out);
}

__attribute__((noinline)) inline void pbkdf2Round(const HmacSha256 &keyed, uint8_t u[32]) {
    HmacSha256 mac = keyed;
    mac.update(u, 32);
    mac.final(u);
}

__attribute__((noinline)) inline void pbkdf2First(const HmacSha256 &keyed, const uint8_t *salt, size_t saltLength,
                                                  uint8_t u[32]) {
    const uint8_t index[4] = {0, 0, 0, 1};
    HmacSha256 mac = keyed;
    mac.update(salt, saltLength);
    mac.update(index, sizeof(index));
    mac.final(u);
}

// PBKDF2-HMAC-SHA256 with a single 32-byte output block.
__attribute__((noinline)) inline void pbkdf2(const uint8_t *password, size_t passwordLength, const uint8_t *salt,
                                             size_t saltLength, uint32_t iterations, uint8_t out[32]) {
    const HmacSha256 keyed(password, passwordLength);
    uint8_t u[32];
    pbkdf2First(keyed, salt, saltLength, u);
    for (unsigned i = 0; i < 32; ++i) out[i] = u[i];
    for (uint32_t round = 1; round < iterations; ++round) {
        pbkdf2Round(keyed, u);
        for (unsigned i = 0; i < 32; ++i) out[i] ^= u[i];
    }
    wipe(u, sizeof(u));
}

} // namespace opd2515_sec
