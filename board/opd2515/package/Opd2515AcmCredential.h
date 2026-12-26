// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// AppleCredentialManager (ACM) packets: "add credential" for a password that has been verified, and "get data" for a
// password that a dialog has put into a context.
//
// Layouts are read from AppleCredentialManager of macOS 27.3 (26C5035r), the kernel collection this board boots:
//   packet      magic "DRCS", command 5, 0, 0, version 2, handle[16], credential, scope (u32, 1 = this context)
//   get data    magic "DRCS", command 0x29, 0, 0, version 2, handle[16], data type (u32), size only (u8), parameters
//               (u32, 0 of them: the answer is not encrypted)
//   credential  type @0, domain @4, sets @8, uid @12, timestamp @16, usage @24, dataLength @28, data
//   type 1      flags @0, @4 not identified (8 bytes, sent as zero), keybag UUID @12          (0x1c bytes)
//   type 10     flags @0, user UUID @4, token UUID @20, @36 not identified (16 bytes, zero)   (0x34 bytes)
// ACM checks the size of every type and refuses a packet that does not fit, so a changed layout cannot be taken for
// another credential.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace opd2515_sec {

constexpr size_t kAcmHandleBytes = 16;
constexpr size_t kAcmPasscodePacket = 88, kAcmSecureTokenPacket = 112;
constexpr uint32_t kAcmPasscodeValidated = 1, kAcmPasscodeValidated2 = 10;
constexpr uint32_t kAcmPasscodeFlags = 1u << 1;      // verified for this device; bit 0 would mean "no password is set"
constexpr uint32_t kAcmSecureTokenFlags = 1u << 4;   // the BootPolicy checks need this bit

struct AcmCommandContext {
    int32_t session;
    uint64_t task;
    uint8_t command;
    uint64_t reserved[2];
} __attribute__((packed));
static_assert(sizeof(AcmCommandContext) == 0x1d, "ACMPerformCommandContextV3");

constexpr uint8_t kAcmAddCredential = 5, kAcmGetData = 0x29;
constexpr int32_t kAcmKernelSession = -2;  // the only session for which ACM accepts these credential types

// LocalAuthentication keeps a typed password under one of these data types. ACM stores at most 256 bytes for each.
constexpr uint32_t kAcmSecurePassword = 5, kAcmPassword = 7;
constexpr size_t kAcmMaxPassword = 256, kAcmGetDataPacket = 33;

namespace acm_detail {
inline void put32(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
// Returns where the credential data starts.
inline uint8_t *begin(uint8_t *packet, size_t size, const uint8_t handle[kAcmHandleBytes], uint32_t type) {
    constexpr size_t header = 8, credentialHeader = 0x20, scope = 4;
    __builtin_memset(packet, 0, size);
    put32(packet, 0x53435244u);
    packet[4] = kAcmAddCredential;
    packet[7] = 2;
    __builtin_memcpy(packet + header, handle, kAcmHandleBytes);
    uint8_t *credential = packet + header + kAcmHandleBytes;
    put32(credential, type);
    put32(credential + 4, 1);
    put32(credential + 12, 0xffffffffu);
    put32(credential + 28, static_cast<uint32_t>(size - header - kAcmHandleBytes - credentialHeader - scope));
    put32(packet + size - scope, 1);
    return credential + credentialHeader;
}
} // namespace acm_detail

inline void acmGetDataPacket(const uint8_t handle[kAcmHandleBytes], uint32_t type, uint8_t out[kAcmGetDataPacket]) {
    __builtin_memset(out, 0, kAcmGetDataPacket);
    acm_detail::put32(out, 0x53435244u);
    out[4] = kAcmGetData;
    out[7] = 2;
    __builtin_memcpy(out + 8, handle, kAcmHandleBytes);
    acm_detail::put32(out + 24, type);
}

inline void acmPasscodePacket(const uint8_t handle[kAcmHandleBytes], uint8_t out[kAcmPasscodePacket]) {
    acm_detail::put32(acm_detail::begin(out, kAcmPasscodePacket, handle, kAcmPasscodeValidated), kAcmPasscodeFlags);
}

inline void acmSecureTokenPacket(const uint8_t handle[kAcmHandleBytes], const uint8_t user[16],
                                 const uint8_t token[16], uint8_t out[kAcmSecureTokenPacket]) {
    uint8_t *data = acm_detail::begin(out, kAcmSecureTokenPacket, handle, kAcmPasscodeValidated2);
    acm_detail::put32(data, kAcmSecureTokenFlags);
    __builtin_memcpy(data + 4, user, 16);
    __builtin_memcpy(data + 20, token, 16);
}

} // namespace opd2515_sec
