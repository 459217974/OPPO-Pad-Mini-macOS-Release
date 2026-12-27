// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the volume name the system volume hands APFS (Opd2515RootVolname.h and Opd2515RootWindows.cpp).
// tests/test_root_volname.py cuts readVerified(), the choice of the pin in configure(), volnameApply(), the reading of the
// boot argument root-volname and opd2515_root_volname_format() out of the driver into the .inc files included here. The disk is memory; the hashes are not
// SHA-256 but as strict here.
#undef NDEBUG
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

// ---- What the driver uses of the kernel --------------------------------------------------------------------------------

typedef int IOReturn;
enum : int { kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnIOError = 2, kIOReturnNotReady = 3, kIOReturnNotPrivileged = 5 };
#define bzero(p, n) memset((p), 0, (n))

enum { VR_OK = 0, VR_BLOCK = 1 };
struct vr_crypto { int (*sha256)(const void *, size_t, uint8_t *); };
struct vr_view {
    const uint8_t *hashes;
    uint64_t image_bytes, block_count;
};
int fakeSha(const void *data, size_t n, uint8_t *out) {
    uint64_t h[4] = {1, 2, 3, 4};
    const uint8_t *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < n; ++i) h[i & 3] = (h[i & 3] ^ p[i] ^ (h[(i + 1) & 3] >> 7)) * 0x100000001b3ull;
    memcpy(out, h, 32);
    return 1;
}
const vr_crypto vr_xnu_crypto = {fakeSha};
int vr_verify_block(const vr_view *v, uint64_t index, const void *data, size_t n, const vr_crypto *crypto) {
    uint8_t digest[32];
    if (index >= v->block_count) return VR_BLOCK;
    crypto->sha256(data, n, digest);
    return memcmp(digest, v->hashes + index * 32, 32) == 0 ? VR_OK : VR_BLOCK;
}
// Only the wired hash table is used here (verified.hashes is set), so the page-cached path is never taken.
struct VrootShared { int cache; };
struct VrootTable {};
struct UfsPartitionSource { uint64_t partFirstLba, partBytes; };
struct VrootWindowOps { VrootShared *shared; const UfsPartitionSource *src; };
template <typename... A> int vrootVerifyBlock(A &&...) { abort(); }

#include "Opd2515RootVolname.h"

extern "C" {
volatile uint32_t opd2515_root_window_integrity_failures = 0;
volatile uint32_t opd2515_root_window_read_failures = 0;
volatile uint64_t opd2515_root_window_verified_blocks = 0;
volatile uint32_t opd2515_root_volname = 0;  // as in the driver: off unless root-volname=1
volatile uint32_t opd2515_root_volname_windows = 0;
volatile uint64_t opd2515_root_volname_replaced = 0;
volatile uint64_t opd2515_root_volname_off = 0;
volatile uint64_t opd2515_root_volname_other = 0;
void opd2515_root_volname_format(char *buf, uint32_t cap);
}

namespace {
constexpr uint64_t kBlock = 4096;
constexpr uint32_t kChunk = 1024 * 1024;
constexpr uint64_t kImage = 512;  // blocks of the window
constexpr uint64_t kHead = 3;     // the window starts here in the partition
std::vector<uint8_t> gDisk;
bool gReadFails = false;

IOReturn ufsReadPartition(const UfsPartitionSource &src, uint64_t offset, uint64_t bytes, void *dst) {
    assert(offset % kBlock == 0 && bytes % kBlock == 0 && offset + bytes <= src.partBytes);
    if (gReadFails) return kIOReturnIOError;
    memcpy(dst, &gDisk[offset], bytes);
    return kIOReturnSuccess;
}

#include "root_volname_apply.inc"

// The boot arguments of one boot: root-volname given or not, and its value.
bool gArgGiven = false;
uint32_t gArgValue = 0;
bool PE_parse_boot_argn(const char *name, void *out, int bytes) {
    assert(!strcmp(name, "root-volname") && bytes == sizeof(uint32_t));
    if (gArgGiven) memcpy(out, &gArgValue, sizeof(gArgValue));
    return gArgGiven;
}
// The part of opd2515_root_windows_start() that reads root-volname, before any window is configured.
void bootArgs() {
#include "root_volname_bootarg.inc"
}
}  // namespace

class Opd2515RootWindow {
public:
    const UfsPartitionSource *src = nullptr;
    char label[32] = {};
    uint64_t offset = 0, capacity = 0;
    struct vr_view verified = {};
    struct VrootTable table = {};
    VrootShared *shared = nullptr;
    const opd_volname::Pin *volnamePin = nullptr;
    bool volnameOff = false;

    IOReturn readVerified(uint64_t sector, uint32_t bytes, unsigned char *buf);
    // The part of configure() that settles the pin, once the window's policy (label, imageSha, bytes) is known.
    void choosePin(const uint8_t imageSha[32], uint64_t bytes) {
#include "root_volname_choose.inc"
    }
};
#include "root_volname_read.inc"

extern "C" {
#include "root_volname_format.inc"
}

namespace {

UfsPartitionSource gSource;
std::vector<uint8_t> gHashes;

void makeDisk() {
    gDisk.resize((kHead + kImage) * kBlock);
    std::mt19937_64 rng(7);
    for (size_t i = 0; i < gDisk.size(); i += 8) {
        const uint64_t v = rng();
        memcpy(&gDisk[i], &v, 8);
    }
    gSource = {0, gDisk.size()};
}

void hashDisk() {
    gHashes.resize(kImage * 32);
    for (uint64_t b = 0; b < kImage; ++b) fakeSha(&gDisk[(kHead + b) * kBlock], kBlock, &gHashes[b * 32]);
}

Opd2515RootWindow window(const char *label) {
    Opd2515RootWindow w;
    strncpy(w.label, label, sizeof(w.label) - 1);
    w.src = &gSource;
    w.offset = kHead * kBlock;
    w.capacity = kImage * 8;
    w.verified = {gHashes.data(), kImage * kBlock, kImage};
    return w;
}

void setSum(uint8_t *block) {
    const uint64_t sum = opd_volname::fletcher64(block, kBlock);
    for (unsigned i = 0; i < 8; ++i) block[i] = uint8_t(sum >> (8 * i));
}

uint64_t storedSum(const uint8_t *block) {
    uint64_t sum = 0;
    for (unsigned i = 0; i < 8; ++i) sum |= uint64_t(block[i]) << (8 * i);
    return sum;
}

bool counts(uint64_t replaced, uint64_t off, uint64_t other) {
    return opd2515_root_volname_replaced == replaced && opd2515_root_volname_off == off && opd2515_root_volname_other == other;
}

void header() {
    using namespace opd_volname;
    // Fletcher-64 as APFS stores it (the values of scripts/root_volname_pin.py, which checks it on Apple's images)
    std::vector<uint8_t> v(kBlock);
    for (size_t i = 0; i < v.size(); ++i) v[i] = uint8_t(i * 7 + 3);
    assert(fletcher64(v.data(), kBlock) == 0x5693ee3ff7a83be8ull);
    std::fill(v.begin(), v.end(), 0);
    assert(fletcher64(v.data(), kBlock) == ~0ull);

    // Only the SystemOS window of a pinned image, of a size that holds the pin's block, has a pin.
    const Pin &known = kPins[0];
    const uint64_t bytes = (known.block + 1) * kBlockBytes;
    assert(pinFor("SystemOS", known.imageSha, bytes) == &known);
    assert(!pinFor("SystemOS", known.imageSha, bytes - kBlockBytes));
    assert(!pinFor("OS", known.imageSha, bytes) && !pinFor("App", known.imageSha, bytes) && !pinFor(nullptr, known.imageSha, bytes));
    assert(!pinFor("SystemOS", nullptr, bytes));
    uint8_t other[32];
    memcpy(other, known.imageSha, 32);
    other[31] ^= 1;
    assert(!pinFor("SystemOS", other, bytes));
}

void reads() {
    using namespace opd_volname;
    constexpr uint64_t kSb = 300;
    // A volume superblock with Apple's name and a good checksum at block kSb of the window
    uint8_t *sb = &gDisk[(kHead + kSb) * kBlock];
    memcpy(sb + 0x20, "APSB", 4);
    memset(sb + kNameOffset, 0, kNameBytes);
    memcpy(sb + kNameOffset, "FizzSeedUpdate26C5035r.arm64eSystemCryptex", 42);
    setSum(sb);
    hashDisk();
    const std::vector<uint8_t> apple(sb, sb + kBlock);
    std::vector<uint8_t> named = apple;
    memset(&named[kNameOffset], 0, kNameBytes);
    memcpy(&named[kNameOffset], kName, sizeof(kName) - 1);
    setSum(named.data());
    assert(storedSum(named.data()) != storedSum(apple.data()));

    // The pin of this image: its window SHA-256 and the block's SHA-256 as Apple made it
    Pin pin = {"test", {}, kSb, {}};
    fakeSha(apple.data(), kBlock, pin.blockSha);
    const std::vector<uint8_t> disk = gDisk;

    // What the reader gets from sector `at` on: the disk, with the named block where it lies in the request.
    auto expect = [&](uint64_t at, uint64_t count, bool replaced) {
        std::vector<uint8_t> want(&gDisk[kHead * kBlock + at * 512], &gDisk[kHead * kBlock + (at + count) * 512]);
        for (uint64_t i = 0; replaced && i < want.size(); ++i) {
            const uint64_t pos = at * 512 + i;
            if (pos / kBlock == kSb) want[i] = named[pos % kBlock];
        }
        return want;
    };
    std::vector<uint8_t> buf(kChunk + kBlock);
    auto read = [&](Opd2515RootWindow &w, uint64_t at, uint32_t count) {
        std::fill(buf.begin(), buf.end(), 0xA5);
        const IOReturn status = w.readVerified(at, count * 512, buf.data());
        return std::make_pair(status, std::vector<uint8_t>(buf.begin(), buf.begin() + count * 512));
    };

    Opd2515RootWindow w = window("SystemOS");
    w.volnamePin = &pin;
    // The whole block, a request that holds it among others, the first sector (the checksum), the sector with the name
    // (0x2C0..0x3C0) and one without a change: each is read with the whole block, so each counts.
    const uint64_t at[] = {kSb * 8, kSb * 8 - 1000, kSb * 8, kSb * 8 + 1, kSb * 8 + 5};
    const uint32_t count[] = {8, 2048, 1, 1, 1};
    for (unsigned i = 0; i < 5; ++i) {
        const auto got = read(w, at[i], count[i]);
        assert(got.first == kIOReturnSuccess && got.second == expect(at[i], count[i], true));
        assert(counts(i + 1, 0, 0));
    }
    // Requests without the block do not count.
    auto got = read(w, (kSb + 1) * 8, 64);
    assert(got.first == kIOReturnSuccess && got.second == expect((kSb + 1) * 8, 64, false) && counts(5, 0, 0));
    got = read(w, (kSb - 8) * 8, 64);
    assert(got.first == kIOReturnSuccess && got.second == expect((kSb - 8) * 8, 64, false) && counts(5, 0, 0));

    // A block with another SHA-256 than the pin's stays as it is.
    pin.blockSha[0] ^= 1;
    got = read(w, kSb * 8, 8);
    assert(got.first == kIOReturnSuccess && got.second == expect(kSb * 8, 8, false) && counts(5, 0, 1));
    pin.blockSha[0] ^= 1;

    // A block that fails the hash check is refused before the name is looked at.
    const uint32_t failures = opd2515_root_window_integrity_failures;
    gDisk[(kHead + kSb) * kBlock + kNameOffset] ^= 1;
    got = read(w, kSb * 8, 8);
    assert(got.first == kIOReturnNotPrivileged && counts(5, 0, 1) && opd2515_root_window_integrity_failures == failures + 1);
    gDisk[(kHead + kSb) * kBlock + kNameOffset] ^= 1;

    // A read error hands nothing on and counts nothing.
    gReadFails = true;
    got = read(w, kSb * 8, 8);
    assert(got.first == kIOReturnIOError && counts(5, 0, 1));
    gReadFails = false;

    // Without a pin nothing changes and nothing counts.
    w.volnamePin = nullptr;
    got = read(w, kSb * 8, 8);
    assert(got.first == kIOReturnSuccess && got.second == expect(kSb * 8, 8, false) && counts(5, 0, 1));

    // The disk itself is never changed.
    assert(gDisk == disk);
}

void choose() {
    using namespace opd_volname;
    const Pin &known = kPins[0];
    const uint64_t bytes = (known.block + 1) * kBlockBytes;
    opd2515_root_volname_replaced = opd2515_root_volname_off = opd2515_root_volname_other = 0;

    // Without root-volname, with root-volname=0 or 2, or with a word ("off" arrives as its characters), the setting stays
    // off; only 1 turns it on.
    assert(opd2515_root_volname == 0);
    bootArgs();
    assert(opd2515_root_volname == 0);
    gArgGiven = true;
    gArgValue = 0;
    bootArgs();
    assert(opd2515_root_volname == 0);
    gArgValue = 2;
    bootArgs();
    assert(opd2515_root_volname == 0);
    gArgValue = 0x0066666fu;  // "off"
    bootArgs();
    assert(opd2515_root_volname == 0);

    // Off (the default): the pinned window gets no pin and is marked as left alone, the others are not, so no read of the
    // window changes a block (reads() checks a window without a pin). The count is made by the caller once the window is
    // configured, so choosing counts nothing.
    Opd2515RootWindow off = window("SystemOS"), offOs = window("OS");
    off.choosePin(known.imageSha, bytes);
    offOs.choosePin(known.imageSha, bytes);
    assert(!off.volnamePin && off.volnameOff && !offOs.volnamePin && !offOs.volnameOff && counts(0, 0, 0));

    // root-volname=1: only the SystemOS window of the pinned image gets the pin.
    gArgValue = 1;
    bootArgs();
    assert(opd2515_root_volname == 1);
    Opd2515RootWindow sys = window("SystemOS"), os = window("OS");
    sys.choosePin(known.imageSha, bytes);
    os.choosePin(known.imageSha, bytes);
    assert(sys.volnamePin == &known && !sys.volnameOff && !os.volnamePin && !os.volnameOff && counts(0, 0, 0));

    // A window that was left without its pin stays so: the setting is read only while the window is configured.
    assert(!off.volnamePin && off.volnameOff);

    char text[128];
    opd2515_root_volname_windows = 1;
    opd2515_root_volname_off = 1;
    opd2515_root_volname_replaced = 4;
    opd2515_root_volname_other = 2;
    opd2515_root_volname_format(text, sizeof(text));
    assert(std::string(text) == "on=1 windows=1 replaced=4 off=1 other=2");
    opd2515_root_volname = 0;
    opd2515_root_volname_format(text, sizeof(text));
    assert(std::string(text) == "on=0 windows=1 replaced=4 off=1 other=2");
    gArgGiven = false;
}

}  // namespace

int main() {
    makeDisk();
    hashDisk();
    header();
    reads();
    choose();
    std::printf("PASS: root_volname_host_test (pins, reads of the window, root-volname off by default and on with 1, choice of the pin, status)\n");
    return 0;
}
