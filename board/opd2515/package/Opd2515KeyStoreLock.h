// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Whether a login session is locked, as AppleKeyStore tells loginwindow. Without IOKit, so that it also builds on a host.
//
//   8  aks_lock_device               scalar: handle. Locks once the delay of "Require password after ..." has passed.
//   32 aks_lock_device (immediate)   scalar: handle. Locks at once: Lock Screen command, session off the console.
//   9  aks_unlock_device             scalars: handle, address and length of a secret, 1 if the secret is an ACM handle.
//      Without a secret it succeeds only while the session is not locked, and never for a handle without a session.
//      loginwindow asks this when the display comes back: success means that no password is needed. With a secret the
//      kernel checks the password against the local record of the handle's account alone (Opd2515ShadowRecord.cpp).
//   12 aks_unlock_bag                scalars: bag, address, length, flags, options. The bag comes from selector 2 or 6,
//      which are not supported here, so there is no bag to unlock.
//
// loginwindow checks a typed password with OpenDirectory and ignores the result of selector 9 that follows. A session
// that stays locked here therefore costs another password prompt the next time, and never keeps its owner out.
//
// Every change of the state that 7, 17 and 35 report is announced to the interested clients of AppleKeyStore with the
// message 0xe3ffd00d, as AppleSEPKeyStore does. libaks (AKSEventsRegister, aks_register_for_notifications) reads the
// state again when it arrives; secd, dasd, appleaccountd and applekeystored register for it.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace opd2515_grace {

constexpr uint32_t kSelLock = 8, kSelUnlock = 9, kSelUnlockBag = 12, kSelLockNow = 32;

// kern.opd2515_screen_lock and the boot argument aks-lock.
enum LockLevel : uint32_t {
    kLockIgnored = 0,   // 8 and 32 are not supported; 9 and 12 always succeed
    kLockEnforced = 1,  // 8, 9, 12 and 32 as above
    kLockReported = 2,  // also 7, 17 and 35 report a locked session as locked
};
constexpr uint32_t kLockDefault = kLockReported;

// kern.opd2515_screen_lock_state.
enum LockState : uint32_t { kStateOff = 0, kUnlocked = 1, kPending = 2, kLocked = 3 };

constexpr uint32_t kNever = 0x7fffffff;  // seconds

// The message that announces a change. libaks takes its argument as the keybag handle whose state it reads again;
// -3 stands for the session of each listener.
constexpr uint32_t kLockStateChanged = 0xe3ffd00d;

// The account that a keybag handle stands for. -3 is the session of the caller, -501 the session of uid 501.
// 0: a handle without a login session, or root. Nothing is recorded for it, and unlocking it never succeeds.
inline uint32_t handleUid(uint64_t scalar, uint32_t caller) {
    const uint32_t low = static_cast<uint32_t>(scalar);
    int32_t handle;
    __builtin_memcpy(&handle, &low, sizeof(handle));
    if (handle == -3) return caller;
    return handle < -3 && handle != -6 ? 0u - low : 0;  // -6: system keychain
}

// Whether `caller` may lock or unlock the session of `uid`.
inline bool mayUse(uint32_t uid, uint32_t caller) { return !uid || !caller || caller == uid; }

// Sessions are unlocked after a restart: getting to one takes a password, or automatic login. The caller serializes all
// calls. Times are milliseconds of a clock that also counts sleep.
struct LockTable {
    static constexpr size_t kSlots = 32;
    struct Slot {
        uint32_t uid;    // 0: free
        uint32_t state;  // LockState
        uint64_t deadline;
        uint64_t lockId;
    } slots[kSlots];
    uint64_t lastLockId;
    uint32_t changes;  // grows with every change of a session's state
    bool full;         // an account that has no slot counts as locked

    void set(Slot &s, uint32_t state) {
        if (s.state != state) ++changes;
        s.state = state;
    }

    Slot *find(uint32_t uid) {
        for (Slot &s : slots) {
            if (uid && s.uid == uid) return &s;
        }
        return nullptr;
    }

    uint32_t state(uint32_t uid, uint64_t now) {
        Slot *s = find(uid);
        if (!s) return uid && full ? kLocked : kUnlocked;
        if (s->state == kPending && now >= s->deadline) set(*s, kLocked);
        return s->state;
    }

    // Lets every pending lock whose time has come take effect.
    void settle(uint64_t now) {
        for (const Slot &s : slots) {
            if (s.uid) state(s.uid, now);
        }
    }

    // Milliseconds until the next pending lock takes effect; 0 when none is pending.
    uint64_t nextDeadline(uint64_t now) {
        uint64_t next = 0;
        for (const Slot &s : slots) {
            const uint64_t left = s.uid ? remaining(s.uid, now) : 0;
            if (left && (!next || left < next)) next = left;
        }
        return next;
    }

    uint64_t remaining(uint32_t uid, uint64_t now) {
        return state(uid, now) == kPending ? find(uid)->deadline - now : 0;
    }

    // Changes with every lock request, so that a password checked for an earlier one does not undo a later one.
    uint64_t lockId(uint32_t uid) {
        const Slot *s = find(uid);
        return s ? s->lockId : 0;
    }

    // `seconds`: 0 at once, kNever not at all. A later request never puts off an earlier one.
    void lock(uint32_t uid, uint32_t seconds, uint64_t now) {
        if (!uid || seconds >= kNever) return;
        const uint32_t before = state(uid, now);
        Slot *s = find(uid);
        if (!s) {
            for (Slot &other : slots) {
                if (!other.uid || state(other.uid, now) == kUnlocked) {
                    s = &other;
                    break;
                }
            }
            if (!s) {
                if (!full) ++changes;
                full = true;
                return;
            }
            *s = {uid, kUnlocked, 0, 0};
        }
        s->lockId = ++lastLockId;
        if (before == kLocked || !seconds) {
            set(*s, kLocked);
            return;
        }
        const uint64_t deadline = now + static_cast<uint64_t>(seconds) * 1000;
        if (before != kPending || deadline < s->deadline) s->deadline = deadline;
        set(*s, kPending);
    }

    // Without a password.
    bool resume(uint32_t uid, uint64_t now) {
        if (!uid || state(uid, now) == kLocked) return false;
        if (Slot *s = find(uid)) set(*s, kUnlocked);
        return true;
    }

    // The password that was given while `id` was the lock id belongs to the account.
    bool verified(uint32_t uid, uint64_t id) {
        if (lockId(uid) != id) return false;
        if (Slot *s = find(uid)) set(*s, kUnlocked);
        return true;
    }
};

} // namespace opd2515_grace
