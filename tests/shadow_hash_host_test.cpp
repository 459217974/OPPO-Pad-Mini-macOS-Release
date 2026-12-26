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

// plistlib.dumps({"uid": ["501"], "name": ["caoda"], "home": [...], "generateduid": [...], "ShadowHashData": [inner]})
// with inner = {"SALTED-SHA512-PBKDF2": {entropy, salt, iterations = 1000}, "SRP-RFC5054-4096-SHA512-PBKDF2": {...}},
// entropy = PBKDF2-HMAC-SHA512("right密码" in UTF-8, salt, 1000, 128), salt[i] = 7 * i + 3.
static const char kRecordHex[] =
    "62706c6973743030d5010203040506080a0c0e5e536861646f7748617368446174615c67656e65726174656475696454686f6d65546e616d"
    "6553756964a1074f11016a62706c6973743030d20102030a5f101453414c5445442d5348413531322d50424b4446325f101e5352502d5246"
    "43353035342d343039362d5348413531322d50424b444632d304050607080957656e74726f70795a697465726174696f6e735473616c744f"
    "1080a04cf85a4ea86f9dc6662a0a922522b6deb326b310016b46d8254492a4e4d7f39991644fff23b19e9a1d3d553ff4ac06f82c1e223695"
    "3c01bb4c9893184952b902812b3b7b29dbfb57e1e62fb8fd29c94468d45c0b38333c9c80158c4dc32fdd526cddbef1fa6372a662f38230f2"
    "0fae52507d2b556640a65664cdcbb3a14f5c1103e84f1020030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dc"
    "d305060b08090c5876657269666965724f1010010101010101010101010101010101010008000d00240045004c0054005f006400e700ea01"
    "0d0114011d0000000000000201000000000000000d00000000000000000000000000000130a1095f102430313233343536372d383941422d"
    "434445462d303132332d343536373839414243444546a10b5c2f55736572732f63616f6461a10d5563616f6461a10f533530310008001300"
    "22002f00340039003d003f01ad01af01d601d801e501e701ed01ef0000000000000201000000000000001000000000000000000000000000"
    "0001f3";

static const std::string kRight = "right\xe5\xaf\x86\xe7\xa0\x81";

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

    // The search: exactly one record of the uid, with a hash.
    RecordSearch one(501);
    one.add(record.data(), record.size(), hash);
    assert(one.found());
    RecordSearch twice(501);
    twice.add(record.data(), record.size(), hash);
    twice.add(record.data(), record.size(), hash);
    assert(!twice.found());
    RecordSearch none(502);
    none.add(record.data(), record.size(), hash);
    assert(!none.found() && none.matches == 0);
    assert(RecordSearch::candidate("caoda.plist", 11) && !RecordSearch::candidate("_spotlight.plist", 16));
    assert(!RecordSearch::candidate(".plist", 6) && !RecordSearch::candidate(".hidden.plist", 13));
    assert(!RecordSearch::candidate("caoda.plist~", 12) && !RecordSearch::candidate("caoda", 5));
}

int main() {
    testSha512();
    testPbkdf2();
    testRecord();
    std::puts("PASS: shadow_hash_host_test (SHA-512, PBKDF2-HMAC-SHA512, record reader, bounds, search)");
}
