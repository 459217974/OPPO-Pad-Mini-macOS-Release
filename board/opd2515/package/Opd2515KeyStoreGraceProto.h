// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// AppleKeyStore selectors between the kernel and opd-unlockd for "Require password after display is turned off": a change
// of that setting, and the password that unlocks a locked session.
// Only root may use them. The numbers are far above those of AppleKeyStore itself.
#pragma once

#include <stdint.h>

namespace opd2515_grace {

// Scalars in: address and size of a GraceRequest. Blocks until a change of the setting has to be checked.
// It never returns an unlock request, because an opd-unlockd that only knows this selector would store it as a setting.
constexpr uint32_t kSelGraceTake = 0x4f504401;
// Scalars in: request id, GraceAnswer. kIOReturnNotFound: nobody waits for this answer and the value did not change.
constexpr uint32_t kSelGraceAnswer = 0x4f504402;
// Scalars in: uid, seconds. Puts back a stored value after a restart.
constexpr uint32_t kSelGraceRestore = 0x4f504403;
// As kSelGraceTake, and also returns unlock requests.
constexpr uint32_t kSelGraceTakeAny = 0x4f504404;

constexpr bool isGraceSelector(uint32_t selector) {
    return selector >= kSelGraceTake && selector <= kSelGraceTakeAny;
}

constexpr uint32_t kGraceNever = 0x7fffffff;  // seconds; what macOS stores for "Never"
constexpr uint32_t kGraceMaxPassword = 1024;

enum GraceAnswer : uint32_t {
    kGraceVerified = 1,    // the password belongs to the account, and a changed value is stored
    kGraceWrong = 2,       // the password does not belong to the account
    kGraceUnverified = 3,  // the password could not be checked, or the value could not be stored
};

enum GraceKind : uint32_t {
    kGraceChange = 0,
    kGraceUnlock = 1,  // only the password has to be checked; `seconds` is 0 and must not be stored
};

struct GraceRequest {
    uint64_t id;
    uint32_t uid;
    uint32_t seconds;
    uint32_t passwordLength;  // 1...kGraceMaxPassword, no NUL among them
    uint8_t password[kGraceMaxPassword];
    uint32_t kind;            // GraceKind
};
static_assert(sizeof(GraceRequest) == 1048, "shared by the kernel and opd-unlockd");

} // namespace opd2515_grace
