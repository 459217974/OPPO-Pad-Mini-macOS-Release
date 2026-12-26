// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Portions adapted from onepluspad-2pro-macos (drivers/common/platform/KeyStoreStandIn.cpp, BSD-2-Clause-Patent),
// Copyright (c) 2026 yzddMr6 and contributors: the bounds of the binary property list reader and of the record.
//
// A login password checked as OpenDirectory checks it (shadowhash_helpers_verify): PBKDF2-HMAC-SHA512 with the salt and
// the iteration count of the SALTED-SHA512-PBKDF2 entry in the ShadowHashData of the account's local record, all 128
// bytes compared. Nothing of the password is kept. Freestanding, so that it also builds on a host: no heap, no tables
// indexed by secret data, no FP/NEON, and every frame below the 512-byte driver budget.
//
// The record is /private/var/db/dslocal/nodes/Default/users/<name>.plist, a binary property list whose values are
// arrays: "uid" holds the uid as a decimal string, "authentication_authority" strings such as ";ShadowHash;HASHLIST:<...>"
// and ";DisabledUser;", "ShadowHashData" one data object, itself a binary property list:
//   { "SALTED-SHA512-PBKDF2" = { entropy = <128 bytes>; salt = <32 bytes>; iterations = <integer>; }; ... }
//
// A record without ";ShadowHash;" in authentication_authority is not checked here (OpenDirectory would not check its
// ShadowHashData either). A record with ";DisabledUser;" never matches. Password policies (lockout after failures,
// expiry, and isDisabled in accountPolicyData, which pwpolicy -disableuser sets) are not read: the Secure Enclave of a
// Mac checks an unlock against the user's keybag without them, and the kernel's own count of failures and delays applies
// instead.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "Opd2515SecureCrypto.h"

namespace opd2515_shadow {

using opd2515_sec::wipe;

// Results of opd2515_shadow_check.
enum Verdict : int32_t {
    kShadowMatch = 0,
    kShadowWrong = 1,    // also every password of a disabled account
    kShadowMissing = 2,  // no readable local record of the session's account with a usable SALTED-SHA512-PBKDF2 entry
};

constexpr size_t kMaxRecordBytes = 1u << 20;  // a record with its picture: tens of KiB
constexpr size_t kMaxShadowBytes = 4096;      // SALTED-SHA512-PBKDF2 and SRP-RFC5054-4096-SHA512-PBKDF2: under 1 KiB
constexpr size_t kEntropyBytes = 128, kSaltBytes = 32;  // what shadowhash_helpers_verify passes to CCKeyDerivationPBKDF
// OpenDirectory calibrates the count to about 100 ms of CommonCrypto, tens of thousands of rounds. A count above a
// million makes the record unusable here (it goes to opd-unlockd), so that a damaged record holds the caller for at most
// about 1.5 s of the host's time.
constexpr int64_t kMinIterations = 1, kMaxIterations = 1000000;
constexpr size_t kMaxRecordName = 255 - 6;  // "<name>.plist" within a file name

struct ShadowHash {
    uint8_t entropy[kEntropyBytes];
    uint8_t salt[kSaltBytes];
    uint32_t iterations;
};

// ---- SHA-512 (FIPS 180-4) ----

constexpr uint64_t kSha512Iv[8] = {0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull,
                                   0xa54ff53a5f1d36f1ull, 0x510e527fade682d1ull, 0x9b05688c2b3e6c1full,
                                   0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull};

inline uint64_t rotate64(uint64_t v, unsigned n) { return v >> n | v << (64 - n); }

__attribute__((noinline)) inline void sha512Block(uint64_t h[8], const uint8_t *p) {
    static constexpr uint64_t k[80] = {
        0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull,
        0x3956c25bf348b538ull, 0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull,
        0xd807aa98a3030242ull, 0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
        0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull, 0xc19bf174cf692694ull,
        0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
        0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
        0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull,
        0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull, 0x06ca6351e003826full, 0x142929670a0e6e70ull,
        0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
        0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
        0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull,
        0xd192e819d6ef5218ull, 0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
        0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull,
        0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull,
        0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
        0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull,
        0xca273eceea26619cull, 0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull,
        0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
        0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull,
        0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull};
    uint64_t w[16], s[8];
    for (unsigned i = 0; i < 16; ++i) {
        uint64_t v = 0;
        for (unsigned j = 0; j < 8; ++j) v = v << 8 | p[8 * i + j];
        w[i] = v;
    }
    for (unsigned i = 0; i < 8; ++i) s[i] = h[i];
    for (unsigned i = 0; i < 80; ++i) {
        if (i >= 16) {
            const uint64_t a = w[(i + 1) & 15], b = w[(i + 14) & 15];
            w[i & 15] += (rotate64(a, 1) ^ rotate64(a, 8) ^ (a >> 7)) + w[(i + 9) & 15] +
                         (rotate64(b, 19) ^ rotate64(b, 61) ^ (b >> 6));
        }
        const uint64_t t1 = s[7] + (rotate64(s[4], 14) ^ rotate64(s[4], 18) ^ rotate64(s[4], 41)) +
                            ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i & 15];
        const uint64_t t2 = (rotate64(s[0], 28) ^ rotate64(s[0], 34) ^ rotate64(s[0], 39)) +
                            ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        s[7] = s[6]; s[6] = s[5]; s[5] = s[4]; s[4] = s[3] + t1;
        s[3] = s[2]; s[2] = s[1]; s[1] = s[0]; s[0] = t1 + t2;
    }
    for (unsigned i = 0; i < 8; ++i) h[i] += s[i];
    wipe(w, sizeof(w));
    wipe(s, sizeof(s));
}

inline void storeDigest(const uint64_t h[8], uint8_t out[64]) {
    for (unsigned i = 0; i < 64; ++i) out[i] = static_cast<uint8_t>(h[i / 8] >> (56 - 8 * (i % 8)));
}

class Sha512 {
    uint64_t h_[8];
    uint8_t buffer_[128] = {};
    uint64_t total_;  // bytes
    uint32_t fill_ = 0;

public:
    Sha512() : total_(0) {
        for (unsigned i = 0; i < 8; ++i) h_[i] = kSha512Iv[i];
    }
    // Goes on from a state that has taken `absorbed` bytes, a multiple of 128.
    Sha512(const uint64_t state[8], uint64_t absorbed) : total_(absorbed) {
        for (unsigned i = 0; i < 8; ++i) h_[i] = state[i];
    }
    ~Sha512() { wipe(this, sizeof(*this)); }

    void update(const void *data, size_t n) {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        total_ += n;
        while (n) {
            if (!fill_ && n >= 128) {
                sha512Block(h_, p);
                p += 128;
                n -= 128;
                continue;
            }
            buffer_[fill_++] = *p++;
            --n;
            if (fill_ == 128) {
                sha512Block(h_, buffer_);
                fill_ = 0;
            }
        }
    }

    void final(uint8_t out[64]) {
        const uint64_t bits = total_ * 8;
        const uint8_t one = 0x80, zero = 0;
        update(&one, 1);
        while (fill_ != 112) update(&zero, 1);
        uint8_t length[16] = {};  // 128 bits, of which the upper 64 stay zero
        for (unsigned i = 0; i < 8; ++i) length[8 + i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
        update(length, sizeof(length));
        storeDigest(h_, out);
    }
};

// ---- PBKDF2-HMAC-SHA512 (RFC 8018 5.2, RFC 2104) ----

// The two padded key blocks, absorbed. Every later HMAC of a 64-byte message then costs two compressions.
struct HmacSha512Key {
    uint64_t inner[8], outer[8];
};

__attribute__((noinline)) inline void hashLongKey(const uint8_t *key, size_t n, uint8_t out[64]) {
    Sha512 hash;
    hash.update(key, n);
    hash.final(out);
}

__attribute__((noinline)) inline void hmacSha512Key(const uint8_t *key, size_t n, HmacSha512Key &out) {
    uint8_t pad[128] = {};
    if (n > sizeof(pad)) {
        hashLongKey(key, n, pad);
    } else {
        for (size_t i = 0; i < n; ++i) pad[i] = key[i];
    }
    for (uint8_t &b : pad) b ^= 0x36;
    for (unsigned i = 0; i < 8; ++i) out.inner[i] = kSha512Iv[i];
    sha512Block(out.inner, pad);
    for (uint8_t &b : pad) b ^= 0x36 ^ 0x5c;
    for (unsigned i = 0; i < 8; ++i) out.outer[i] = kSha512Iv[i];
    sha512Block(out.outer, pad);
    wipe(pad, sizeof(pad));
}

// SHA-512 of one absorbed block followed by the 64 bytes of `m`, written over `m`.
__attribute__((noinline)) inline void afterKeyBlock(const uint64_t state[8], uint8_t m[64]) {
    uint8_t block[128] = {};
    uint64_t h[8];
    for (unsigned i = 0; i < 64; ++i) block[i] = m[i];
    block[64] = 0x80;
    block[126] = 0x06;  // (128 + 64) * 8 = 0x600 bits
    for (unsigned i = 0; i < 8; ++i) h[i] = state[i];
    sha512Block(h, block);
    storeDigest(h, m);
    wipe(block, sizeof(block));
    wipe(h, sizeof(h));
}

// U1 of the output block `index`: HMAC(password, salt || INT(index)).
__attribute__((noinline)) inline void pbkdf2Sha512First(const HmacSha512Key &key, const uint8_t *salt, size_t saltLength,
                                                        uint32_t index, uint8_t u[64]) {
    const uint8_t counter[4] = {static_cast<uint8_t>(index >> 24), static_cast<uint8_t>(index >> 16),
                                static_cast<uint8_t>(index >> 8), static_cast<uint8_t>(index)};
    {
        Sha512 inner(key.inner, 128);
        inner.update(salt, saltLength);
        inner.update(counter, sizeof(counter));
        inner.final(u);
    }
    afterKeyBlock(key.outer, u);
}

__attribute__((noinline)) inline void pbkdf2Sha512(const uint8_t *password, size_t passwordLength, const uint8_t *salt,
                                                   size_t saltLength, uint32_t iterations, uint8_t *out,
                                                   size_t outLength) {
    HmacSha512Key key;
    uint8_t u[64], t[64];
    hmacSha512Key(password, passwordLength, key);
    for (uint32_t index = 1; outLength; ++index) {
        pbkdf2Sha512First(key, salt, saltLength, index, u);
        for (unsigned i = 0; i < 64; ++i) t[i] = u[i];
        for (uint32_t round = 1; round < iterations; ++round) {
            afterKeyBlock(key.inner, u);
            afterKeyBlock(key.outer, u);
            for (unsigned i = 0; i < 64; ++i) t[i] ^= u[i];
        }
        const size_t take = outLength < 64 ? outLength : 64;
        for (size_t i = 0; i < take; ++i) out[i] = t[i];
        out += take;
        outLength -= take;
    }
    wipe(&key, sizeof(key));
    wipe(u, sizeof(u));
    wipe(t, sizeof(t));
}

// Compared in constant time.
__attribute__((noinline)) inline bool shadowMatches(const uint8_t *password, size_t length, const ShadowHash &hash) {
    uint8_t derived[kEntropyBytes];
    pbkdf2Sha512(password, length, hash.salt, kSaltBytes, hash.iterations, derived, sizeof(derived));
    const bool ok = opd2515_sec::equalConstantTime(derived, hash.entropy, sizeof(derived));
    wipe(derived, sizeof(derived));
    return ok;
}

// ---- bplist00 ----

// Every offset, length and reference is checked against the buffer, and an object of an unexpected type fails the
// lookup. Only what a record needs: dictionaries with ASCII keys, arrays, data, ASCII strings and integers.
class PropertyList {
    const uint8_t *bytes_ = nullptr;
    size_t table_ = 0;  // the offset table; objects lie in [8, table_)
    uint64_t count_ = 0, top_ = 0;
    uint8_t offsetSize_ = 0, refSize_ = 0;

    static uint64_t bigEndian(const uint8_t *p, size_t n) {
        uint64_t v = 0;
        for (size_t i = 0; i < n; ++i) v = v << 8 | p[i];
        return v;
    }
    static bool validWidth(uint8_t width) { return width == 1 || width == 2 || width == 4 || width == 8; }
    uint64_t refAt(size_t at) const { return bigEndian(bytes_ + at, refSize_); }

    // `count`: bytes for an integer, elements otherwise.
    bool object(uint64_t ref, uint8_t &type, uint64_t &count, size_t &body) const {
        if (ref >= count_) return false;
        const uint64_t at = bigEndian(bytes_ + table_ + ref * offsetSize_, offsetSize_);
        if (at < 8 || at >= table_) return false;
        type = bytes_[at] >> 4;
        count = bytes_[at] & 0xf;
        body = static_cast<size_t>(at) + 1;
        if (type == 0x1) {
            if (count > 3 || (size_t(1) << count) > table_ - body) return false;
            count = size_t(1) << count;
            return true;
        }
        if (count == 0xf) {
            if (body >= table_ || bytes_[body] >> 4 != 0x1 || (bytes_[body] & 0xf) > 3) return false;
            const size_t width = size_t(1) << (bytes_[body] & 0xf);
            if (width > table_ - body - 1) return false;
            count = bigEndian(bytes_ + body + 1, width);
            body += 1 + width;
        }
        return true;
    }
    bool fits(size_t body, uint64_t count, size_t unit) const { return count <= (table_ - body) / unit; }
    bool typed(uint64_t ref, uint8_t want, size_t unit, uint64_t &count, size_t &body) const {
        uint8_t type = 0;
        return object(ref, type, count, body) && type == want && fits(body, count, unit);
    }

public:
    bool open(const uint8_t *bytes, size_t n) {
        static constexpr uint8_t kMagic[8] = {'b', 'p', 'l', 'i', 's', 't', '0', '0'};
        if (n < 8 + 1 + 32 || __builtin_memcmp(bytes, kMagic, sizeof(kMagic)) != 0) return false;
        const uint8_t *trailer = bytes + n - 32;
        const uint64_t table = bigEndian(trailer + 24, 8);
        offsetSize_ = trailer[6];
        refSize_ = trailer[7];
        count_ = bigEndian(trailer + 8, 8);
        top_ = bigEndian(trailer + 16, 8);
        if (!validWidth(offsetSize_) || !validWidth(refSize_) || !count_ || top_ >= count_ || table < 9 ||
            table > n - 32 || count_ > (n - 32 - table) / offsetSize_)
            return false;
        bytes_ = bytes;
        table_ = static_cast<size_t>(table);
        return true;
    }

    uint64_t top() const { return top_; }

    // Every key must be a string, and `key` must occur once.
    bool lookup(uint64_t dict, const char *key, uint64_t &value) const {
        uint64_t count = 0;
        size_t body = 0, found = 0, length = 0;
        if (!typed(dict, 0xd, 2u * refSize_, count, body)) return false;
        while (key[length]) ++length;
        for (uint64_t i = 0; i < count; ++i) {
            uint8_t type = 0;
            uint64_t chars = 0;
            size_t at = 0;
            if (!object(refAt(body + i * refSize_), type, chars, at) || (type != 0x5 && type != 0x6) ||
                !fits(at, chars, type == 0x5 ? 1 : 2))
                return false;
            if (type == 0x5 && chars == length && __builtin_memcmp(bytes_ + at, key, length) == 0) {
                value = refAt(body + (count + i) * refSize_);
                ++found;
            }
        }
        return found == 1;
    }

    // The single element of an array.
    bool only(uint64_t array, uint64_t &element) const {
        uint64_t count = 0;
        size_t body = 0;
        if (!typed(array, 0xa, refSize_, count, body) || count != 1) return false;
        element = refAt(body);
        return true;
    }

    // The elements of an array: element(body, i) for i < count.
    bool array(uint64_t ref, uint64_t &count, size_t &body) const { return typed(ref, 0xa, refSize_, count, body); }
    uint64_t element(size_t body, uint64_t i) const { return refAt(body + i * refSize_); }

    // An ASCII or UTF-16 string: `wide` units of two big-endian bytes.
    bool text(uint64_t ref, const uint8_t *&units, size_t &length, bool &wide) const {
        uint8_t type = 0;
        uint64_t count = 0;
        size_t body = 0;
        if (!object(ref, type, count, body) || (type != 0x5 && type != 0x6) || !fits(body, count, type == 0x5 ? 1 : 2))
            return false;
        units = bytes_ + body;
        length = static_cast<size_t>(count);
        wide = type == 0x6;
        return true;
    }

    bool data(uint64_t ref, const uint8_t *&bytes, size_t &length) const {
        uint64_t count = 0;
        size_t body = 0;
        if (!typed(ref, 0x4, 1, count, body)) return false;
        bytes = bytes_ + body;
        length = static_cast<size_t>(count);
        return true;
    }

    bool ascii(uint64_t ref, const uint8_t *&chars, size_t &length) const {
        uint64_t count = 0;
        size_t body = 0;
        if (!typed(ref, 0x5, 1, count, body)) return false;
        chars = bytes_ + body;
        length = static_cast<size_t>(count);
        return true;
    }

    // Integers of 1, 2 and 4 bytes are unsigned, those of 8 bytes signed.
    bool integer(uint64_t ref, int64_t &value) const {
        uint64_t width = 0;
        size_t body = 0;
        if (!typed(ref, 0x1, 1, width, body)) return false;
        value = static_cast<int64_t>(bigEndian(bytes_ + body, static_cast<size_t>(width)));
        return true;
    }
};

inline bool recordUid(const PropertyList &record, uint32_t &uid) {
    uint64_t array = 0, element = 0;
    const uint8_t *chars = nullptr;
    size_t length = 0;
    if (!record.lookup(record.top(), "uid", array) || !record.only(array, element) ||
        !record.ascii(element, chars, length) || !length || length > 10)
        return false;
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        if (chars[i] < '0' || chars[i] > '9') return false;
        value = value * 10 + static_cast<uint64_t>(chars[i] - '0');
    }
    if (value > 0x7fffffff) return false;
    uid = static_cast<uint32_t>(value);
    return true;
}

inline bool recordShadowHash(const PropertyList &record, ShadowHash &hash) {
    uint64_t array = 0, element = 0, entry = 0, field = 0;
    const uint8_t *bytes = nullptr;
    size_t length = 0;
    PropertyList shadow;
    if (!record.lookup(record.top(), "ShadowHashData", array) || !record.only(array, element) ||
        !record.data(element, bytes, length) || length > kMaxShadowBytes || !shadow.open(bytes, length) ||
        !shadow.lookup(shadow.top(), "SALTED-SHA512-PBKDF2", entry))
        return false;
    if (!shadow.lookup(entry, "entropy", field) || !shadow.data(field, bytes, length) || length != kEntropyBytes)
        return false;
    for (size_t i = 0; i < kEntropyBytes; ++i) hash.entropy[i] = bytes[i];
    if (!shadow.lookup(entry, "salt", field) || !shadow.data(field, bytes, length) || length != kSaltBytes) return false;
    for (size_t i = 0; i < kSaltBytes; ++i) hash.salt[i] = bytes[i];
    int64_t iterations = 0;
    if (!shadow.lookup(entry, "iterations", field) || !shadow.integer(field, iterations) ||
        iterations < kMinIterations || iterations > kMaxIterations)
        return false;
    hash.iterations = static_cast<uint32_t>(iterations);
    return true;
}

// Where `needle` (ASCII) occurs in a string of PropertyList::text: at its start only, or anywhere.
inline bool textHas(const uint8_t *units, size_t length, bool wide, const char *needle, bool atStart) {
    size_t n = 0;
    while (needle[n]) ++n;
    for (size_t from = 0; n <= length && from <= length - n; ++from) {
        size_t i = 0;
        while (i < n && (wide ? units[2 * (from + i)] == 0 && units[2 * (from + i) + 1] == uint8_t(needle[i])
                              : units[from + i] == uint8_t(needle[i])))
            ++i;
        if (i == n) return true;
        if (atStart) return false;
    }
    return false;
}

struct Authority {
    bool shadowHash = false;  // ";ShadowHash;..."
    bool disabled = false;    // ";DisabledUser;"
};

inline bool recordAuthority(const PropertyList &record, Authority &out) {
    uint64_t array = 0, count = 0;
    size_t body = 0;
    if (!record.lookup(record.top(), "authentication_authority", array) || !record.array(array, count, body))
        return false;
    for (uint64_t i = 0; i < count; ++i) {
        const uint8_t *units = nullptr;
        size_t length = 0;
        bool wide = false;
        if (!record.text(record.element(body, i), units, length, wide)) return false;
        out.shadowHash = out.shadowHash || textHas(units, length, wide, ";ShadowHash;", true);
        out.disabled = out.disabled || textHas(units, length, wide, ";DisabledUser;", false);
    }
    return true;
}

enum RecordKind {
    kOtherRecord,        // not a record, or the record of another uid
    kRecordWithHash,     // `hash` holds its SALTED-SHA512-PBKDF2 entry
    kRecordWithoutHash,  // no usable entry, or not checked with ShadowHash
    kRecordDisabled,     // ";DisabledUser;": no password opens it
};

// Whether `bytes` is the record of `uid`, and its hash if it is usable.
inline RecordKind readRecord(const uint8_t *bytes, size_t n, uint32_t uid, ShadowHash &hash) {
    PropertyList record;
    uint32_t owner = 0;
    if (!record.open(bytes, n) || !recordUid(record, owner) || owner != uid) return kOtherRecord;
    Authority authority;
    if (!recordAuthority(record, authority)) return kRecordWithoutHash;
    if (authority.disabled) return kRecordDisabled;
    if (!authority.shadowHash) return kRecordWithoutHash;
    return recordShadowHash(record, hash) ? kRecordWithHash : kRecordWithoutHash;
}

// A short name that names one file in the users directory: letters, digits, '_', '-' and '.', not starting with '.'.
inline bool recordName(const char *name, size_t length) {
    if (!length || length > kMaxRecordName || name[0] == '.') return false;
    for (size_t i = 0; i < length; ++i) {
        const char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
              c == '.'))
            return false;
    }
    return true;
}

} // namespace opd2515_shadow

// Checks `password` for the session of `uid` against that account's local record alone. Returns an
// opd2515_shadow::Verdict.
extern "C" int32_t opd2515_shadow_check(uint32_t uid, const uint8_t *password, size_t length);
