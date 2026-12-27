// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): the system volume reads as "Macintosh HD", the name of the system volume of a Mac.
//
// Apple names the SystemOS volume of each build after the cryptex (26C5035r: FizzSeedUpdate26C5035r.arm64eSystemCryptex).
// "/" is that volume, so the name is what /Volumes, Finder, diskutil and Disk Arbitration show. The image on the unixnu
// partition stays as Apple made it: Opd2515RootWindows.cpp changes the name in the copy of the APFS volume superblock it hands
// to APFS, after the block has passed the hash check. The seal of the volume covers the file system tree, not the
// superblock, so the volume still mounts sealed with the other name.
//
// A block is changed only when all of these hold:
//   - it is read through the window named SystemOS, the SHA-256 of that window's image is the one of a pin below, and the
//     pin's block lies inside the window (each pin belongs to one macOS build; a build without a pin keeps Apple's name and
//     nothing it reads changes);
//   - it is the pin's block: the volume superblock that the newest checkpoint's object map points at;
//   - its SHA-256 as read is the pin's.
// Off by default: without the boot argument root-volname=1 every window is left without a pin for the boot.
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
    {"26C5035r",
     {0x14, 0x33, 0x0e, 0xd9, 0x90, 0xfe, 0x70, 0x22, 0x11, 0x4b, 0x10, 0x71, 0x8f, 0x4d, 0xef, 0xe3,
      0x04, 0x9d, 0x49, 0xb6, 0xe5, 0xd5, 0x2f, 0xd3, 0xac, 0x71, 0xa4, 0x87, 0x54, 0x1c, 0xd1, 0xf3},
     107872,
     {0x00, 0x5b, 0x38, 0xb7, 0x08, 0x31, 0x8a, 0xb8, 0x56, 0x55, 0x48, 0x15, 0x9a, 0x99, 0x60, 0x19,
      0xed, 0xd7, 0xb9, 0x34, 0x4d, 0x23, 0x37, 0x95, 0xbd, 0x32, 0x49, 0x93, 0xc8, 0xea, 0xd3, 0x10}},
};
// END PINS

// The pin of a window of `imageBytes` bytes, or null: then nothing it reads is changed.
inline const Pin *pinFor(const char *window, const uint8_t imageSha[32], uint64_t imageBytes)
{
    if (!window || !imageSha || strcmp(window, kWindow) != 0) return nullptr;
    for (const Pin &pin : kPins) {
        if (memcmp(pin.imageSha, imageSha, 32) == 0) return pin.block < imageBytes / kBlockBytes ? &pin : nullptr;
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

// `block` is the pin's block as read and checked. It gets the name and the checksum for it and true comes back; false: its
// SHA-256 is not the pin's (or could not be computed), and it stays as it is.
template <typename Sha256>
inline bool apply(uint8_t *block, const Pin &pin, Sha256 sha256)
{
    uint8_t digest[32];
    if (!sha256(block, kBlockBytes, digest) || memcmp(digest, pin.blockSha, sizeof(digest)) != 0) return false;
    memset(block + kNameOffset, 0, kNameBytes);
    memcpy(block + kNameOffset, kName, sizeof(kName) - 1);
    const uint64_t sum = fletcher64(block, kBlockBytes);
    for (unsigned i = 0; i < 8; ++i) block[i] = uint8_t(sum >> (8 * i));
    return true;
}

}  // namespace opd_volname
