// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// AppleKeyStore selectors between the kernel and opd-unlockd for "Require password after display is turned off".
// Only root may use them. The numbers are far above those of AppleKeyStore itself.
#pragma once

#include <stdint.h>

namespace opd2515_grace {

// Scalars in: address and size of a GraceRequest. Blocks until a change has to be checked.
constexpr uint32_t kSelGraceTake = 0x4f504401;
// Scalars in: request id, GraceAnswer. kIOReturnNotFound: nobody waits for this answer and the value did not change.
constexpr uint32_t kSelGraceAnswer = 0x4f504402;
// Scalars in: uid, seconds. Puts back a stored value after a restart.
constexpr uint32_t kSelGraceRestore = 0x4f504403;

constexpr bool isGraceSelector(uint32_t selector) {
    return selector >= kSelGraceTake && selector <= kSelGraceRestore;
}

constexpr uint32_t kGraceNever = 0x7fffffff;  // seconds; what macOS stores for "Never"
constexpr uint32_t kGraceMaxPassword = 1024;

enum GraceAnswer : uint32_t {
    kGraceVerified = 1,    // the password belongs to the account and the value is stored
    kGraceWrong = 2,       // the password does not belong to the account
    kGraceUnverified = 3,  // the password could not be checked, or the value could not be stored
};

struct GraceRequest {
    uint64_t id;
    uint32_t uid;
    uint32_t seconds;
    uint32_t passwordLength;  // 1...kGraceMaxPassword, no NUL among them
    uint8_t password[kGraceMaxPassword];
    uint32_t reserved;
};
static_assert(sizeof(GraceRequest) == 1048, "shared by the kernel and opd-unlockd");

} // namespace opd2515_grace
