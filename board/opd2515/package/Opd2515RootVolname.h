// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): the system volume reads as "Macintosh HD", the name of the system volume of a Mac.
//
// Apple names the SystemOS volume of each build after the cryptex (26C91: FizzC26C91.arm64eSystemCryptex). "/" is that
// volume, so the name is what /Volumes, Finder, diskutil and Disk Arbitration show. The image on p16 stays as Apple made it:
// Opd2515RootWindows.cpp changes the name in the copy of the APFS volume superblock it hands to APFS, after the block has
// passed the hash check. The seal of the volume covers the file system tree, not the superblock, so the volume still mounts
// sealed with the other name.
//
// A block is changed only when all of these hold:
//   - it is read through the window named SystemOS, and the SHA-256 of that window's image is the one of a pin below (each
//     pin belongs to one macOS build; other builds keep their name);
//   - it is the pin's block: the volume superblock that the newest checkpoint's object map points at;
//   - its SHA-256 as read is the pin's.
// kern.opd2515.root_volname turns it off (0) and on (1, the default); the boot argument root-volname=0 starts with it off.
// The includer provides memcmp, memcpy, memset and strcmp.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace opd_volname {

constexpr uint32_t kBlockBytes = 4096;
constexpr uint32_t kNameOffset = 0x2C0;  // apfs_superblock_t.apfs_volname
constexpr uint32_t kNameBytes = 256;     // APFS_VOLNAME_LEN
constexpr char kName[] = "Macintosh HD";
constexpr char kWindow[] = "SystemOS";

struct Pin {
    const char *build;
    uint8_t imageSha[32];  // SHA-256 of the SystemOS window
    uint64_t block;        // 4 KiB block of the volume superblock in the window
    uint8_t blockSha[32];  // SHA-256 of that block as Apple made it
};

// BEGIN PINS: written by scripts/root_volname_pin.py --write-header from the SystemOS window of each build
constexpr Pin kPins[] = {
    {"26C91",
     {0xfb, 0x1c, 0x25, 0xbc, 0x24, 0x93, 0x6a, 0xdd, 0xb7, 0xdb, 0xf5, 0x24, 0xdb, 0x6d, 0x57, 0xfb,
      0x55, 0x2a, 0xbf, 0x5f, 0xdb, 0x45, 0x98, 0xd2, 0x63, 0x1b, 0xbd, 0x28, 0xd5, 0xd2, 0xc4, 0xfc},
     107341,
     {0xeb, 0x81, 0x8f, 0x70, 0xfe, 0xd5, 0x22, 0xf6, 0x4f, 0x6c, 0xd0, 0xac, 0x46, 0xd4, 0x8d, 0x87,
      0x48, 0x7d, 0x53, 0x6d, 0x7a, 0x11, 0x97, 0x20, 0xf0, 0x4e, 0x68, 0xb5, 0x75, 0xda, 0x78, 0x73}},
};
// END PINS

// The pin of a window, or null: then nothing it reads is changed.
inline const Pin *pinFor(const char *window, const uint8_t imageSha[32])
{
    if (!window || !imageSha || strcmp(window, kWindow) != 0) return nullptr;
    for (const Pin &pin : kPins) {
        if (memcmp(pin.imageSha, imageSha, 32) == 0) return &pin;
    }
    return nullptr;
}

// APFS object checksum (Fletcher-64 over the 32-bit little-endian words after the first 8 bytes), as stored in bytes 0..7.
inline uint64_t fletcher64(const uint8_t *block, uint32_t bytes)
{
    constexpr uint64_t kMod = 0xFFFFFFFFull;
    uint64_t sum1 = 0, sum2 = 0;
    for (uint32_t at = 8; at + 4 <= bytes; at += 4) {
        const uint32_t word = uint32_t(block[at]) | uint32_t(block[at + 1]) << 8 | uint32_t(block[at + 2]) << 16 |
                              uint32_t(block[at + 3]) << 24;
        sum1 = (sum1 + word) % kMod;
        sum2 = (sum2 + sum1) % kMod;
    }
    const uint64_t low = kMod - (sum1 + sum2) % kMod;
    const uint64_t high = kMod - (sum1 + low) % kMod;
    return high << 32 | low;
}

enum Outcome : uint32_t { kReplaced = 0, kOff = 1, kOther = 2 };

// `block` is the pin's block as read and checked. kOther: its SHA-256 is not the pin's (or could not be computed), and it
// stays as it is.
template <typename Sha256>
inline Outcome apply(uint8_t *block, const Pin &pin, bool on, Sha256 sha256)
{
    if (!on) return kOff;
    uint8_t digest[32];
    if (!sha256(block, kBlockBytes, digest) || memcmp(digest, pin.blockSha, sizeof(digest)) != 0) return kOther;
    memset(block + kNameOffset, 0, kNameBytes);
    memcpy(block + kNameOffset, kName, sizeof(kName) - 1);
    const uint64_t sum = fletcher64(block, kBlockBytes);
    for (unsigned i = 0; i < 8; ++i) block[i] = uint8_t(sum >> (8 * i));
    return kReplaced;
}

}  // namespace opd_volname
