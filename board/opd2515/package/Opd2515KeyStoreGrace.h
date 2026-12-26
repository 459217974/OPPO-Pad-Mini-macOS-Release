// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// "Require password after display is turned off" (GracePeriod), without IOKit so that it also builds on a host.
//
// aks_set_configuration is selector 30: scalars keybag handle, address and length of a DER SET of
// SEQUENCE { UTF8String key, value }. System Settings and sysadminctl send "gp" (INTEGER, seconds; 0 at once,
// 0x7fffffff never) and one of "p" (the password) and "acmh" (the 16 byte handle of an AppleCredentialManager context
// that holds the password). On a Mac the kernel hands the request to the Secure Enclave. Here opd-unlockd checks the
// password with OpenDirectory, and the value changes only after it has said that the password is right.
//
// A Mac also tells the Secure Enclave whether the caller has com.apple.keystore.config.set. loginwindow has it and sends no
// password. Here no caller is excused from the password.
#pragma once

#include "Opd2515FvCredential.h"
#include "Opd2515KeyStoreGraceProto.h"
#include "Opd2515KeyStoreLock.h"

namespace opd2515_grace {

using opd2515_sec::Bytes;

constexpr uint32_t kSelSetConfiguration = 30;
constexpr int32_t kSessionKeybag = -3;

constexpr int32_t kOk = 0;
constexpr int32_t kNoSpace = opd2515_sec::kFvNoSpace;
constexpr int32_t kBadArgument = opd2515_sec::kFvBadArgument;
constexpr int32_t kUnsupported = opd2515_sec::kFvUnsupported;
constexpr int32_t kNotReady = opd2515_sec::kFvNotReady;                     // nobody could check the password
constexpr int32_t kDenied = opd2515_sec::kFvDenied;                         // wrong password, or none given
constexpr int32_t kNotFound = static_cast<int32_t>(0xe00002f0);

constexpr size_t kMaxSetRequest = kGraceMaxPassword + 64;

struct SetRequest {
    uint32_t seconds = 0;
    Bytes password, acm;  // at most one of them is set
};

inline bool isKey(const Bytes &key, const char *name, size_t n) {
    return key.size == n && __builtin_memcmp(key.data, name, n) == 0;
}

// Accepts nothing but "gp" and one secret, so an unknown setting is refused instead of being dropped.
inline int32_t parseSet(Bytes in, SetRequest &out) {
    out = {};
    Bytes set;
    if (!opd2515_sec::readDer(in, 0x31, set) || in.size) return kBadArgument;
    bool haveSeconds = false;
    while (set.size) {
        Bytes entry, key, value;
        if (!opd2515_sec::readDer(set, 0x30, entry) || !opd2515_sec::readDer(entry, 0x0c, key)) return kBadArgument;
        if (isKey(key, "gp", 2)) {
            if (haveSeconds || !opd2515_sec::readDer(entry, 0x02, value) || entry.size) return kBadArgument;
            // DER INTEGER: shortest form, not negative, at most kGraceNever.
            if (!value.size || value.size > 4 || (value.data[0] & 0x80) ||
                (value.size > 1 && !value.data[0] && !(value.data[1] & 0x80))) return kBadArgument;
            for (size_t i = 0; i < value.size; ++i) out.seconds = out.seconds << 8 | value.data[i];
            haveSeconds = true;
        } else if (isKey(key, "p", 1) || isKey(key, "acmh", 4)) {
            if (out.password.data || out.acm.data || !opd2515_sec::readDer(entry, 0x04, value) || entry.size)
                return kBadArgument;
            (key.size == 1 ? out.password : out.acm) = value;
        } else {
            return kUnsupported;
        }
    }
    if (!haveSeconds) return kUnsupported;
    if (out.acm.data && out.acm.size != opd2515_sec::kAcmHandleBytes) return kBadArgument;
    return kOk;
}

// Values per account, since boot. An account without one asks for the password at once.
struct GraceTable {
    static constexpr size_t kSlots = 32;
    struct Slot {
        uint32_t uid;  // 0: free
        uint32_t seconds;
    } slots[kSlots];

    uint32_t get(uint32_t uid) const {
        for (const Slot &s : slots) {
            if (uid && s.uid == uid) return s.seconds;
        }
        return 0;
    }
    bool set(uint32_t uid, uint32_t seconds) {
        if (!uid || seconds > kGraceNever) return false;
        Slot *free = nullptr;
        for (Slot &s : slots) {
            if (s.uid == uid) {
                s.seconds = seconds;
                return true;
            }
            if (!s.uid && !free) free = &s;
        }
        if (!free) return false;
        *free = {uid, seconds};
        return true;
    }
};

// Wrong passwords are counted per account and separately for each origin, so that one cannot hold up another.
enum Origin : uint32_t {
    kFromSettings = 0,    // changes of the setting
    kFromLockScreen = 1,  // unlocks by loginwindow
    kFromOthers = 2,      // unlocks by others. Any program can cause these: securityd passes on the password of a keychain
    kOrigins = 3,
};

// An unlock whose password the kernel checks itself, between beginCheck and endCheck.
struct DirectCheck {
    uint32_t uid;
    uint32_t origin;  // Origin
    uint64_t lockId;  // LockTable::lockId when the check began
};

// One change or unlock at a time on its way to opd-unlockd and back, and the unlocks that the kernel checks itself. The
// caller serializes all calls. `now` is in seconds.
struct GraceBoard {
    enum State : uint32_t { kIdle, kPosted, kTaken, kDone };
    State state;
    int32_t result;       // valid in kDone
    uint64_t lastId;
    GraceRequest request;
    uint64_t lockId;      // LockTable::lockId when an unlock was posted
    uint32_t origin;      // Origin of the request
    GraceTable table;
    LockTable lock;
    opd2515_sec::FvLimiter limiters[kOrigins];

    static void account(uint32_t uid, uint8_t out[16]) {
        __builtin_memset(out, 0, 16);
        opd2515_sec::storeLe32(out, uid);
    }

    // The board must be idle.
    int32_t post(Origin from, uint32_t uid, uint32_t seconds, const Bytes &password, uint64_t now) {
        if (state != kIdle || !uid || seconds > kGraceNever || from >= kOrigins) return kBadArgument;
        if (!opd2515_sec::isPassword(password) || password.size > kGraceMaxPassword) return kDenied;
        uint8_t key[16];
        account(uid, key);
        if (limiters[from].remaining(key, now)) return kNotReady;
        request.id = ++lastId;
        request.uid = uid;
        request.seconds = seconds;
        request.passwordLength = static_cast<uint32_t>(password.size);
        request.kind = from == kFromSettings ? kGraceChange : kGraceUnlock;
        origin = from;
        __builtin_memcpy(request.password, password.data, password.size);
        lockId = lock.lockId(uid);
        state = kPosted;
        return kOk;
    }
    int32_t post(uint32_t uid, uint32_t seconds, const Bytes &password, uint64_t now) {
        return post(kFromSettings, uid, seconds, password, now);
    }
    int32_t postUnlock(uint32_t uid, const Bytes &password, uint64_t now) {
        return post(kFromLockScreen, uid, 0, password, now);
    }

    // An unlock checked against the account's record counts its wrong passwords as one that opd-unlockd checks.
    int32_t beginCheck(Origin from, uint32_t uid, uint64_t now, DirectCheck &out) {
        if (!uid || from == kFromSettings || from >= kOrigins) return kBadArgument;
        uint8_t key[16];
        account(uid, key);
        if (limiters[from].remaining(key, now)) return kNotReady;
        out = {uid, from, lock.lockId(uid)};
        return kOk;
    }
    // `match`: the password belongs to the account. The session opens unless it was locked again meanwhile.
    int32_t endCheck(const DirectCheck &check, bool match, uint64_t now) {
        uint8_t key[16];
        account(check.uid, key);
        if (!match) {
            limiters[check.origin].failed(key, now);
            return kDenied;
        }
        limiters[check.origin].succeeded(key);
        return lock.verified(check.uid, check.lockId) ? kOk : kNotReady;
    }

    bool take(GraceRequest &out, bool unlocksToo = false) {
        if (state != kPosted || (request.kind == kGraceUnlock && !unlocksToo)) return false;
        out = request;
        opd2515_sec::wipe(request.password, sizeof(request.password));
        state = kTaken;
        return true;
    }

    // The value changes here and nowhere else, except for restore. A locked session is unlocked here and nowhere else.
    int32_t answer(uint64_t id, uint32_t verdict, uint64_t now) {
        if (state != kTaken || id != request.id) return kNotFound;
        uint8_t key[16];
        account(request.uid, key);
        switch (verdict) {
        case kGraceVerified:
            limiters[origin].succeeded(key);
            if (request.kind == kGraceUnlock) result = lock.verified(request.uid, lockId) ? kOk : kNotReady;
            else result = table.set(request.uid, request.seconds) ? kOk : kNoSpace;
            break;
        case kGraceWrong:
            limiters[origin].failed(key, now);
            result = kDenied;
            break;
        default: result = kNotReady; break;
        }
        state = kDone;
        return result == kNoSpace ? kNoSpace : kOk;
    }

    // Ends the request, answered or not. An answer that comes later finds nothing. A password that was handed out but not
    // answered counts as wrong, so that a caller cannot avoid the delays by giving up before the answer.
    int32_t finish(int32_t unanswered, uint64_t now) {
        if (state == kTaken) {
            uint8_t key[16];
            account(request.uid, key);
            limiters[origin].failed(key, now);
        }
        const int32_t rc = state == kDone ? result : unanswered == kOk ? kNotReady : unanswered;
        opd2515_sec::wipe(&request, sizeof(request));
        state = kIdle;
        result = 0;
        return rc;
    }
};

} // namespace opd2515_grace
