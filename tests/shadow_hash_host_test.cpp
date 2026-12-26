// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: the password check of Opd2515ShadowHash.h. SHA-512 against FIPS 180-4, PBKDF2-HMAC-SHA512 and the record
// against Python's hashlib (OpenSSL) and plistlib, which wrote the vectors and the record below.
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "Opd2515ShadowHash.h"

using namespace opd2515_shadow;

static std::vector<uint8_t> hex(const char *text) {
    std::vector<uint8_t> out;
    for (size_t i = 0; text[i] && text[i + 1]; i += 2) {
        unsigned v = 0;
        std::sscanf(text + i, "%2x", &v);
        out.push_back(static_cast<uint8_t>(v));
    }
    return out;
}

static std::vector<uint8_t> bytes(const std::string &s) { return {s.begin(), s.end()}; }

static void testSha512() {
    struct Case { std::string input; const char *digest; };
    const Case cases[] = {
        {"abc", "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d44"
                "23643ce80e2a9ac94fa54ca49f"},
        {std::string(1000, 'a'), "67ba5535a46e3f86dbfbed8cbbaf0125c76ed549ff8b0b9e03e0c88cf90fa634fa7b12b47d77b694de48"
                                 "8ace8d9a65967dc96df599727d3292a8d9d447709c97"},
        // 111 bytes leave room for the length in the block, 112 do not.
        {std::string(111, 'b'), "419c4a5a61a60515b115bc4c67f412b9d5e3a9b044451cccf91fd9cf917ff1488c05942ea6598d2fc40"
                                "183befd85786cff8ac0bcd5fd7fff666968a198f22e21"},
        {std::string(112, 'b'), "fd29e3caf85c0e469f0f157a3d8dad942e776c4cf8fcd1e10fc5592af6024ade7e2c163a127cee9f605"
                                "3311cae50c40d682260c8f1d4d2b63608a55a66e44f1d"},
    };
    for (const Case &c : cases) {
        uint8_t out[64];
        Sha512 whole;
        whole.update(c.input.data(), c.input.size());
        whole.final(out);
        assert(std::memcmp(out, hex(c.digest).data(), 64) == 0);
        Sha512 pieces;  // the same in uneven pieces
        for (size_t at = 0; at < c.input.size(); at += 37)
            pieces.update(c.input.data() + at, std::min<size_t>(37, c.input.size() - at));
        pieces.final(out);
        assert(std::memcmp(out, hex(c.digest).data(), 64) == 0);
    }
}

static std::vector<uint8_t> derive(const std::vector<uint8_t> &pw, const std::string &salt, uint32_t c, size_t n) {
    std::vector<uint8_t> out(n);
    pbkdf2Sha512(pw.data(), pw.size(), reinterpret_cast<const uint8_t *>(salt.data()), salt.size(), c, out.data(), n);
    return out;
}

static void testPbkdf2() {
    const auto pw = bytes("password");
    assert(derive(pw, "salt", 1, 64) == hex("867f70cf1ade02cff3752599a3a53dc4af34c7a669815ae5d513554e1c8cf252c02d470a2"
                                             "85a0501bad999bfe943c08f050235d7d68b1da55e63f73b60a57fce"));
    assert(derive(pw, "salt", 2, 64) == hex("e1d9c16aa681708a45f5c7c4e215ceb66e011a2e9f0040713f18aefdb866d53cf76cab286"
                                             "8a39b9f7840edce4fef5a82be67335c77a6068e04112754f27ccf4e"));
    assert(derive(pw, "salt", 4096, 64) == hex("d197b1b33db0143e018b12f3d1d1479e6cdebdcc97c5c0f87f6902e072f457b5143f306"
                                                "02641b3d55cd335988cb36b84376060ecd532e039b742a239434af2d5"));
    // A key longer than a block is hashed first; outputs that are not whole blocks.
    std::vector<uint8_t> longKey;
    for (int i = 1; i <= 200; ++i) longKey.push_back(static_cast<uint8_t>(i));
    assert(derive(longKey, "NaCl", 3, 64) == hex("2ffcf11e5a40bcebf670408e5e9ab27ddcac0f79364a402fd898fe92d8e1e3ca925fc7"
                                                  "f6a3304dc521be93c855d3858245ecdd949ac6fea2d6c61c68f17e8ad8"));
    assert(derive(bytes("pass"), "saltSALT", 5, 100) ==
           hex("1908e6d76dae128783be729e4fbd21151c7259f5e56f28d7435eea43595cd226892aaa15717976148beb3ee9d1efeee7698bfa0"
               "d2c927ea75b0221762f9d6600358b6e6e889d5f7f7be841b54556309e5b23fd119db2edfee1d596002032b1a20480cb24"));
}

// plistlib.dumps(..., fmt=FMT_BINARY, sort_keys=True) of
//   {"uid": ["501"], "name": ["caoda"], "home": [...], "generateduid": [...], "ShadowHashData": [inner],
//    "authentication_authority": [";ShadowHash;HASHLIST:<...>", ";Kerberosv5;;...", ";SecureToken;"]}
// with inner = {"SALTED-SHA512-PBKDF2": {entropy, salt, iterations = 1000}, "SRP-RFC5054-4096-SHA512-PBKDF2": {...}},
// entropy = PBKDF2-HMAC-SHA512("right密码" in UTF-8, salt, 1000, 128), salt[i] = 7 * i + 3.
static const char kRecordHex[] =
    "62706c6973743030d601020304050607090d0f11135e536861646f7748617368446174615f101861757468656e7469636174696f6e5f6175"
    "74686f726974795c67656e65726174656475696454686f6d65546e616d6553756964a1084f11016a62706c6973743030d20102030a5f1014"
    "53414c5445442d5348413531322d50424b4446325f101e5352502d524643353035342d343039362d5348413531322d50424b444632d30405"
    "0607080957656e74726f70795a697465726174696f6e735473616c744f1080a04cf85a4ea86f9dc6662a0a922522b6deb326b310016b46d8"
    "254492a4e4d7f39991644fff23b19e9a1d3d553ff4ac06f82c1e2236953c01bb4c9893184952b902812b3b7b29dbfb57e1e62fb8fd29c944"
    "68d45c0b38333c9c80158c4dc32fdd526cddbef1fa6372a662f38230f20fae52507d2b556640a65664cdcbb3a14f5c1103e84f1020030a11"
    "181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dcd305060b08090c5876657269666965724f10100102030405060708"
    "090a0b0c0d0e0f100008000d00240045004c0054005f006400e700ea010d0114011d0000000000000201000000000000000d000000000000"
    "00000000000000000130a30a0b0c5f104a3b536861646f77486173683b484153484c4953543a3c53414c5445442d5348413531322d50424b"
    "4446322c5352502d524643353035342d343039362d5348413531322d50424b4446323e5f10313b4b65726265726f7376353b3b63616f6461"
    "404c4b44433a534841312e303132333b4c4b44433a534841312e303132333b5d3b536563757265546f6b656e3ba10e5f1024303132333435"
    "36372d383941422d434445462d303132332d343536373839414243444546a1105c2f55736572732f63616f6461a1125563616f6461a11453"
    "353031000800150024003f004c00510056005a005c01ca01ce021b024f025d025f0286028802950297029d029f0000000000000201000000"
    "0000000015000000000000000000000000000002a3";

// A disabled account: uid 503, name "retired", "authentication_authority": [";DisabledUser;",
// ";ShadowHash;HASHLIST:<...>"], a real hash of "retired-password" with salt[i] = 11 * i + 5 and 1000 iterations.
static const char kDisabledHex[] =
    "62706c6973743030d40102030405070a0c5e536861646f7748617368446174615f101861757468656e7469636174696f6e5f617574686f72"
    "697479546e616d6553756964a1064f11016a62706c6973743030d20102030a5f101453414c5445442d5348413531322d50424b4446325f10"
    "1e5352502d524643353035342d343039362d5348413531322d50424b444632d304050607080957656e74726f70795a697465726174696f6e"
    "735473616c744f1080a31303c810c0163bd264efb78525e4fa765a4be98016e5a541e4bb235f3d4aadf96ca17cb764b36f18fcf5240dd6be"
    "f552cc9e34fbee2a60173e5af27b9050f2a1ee957a478378315b0af00c29374bc5181960e432eb36ee8ea4eb0484449f52d1e348a9bfe0ef"
    "0df8aa57b435f0d8132d276b6cc18cb695424dd3c63d34617b1103e84f102005101b26313c47525d68737e89949faab5c0cbd6e1ecf7020d"
    "18232e39444f5ad305060b08090c5876657269666965724f10100102030405060708090a0b0c0d0e0f100008000d00240045004c0054005f"
    "006400e700ea010d0114011d0000000000000201000000000000000d00000000000000000000000000000130a208095e3b44697361626c65"
    "64557365723b5f104a3b536861646f77486173683b484153484c4953543a3c53414c5445442d5348413531322d50424b4446322c5352502d"
    "524643353035342d343039362d5348413531322d50424b4446323ea10b5772657469726564a10d53353033000800110020003b0040004400"
    "4601b401b701c602130215021d021f0000000000000201000000000000000e00000000000000000000000000000223";

// uid 501, [";ShadowHash;"], a zero hash with 1000000 (kLimitHex) and 1000001 (kSlowHex) iterations.
static const char kLimitHex[] =
    "62706c6973743030d30102030406085e536861646f7748617368446174615f101861757468656e7469636174696f6e5f617574686f726974"
    "7953756964a1054f11011562706c6973743030d101025f101453414c5445442d5348413531322d50424b444632d303040506070857656e74"
    "726f70795a697465726174696f6e735473616c744f1080000000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
    "00000000000000000000000000000000000000000000000000000000000000000000000000000012000f42404f1020000000000000000000"
    "0000000000000000000000000000000000000000000000080b2229313c41c4c9000000000000010100000000000000090000000000000000"
    "00000000000000eca1075c3b536861646f77486173683ba109533530310008000f001e0039003d003f0158015a0167016900000000000002"
    "01000000000000000a0000000000000000000000000000016d";
static const char kSlowHex[] =
    "62706c6973743030d30102030406085e536861646f7748617368446174615f101861757468656e7469636174696f6e5f617574686f726974"
    "7953756964a1054f11011562706c6973743030d101025f101453414c5445442d5348413531322d50424b444632d303040506070857656e74"
    "726f70795a697465726174696f6e735473616c744f1080000000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
    "00000000000000000000000000000000000000000000000000000000000000000000000000000012000f42414f1020000000000000000000"
    "0000000000000000000000000000000000000000000000080b2229313c41c4c9000000000000010100000000000000090000000000000000"
    "00000000000000eca1075c3b536861646f77486173683ba109533530310008000f001e0039003d003f0158015a0167016900000000000002"
    "01000000000000000a0000000000000000000000000000016d";

static const std::string kRight = "right\xe5\xaf\x86\xe7\xa0\x81";
static const std::string kRetired = "retired-password";

// `record` with the first `from` replaced by `to` of the same length.
static std::vector<uint8_t> edited(const std::vector<uint8_t> &record, const std::string &from, const std::string &to) {
    assert(from.size() == to.size());
    const auto at = std::search(record.begin(), record.end(), from.begin(), from.end());
    assert(at != record.end());
    std::vector<uint8_t> out = record;
    std::copy(to.begin(), to.end(), out.begin() + (at - record.begin()));
    return out;
}

static void testRecord() {
    const std::vector<uint8_t> record = hex(kRecordHex);
    ShadowHash hash{};
    assert(readRecord(record.data(), record.size(), 501, hash) == kRecordWithHash && hash.iterations == 1000);
    for (size_t i = 0; i < kSaltBytes; ++i) assert(hash.salt[i] == static_cast<uint8_t>(7 * i + 3));
    const auto right = bytes(kRight);
    assert(shadowMatches(right.data(), right.size(), hash));
    for (const std::string &wrong : {std::string("right"), kRight + "x", std::string("Right\xe5\xaf\x86\xe7\xa0\x81")}) {
        const auto w = bytes(wrong);
        assert(!shadowMatches(w.data(), w.size(), hash));
    }
    ShadowHash other{};
    assert(readRecord(record.data(), record.size(), 502, other) == kOtherRecord);

    // Every truncation and every single changed byte is refused or read in bounds (ASan watches the reads).
    for (size_t n = 0; n < record.size(); ++n) {
        std::vector<uint8_t> cut(record.begin(), record.begin() + static_cast<std::ptrdiff_t>(n));
        ShadowHash h{};
        assert(readRecord(cut.data(), cut.size(), 501, h) == kOtherRecord);
    }
    for (size_t i = 0; i < record.size(); ++i) {
        for (const uint8_t flip : {0x01, 0x80, 0xff}) {
            std::vector<uint8_t> bad = record;
            bad[i] ^= flip;
            ShadowHash h{};
            readRecord(bad.data(), bad.size(), 501, h);
            assert(h.iterations <= kMaxIterations);
        }
    }
    // A changed hash still reads, and the password does not match it.
    const auto at = std::search(record.begin(), record.end(), hash.entropy, hash.entropy + kEntropyBytes);
    assert(at != record.end());
    std::vector<uint8_t> changed = record;
    changed[static_cast<size_t>(at - record.begin()) + 77] ^= 1;
    ShadowHash h{};
    assert(readRecord(changed.data(), changed.size(), 501, h) == kRecordWithHash);
    assert(!shadowMatches(right.data(), right.size(), h));

    // Without authentication_authority, or without ShadowHash in it, OpenDirectory would not check this hash.
    assert(readRecord(edited(record, "authentication_authority", "authentication_authorit_").data(), record.size(), 501,
                      h) == kRecordWithoutHash);
    assert(readRecord(edited(record, ";ShadowHash;", ";ShadowHasX;").data(), record.size(), 501, h) ==
           kRecordWithoutHash);
    assert(readRecord(edited(record, ";Kerberosv5;", ";DisabledUs;").data(), record.size(), 501, h) ==
           kRecordWithHash);  // only the whole tag disables
}

// A disabled account whose record and hash are still there: its password opens neither its own account nor caoda's,
// whose check never reads its record. The fvtest account on the tablet is not of this kind: uid 502 with the shell
// /usr/bin/false and no authentication_authority, so its record has no hash the kernel checks (kRecordWithoutHash) and
// its passwords go to opd-unlockd.
static void testDisabled() {
    const std::vector<uint8_t> caoda = hex(kRecordHex), retired = hex(kDisabledHex);
    const auto password = bytes(kRetired);
    ShadowHash hash{};
    assert(readRecord(retired.data(), retired.size(), 503, hash) == kRecordDisabled);
    assert(readRecord(retired.data(), retired.size(), 501, hash) == kOtherRecord);
    assert(readRecord(caoda.data(), caoda.size(), 501, hash) == kRecordWithHash);
    assert(!shadowMatches(password.data(), password.size(), hash));
    // The hash is real: only ";DisabledUser;" keeps its password out.
    const std::vector<uint8_t> enabled = edited(retired, ";DisabledUser;", ";EnabledUser_;");
    assert(readRecord(enabled.data(), enabled.size(), 503, hash) == kRecordWithHash && hash.iterations == 1000);
    assert(shadowMatches(password.data(), password.size(), hash));
    const auto right = bytes(kRight);
    assert(!shadowMatches(right.data(), right.size(), hash));

    // The tags in UTF-16 strings too.
    const uint8_t wide[] = {0, ';', 0, 'D', 0, 'i', 0, 's', 0, 'a', 0, 'b', 0, 'l', 0, 'e', 0, 'd',
                            0, 'U', 0, 's', 0, 'e', 0, 'r', 0, ';', 0x7e, 0x20};
    assert(textHas(wide, 15, true, ";DisabledUser;", false) && !textHas(wide, 13, true, ";DisabledUser;", false));
    assert(textHas(wide + 2, 14, true, "DisabledUser;", true) && !textHas(wide + 2, 14, true, ";Disabled", true));
    const uint8_t narrow[] = {'x', ';', 'S', 'h', 'a', 'd', 'o', 'w', 'H', 'a', 's', 'h', ';'};
    assert(textHas(narrow, 13, false, ";ShadowHash;", false) && !textHas(narrow, 13, false, ";ShadowHash;", true));
}

// Counts above kMaxIterations make the record unusable, so that a damaged one cannot hold the caller for long.
static void testIterations() {
    const std::vector<uint8_t> limit = hex(kLimitHex), slow = hex(kSlowHex);
    ShadowHash hash{};
    assert(kMaxIterations == 1000000);
    assert(readRecord(limit.data(), limit.size(), 501, hash) == kRecordWithHash && hash.iterations == 1000000);
    assert(readRecord(slow.data(), slow.size(), 501, hash) == kRecordWithoutHash);
}

static void testNames() {
    assert(recordName("caoda", 5) && recordName("fvtest", 6) && recordName("a.b-c_d", 7) && recordName("_mbsetupuser", 12));
    assert(!recordName("", 0) && !recordName(".hidden", 7) && !recordName("..", 2) && !recordName("a/b", 3));
    assert(!recordName("caoda\0", 6) && !recordName("ca oda", 6) && !recordName("\xe6\x9b\xb9", 3));
    const std::string longest(kMaxRecordName, 'a'), tooLong(kMaxRecordName + 1, 'a');
    assert(recordName(longest.data(), longest.size()) && !recordName(tooLong.data(), tooLong.size()));
}

int main() {
    testSha512();
    testPbkdf2();
    testRecord();
    testDisabled();
    testIterations();
    testNames();
    std::puts("PASS: shadow_hash_host_test (SHA-512, PBKDF2-HMAC-SHA512, record reader, bounds, disabled account, "
              "iteration limit, record names)");
}
