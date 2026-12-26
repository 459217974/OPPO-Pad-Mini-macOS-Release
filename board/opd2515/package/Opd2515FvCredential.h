// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Password-bound account credentials ("SEP credential" / SecureToken) for opendirectoryd.
//
// Requests follow libaks of macOS 27.3 (26C5035r; 26C62 has the same code). Each one is a DER SEQUENCE of OCTET STRINGs
// whose first element, the parameters, may be empty:
//   74 new access token  params password verifier uuid
//   75 verify            params password verifier token acm
//   76 new verifier      params password uuid
//   77 rewrap verifier   params oldPassword oldVerifier uuid newPassword
//   78 blob size         params                               (scalar: 1 token, 2 verifier)
//   84 protection, op 3  params password verifier token       (bind the token)
//                  op 17 four empty fields                    (does this device have volume owners?)
//   85 blob state        params blob
//
// A token belongs to the device: opendirectoryd gives it the UUID of the access token file and shows the same token for
// every account. It is therefore checked by its MAC and never compared with the account UUID in the verifier.
//
// A verifier is a PBKDF2 result keyed with the device root. It can be checked only on this device and only with the
// password. It does not hold a volume key, so it cannot unlock a FileVault volume.
#pragma once

#include "Opd2515AcmCredential.h"
#include "Opd2515SecureCrypto.h"

namespace opd2515_sec {

constexpr uint32_t kFvNewToken = 74, kFvVerify = 75, kFvNewVerifier = 76, kFvRewrapVerifier = 77;
constexpr uint32_t kFvBlobSize = 78, kFvProtection = 84, kFvBlobState = 85;
constexpr uint64_t kFvBindToken = 3, kFvOwnersExist = 17, kFvSizeToken = 1, kFvSizeVerifier = 2;

// Whether the boot arguments let the selectors be answered: on unless aks-fv=0, as a Mac always has its credentials.
// ACM also needs acm_fastsim=1, without which it waits for a Secure Enclave that this device does not have.
constexpr bool fvEnabled(bool aksFvGiven, uint32_t aksFv, uint32_t acmFastsim) {
    return (!aksFvGiven || aksFv != 0) && acmFastsim == 1;
}

// Who may call the selectors: what AppleSEPKeyStore asks (handle_filevault), the entitlement alone, whichever user runs
// the program. On macOS 27.3 it is held by opendirectoryd, authd, authorizationhost, coreauthd, storagekitd, keybagd,
// applekeystored, syspolicyd, fdesetup, and by coreautha, which draws the password dialogs of LocalAuthentication as the
// logged-in user (System Settings, the Passwords app, any app that asks for the device owner). Before it takes a password
// it reads the state of the account's SecureToken (85) and checks the password with 75, which puts the credential into
// the dialog's ACM context. Root without the entitlement gets nothing.
constexpr char kFvEntitlement[] = "com.apple.keystore.filevault";
template <typename Entitled>
inline bool fvCallerAllowed(Entitled entitled) {
    return entitled(kFvEntitlement);
}

constexpr bool isFvSelector(uint32_t selector) {
    return (selector >= kFvNewToken && selector <= kFvBlobSize) || selector == kFvProtection ||
           selector == kFvBlobState;
}

// Scalar inputs of libaks. For the selectors that pass the request by address:
//   74, 77  address length
//   75      address length options
//   76      options address length
//   84      operation argument address length
// 78 has one scalar, the kind of blob, and 85 has none; both send the request as structure input.
constexpr uint32_t fvScalarCount(uint32_t selector) {
    switch (selector) {
    case kFvNewToken: case kFvRewrapVerifier: return 2;
    case kFvVerify: case kFvNewVerifier: return 3;
    case kFvProtection: return 4;
    case kFvBlobSize: return 1;
    default: return 0;
    }
}
constexpr bool fvRequestByAddress(uint32_t selector) {
    return isFvSelector(selector) && selector != kFvBlobSize && selector != kFvBlobState;
}
// Index of the address; the length follows it.
constexpr uint32_t fvAddressScalar(uint32_t selector) {
    return selector == kFvProtection ? 2 : selector == kFvNewVerifier ? 1 : 0;
}

// IOReturn values, spelled out so that this file also builds on a host.
constexpr int32_t kFvOk = 0;
constexpr int32_t kFvBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kFvUnsupported = static_cast<int32_t>(0xe00002c7);
constexpr int32_t kFvNotReady = static_cast<int32_t>(0xe00002d8);
constexpr int32_t kFvNoSpace = static_cast<int32_t>(0xe00002db);
constexpr int32_t kFvDenied = static_cast<int32_t>(0xe00002e2);
// "Ownership not supported on this device": opendirectoryd then treats every volume as owned and skips the local policy.
constexpr int32_t kFvNoOwnership = static_cast<int32_t>(0xe00002e6);
// opendirectoryd answers this one by reading the blob state and reporting how long the account has to wait.
constexpr int32_t kFvWait = static_cast<int32_t>(0xe007c008);

// Wrong passwords per account since boot. After kFvFreeFailures of them each further one starts a delay, during which
// no password is tried at all. The delay is bounded, so an account is never locked for good.
constexpr uint32_t kFvFreeFailures = 10;  // opendirectoryd can check one typed password more than once
constexpr uint32_t fvDelaySeconds(uint32_t failures) {
    if (failures < kFvFreeFailures) return 0;
    switch (failures - kFvFreeFailures) {
    case 0: return 30;
    case 1: return 60;
    case 2: return 300;
    default: return 900;
    }
}

struct FvLimiter {
    static constexpr size_t kSlots = 8;
    struct Slot {
        uint8_t uuid[16];
        uint32_t failures;
        uint64_t until;  // seconds
    } slots[kSlots];

    Slot *find(const uint8_t uuid[16]) {
        for (Slot &s : slots) {
            if (s.failures && __builtin_memcmp(s.uuid, uuid, 16) == 0) return &s;
        }
        return nullptr;
    }
    uint32_t failures(const uint8_t uuid[16]) {
        const Slot *s = find(uuid);
        return s ? s->failures : 0;
    }
    uint32_t remaining(const uint8_t uuid[16], uint64_t now) {
        const Slot *s = find(uuid);
        return s && s->until > now ? static_cast<uint32_t>(s->until - now) : 0;
    }
    // A full table gives up the account with the fewest failures.
    void failed(const uint8_t uuid[16], uint64_t now) {
        Slot *s = find(uuid);
        if (!s) {
            s = &slots[0];
            for (Slot &other : slots) {
                if (other.failures < s->failures) s = &other;
            }
            __builtin_memcpy(s->uuid, uuid, 16);
            s->failures = 0;
        }
        if (s->failures != UINT32_MAX) ++s->failures;
        s->until = now + fvDelaySeconds(s->failures);
    }
    void succeeded(const uint8_t uuid[16]) {
        if (Slot *s = find(uuid)) *s = {};
    }
};

struct FvOps {
    void *context;
    bool (*root)(void *context, uint8_t out[32]);
    bool (*random)(void *context, uint8_t *out, size_t n);
    uint64_t (*seconds)(void *context);  // monotonic, also counts time asleep
    FvLimiter *limiter;                  // the caller serializes handleFv
};

struct Bytes {
    const uint8_t *data = nullptr;
    size_t size = 0;
};

constexpr size_t kFvMaxFields = 5, kFvMaxRequest = 4096, kFvMaxPassword = 1024, kFvMaxReply = 256;

inline bool readDer(Bytes &in, uint8_t tag, Bytes &body) {
    if (in.size < 2 || in.data[0] != tag) return false;
    size_t length = in.data[1], header = 2;
    if (length & 0x80) {
        const size_t count = length & 0x7f;
        if (count == 0 || count > 2 || in.size < 2 + count) return false;
        length = 0;
        for (size_t i = 0; i < count; ++i) length = length << 8 | in.data[2 + i];
        if (length < 0x80 || (count == 2 && length < 0x100)) return false;
        header += count;
    }
    if (length > in.size - header) return false;
    body = {in.data + header, length};
    in.data += header + length;
    in.size -= header + length;
    return true;
}

// Succeeds only when the request is exactly one SEQUENCE of `count` OCTET STRINGs.
inline bool readRequest(Bytes in, Bytes (&fields)[kFvMaxFields], size_t count) {
    Bytes sequence;
    if (count > kFvMaxFields || !readDer(in, 0x30, sequence) || in.size) return false;
    for (size_t i = 0; i < count; ++i) {
        if (!readDer(sequence, 0x04, fields[i])) return false;
    }
    return sequence.size == 0;
}

constexpr uint8_t kRootChipId = 1;  // the only device root

// Verifier: magic[4] version[1] root[1] zero[2] iterations[4] salt[16] uuid[16] mac[32].
constexpr uint8_t kVerifierMagic[5] = {'O', 'P', 'D', 'V', 1};
constexpr size_t kVerifierBytes = 76, kVerifierUuidAt = 28, kVerifierMacAt = 44;
constexpr uint32_t kVerifierIterations = 100000, kVerifierMaxIterations = 1000000;

// Token: magic[4] version[1] root[1] zero[2] uuid[16] random[16] mac[32].
constexpr uint8_t kTokenMagic[5] = {'O', 'P', 'D', 'T', 1};
constexpr size_t kTokenBytes = 72, kTokenUuidAt = 8, kTokenMacAt = 40;

inline bool isVerifier(const Bytes &b) {
    return b.size == kVerifierBytes && __builtin_memcmp(b.data, kVerifierMagic, sizeof(kVerifierMagic)) == 0 &&
           b.data[5] == kRootChipId &&
           loadLe32(b.data + 8) != 0 && loadLe32(b.data + 8) <= kVerifierMaxIterations;
}

inline bool isToken(const Bytes &b) {
    return b.size == kTokenBytes && __builtin_memcmp(b.data, kTokenMagic, sizeof(kTokenMagic)) == 0 &&
           b.data[5] == kRootChipId;
}

__attribute__((noinline)) inline bool verifierMac(const FvOps &ops, const uint8_t *verifier, const Bytes &password,
                                                  uint8_t mac[32]) {
    uint8_t root[32], key[32];
    if (!ops.root(ops.context, root)) return false;
    deriveKey(root, "OPD2515 verifier v1", key);
    pbkdf2(password.data, password.size, verifier + 12, 16, loadLe32(verifier + 8), root);
    HmacSha256 hmac(key, sizeof(key));
    hmac.update(verifier, kVerifierMacAt);
    hmac.update(root, sizeof(root));
    hmac.final(mac);
    wipe(root, sizeof(root));
    wipe(key, sizeof(key));
    return true;
}

__attribute__((noinline)) inline bool tokenMac(const FvOps &ops, const uint8_t *token, uint8_t mac[32]) {
    uint8_t root[32], key[32];
    if (!ops.root(ops.context, root)) return false;
    deriveKey(root, "OPD2515 access token v1", key);
    HmacSha256 hmac(key, sizeof(key));
    hmac.update(token, kTokenMacAt);
    hmac.final(mac);
    wipe(root, sizeof(root));
    wipe(key, sizeof(key));
    return true;
}

// HMAC pads short keys with zero bytes, so a password followed by NUL would pass as the password itself. macOS never
// sends one with a NUL.
inline bool isPassword(const Bytes &b) {
    if (b.size == 0 || b.size > kFvMaxPassword) return false;
    for (size_t i = 0; i < b.size; ++i) {
        if (!b.data[i]) return false;
    }
    return true;
}

inline int32_t checkPassword(const FvOps &ops, const Bytes &password, const Bytes &verifier) {
    if (!isPassword(password) || !isVerifier(verifier)) return kFvBadArgument;
    const uint8_t *account = verifier.data + kVerifierUuidAt;
    if (ops.limiter->remaining(account, ops.seconds(ops.context))) return kFvWait;
    uint8_t mac[32];
    if (!verifierMac(ops, verifier.data, password, mac)) return kFvNotReady;
    const bool ok = equalConstantTime(mac, verifier.data + kVerifierMacAt, sizeof(mac));
    wipe(mac, sizeof(mac));
    if (ok) ops.limiter->succeeded(account);
    else ops.limiter->failed(account, ops.seconds(ops.context));
    return ok ? kFvOk : kFvDenied;
}

inline int32_t checkToken(const FvOps &ops, const Bytes &token) {
    if (!isToken(token)) return kFvBadArgument;
    uint8_t mac[32];
    if (!tokenMac(ops, token.data, mac)) return kFvNotReady;
    return equalConstantTime(mac, token.data + kTokenMacAt, sizeof(mac)) ? kFvOk : kFvDenied;
}

inline int32_t makeVerifier(const FvOps &ops, const Bytes &password, const Bytes &uuid, uint8_t *out) {
    if (!isPassword(password) || uuid.size != 16) return kFvBadArgument;
    __builtin_memset(out, 0, kVerifierBytes);
    __builtin_memcpy(out, kVerifierMagic, sizeof(kVerifierMagic));
    out[5] = kRootChipId;
    storeLe32(out + 8, kVerifierIterations);
    if (!ops.random(ops.context, out + 12, 16)) return kFvNotReady;
    __builtin_memcpy(out + kVerifierUuidAt, uuid.data, 16);
    return verifierMac(ops, out, password, out + kVerifierMacAt) ? kFvOk : kFvNotReady;
}

inline int32_t makeToken(const FvOps &ops, const uint8_t uuid[16], uint8_t *out) {
    __builtin_memset(out, 0, kTokenBytes);
    __builtin_memcpy(out, kTokenMagic, sizeof(kTokenMagic));
    out[5] = kRootChipId;
    __builtin_memcpy(out + kTokenUuidAt, uuid, 16);
    if (!ops.random(ops.context, out + 24, 16)) return kFvNotReady;
    return tokenMac(ops, out, out + kTokenMacAt) ? kFvOk : kFvNotReady;
}

struct FvReply {
    uint8_t data[kFvMaxReply];
    size_t size = 0;
    uint64_t scalar = 0;
    bool hasScalar = false;

    // Set only by a successful 75 that names an ACM context. The caller must add both credentials to that context
    // before it reports success.
    bool authorize = false;
    uint8_t acmHandle[kAcmHandleBytes], user[16], token[16];

    uint8_t *octets(size_t n) {  // SEQUENCE { OCTET STRING n }, n < 0x7e
        data[0] = 0x30;
        data[1] = static_cast<uint8_t>(n + 2);
        data[2] = 0x04;
        data[3] = static_cast<uint8_t>(n);
        size = n + 4;
        return data + 4;
    }
    void empty() {
        data[0] = 0x30;
        data[1] = 0x00;
        size = 2;
    }
    void number(const char *name, uint32_t v) {  // v < 0x8000
        const uint8_t bytes[2] = {static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)};
        const bool one = v < 0x80;
        add(name, bytes + one, one ? 1 : 2, 0x02);
    }
    void add(const char *name, const uint8_t *value, size_t n, uint8_t tag) {  // SEQUENCE { UTF8String, value }
        size_t length = 0;
        while (name[length]) ++length;
        data[size++] = 0x30;
        data[size++] = static_cast<uint8_t>(length + n + 4);
        data[size++] = 0x0c;
        data[size++] = static_cast<uint8_t>(length);
        for (size_t i = 0; i < length; ++i) data[size++] = static_cast<uint8_t>(name[i]);
        data[size++] = tag;
        data[size++] = static_cast<uint8_t>(n);
        for (size_t i = 0; i < n; ++i) data[size++] = value[i];
    }
};

// State flag of a verifier: the account is an owner of the volume. opendirectoryd tests bit 12.
constexpr uint32_t kFvStateOwner = 1u << 12;

// DER SET of named values. "kt" is the kind of blob; libaks requires 1 for a token, and a verifier reports the number
// that selector 78 uses for it. In the flags of a token, 0 means bound. "sfa"/"sb" are the failures and the seconds left
// to wait for the console login, "sfao"/"sbo" the same for other logins. "mua", the number of failures after which
// opendirectoryd refuses an account for good, is 0: no such limit. libaks takes "kid", "id" and "sr" only as octet
// strings (the use of "sr" is not identified) and refuses the whole state if one is missing. opendirectoryd reads the
// state of the token before it checks a password here: with a state that libaks refuses no password reaches selector 75,
// a plain login is left to the password hash, and every check that names an ACM context fails.
__attribute__((noinline)) inline int32_t blobState(const FvOps &ops, const Bytes &blob, FvReply &reply) {
    const bool verifier = isVerifier(blob);
    if (!verifier && !isToken(blob)) return kFvBadArgument;
    uint8_t root[32], digest[32];
    if (!ops.root(ops.context, root)) return kFvNotReady;
    reply.data[0] = 0x31;
    reply.data[1] = 0x81;
    reply.size = 3;
    reply.number("kt", verifier ? kFvSizeVerifier : kFvSizeToken);
    deriveKey(root, "OPD2515 key id v1", digest);
    wipe(root, sizeof(root));
    reply.add("kid", digest, 16, 0x04);
    {
        Sha256 hash;
        hash.update(blob.data, blob.size);
        hash.final(digest);
    }
    reply.add("id", digest, 16, 0x04);
    const uint8_t *account = blob.data + kVerifierUuidAt;
    const uint32_t count = verifier ? ops.limiter->failures(account) : 0;
    const uint32_t failures = count < 0x7fff ? count : 0x7fff;
    const uint32_t wait = verifier ? ops.limiter->remaining(account, ops.seconds(ops.context)) : 0;
    reply.number("f", verifier ? kFvStateOwner : 0);
    reply.number("kv", 1);
    constexpr uint8_t sr[8] = {};
    reply.add("sr", sr, sizeof(sr), 0x04);
    reply.number("sfa", failures);
    reply.number("sfao", failures);
    reply.number("mua", 0);
    reply.number("sb", wait);
    reply.number("sbo", wait);
    reply.number("cap", 0);
    reply.number("refc", 0);
    reply.number("vgsg", 0);
    reply.data[2] = static_cast<uint8_t>(reply.size - 3);
    return kFvOk;
}

// Password, then token, then the ACM context. No credential leaves this function unless all three are in order.
inline int32_t verifyLogin(const FvOps &ops, const Bytes &password, const Bytes &verifier, const Bytes &token,
                           const Bytes &acm, FvReply &reply) {
    if (!isToken(token) || (acm.size != 0 && acm.size != kAcmHandleBytes)) return kFvBadArgument;
    int32_t rc = checkPassword(ops, password, verifier);
    if (rc == kFvOk) rc = checkToken(ops, token);
    if (rc != kFvOk) return rc;
    if (acm.size) {
        __builtin_memcpy(reply.acmHandle, acm.data, kAcmHandleBytes);
        __builtin_memcpy(reply.user, verifier.data + kVerifierUuidAt, 16);
        __builtin_memcpy(reply.token, token.data + kTokenUuidAt, 16);
        reply.authorize = true;
    }
    reply.empty();
    return kFvOk;
}

inline int32_t handleFv(const FvOps &ops, uint32_t selector, uint64_t scalar, const Bytes &request, FvReply &reply) {
    Bytes f[kFvMaxFields];
    int32_t rc;
    switch (selector) {
    case kFvNewVerifier:
        if (!readRequest(request, f, 3)) return kFvBadArgument;
        return makeVerifier(ops, f[1], f[2], reply.octets(kVerifierBytes));
    case kFvRewrapVerifier:
        if (!readRequest(request, f, 5) || !isPassword(f[4]) || f[3].size != 16) return kFvBadArgument;
        rc = checkPassword(ops, f[1], f[2]);
        return rc ? rc : makeVerifier(ops, f[4], f[3], reply.octets(kVerifierBytes));
    case kFvNewToken:
        if (!readRequest(request, f, 4) || f[3].size != 16) return kFvBadArgument;
        rc = checkPassword(ops, f[1], f[2]);
        return rc ? rc : makeToken(ops, f[3].data, reply.octets(kTokenBytes));
    case kFvVerify:
        if (!readRequest(request, f, 5)) return kFvBadArgument;
        return verifyLogin(ops, f[1], f[2], f[3], f[4], reply);
    case kFvProtection:
        if (scalar == kFvOwnersExist) return kFvNoOwnership;
        if (scalar != kFvBindToken) return kFvUnsupported;
        if (!readRequest(request, f, 4) || !isToken(f[3])) return kFvBadArgument;
        rc = checkPassword(ops, f[1], f[2]);
        if (rc == kFvOk) rc = checkToken(ops, f[3]);
        return rc ? rc : makeToken(ops, f[3].data + kTokenUuidAt, reply.octets(kTokenBytes));
    case kFvBlobState:
        if (!readRequest(request, f, 2)) return kFvBadArgument;
        return blobState(ops, f[1], reply);
    case kFvBlobSize:
        if (scalar != kFvSizeToken && scalar != kFvSizeVerifier) return kFvUnsupported;
        reply.scalar = scalar == kFvSizeToken ? kTokenBytes : kVerifierBytes;
        reply.hasScalar = true;
        return kFvOk;
    default: return kFvUnsupported;
    }
}

} // namespace opd2515_sec
