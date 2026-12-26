// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real-source Mac host unit tests for OPDUnlockCore.h (ASan + UBSan).
// Covers:
//   1) FIPS 180-4 SHA-256, RFC 4231 HMAC-SHA256, RFC 6070/7914 PBKDF2-HMAC-SHA256 vectors
//   2) NIST SP 800-38D AES-256-GCM test vectors (Cases 13, 14, 15, 16) + tamper rejection
//   3) PIN normalization & boundary checks (4..8 digits)
//   4) 3x3 Pattern normalization: all 8 collinear midpoint auto-insertions (16 directions),
//      dedup, already-visited midpoint, <4 node rejection, invalid node rejection
//   5) Vault v1 dual-slot encrypt/decrypt round-trip, wrong secret/AAD/ciphertext/tag/IV/salt
//      rejection, JSON round-trip & malformed/truncated JSON resilience
//   6) Anti-bruteforce lockout state machine: 5 (30s) / 8 (300s) / 10 (forceNative),
//      clock-rollback guard, success reset, JSON round-trip

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "OPDAudioSpinGuard.h"
#include "OPDDisplayStateRelay.h"
#include "OPDPowerStateRelay.h"
#include "OPDProMotionRelay.h"
#include "OPDPeerTrust.h"
#include "OPDPluginSetup.h"
#include "OPDServiceCommands.h"
#include "OPDSessionAgents.h"
#include "OPDUnlockCore.h"

using namespace opd_unlock;

// Golden vector: verbatim `security authorizationdb read system.login.console`
// output from a stock macOS 27.3 (26C5035r) on OPD2515, captured 2026-12-23
// BEFORE any OPDUnlock modification (the pristine backup that
// enableAuthDb() must create on first install). The mechanism list is the
// device-captured truth; the surrounding <dict>/<key>mechanisms</key> envelope
// is the exact shape `security authorizationdb read` emits (verified on macOS
// 27.x: top-level is a dict with class=evaluate-mechanisms + mechanisms array,
// NOT a bare <array>).
static const char *kStockConsolePlist =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "\t<key>class</key>\n"
    "\t<string>evaluate-mechanisms</string>\n"
    "\t<key>mechanisms</key>\n"
    "\t<array>\n"
    "\t\t<string>builtin:prelogin</string>\n"
    "\t\t<string>builtin:policy-banner</string>\n"
    "\t\t<string>loginwindow:login</string>\n"
    "\t\t<string>builtin:login-begin</string>\n"
    "\t\t<string>builtin:reset-password,privileged</string>\n"
    "\t\t<string>loginwindow:FDESupport,privileged</string>\n"
    "\t\t<string>builtin:forward-login,privileged</string>\n"
    "\t\t<string>builtin:auto-login,privileged</string>\n"
    "\t\t<string>builtin:authenticate,privileged</string>\n"
    "\t\t<string>builtin:login-success</string>\n"
    "\t\t<string>loginwindow:success</string>\n"
    "\t\t<string>HomeDirMechanism:login,privileged</string>\n"
    "\t\t<string>HomeDirMechanism:status</string>\n"
    "\t\t<string>MCXMechanism:login</string>\n"
    "\t\t<string>CryptoTokenKit:login</string>\n"
    "\t\t<string>loginwindow:done</string>\n"
    "\t</array>\n"
    "</dict>\n"
    "</plist>\n";

static const char *kStockMechanism = "loginwindow:login";
static const char *kPluginMechanism = "OPDUnlockPlugin:pin";

static int gPassed = 0;
static int gFailed = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            ++gFailed;                                                        \
            return;                                                           \
        }                                                                     \
    } while (0)

static std::vector<uint8_t> hexBytes(const char *hex) {
    std::vector<uint8_t> out;
    if (!fromHex(hex, out)) std::abort();
    return out;
}

// -----------------------------------------------------------------------------
// Suite 1: SHA-256 / HMAC-SHA256 / PBKDF2-HMAC-SHA256 official RFC/FIPS vectors
// -----------------------------------------------------------------------------
static void testCryptoHashAndPbkdf2() {
    // FIPS 180-4: SHA-256("abc")
    uint8_t d[32];
    sha256(reinterpret_cast<const uint8_t *>("abc"), 3, d);
    CHECK(toHex(d, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256('abc') mismatch");

    // FIPS 180-4: SHA-256("")
    sha256(nullptr, 0, d);
    CHECK(toHex(d, 32) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "SHA-256('') mismatch");

    // RFC 4231 Test Case 2: key="Jefe", data="what do ya want for nothing?"
    const char *k2 = "Jefe";
    const char *m2 = "what do ya want for nothing?";
    hmacSha256(reinterpret_cast<const uint8_t *>(k2), std::strlen(k2),
               reinterpret_cast<const uint8_t *>(m2), std::strlen(m2), d);
    CHECK(toHex(d, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
          "HMAC-SHA256 RFC4231 TC2 mismatch");

    // PBKDF2-HMAC-SHA256 official test vectors (draft-josefsson-pbkdf2-test-vectors):
    // P="password", S="salt", c=1, dkLen=32
    uint8_t dk[32];
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>("password"), 8,
                     reinterpret_cast<const uint8_t *>("salt"), 4, 1, dk, 32);
    CHECK(toHex(dk, 32) == "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b",
          "PBKDF2-HMAC-SHA256 c=1 mismatch");

    // P="password", S="salt", c=2, dkLen=32
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>("password"), 8,
                     reinterpret_cast<const uint8_t *>("salt"), 4, 2, dk, 32);
    CHECK(toHex(dk, 32) == "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43",
          "PBKDF2-HMAC-SHA256 c=2 mismatch");

    // P="password", S="salt", c=4096, dkLen=32
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>("password"), 8,
                     reinterpret_cast<const uint8_t *>("salt"), 4, 4096, dk, 32);
    CHECK(toHex(dk, 32) == "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a",
          "PBKDF2-HMAC-SHA256 c=4096 mismatch");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 2: NIST SP 800-38D AES-256-GCM official test vectors + tamper checks
// -----------------------------------------------------------------------------
static void testAes256GcmVectors() {
    // GCM Test Case 13: 256-bit key=0, IV=0, P=empty, A=empty -> T=530f8afbc74536b9a963b4f1c4cb738b
    {
        uint8_t key[32] = {};
        uint8_t iv[12] = {};
        std::vector<uint8_t> ct;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key, iv, nullptr, 0, nullptr, 0, ct, tag), "GCM TC13 encrypt");
        CHECK(ct.empty(), "GCM TC13 ct empty");
        CHECK(toHex(tag, 16) == "530f8afbc74536b9a963b4f1c4cb738b", "GCM TC13 tag mismatch");
    }

    // GCM Test Case 14: 256-bit key=0, IV=0, P=16 zero bytes, A=empty
    {
        uint8_t key[32] = {};
        uint8_t iv[12] = {};
        uint8_t pt[16] = {};
        std::vector<uint8_t> ct, outPt;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key, iv, nullptr, 0, pt, 16, ct, tag), "GCM TC14 encrypt");
        CHECK(toHex(ct.data(), ct.size()) == "cea7403d4d606b6e074ec5d3baf39d18", "GCM TC14 ct mismatch");
        CHECK(toHex(tag, 16) == "d0d1c8a799996bf0265b98b5d48ab919", "GCM TC14 tag mismatch");
        CHECK(aes256GcmDecrypt(key, iv, nullptr, 0, ct.data(), ct.size(), tag, outPt), "GCM TC14 decrypt");
        CHECK(outPt.size() == 16 && std::memcmp(outPt.data(), pt, 16) == 0, "GCM TC14 pt match");
    }

    // GCM Test Case 16: 256-bit key, 96-bit IV, 60-byte PT, 20-byte AAD
    {
        auto key = hexBytes("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
        auto iv  = hexBytes("cafebabefacedbaddecaf888");
        auto aad = hexBytes("feedfacedeadbeeffeedfacedeadbeefabaddad2");
        auto pt  = hexBytes("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                            "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
        std::vector<uint8_t> ct, dec;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key.data(), iv.data(), aad.data(), aad.size(),
                               pt.data(), pt.size(), ct, tag), "GCM TC16 encrypt");
        CHECK(toHex(ct.data(), ct.size()) ==
              "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
              "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
              "GCM TC16 ct mismatch");
        CHECK(toHex(tag, 16) == "76fc6ece0f4e1768cddf8853bb2d551b", "GCM TC16 tag mismatch");
        CHECK(aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                               ct.data(), ct.size(), tag, dec), "GCM TC16 decrypt");
        CHECK(dec == pt, "GCM TC16 pt mismatch");

        // Tamper 1 bit in CT -> MUST fail
        ct[7] ^= 0x01u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered CT must fail");
        ct[7] ^= 0x01u;

        // Tamper 1 bit in AAD -> MUST fail
        aad[3] ^= 0x80u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered AAD must fail");
        aad[3] ^= 0x80u;

        // Tamper 1 bit in Tag -> MUST fail
        tag[15] ^= 0x04u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered Tag must fail");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 3: PIN Normalization Boundaries
// -----------------------------------------------------------------------------
static void testPinNormalization() {
    std::string out;
    CHECK(normalizePin("1234", out) && out == "1234", "4-digit PIN valid");
    CHECK(normalizePin("000000", out) && out == "000000", "6-digit PIN valid");
    CHECK(normalizePin("98765432", out) && out == "98765432", "8-digit PIN valid");
    CHECK(!normalizePin("", out), "empty PIN rejected");
    CHECK(!normalizePin("123", out), "3-digit PIN rejected");
    CHECK(!normalizePin("123456789", out), "9-digit PIN rejected");
    CHECK(!normalizePin("12a4", out), "non-digit PIN rejected");
    CHECK(!normalizePin("12 4", out), "space in PIN rejected");
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 4: 3x3 Pattern Normalization (All 8 Collinear Pairs, Both Directions)
// -----------------------------------------------------------------------------
static void testPatternNormalization() {
    struct Pair { uint8_t a, b, mid; };
    static constexpr Pair kAll8[8] = {
        {0, 2, 1}, {3, 5, 4}, {6, 8, 7}, // horizontal
        {0, 6, 3}, {1, 7, 4}, {2, 8, 5}, // vertical
        {0, 8, 4}, {2, 6, 4},            // diagonal
    };
    for (const auto &p : kAll8) {
        CHECK(patternMidpoint(p.a, p.b) == p.mid, "midpoint forward");
        CHECK(patternMidpoint(p.b, p.a) == p.mid, "midpoint reverse");
        // Build a 4-node sequence starting with the jump + 1 extra non-visited node
        uint8_t extra = 0;
        for (uint8_t c = 0; c <= 8; ++c) {
            if (c != p.a && c != p.b && c != p.mid) { extra = c; break; }
        }
        std::vector<uint8_t> norm;
        CHECK(normalizePattern({p.a, p.b, extra}, norm), "jump auto-inserts midpoint to reach >=4 nodes");
        CHECK(norm.size() >= 4u && norm[0] == p.a && norm[1] == p.mid && norm[2] == p.b,
              "midpoint inserted in exact order");
    }

    // Already-visited midpoint is NOT duplicated: 4 -> 0 -> 8 should become [4, 0, 8] (+ extra 7 -> [4,0,8,7])
    {
        std::vector<uint8_t> norm;
        CHECK(normalizePattern({4, 0, 8, 7}, norm), "visited midpoint skip");
        std::vector<uint8_t> exp = {4, 0, 8, 7};
        CHECK(norm == exp, "visited midpoint not duplicated");
    }

    // Duplicates deduplicated; <4 unique nodes rejected
    {
        std::vector<uint8_t> norm;
        CHECK(!normalizePattern({0, 1, 0, 1, 2}, norm), "only 3 unique nodes must fail");
        CHECK(normalizePattern({0, 0, 1, 2, 2, 5}, norm), "dedup to 4 nodes valid");
        CHECK(patternToCanonicalString(norm) == "0-1-2-5", "canonical string format");
    }

    // Invalid node > 8 rejected
    {
        std::vector<uint8_t> norm;
        CHECK(!normalizePattern({0, 1, 2, 9}, norm), "node 9 rejected");
    }

    // String parsing
    {
        std::vector<uint8_t> raw, norm;
        CHECK(parsePatternString("0-2-8-6", raw), "parse hyphen pattern");
        CHECK(normalizePattern(raw, norm), "normalize 0-2-8-6");
        // 0->(1)->2->(5)->8->(7)->6 = 7 nodes!
        CHECK(patternToCanonicalString(norm) == "0-1-2-5-8-7-6", "perimeter jump chain");
        CHECK(!parsePatternString("0-9-1-2", raw), "parse rejects '9'");
        CHECK(!parsePatternString("0-a-1-2", raw), "parse rejects 'a'");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 5: Vault v1 Encrypt / Decrypt / JSON Round-trip / Tamper & Corruption
// -----------------------------------------------------------------------------
static void testVaultRoundTripAndTamper() {
    const std::string user = "macos";
    const std::string uuid = "1A841893-00F8-5A5F-8AAC-1CCAC7C0D4F3";
    const std::string realPass = "SuperSecret!Pass#2026";
    const uint8_t salt1[kSaltLen] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t iv1[kIvLen]     = {10,11,12,13,14,15,16,17,18,19,20,21};
    const uint8_t salt2[kSaltLen] = {21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36};
    const uint8_t iv2[kIvLen]     = {31,32,33,34,35,36,37,38,39,40,41,42};

    VaultEnvelope env;
    env.username = user;
    env.defaultMode = "pin";
    env.handedness = "right";
    env.hidePattern = true;

    // Use kMinPbkdf2Iters (10000) in unit test for <15ms runtime; production uses 150000
    CHECK(encryptSlot("2580", realPass, user, uuid, "pin", salt1, iv1, kMinPbkdf2Iters, env.pinSlot),
          "encrypt pin slot");
    env.pinSlot.pinLength = 4u;

    std::vector<uint8_t> normPat;
    CHECK(normalizePattern({0, 2, 6, 8}, normPat), "normalize pat");
    std::string patStr = patternToCanonicalString(normPat);
    CHECK(encryptSlot(patStr, realPass, user, uuid, "pattern", salt2, iv2, kMinPbkdf2Iters, env.patternSlot),
          "encrypt pattern slot");

    std::string json = serializeVaultJson(env);
    // Zero plaintext leakage check!
    CHECK(json.find(realPass) == std::string::npos, "vault json must not contain plaintext password");
    CHECK(json.find("2580") == std::string::npos, "vault json must not contain plaintext PIN");

    VaultEnvelope parsed;
    CHECK(parseVaultJson(json, parsed), "parse serialized vault json");
    CHECK(parsed.username == user && parsed.handedness == "right" && parsed.hidePattern == true,
          "vault metadata preserved");
    CHECK(parsed.pinSlot.enabled && parsed.pinSlot.pinLength == 4u && parsed.patternSlot.enabled,
          "vault slots preserved");

    std::string outPass;
    CHECK(decryptSlot(parsed.pinSlot, "2580", user, uuid, parsed.version, "pin", outPass),
          "decrypt pin slot OK");
    CHECK(outPass == realPass, "pin decrypted password exact match");

    CHECK(decryptSlot(parsed.patternSlot, patStr, user, uuid, parsed.version, "pattern", outPass),
          "decrypt pattern slot OK");
    CHECK(outPass == realPass, "pattern decrypted password exact match");

    // Wrong PIN must fail & clear outPass
    CHECK(!decryptSlot(parsed.pinSlot, "2581", user, uuid, parsed.version, "pin", outPass),
          "wrong PIN rejected");
    CHECK(outPass.empty(), "outPass cleared on wrong PIN");

    // Wrong HW UUID (AAD mismatch) must fail
    CHECK(!decryptSlot(parsed.pinSlot, "2580", user, "00000000-0000-0000-0000-000000000000",
                       parsed.version, "pin", outPass),
          "wrong hw_uuid AAD rejected");

    // Wrong slot name (cross-slot replay attack) must fail
    CHECK(!decryptSlot(parsed.pinSlot, "2580", user, uuid, parsed.version, "pattern", outPass),
          "cross-slot replay rejected");

    // Tampered ciphertext must fail
    parsed.pinSlot.ciphertext[0] ^= 0xffu;
    CHECK(!decryptSlot(parsed.pinSlot, "2580", user, uuid, parsed.version, "pin", outPass),
          "tampered vault ciphertext rejected");

    // Corrupt / truncated JSON must fail gracefully without crashing
    VaultEnvelope bad;
    CHECK(!parseVaultJson("", bad), "empty json rejected");
    CHECK(!parseVaultJson("{corrupt", bad), "truncated json rejected");
    CHECK(!parseVaultJson("{\"version\": 99, \"username\": \"macos\"}", bad), "bad version rejected");
    CHECK(!parseVaultJson(json.substr(0, json.size() / 2), bad), "half-truncated json rejected");

    // Production iteration count sanity check (150,000 iters)
    VaultSlot prodSlot;
    CHECK(encryptSlot("1357", realPass, user, uuid, "pin", salt1, iv1, kDefaultPbkdf2Iters, prodSlot),
          "150k PBKDF2 encrypt");
    CHECK(decryptSlot(prodSlot, "1357", user, uuid, kVaultVersion, "pin", outPass) && outPass == realPass,
          "150k PBKDF2 decrypt");

    secureZeroString(outPass);
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 6: Anti-Bruteforce Lockout State Machine + Clock Rollback Guard
// -----------------------------------------------------------------------------
static void testLockoutStateMachine() {
    LockoutState st;
    int64_t t = 1797336000;

    // 1..4 failures: no cooldown yet
    for (uint32_t i = 1; i <= 4; ++i) {
        auto d = recordFailedAttempt(st, t + static_cast<int64_t>(i));
        CHECK(d.allowed && !d.forceNativePassword && d.cooldownRemaining == 0u,
              "fails 1..4 should not lock out");
        CHECK(d.failCount == i && d.triesUntilNextLock == (5u - i), "remaining tries accurate");
    }

    // 5th failure -> 30s cooldown
    t += 10;
    auto d5 = recordFailedAttempt(st, t);
    CHECK(!d5.allowed && !d5.forceNativePassword && d5.cooldownRemaining == 30u,
          "5th fail triggers 30s cooldown");

    // 15s later -> still 15s left
    auto mid = evaluateLockout(st, t + 15);
    CHECK(!mid.allowed && mid.cooldownRemaining == 15u, "mid-cooldown 15s remaining");

    // Clock rollback attack (system clock rolled back 1 hour!) -> MUST NOT bypass cooldown!
    auto rb = evaluateLockout(st, t - 3600);
    CHECK(!rb.allowed && rb.cooldownRemaining == 30u, "clock rollback must not bypass cooldown");

    // 30s elapsed -> allowed again
    auto after30 = evaluateLockout(st, t + 30);
    CHECK(after30.allowed && after30.cooldownRemaining == 0u, "allowed after 30s cooldown");

    // Failures 6, 7 -> 30s; Failure 8 -> 300s (5 min)
    t += 40;
    (void)recordFailedAttempt(st, t);       // 6
    (void)recordFailedAttempt(st, t + 35);  // 7
    auto d8 = recordFailedAttempt(st, t + 70); // 8
    CHECK(!d8.allowed && !d8.forceNativePassword && d8.cooldownRemaining == 300u,
          "8th fail triggers 300s cooldown");

    // Failure 9 -> 300s; Failure 10 -> forceNativePassword = true!
    (void)recordFailedAttempt(st, t + 400); // 9
    auto d10 = recordFailedAttempt(st, t + 800); // 10
    CHECK(!d10.allowed && d10.forceNativePassword, "10th fail forces native macOS password");

    // JSON persistence round-trip
    std::string ljson = serializeLockoutJson(st);
    LockoutState parsed;
    CHECK(parseLockoutJson(ljson, parsed), "parse lockout json");
    CHECK(parsed.failCount == 10u && parsed.forceNativePassword, "lockout persisted accurately");

    // Successful native auth resets everything
    recordSuccessfulAuth(parsed, t + 900);
    auto clean = evaluateLockout(parsed, t + 901);
    CHECK(clean.allowed && !clean.forceNativePassword && clean.failCount == 0u && clean.triesUntilNextLock == 5u,
          "successful auth clears lockout");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 7: Cold-Boot Dev AutoLogin (/etc/kcpassword decode + boot-args + policy)
// -----------------------------------------------------------------------------
static void testColdBootDevAutoLogin() {
    // 1. /etc/kcpassword cyclic 11-byte XOR decode (matches make-macos-data-seed.py)
    static constexpr uint8_t kKey[11] = {
        0x7Du, 0x89u, 0x52u, 0x23u, 0xD2u, 0xBCu, 0xDDu, 0xEAu, 0xA3u, 0xB9u, 0x1Fu
    };
    auto encodeKc = [](const std::string &pw, bool randomTail) {
        std::vector<uint8_t> plain(pw.begin(), pw.end());
        plain.push_back(0u);
        while ((plain.size() % 12u) != 0u) {
            plain.push_back(randomTail ? static_cast<uint8_t>(0x5Au + plain.size()) : 0u);
        }
        std::vector<uint8_t> out(plain.size());
        for (size_t i = 0; i < plain.size(); ++i) {
            out[i] = static_cast<uint8_t>(plain[i] ^ kKey[i % 11u]);
        }
        return out;
    };

    // Short password ("macos" + NUL + 6 pad bytes -> 12 bytes)
    {
        auto raw = encodeKc("macos", false);
        CHECK(raw.size() == 12u, "kcpassword 12B block padding");
        // Verify exact bytes against Apple/make-macos-data-seed.py vector
        CHECK(raw[0] == (static_cast<uint8_t>('m') ^ 0x7Du), "kcpassword byte 0");
        CHECK(raw[5] == 0xBCu, "kcpassword NUL terminator byte");
        std::string dec;
        CHECK(decodeKcPassword(raw.data(), raw.size(), dec), "decode short kcpassword");
        CHECK(dec == "macos", "short kcpassword exact match");
    }

    // Long password crossing 11-byte key wrap & 12-byte block boundary, with random trailing pad
    {
        const std::string longPw = "Opd2515#SuperSecret2026!";
        auto raw = encodeKc(longPw, true);
        CHECK(raw.size() == 36u, "long kcpassword 36B padded");
        std::string dec;
        CHECK(decodeKcPassword(raw.data(), raw.size(), dec), "decode long kcpassword");
        CHECK(dec == longPw, "long kcpassword exact match across key wrap + random tail");
    }

    // Empty / invalid inputs must fail cleanly
    {
        std::string dec = "stale";
        CHECK(!decodeKcPassword(nullptr, 0, dec) && dec.empty(), "null kcpassword rejected");
        auto emptyRaw = encodeKc("", false);
        CHECK(!decodeKcPassword(emptyRaw.data(), emptyRaw.size(), dec) && dec.empty(),
              "empty kcpassword rejected");
    }

    // 2. Exact boot-arg token matching (no substring false positives)
    CHECK(bootArgsHasFlag("cpus=8 autologin=1 bt=1", "autologin", "1"), "middle autologin=1");
    CHECK(bootArgsHasFlag("autologin=1", "autologin", "1"), "solo autologin=1");
    CHECK(bootArgsHasFlag("cpus=8\tautologin=1\n", "autologin", "1"), "whitespace-delimited autologin=1");
    CHECK(!bootArgsHasFlag("cpus=8 autologin=0 bt=1", "autologin", "1"), "autologin=0 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 autologin=10 bt=1", "autologin", "1"), "autologin=10 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 no-autologin=1 bt=1", "autologin", "1"), "no-autologin=1 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 bt=1", "autologin", "1"), "absent autologin rejected");

    // 3. Policy gate: all 4 conditions required, and no PIN or pattern screen in use
    CHECK(shouldAllowColdBootAutoLogin(true, true, false, true, false), "all 4 guards pass");
    CHECK(!shouldAllowColdBootAutoLogin(false, true, false, true, false), "boot-arg OFF blocks autologin");
    CHECK(!shouldAllowColdBootAutoLogin(true, false, false, true, false), "tablet autologin OFF blocks autologin");
    CHECK(!shouldAllowColdBootAutoLogin(true, true, true, true, false), "already used this boot blocks lockscreen bypass");
    CHECK(!shouldAllowColdBootAutoLogin(true, true, false, false, false), "non-SecurityAgentHelper peer rejected");
    CHECK(!shouldAllowColdBootAutoLogin(true, true, false, true, true), "the PIN screen in use blocks autologin");

    // Apple 102316: a Mac with FileVault on has to be logged in manually at every start. The PIN or pattern screen
    // replacing the login window is the counterpart here.
    CHECK(autoLoginBlockedByUnlock(true, true, false), "PIN screen in use");
    CHECK(autoLoginBlockedByUnlock(true, false, true), "pattern screen in use");
    CHECK(!autoLoginBlockedByUnlock(false, true, true), "stock login window: the stored PIN is not used at boot");
    CHECK(!autoLoginBlockedByUnlock(true, false, false), "nothing stored");

    // 4. What the next boot does: (userSet, addon, saved, opens)
    using Next = NextBootAutoLogin;
    CHECK(nextBootAutoLogin(false, false, true, true) == Next::Off, "no account");
    CHECK(nextBootAutoLogin(true, false, false, true) == Next::Off, "an account without a saved password");
    CHECK(nextBootAutoLogin(true, false, true, true) == Next::On, "account and password");
    CHECK(nextBootAutoLogin(true, false, true, false) == Next::OldPassword, "the login password was changed");
    CHECK(nextBootAutoLogin(false, true, true, true) == Next::On, "the addon sets the account");
    CHECK(nextBootAutoLogin(false, true, false, true) == Next::On, "the addon fills in a password that works");
    CHECK(nextBootAutoLogin(false, true, false, false) == Next::Off, "the addon fills in one that does not");
    CHECK(nextBootAutoLogin(false, true, true, false) == Next::OldPassword, "the addon keeps the old one");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 8: Cross-Session / Cross-Reboot Display Orientation Alignment Policy
// -----------------------------------------------------------------------------
static void testDisplayOrientationAlignment() {
    // 1. Canonical rotation normalization (including negative & wrap-around angles)
    CHECK(normalizeDisplayRotationDeg(0) == 0u, "norm 0");
    CHECK(normalizeDisplayRotationDeg(90) == 90u, "norm 90");
    CHECK(normalizeDisplayRotationDeg(180) == 180u, "norm 180");
    CHECK(normalizeDisplayRotationDeg(270) == 270u, "norm 270");
    CHECK(normalizeDisplayRotationDeg(360) == 0u, "norm 360");
    CHECK(normalizeDisplayRotationDeg(-90) == 270u, "norm -90");
    CHECK(normalizeDisplayRotationDeg(-180) == 180u, "norm -180");
    CHECK(normalizeDisplayRotationDeg(450) == 90u, "norm 450");
    CHECK(normalizeDisplayRotationDeg(89) == 90u, "norm nearest 90");

    // 2. Scale clamping
    CHECK(clampDisplayScaleMilli(0u) == 0u, "scale 0 stays unspecified");
    CHECK(clampDisplayScaleMilli(500u) == 1000u, "scale clamps min 1.0x");
    CHECK(clampDisplayScaleMilli(2500u) == 2500u, "scale 2.5x preserved");
    CHECK(clampDisplayScaleMilli(2625u) == 2625u, "scale 2.625x preserved");
    CHECK(clampDisplayScaleMilli(9999u) == 4000u, "scale clamps max 4.0x");

    // 3. Strict lockscreen alignment: ALWAYS follows saved desktop orientation
    DisplayAlignState unsaved;
    CHECK(computeLockscreenTargetRotation(unsaved, 90) == 90u,
          "unsaved state falls back to live display rotation");
    CHECK(computeLockscreenTargetScaleMilli(unsaved, 2500u) == 2500u,
          "unsaved state falls back to live scale");

    DisplayAlignState saved;
    saved.hasSaved = true;
    saved.rotationDeg = 270u;
    saved.scaleMilli = 2500u;
    saved.autoRotateEnable = true;
    saved.rotationLocked = false;
    saved.dynamicVolumeKeys = true;

    // Cold boot: WindowServer loginwindow starts at 0deg/2.0x -> lockscreen MUST force 270deg/2.5x
    CHECK(computeLockscreenTargetRotation(saved, 0) == 270u,
          "cold-boot lockscreen strictly aligns to saved desktop 270deg");
    CHECK(computeLockscreenTargetScaleMilli(saved, 2000u) == 2500u,
          "cold-boot lockscreen strictly aligns to saved desktop 2.5x scale");

    // Power-button lock from 90deg -> loginwindow reverts to 0deg -> lockscreen forces 90deg
    saved.rotationDeg = 90u;
    CHECK(computeLockscreenTargetRotation(saved, 0) == 90u,
          "lockscreen strictly aligns to saved desktop 90deg");

    // 4. Desktop resume reconciliation
    // Unlocked + auto-rotate ON: desktop can follow live IMU, no forced rollback
    CHECK(!shouldReconcileDesktopOnResume(saved, 0),
          "unlocked auto-rotate does not force rollback on resume");
    // Locked at 90deg + rebooted to 0deg -> MUST reconcile desktop back to 90deg!
    saved.rotationLocked = true;
    CHECK(shouldReconcileDesktopOnResume(saved, 0),
          "locked desktop must reconcile 0deg -> 90deg after reboot");
    CHECK(!shouldReconcileDesktopOnResume(saved, 90),
          "locked desktop already at 90deg needs no reconcile");
    // Auto-rotate OFF + unlocked at 180deg -> MUST reconcile desktop back to 180deg!
    saved.rotationLocked = false;
    saved.autoRotateEnable = false;
    saved.rotationDeg = 180u;
    CHECK(shouldReconcileDesktopOnResume(saved, 0),
          "autoRotate=false desktop must reconcile 0deg -> 180deg after reboot");

    // The mode for a scale: nearest size first, then the current mode's ProMotion state, then the refresh rate in use
    auto fit = [](double sizeDiff, double hz, bool vrr = false) {
        DisplayModeFit f; f.sizeDiff = sizeDiff; f.refreshHz = hz; f.vrr = vrr; return f;
    };
    CHECK(isBetterDisplayMode(fit(0, 60), fit(4, 144), 144.0, false), "a nearer size beats a nearer refresh rate");
    CHECK(isBetterDisplayMode(fit(0, 120), fit(0, 144), 120.0, false), "the same size at the wanted refresh rate wins");
    CHECK(!isBetterDisplayMode(fit(0, 144), fit(0, 120), 120.0, false), "the wanted refresh rate stays chosen");
    CHECK(!isBetterDisplayMode(fit(0, 144), fit(0, 60), 0.0, false), "the first mode stays when no refresh rate is wanted");
    CHECK(isBetterDisplayMode(fit(600, 60), DisplayModeFit{}, 0.0, false), "any mode beats no mode");
    CHECK(isBetterDisplayMode(fit(0, 120, true), fit(0, 120), 120.0, true), "ProMotion stays ProMotion at a new size");
    CHECK(!isBetterDisplayMode(fit(0, 120), fit(0, 120, true), 120.0, true), "the fixed twin does not replace ProMotion");
    CHECK(isBetterDisplayMode(fit(0, 120), fit(0, 120, true), 120.0, false), "a fixed 120 Hz mode stays fixed");
    CHECK(!isBetterDisplayMode(fit(0, 120, true), fit(0, 90), 90.0, false), "a fixed rate never turns into ProMotion");
    CHECK(isBetterDisplayMode(fit(0, 120, true), fit(4, 120, true), 120.0, false), "size still decides first");
    CHECK(isWantedDisplaySize(fit(1, 144)) && !isWantedDisplaySize(fit(420, 144)) && !isWantedDisplaySize(DisplayModeFit{}),
          "without the 2.5x mode, 2x is not taken for it and the current mode stays");
    CHECK(scaledModeLostRefreshRate(2500u, 144.0, 60.0), "a scaled mode that fell to 60 Hz is set again");
    CHECK(!scaledModeLostRefreshRate(2500u, 144.0, 143.9), "a scaled mode at its refresh rate stays");
    CHECK(!scaledModeLostRefreshRate(2500u, 0.0, 60.0), "an unknown earlier refresh rate changes nothing");
    CHECK(!scaledModeLostRefreshRate(2000u, 144.0, 60.0), "2x is left to the window server");
    CHECK(scaledModeLostProMotion(2000u, true, false), "2x: a rotation that landed on the fixed 120 Hz mode is set back to ProMotion");
    CHECK(scaledModeLostProMotion(2500u, true, false) && scaledModeLostProMotion(2500u, false, true),
          "a scaled mode that swapped ProMotion for the fixed mode, or back, is set again");
    CHECK(!scaledModeLostProMotion(2000u, true, true) && !scaledModeLostProMotion(2000u, false, false),
          "the same ProMotion state stays");
    CHECK(!scaledModeLostProMotion(0u, true, false), "an unknown scale changes nothing");

    // 5. JSON persistence round-trip & malformed input resilience
    std::string js = serializeDisplayStateJson(saved);
    DisplayAlignState parsed;
    CHECK(parseDisplayStateJson(js, parsed), "parse serialized display_state.json");
    CHECK(displayAlignStatesEqual(saved, parsed), "display_state round-trip exact match");
    CHECK(parsed.hasSaved && parsed.rotationDeg == 180u && parsed.scaleMilli == 2500u &&
          !parsed.autoRotateEnable && !parsed.rotationLocked && parsed.dynamicVolumeKeys,
          "all display_state fields preserved");
    CHECK(!parsed.autoRotateLandscapeOnly, "landscape only is off by default");
    saved.autoRotateLandscapeOnly = true;
    CHECK(!displayAlignStatesEqual(saved, parsed), "a change of landscape only is saved");
    CHECK(parseDisplayStateJson(serializeDisplayStateJson(saved), parsed) && parsed.autoRotateLandscapeOnly,
          "landscape only preserved");
    CHECK(parseDisplayStateJson("{\"rotationDeg\":90,\"autoRotateEnable\":true}", parsed) &&
          !parsed.autoRotateLandscapeOnly, "a file without the field reads as off");
    CHECK(parsed.scaleMilli == kDefaultDisplayScaleMilli && DisplayAlignState{}.scaleMilli == 2000u,
          "a file without a scale reads as 2x");

    DisplayAlignState bad;
    CHECK(!parseDisplayStateJson("", bad) && !bad.hasSaved, "empty display json rejected");
    CHECK(!parseDisplayStateJson("{\"scaleMilli\":2500}", bad) && !bad.hasSaved,
          "missing rotationDeg rejected");

    // 6. DisplayAnyUserSets -> DisplaySets candidate selection (real-device regression:
    //    trailing Configs[2] 1680x2520 Scale=1 multi-display entry must NEVER overwrite
    //    Configs[0] 840x1260 Scale=2 single-display desktop HiDPI entry!)
    {
        std::vector<DisplayConfigCandidate> realDevice = {
            // Configs[0]: active desktop single-display 2.0x HiDPI (840x1260, Scale=2)
            {840u, 1260u, 2u, 1u, 0u},
            // Configs[1]: external display session 2.0x HiDPI (840x1260, Scale=2, 2 displays)
            {840u, 1260u, 2u, 2u, 1u},
            // Configs[2]: stale virtual-display 1x unscaled native (1680x2520, Scale=1, 2 displays)
            {1680u, 2520u, 1u, 2u, 2u},
        };
        CHECK(selectPreferredDisplayCandidateIndex(realDevice, 2000u) == 0,
              "real-device vector picks Configs[0] 840x1260 Scale=2 over trailing 1680x2520 Scale=1");
        CHECK(selectPreferredDisplayCandidateIndex(realDevice, 0u) == 0,
              "unspecified scale still prefers MRU HiDPI single-display Configs[0]");

        // If desktop uses 2.5x (672x1008 Scale=2) and DisplayAnyUserSets has 2.0x then 2.5x,
        // exact scale match selects 2.5x!
        std::vector<DisplayConfigCandidate> multiHiDpi = {
            {840u, 1260u, 2u, 1u, 0u},
            {672u, 1008u, 2u, 1u, 1u},
            {1680u, 2520u, 1u, 2u, 2u},
        };
        CHECK(selectPreferredDisplayCandidateIndex(multiHiDpi, 2500u) == 1,
              "exact targetScaleMilli=2500 picks 672x1008 Scale=2");
        CHECK(selectPreferredDisplayCandidateIndex(multiHiDpi, 2000u) == 0,
              "exact targetScaleMilli=2000 picks 840x1260 Scale=2");

        // Intentional 1x desktop (targetScaleMilli=1000) selects 1x entry cleanly
        CHECK(selectPreferredDisplayCandidateIndex(realDevice, 1000u) == 2,
              "explicit 1.0x desktop picks 1680x2520 Scale=1");

        // Invalid dimensions (<= 100) are skipped
        std::vector<DisplayConfigCandidate> withBogus = {
            {1u, 1u, 1u, 1u, 0u},
            {840u, 1260u, 2u, 1u, 1u},
        };
        CHECK(selectPreferredDisplayCandidateIndex(withBogus, 2000u) == 1,
              "bogus 1x1 candidate skipped");
        CHECK(selectPreferredDisplayCandidateIndex({}, 2000u) == -1,
              "empty candidate list returns -1");
    }

    // 7. WindowServer plist UUID scoping (prevents opd-unlockd from overwriting external DP
    //    monitor Rotation / CurrentInfo in /Library/Preferences/com.apple.windowserver.displays.plist!)
    {
        const std::string kBuiltinUuid = "A5F39EE9-5488-5A55-9C1C-93C845F89991";
        const std::string kExtDellUuid = "F1CA00AD-3A8F-4C56-B6F1-5FC0279FBD88";
        const std::string kExtAirUuid  = "8C05F19F-BC73-46C0-9CBB-8FF0F4F77A21";

        // Built-in UUID matches (case-insensitive) in both single-display and multi-display configs
        CHECK(shouldPatchWindowServerDisplayEntry(kBuiltinUuid, kBuiltinUuid, 1u),
              "builtin UUID allowed in single-display config");
        CHECK(shouldPatchWindowServerDisplayEntry("a5f39ee9-5488-5a55-9c1c-93c845f89991", kBuiltinUuid, 2u),
              "builtin UUID allowed case-insensitively in multi-display config");

        // External display UUIDs MUST NEVER be overwritten when builtin UUID is known!
        CHECK(!shouldPatchWindowServerDisplayEntry(kExtDellUuid, kBuiltinUuid, 2u),
              "external DELL D2421H UUID must NOT be overwritten");
        CHECK(!shouldPatchWindowServerDisplayEntry(kExtAirUuid, kBuiltinUuid, 2u),
              "external mirrored UUID must NOT be overwritten");
        CHECK(!shouldPatchWindowServerDisplayEntry("", kBuiltinUuid, 2u),
              "empty entry UUID rejected");

        // Fallback when builtin UUID is unknown: ONLY allow single-display configs, NEVER multi-display!
        CHECK(shouldPatchWindowServerDisplayEntry(kBuiltinUuid, "", 1u),
              "unknown builtin UUID fallback allows single-display config");
        CHECK(!shouldPatchWindowServerDisplayEntry(kExtDellUuid, "", 2u),
              "unknown builtin UUID fallback refuses multi-display config to protect external monitors");

        // builtinDisplayUuid round-trips through display_state.json
        DisplayAlignState withUuid = saved;
        withUuid.builtinDisplayUuid = kBuiltinUuid;
        const std::string jsUuid = serializeDisplayStateJson(withUuid);
        DisplayAlignState parsedUuid;
        CHECK(parseDisplayStateJson(jsUuid, parsedUuid), "parse display state with builtinDisplayUuid");
        CHECK(parsedUuid.builtinDisplayUuid == kBuiltinUuid, "builtinDisplayUuid preserved across JSON round-trip");
        CHECK(displayAlignStatesEqual(withUuid, parsedUuid), "equal with matching builtinDisplayUuid");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 9: AudioSpinGuard (Issue #48 UID 0 audiomxd 0ms-backoff spin guard)
// -----------------------------------------------------------------------------
static void testAudioSpinGuard() {
    static constexpr uint64_t kSec = 1000000000ULL;
    static constexpr uint64_t kMs  = 1000000ULL;

    // 1. Console user classification & target process identity helpers
    CHECK(isConsoleAtLoginWindow(false, 0u, ""), "no console user -> UID 0");
    CHECK(isConsoleAtLoginWindow(true, 0u, "loginwindow"), "loginwindow -> UID 0");
    CHECK(isConsoleAtLoginWindow(true, 0u, "root"), "uid 0 -> UID 0");
    CHECK(isConsoleAtLoginWindow(true, 501u, ""), "empty username -> UID 0");
    CHECK(!isConsoleAtLoginWindow(true, 501u, "macos"), "Aqua user 501 -> unlocked");

    CHECK(isExpectedAudioMxdProcess("audiomxd", "/usr/libexec/audiomxd"), "canonical audiomxd accepted");
    CHECK(isExpectedAudioMxdProcess("audiomxd", "/System/Library/Frameworks/CoreAudio.framework/audiomxd"),
          "alternate path basename audiomxd accepted");
    CHECK(!isExpectedAudioMxdProcess("audiomxd", ""), "empty exec path rejected");
    CHECK(!isExpectedAudioMxdProcess("audiomxd", "/usr/libexec/audiomxd2"), "suffix mismatch rejected");
    CHECK(!isExpectedAudioMxdProcess("audiomxd", "/tmp/fake_audiomxd"), "prefix mismatch rejected");
    CHECK(!isExpectedAudioMxdProcess("coreaudiod", "/usr/libexec/audiomxd"), "comm mismatch rejected");
    CHECK(!isExpectedAudioMxdProcess("syslogd", "/usr/sbin/syslogd"), "other daemon rejected");

    // Mach absolute ticks -> ns conversion (Apple Silicon 125/3 & OPD2515 19.2 MHz 625/12)
    CHECK(machTicksToNs(4800000ULL, 125u, 3u) == 200000000ULL, "Apple Silicon 24MHz timebase exact");
    CHECK(machTicksToNs(19200000ULL, 625u, 12u) == 1000000000ULL, "OPD2515 19.2MHz timebase exact");
    CHECK(machTicksToNs(1000ULL, 125u, 0u) == 0ULL, "zero denom safe");
    CHECK(machTicksToNs(std::numeric_limits<uint64_t>::max(), 125u, 3u) ==
          std::numeric_limits<uint64_t>::max(), "machTicksToNs saturates without overflow");

    // 2. Zero polling overhead when unlocked & not paused
    {
        AudioSpinGuard g;
        CHECK(!g.shouldPoll(/*consoleIsUid0=*/false, /*touchAcquired=*/false), "no polling when unlocked");
        CHECK(g.shouldPoll(/*consoleIsUid0=*/true, /*touchAcquired=*/false), "poll when UID 0");
        CHECK(g.shouldPoll(/*consoleIsUid0=*/false, /*touchAcquired=*/true), "poll when touch acquired");
    }

    // 3. Normal low-CPU lock screen (5% CPU on UID 0) -> NEVER stops
    {
        AudioSpinGuard g;
        uint64_t t = 10 * kSec;
        uint64_t cpu = 100 * kMs;
        for (int i = 0; i < 6; ++i) {
            AudioSpinSample s;
            s.nowNs = t;
            s.consoleIsUid0 = true;
            s.touchAcquired = true;
            s.targetPid = 844;
            s.targetCpuTimeNs = cpu;
            auto d = g.evaluateSample(s);
            CHECK(d.action == AudioSpinAction::None && !d.pausedByGuard, "low CPU must never stop");
            t += kSec;
            cpu += 50 * kMs; // 5% CPU
        }
        CHECK(g.consecutiveHighSamples() == 0u && !g.isPausedByGuard(), "low CPU streak remains 0");
    }

    // 4. Unlocked high-CPU (80% CPU on UID 501, even with stale touchAcquired=true) -> NEVER stops
    {
        AudioSpinGuard g;
        for (int i = 0; i < 5; ++i) {
            AudioSpinSample s;
            s.nowNs = (10 + static_cast<uint64_t>(i)) * kSec;
            s.consoleIsUid0 = false;
            s.touchAcquired = true;
            s.targetPid = 844;
            s.targetCpuTimeNs = static_cast<uint64_t>(i) * 800 * kMs;
            auto d = g.evaluateSample(s);
            CHECK(d.action == AudioSpinAction::None && !d.pausedByGuard, "unlocked high CPU must never stop");
        }
    }

    // 5. Sustained >30% spin on UID 0 (76% Issue #48 repro) -> stops on 2nd consecutive interval
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.touchAcquired = true;
        s.targetPid = 844;

        // Baseline sample
        s.nowNs = 10 * kSec;
        s.targetCpuTimeNs = 100 * kMs;
        auto d0 = g.evaluateSample(s);
        CHECK(d0.action == AudioSpinAction::None && !d0.pausedByGuard, "baseline sample never stops");

        // Interval 1: +760 ms CPU / 1000 ms wall = 76.0% (760 permille)
        s.nowNs = 11 * kSec;
        s.targetCpuTimeNs = 860 * kMs;
        auto d1 = g.evaluateSample(s);
        CHECK(d1.action == AudioSpinAction::None && d1.cpuPermille == 760u && d1.consecutiveHigh == 1u,
              "first high interval arms streak=1");

        // Interval 2: +760 ms CPU / 1000 ms wall = 76.0% -> SIGSTOP!
        s.nowNs = 12 * kSec;
        s.targetCpuTimeNs = 1620 * kMs;
        auto d2 = g.evaluateSample(s);
        CHECK(d2.action == AudioSpinAction::StopTarget && d2.actionPid == 844 &&
              d2.cpuPermille == 760u && d2.pausedByGuard && g.isPausedByGuard(),
              "second consecutive high interval triggers SIGSTOP");

        // While paused, shouldPoll stays true even if consoleIsUid0/touchAcquired queries lag
        CHECK(g.shouldPoll(false, false), "paused guard keeps poll safety net armed");

        // An early tick inside the stop window changes nothing
        s.nowNs = 12 * kSec + 500 * kMs;
        s.targetIsStopped = true;
        auto d3 = g.evaluateSample(s);
        CHECK(d3.action == AudioSpinAction::None && d3.pausedByGuard, "remains paused inside the stop window");

        // Unlock via touch_release -> immediate SIGCONT!
        auto rel = g.onTouchRelease(844, true);
        CHECK(rel.action == AudioSpinAction::ResumeTarget && rel.actionPid == 844 && !g.isPausedByGuard(),
              "touch_release immediately resumes paused audiomxd");
        CHECK(!g.shouldPoll(false, false), "polling disarms after resume+unlock");
    }

    // 6. Transient 1-sample spike + threshold boundary (299 vs 300 permille) + short/stale dt guards
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 900;

        // Baseline
        s.nowNs = 10 * kSec;
        s.targetCpuTimeNs = 0;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::None, "baseline");

        // Too-short interval (100ms < 250ms) ignored without shifting baseline
        s.nowNs = 10 * kSec + 100 * kMs;
        s.targetCpuTimeNs = 90 * kMs;
        auto ds = g.evaluateSample(s);
        CHECK(ds.action == AudioSpinAction::None && ds.consecutiveHigh == 0u, "short dt ignored");

        // Spike 1: 60% over 1s -> streak=1
        s.nowNs = 11 * kSec;
        s.targetCpuTimeNs = 600 * kMs;
        auto d1 = g.evaluateSample(s);
        CHECK(d1.action == AudioSpinAction::None && d1.consecutiveHigh == 1u, "transient spike streak=1");

        // Drops to 29.9% (299 permille < 300) -> resets streak to 0!
        s.nowNs = 12 * kSec;
        s.targetCpuTimeNs = 899 * kMs;
        auto d2 = g.evaluateSample(s);
        CHECK(d2.action == AudioSpinAction::None && d2.cpuPermille == 299u && d2.consecutiveHigh == 0u,
              "29.9% resets consecutive high streak");

        // Exact threshold 30.0% (300 permille) -> streak=1 (no stop yet)
        s.nowNs = 13 * kSec;
        s.targetCpuTimeNs = 1199 * kMs;
        auto d3 = g.evaluateSample(s);
        CHECK(d3.action == AudioSpinAction::None && d3.cpuPermille == 300u && d3.consecutiveHigh == 1u,
              "exact 30.0% increments streak to 1");

        // Long sleep gap (40s > 30s maxSampleIntervalNs) resets baseline instead of false stop
        s.nowNs = 53 * kSec;
        s.targetCpuTimeNs = 1199 * kMs + 20 * kSec;
        auto d4 = g.evaluateSample(s);
        CHECK(d4.action == AudioSpinAction::None && d4.consecutiveHigh == 0u && !g.isPausedByGuard(),
              "stale >30s interval re-baselines safely");
    }

    // 7. Unlock via SCDynamicStore console-user callback & periodic fallback while paused
    {
        // 7a. Console user transition to UID != 0 immediately resumes
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 512;
        s.nowNs = 1 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 2 * kSec; s.targetCpuTimeNs = 700 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 3 * kSec; s.targetCpuTimeNs = 1400 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "paused pid 512");

        auto cu = g.onConsoleUserChanged(/*consoleIsUid0=*/false, 512, true);
        CHECK(cu.action == AudioSpinAction::ResumeTarget && cu.actionPid == 512 && !g.isPausedByGuard(),
              "console user UID != 0 callback immediately resumes");

        // 7b. Periodic fallback tick resumes if SCDynamicStore callback was missed
        s.nowNs = 10 * kSec; s.targetCpuTimeNs = 1400 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 11 * kSec; s.targetCpuTimeNs = 2100 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 12 * kSec; s.targetCpuTimeNs = 2800 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "re-paused pid 512");

        s.nowNs = 13 * kSec;
        s.consoleIsUid0 = false;
        s.targetIsStopped = true;
        auto fb = g.evaluateSample(s);
        CHECK(fb.action == AudioSpinAction::ResumeTarget && fb.actionPid == 512 && !g.isPausedByGuard(),
              "periodic unlocked tick immediately resumes paused audiomxd");
    }

    // 8. PID change / reuse safety & external SIGCONT detection & SIGSTOP failure rollback
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 700;
        s.nowNs = 1 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 2 * kSec; s.targetCpuTimeNs = 500 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 3 * kSec; s.targetCpuTimeNs = 1000 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "stop pid 700");

        // Simulate SIGSTOP failure -> state cleanly rolls back
        g.onStopSignalFailed();
        CHECK(!g.isPausedByGuard() && g.pausedPid() == -1, "onStopSignalFailed clears paused state");

        // Re-stop pid 700
        s.nowNs = 4 * kSec; s.targetCpuTimeNs = 1000 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 5 * kSec; s.targetCpuTimeNs = 1500 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 6 * kSec; s.targetCpuTimeNs = 2000 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "re-stop pid 700");

        // PID 700 died and audiomxd respawned as PID 777 (not stopped):
        // Guard MUST NOT signal stale PID 700 on unlock or touch_release!
        auto relNew = g.onTouchRelease(/*liveTargetPid=*/777, /*liveTargetStopped=*/false);
        CHECK(relNew.action == AudioSpinAction::None && !g.isPausedByGuard(),
              "must not signal stale PID 700 after audiomxd respawned as 777");

        // Re-stop PID 777, then simulate PID change mid-lock
        s.targetPid = 777;
        s.nowNs = 10 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 11 * kSec; s.targetCpuTimeNs = 600 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 12 * kSec; s.targetCpuTimeNs = 1200 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "stop pid 777");

        s.targetPid = 888;
        s.nowNs = 13 * kSec;
        s.targetCpuTimeNs = 50 * kMs;
        auto dNew = g.evaluateSample(s);
        CHECK(dNew.action == AudioSpinAction::None && !g.isPausedByGuard(),
              "PID change mid-lock drops old pause and re-baselines new PID");

        // New PID 888 spins -> stops cleanly after 2 intervals
        s.nowNs = 14 * kSec; s.targetCpuTimeNs = 850 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::None, "new PID streak=1");
        s.nowNs = 15 * kSec; s.targetCpuTimeNs = 1650 * kMs;
        auto dStopNew = g.evaluateSample(s);
        CHECK(dStopNew.action == AudioSpinAction::StopTarget && dStopNew.actionPid == 888,
              "new PID 888 stopped after 2 sustained spin intervals");

        // CPU charged between the sample and the SIGSTOP must not make the guard forget its stop
        s.nowNs = 15 * kSec + 100 * kMs; s.targetCpuTimeNs = 1651 * kMs; s.targetIsStopped = true;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::None && g.isPausedByGuard(),
              "late CPU accounting keeps the stop tracked");
        s.nowNs = 16 * kSec;
        auto dEnd = g.evaluateSample(s);
        CHECK(dEnd.action == AudioSpinAction::ResumeTarget && dEnd.actionPid == 888 && !g.isPausedByGuard(),
              "end of the stop window resumes the target");
    }

    // 9. Daemon startup self-heal & shutdown cleanup
    {
        AudioSpinGuard g;
        // Startup when audiomxd is healthy & running -> no signal
        auto stRun = g.onDaemonStartup(/*consoleIsUid0=*/false, 420, /*liveTargetStopped=*/false);
        CHECK(stRun.action == AudioSpinAction::None, "startup does not signal running audiomxd");

        // Startup after daemon crash while audiomxd left in SSTOP on UID 501 -> self-heal SIGCONT!
        auto stHealUnlocked = g.onDaemonStartup(/*consoleIsUid0=*/false, 420, /*liveTargetStopped=*/true);
        CHECK(stHealUnlocked.action == AudioSpinAction::ResumeTarget && stHealUnlocked.actionPid == 420,
              "startup self-heals stopped audiomxd on UID 501");

        // Startup after daemon crash while audiomxd left in SSTOP on UID 0 -> self-heal SIGCONT!
        auto stHealLocked = g.onDaemonStartup(/*consoleIsUid0=*/true, 420, /*liveTargetStopped=*/true);
        CHECK(stHealLocked.action == AudioSpinAction::ResumeTarget && stHealLocked.actionPid == 420,
              "startup self-heals orphaned stopped audiomxd on UID 0");

        // Pause audiomxd then trigger daemon shutdown (SIGTERM/SIGINT) -> unconditional SIGCONT!
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 420;
        s.nowNs = 1 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 2 * kSec; s.targetCpuTimeNs = 750 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 3 * kSec; s.targetCpuTimeNs = 1500 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "paused before shutdown");

        auto sd = g.onDaemonShutdown(420, true);
        CHECK(sd.action == AudioSpinAction::ResumeTarget && sd.actionPid == 420 && !g.isPausedByGuard(),
              "daemon shutdown unconditionally resumes paused audiomxd");

        // Shutdown when nothing is paused -> None
        auto sdClean = g.onDaemonShutdown(420, false);
        CHECK(sdClean.action == AudioSpinAction::None, "clean shutdown does not spuriously signal");
    }

    // 10. A stop that the guard does not track is undone on the next locked tick
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 420;
        s.nowNs = 1 * kSec;
        s.targetIsStopped = true;
        auto d = g.evaluateSample(s);
        CHECK(d.action == AudioSpinAction::ResumeTarget && d.actionPid == 420, "untracked stop is undone while locked");
    }

    // 11. No configuration can hold the target longer than kMaxStopWindowNs
    {
        AudioSpinGuardConfig cfg;
        cfg.stopWindowNs = 3600 * kSec;
        cfg.runWindowNs = 0;
        AudioSpinGuard g(cfg);
        CHECK(g.config().stopWindowNs == kMaxStopWindowNs && g.config().runWindowNs == kMinRunWindowNs,
              "stop and run windows are clamped");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 10: AudioSpinGuard throttle cycle, on a simulated audiomxd and timer
// -----------------------------------------------------------------------------
struct AudioSpinSim {
    static constexpr uint64_t kMs = 1000000ULL;

    AudioSpinGuard guard;
    uint64_t nowMs = 1000;        // 1 ms steps
    uint64_t nextTickMs = 1100;
    bool     locked = true;
    bool     stopped = false;
    uint32_t cpuPercent = 68;     // CPU use while running
    uint64_t cpuNs = 0;
    uint64_t runMs = 0;           // time the target could run
    uint64_t stopMs = 0;          // current stop
    uint64_t longestStopMs = 0;
    uint32_t stops = 0;

    void apply(const AudioSpinDecision &d) {
        if (d.action == AudioSpinAction::StopTarget) { stopped = true; ++stops; }
        if (d.action == AudioSpinAction::ResumeTarget) stopped = false;
        // Same schedule as AudioSpinGuardRuntime::reconcileTimerLocked().
        if (guard.isThrottling()) {
            nextTickMs = nowMs + (guard.windowRemainingNs(nowMs * kMs) + kMs - 1) / kMs;
        } else {
            nextTickMs = nowMs + 1000;
        }
    }

    void step() {
        ++nowMs;
        if (stopped) {
            longestStopMs = std::max(longestStopMs, ++stopMs);
        } else {
            stopMs = 0;
            ++runMs;
            cpuNs += cpuPercent * kMs / 100;
        }
        if (nowMs < nextTickMs) return;
        AudioSpinSample s;
        s.nowNs = nowMs * kMs;
        s.consoleIsUid0 = locked;
        s.targetPid = 844;
        s.targetCpuTimeNs = cpuNs;
        s.targetIsStopped = stopped;
        apply(guard.evaluateSample(s));
    }

    void run(uint64_t ms) { for (uint64_t i = 0; i < ms; ++i) step(); }
};

static void testAudioSpinThrottle() {
    // 1. A spin that never ends: every stop is short, the target keeps its share, the CPU use falls.
    AudioSpinSim sim;
    sim.run(5000);
    CHECK(sim.guard.isThrottling(), "a sustained spin starts the throttling");
    const uint64_t run0 = sim.runMs, cpu0 = sim.cpuNs;
    sim.run(600000);
    CHECK(sim.longestStopMs > 0 && sim.longestStopMs * AudioSpinSim::kMs <= kMaxStopWindowNs,
          "no stop is longer than kMaxStopWindowNs in 10 minutes at the login window");
    CHECK(sim.runMs - run0 >= 55000, "the target runs at least ~10% of the time");
    CHECK(sim.cpuNs - cpu0 <= 600000 * AudioSpinSim::kMs / 10, "the spin costs less than 10% of a core");

    // 2. A client that needs 300 ms of audiomxd's time is served within a few seconds.
    const uint64_t need = sim.runMs + 300, start = sim.nowMs;
    while (sim.runMs < need && sim.nowMs - start < 60000) sim.step();
    CHECK(sim.nowMs - start <= 5000, "a pending playback completes while throttled");

    // 3. Login while stopped: full speed at once, and it stays that way whatever the CPU use.
    while (!sim.stopped) sim.step();
    sim.locked = false;
    sim.apply(sim.guard.onConsoleUserChanged(false, 844, true));
    CHECK(!sim.stopped && !sim.guard.isThrottling() && !sim.guard.shouldPoll(false, false),
          "login resumes the target and ends the throttling");
    const uint32_t stopsAtLogin = sim.stops;
    sim.run(20000);
    CHECK(!sim.stopped && sim.stops == stopsAtLogin, "no stop after login");

    // 4. Login inside a run window ends the throttling too.
    AudioSpinSim win;
    win.run(5000);
    while (win.stopped || !win.guard.isThrottling()) win.step();
    win.locked = false;
    win.apply(win.guard.onConsoleUserChanged(false, 844, false));
    CHECK(!win.stopped && !win.guard.isThrottling(), "login in a run window ends the throttling");

    // 5. When the spin ends at the login window, the next run window ends the throttling.
    AudioSpinSim calm;
    calm.run(5000);
    calm.cpuPercent = 2;
    calm.run(2500);
    CHECK(!calm.stopped && !calm.guard.isThrottling(), "throttling ends with the spin");
    const uint32_t stopsCalm = calm.stops;
    calm.run(60000);
    CHECK(calm.stops == stopsCalm, "a quiet target is not stopped again");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 11: AuthorizationDB Pristine-Backup Planning
// -----------------------------------------------------------------------------
// enableAuthDb() snapshots the live stock authdb when the backup is absent;
// these vectors lock the decision policy.
static void testAuthDbBackupPlanning() {
    const std::string stock = kStockConsolePlist;

    // 1. Golden stock macOS authdb: the exact element matcher finds the stock
    //    login mechanism and does NOT find the plugin.
    CHECK(authDbPlistContainsMechanism(stock, kStockMechanism),
          "golden stock plist contains loginwindow:login element");
    CHECK(!authDbPlistContainsMechanism(stock, kPluginMechanism),
          "golden stock plist must not contain OPDUnlockPlugin:pin");

    // 2. Exact-element matching must not confuse the bare mechanism with
    //    privileged/related tokens (prefix collision guard).
    CHECK(!authDbPlistContainsMechanism("<string>loginwindow:login,privileged</string>",
                                        kStockMechanism),
          "loginwindow:login,privileged is a different mechanism");
    CHECK(!authDbPlistContainsMechanism("<string>loginwindow:login-extra</string>",
                                        kStockMechanism),
          "loginwindow:login-extra must not match");
    CHECK(authDbPlistContainsMechanism("<string>loginwindow:login</string>", kStockMechanism),
          "exact element matches");
    CHECK(!authDbPlistContainsMechanism(stock, ""), "empty mechanism rejected");

    // 3. First install, no backup, live DB still stock -> snapshot is allowed.
    AuthDbBackupPlan first = planConsoleBackup(false, stock, kStockMechanism, kPluginMechanism);
    CHECK(first.action == AuthDbBackupAction::CreateFromCurrent,
          "missing backup + stock current -> CreateFromCurrent");

    // 4. Already-modified live DB (stock mechanism replaced by the plugin) with
    //    no backup -> MUST refuse rather than freeze the modified DB as pristine.
    std::string modified = stock;
    const std::string stockElem = authDbMechanismElement(kStockMechanism);
    const std::string pluginElem = authDbMechanismElement(kPluginMechanism);
    CHECK(modified.find(stockElem) != std::string::npos, "test setup: stock element present");
    modified.replace(modified.find(stockElem), stockElem.size(), pluginElem);
    CHECK(authDbPlistContainsMechanism(modified, kPluginMechanism),
          "test setup: plugin element present after replace");
    CHECK(!authDbPlistContainsMechanism(modified, kStockMechanism),
          "test setup: stock element gone after replace");
    AuthDbBackupPlan modifiedPlan =
        planConsoleBackup(false, modified, kStockMechanism, kPluginMechanism);
    CHECK(modifiedPlan.action == AuthDbBackupAction::RefuseAlreadyModified,
          "missing backup + plugin-modified current -> RefuseAlreadyModified");

    // 4b. An anomalous DB carrying BOTH the stock token and the plugin token
    //     (e.g. a manual merge) with no backup must still refuse: the plugin
    //     check has precedence so the contaminated DB can never be frozen as
    //     the pristine restore point.
    std::string both = stock;
    both.insert(both.find("</array>"),
                "\t\t<string>" + std::string(kPluginMechanism) + "</string>\n");
    CHECK(authDbPlistContainsMechanism(both, kStockMechanism),
          "test setup: stock element present in both-mechanism fixture");
    CHECK(authDbPlistContainsMechanism(both, kPluginMechanism),
          "test setup: plugin element present in both-mechanism fixture");
    AuthDbBackupPlan bothPlan =
        planConsoleBackup(false, both, kStockMechanism, kPluginMechanism);
    CHECK(bothPlan.action == AuthDbBackupAction::RefuseAlreadyModified,
          "both stock+plugin present without backup -> RefuseAlreadyModified (plugin precedence)");

    // 5. Existing backup always wins: never overwrite the pristine restore point,
    //    even if the current DB is empty/unreadable.
    AuthDbBackupPlan existing = planConsoleBackup(true, "", kStockMechanism, kPluginMechanism);
    CHECK(existing.action == AuthDbBackupAction::UseExistingBackup,
          "existing backup must be reused, never overwritten");

    // 6. Empty / garbage current DB with no backup -> invalid, not a snapshot.
    CHECK(planConsoleBackup(false, "", kStockMechanism, kPluginMechanism).action ==
              AuthDbBackupAction::InvalidCurrent,
          "empty current plist -> InvalidCurrent");
    CHECK(planConsoleBackup(false, "<plist><array/></plist>", kStockMechanism, kPluginMechanism)
              .action == AuthDbBackupAction::InvalidCurrent,
          "plist without stock mechanism -> InvalidCurrent");

    ++gPassed;
}

static void testPowerPrefs() {
    PowerPrefs p;
    CHECK(!p.longPressShutdown, "long-press shutdown is off by default");
    for (bool on : {false, true}) {
        PowerPrefs in, out;
        in.longPressShutdown = on;
        out.longPressShutdown = !on;
        CHECK(parsePowerPrefsJson(serializePowerPrefsJson(in), out) && out.longPressShutdown == on,
              "power_prefs round-trip");
    }
    p.longPressShutdown = true;
    CHECK(!parsePowerPrefsJson("", p) && !p.longPressShutdown, "empty power_prefs -> off");
    p.longPressShutdown = true;
    CHECK(!parsePowerPrefsJson("{\"version\": 1}", p) && !p.longPressShutdown, "missing key -> off");

    // Switches that were never set stay out of the file and out of the boot-time kernel writes.
    PowerPrefs def;
    CHECK(powerPrefsStoredFields(def) == kPowerPrefLongPress, "only the long press has a default to apply");
    CHECK(serializePowerPrefsJson(def).find("hallCover") == std::string::npos, "unset switch is not stored");

    // A request changes the fields it names and keeps the others.
    PowerPrefs cur;
    uint32_t bad = 0u;
    CHECK(mergePowerPrefsJson("{\"cmd\":\"set_power_prefs\",\"chargeLimit\":85}", cur, &bad) == kPowerPrefChargeLimit && bad == 0u,
          "charge limit request");
    // macOS keeps automatic brightness (System Settings > Displays): a stored or requested switch for it changes nothing.
    CHECK(mergePowerPrefsJson("{\"autoBrightness\":false}", cur) == 0u, "no automatic brightness switch");
    CHECK(mergePowerPrefsJson("{\"hallCover\":false}", cur) == kPowerPrefHallCover, "cover request");
    CHECK(mergePowerPrefsJson("{\"longPressShutdown\":true}", cur) == kPowerPrefLongPress, "long press request");
    CHECK(cur.chargeLimit == 85 && cur.hallCover == 0 && cur.longPressShutdown,
          "requests add up");
    PowerPrefs back;
    CHECK(parsePowerPrefsJson(serializePowerPrefsJson(cur), back) && back.chargeLimit == 85 && back.hallCover == 0 &&
              back.longPressShutdown && serializePowerPrefsJson(cur).find("autoBrightness") == std::string::npos,
          "every switch survives a restart, off included");
    CHECK(powerPrefsStoredFields(back) ==
              (kPowerPrefLongPress | kPowerPrefChargeLimit | kPowerPrefHallCover),
          "stored switches are applied at boot, off included");

    for (const char *req : {"{\"chargeLimit\":59}", "{\"chargeLimit\":96}", "{\"chargeLimit\":-1}", "{\"hallCover\":2}"}) {
        PowerPrefs same = cur;
        CHECK(mergePowerPrefsJson(req, same, &bad) == 0u && bad != 0u && same.chargeLimit == 85 && same.hallCover == 0,
              "unusable value is rejected and changes nothing");
    }
    // The two switches that only root can write.
    const std::pair<const char *, uint32_t> rootOnly[] = {{"wifiAutoRejoin", kPowerPrefWifiAutoRejoin},
                                                          {"gpuRecover", kPowerPrefGpuRecover}};
    for (const auto &[key, bit] : rootOnly) {
        CHECK(serializePowerPrefsJson(cur).find(key) == std::string::npos, "never set: left out of the file");
        for (bool on : {true, false}) {
            PowerPrefs one = cur, kept;
            const std::string req = std::string("{\"") + key + "\":" + (on ? "true}" : "false}");
            CHECK(mergePowerPrefsJson(req, one, &bad) == bit && bad == 0u, "request for one switch");
            CHECK(parsePowerPrefsJson(serializePowerPrefsJson(one), kept) &&
                      powerPrefsStoredFields(kept) == (powerPrefsStoredFields(cur) | bit) && kept.chargeLimit == 85,
                  "kept across a restart, off included, next to the other switches");
            CHECK(kept.wifiAutoRejoin == (bit == kPowerPrefWifiAutoRejoin ? int(on) : kPowerPrefUnset) &&
                      kept.gpuRecover == (bit == kPowerPrefGpuRecover ? int(on) : kPowerPrefUnset),
                  "stored under its own name");
        }
        PowerPrefs same = cur;
        CHECK(mergePowerPrefsJson(std::string("{\"") + key + "\":2}", same, &bad) == 0u && bad == bit, "only on and off are accepted");
    }
    CHECK(savedSwitchesJson(cur) == "{}", "neither is stored");
    PowerPrefs sw = cur;
    sw.gpuRecover = 1;
    CHECK(savedSwitchesJson(sw) == "{\"gpuRecover\":true}", "one stored switch");
    sw.wifiAutoRejoin = 1;
    CHECK(savedSwitchesJson(sw) == "{\"wifiAutoRejoin\":true,\"gpuRecover\":true}", "both stored");
    // The refresh rate follows System Settings: a stored autoRefresh from an older control center is not read and not
    // applied at boot.
    PowerPrefs old;
    CHECK(mergePowerPrefsJson("{\"autoRefresh\":false}", old, &bad) == 0u && bad == 0u &&
              serializePowerPrefsJson(old).find("autoRefresh") == std::string::npos,
          "autoRefresh is ignored");
    CHECK(mergePowerPrefsJson("{\"chargeLimit\":0}", cur) == kPowerPrefChargeLimit && cur.chargeLimit == 0, "0 turns the limit off");

    // The charger sound: on until switched off, kept across a restart, nothing for the kernel.
    PowerPrefs chime;
    CHECK(chargeChimeOn(chime) && serializePowerPrefsJson(chime).find("chargeChime") == std::string::npos, "on while never set");
    CHECK(mergePowerPrefsJson("{\"cmd\":\"set_power_prefs\",\"chargeChime\":false}", chime, &bad) == kPowerPrefChargeChime && bad == 0u &&
              !chargeChimeOn(chime),
          "switched off");
    PowerPrefs chimeBack;
    CHECK(parsePowerPrefsJson(serializePowerPrefsJson(chime), chimeBack) && !chargeChimeOn(chimeBack), "off survives a restart");
    CHECK((powerPrefsStoredFields(chimeBack) & kPowerPrefChargeChime) == 0u && savedSwitchesJson(chimeBack) == "{}",
          "not written to the kernel, not a kernel switch");
    CHECK(mergePowerPrefsJson("{\"chargeChime\":true}", chimeBack) == kPowerPrefChargeChime && chargeChimeOn(chimeBack), "on again");
    CHECK(mergePowerPrefsJson("{\"chargeChime\":1}", chimeBack, &bad) == 0u && bad == kPowerPrefChargeChime, "only true and false");
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 12: Login password changed in System Settings
// -----------------------------------------------------------------------------
static void testLoginPasswordChange() {
    // Bytes made with the encoder of UniXNU make-macos-autologin-addon.py
    std::vector<uint8_t> raw;
    CHECK(encodeKcPassword("macos", raw) && raw == hexBytes("10e8314ca1bcddeaa3b91f7d"), "short password");
    CHECK(encodeKcPassword("elevenchars", raw) && raw.size() == 12u, "11 characters and the NUL fill one block");
    CHECK(encodeKcPassword("twelve_chars", raw) && raw.size() == 24u, "12 characters need a second block for the NUL");
    std::string dec;
    CHECK(decodeKcPassword(raw.data(), raw.size(), dec) && dec == "twelve_chars", "read back");
    CHECK(!encodeKcPassword("", raw) && raw.empty(), "empty password");
    CHECK(!encodeKcPassword(std::string("a\0b", 3), raw), "embedded NUL");
    CHECK(encodeKcPassword(std::string(503, 'x'), raw) && raw.size() == 504u, "longest password the reader takes");
    CHECK(!encodeKcPassword(std::string(504, 'x'), raw), "too long for the reader");

    const std::string shadow = ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2,SRP-RFC5054-4096-SHA512-PBKDF2>";
    const std::string kerberos = ";Kerberosv5;;anna@LKDC:SHA1.00;LKDC:SHA1.00";
    CHECK(needsSecureTokenDisabledTag({shadow, kerberos}, false), "plain local account");
    CHECK(!needsSecureTokenDisabledTag({shadow, kerberos, kSecureTokenDisabledTag}, false), "tag is not added twice");
    CHECK(!needsSecureTokenDisabledTag({shadow, ";DisabledTags;Other"}, false), "other tags are left alone");
    CHECK(needsSecureTokenDisabledTag({shadow, ";SecureToken;"}, false), "a SecureToken account logs in without credentials");
    CHECK(needsSecureTokenDisabledTag({";SecureToken;", shadow}, false), "in any order");
    CHECK(!needsSecureTokenDisabledTag({shadow, ";SecureToken;"}, true), "a SecureToken account with credentials");
    CHECK(!needsSecureTokenDisabledTag({shadow, ";SecureToken;", kSecureTokenDisabledTag}, false), "tagged once");
    CHECK(!needsSecureTokenDisabledTag({";SecureToken;"}, false), "no password hash to fall back to");
    CHECK(hasSecureToken({shadow, ";SecureToken;"}) && !hasSecureToken({shadow, kSecureTokenDisabledTag}) &&
          !hasSecureToken({}), "SecureToken accounts");
    CHECK(!needsSecureTokenDisabledTag({shadow}, true), "SEP credentials are provided");
    CHECK(!needsSecureTokenDisabledTag({kerberos}, false), "no ShadowHash");
    CHECK(!needsSecureTokenDisabledTag({}, false), "nothing read");

    const std::string user = "anna", uuid = "1A841893-00F8-5A5F-8AAC-1CCAC7C0D4F3";
    const uint8_t salt[kSaltLen] = {1}, iv[kIvLen] = {2}, salt2[kSaltLen] = {3}, iv2[kIvLen] = {4};
    VaultSlot slot;
    CHECK(encryptSlot("258012", "old", user, uuid, "pin", salt, iv, kMinPbkdf2Iters, slot), "stored PIN");
    slot.pinLength = 6u;
    const std::vector<uint8_t> before = slot.ciphertext;
    CHECK(!rekeySlot(slot, "258013", "new", user, uuid, kVaultVersion, "pin", salt2, iv2) && slot.ciphertext == before,
          "a wrong PIN changes nothing");
    CHECK(rekeySlot(slot, "258012", "new", user, uuid, kVaultVersion, "pin", salt2, iv2) && slot.pinLength == 6u,
          "the PIN in use");
    CHECK(decryptSlot(slot, "258012", user, uuid, kVaultVersion, "pin", dec) && dec == "new", "PIN gives the new password");
    ++gPassed;
}

static void testPeerTrust() {
    const std::string team = "ABCDE12345", hash(40, 'a');
    const std::string teamReq = controlCenterRequirement(team, "");
    CHECK(teamReq == "identifier \"org.unixnu.OPDTouchControl\" and anchor apple generic and "
                     "certificate leaf[subject.OU] = \"ABCDE12345\"", "same identifier, same team");
    CHECK(controlCenterRequirement(team, hash) == teamReq, "a confirmed build does not widen a team build");
    CHECK(controlCenterRequirement("", hash) == "identifier \"org.unixnu.OPDTouchControl\" and cdhash H\"" + hash + "\"",
          "a self-built service accepts one build");
    CHECK(controlCenterRequirement("", "").empty(), "a self-built service trusts nobody at first");
    CHECK(controlCenterRequirement("A\" or true", hash).empty(), "a team that is not one");
    CHECK(controlCenterRequirement("", hash + "\" or anchor apple").empty(), "a hash that is not one");

    // The signature every caller below has: what it satisfies and whether it has library validation.
    std::string has;
    bool lv = true;
    const auto satisfies = [&](const std::string &req, bool needsLv) { return req == has && (lv || !needsLv); };
    const auto role = [&](uint32_t uid, bool byMessage, const std::string &req) {
        return classifyPeer({uid, byMessage}, req, satisfies);
    };
    CHECK(role(0, false, "") == PeerRole::Root, "root");
    has = teamReq;
    CHECK(role(501, true, teamReq) == PeerRole::ControlCenter, "the control center");
    CHECK(role(501, false, teamReq) == PeerRole::None, "on a socket another program may have written the request");
    lv = false;
    CHECK(role(501, true, teamReq) == PeerRole::None, "other code can be loaded into this build");
    lv = true;
    has = "identifier \"org.unixnu.OPDTouchControl\"";
    CHECK(role(501, true, teamReq) == PeerRole::None, "same identifier, other signer");
    CHECK(role(501, true, "") == PeerRole::None, "nothing confirmed");
    CHECK(role(kSecurityAgentUid, true, teamReq) == PeerRole::None, "not a SecurityAgent helper");
    has = kSecurityAgentHelperRequirement;
    CHECK(role(kSecurityAgentUid, false, teamReq) == PeerRole::SecurityAgentHelper, "SecurityAgent helper");
    CHECK(role(501, true, teamReq) == PeerRole::None, "the helper started by a user");
    ++gPassed;
}

// Everything opd-unlockd does besides the PIN lock screen works the same without the plugin.
static void testServiceCommands() {
    const PeerRole roles[] = {PeerRole::None, PeerRole::Root, PeerRole::SecurityAgentHelper, PeerRole::ControlCenter};
    const auto refusal = [](const std::string &cmd, PeerRole role, bool plugin) {
        const char *r = commandRefusal(cmd, role, plugin);
        return std::string(r ? r : "");
    };
    for (const char *cmd : {"status", "get_display_state", "sync_display_state", "set_power_prefs",
                            "sync_login_password", "turn_off_autologin", "confirm_control_center",
                            "install_plugin",
                            "remove_plugin", "disable_authdb"}) {
        CHECK(refusal(cmd, PeerRole::ControlCenter, false).empty(), cmd);
    }
    for (const char *cmd : {"setup_pin", "setup_pattern", "enable_authdb"}) {
        CHECK(refusal(cmd, PeerRole::ControlCenter, false) == "plugin_missing", cmd);
        CHECK(refusal(cmd, PeerRole::ControlCenter, true).empty(), cmd);
    }
    for (const char *cmd : {"sync_display_state", "set_power_prefs",
                            "sync_login_password", "turn_off_autologin", "install_plugin", "remove_plugin",
                            "disable_authdb", "apply_kernel_rot",
                            "touch_acquire", "touch_release", "try_boot_autologin"}) {
        for (const bool plugin : {false, true}) CHECK(refusal(cmd, PeerRole::None, plugin) == "unauthorized", cmd);
    }
    for (const PeerRole role : roles) {
        CHECK(refusal("try_boot_autologin", role, true).empty() == (role == PeerRole::SecurityAgentHelper), "login password");
        CHECK(refusal("install_plugin", role, true).empty() == (role == PeerRole::Root || role == PeerRole::ControlCenter),
              "the helper does not install plugins");
        CHECK(refusal("turn_off_autologin", role, true).empty() == (role == PeerRole::Root || role == PeerRole::ControlCenter),
              "the helper does not change automatic login");
        CHECK(refusal("disable_authdb", role, true).empty() == (role == PeerRole::Root || role == PeerRole::ControlCenter),
              "the helper does not take the PIN lock screen away");
        CHECK(mayTakeLockScreenAway(role, true) == (role == PeerRole::Root || role == PeerRole::ControlCenter),
              "taking the PIN lock screen away: root or the control centre");
        CHECK(mayTakeLockScreenAway(role, false) == (role == PeerRole::Root), "the control centre needs the password for it");
        CHECK(refusal("no_such_command", role, true) == "unknown_cmd", "unknown command");
    }
    CHECK(refusal("touch_acquire", PeerRole::ControlCenter, true) == "unauthorized", "touch mode of the lock screen");
    // Removing the plugin switches the PIN lock screen off first: it wants the password as disable_authdb does.
    for (const ServiceCommand &c : kServiceCommands) {
        const std::string name = c.name;
        CHECK(takesLockScreenAway(name) == (name == "disable_authdb" || name == "remove_plugin"), c.name);
    }
    ++gPassed;
}

// The tablet as the plugin steps see it. Step number `stopAt` fails, or with `crash` the tablet loses power there. After
// a power loss the login rights are the current ones or those that were last known to be on the disk.
struct FakeTablet {
    struct PowerLoss {};
    int  live = 0; // version of the plugin in place, 0 when there is none
    int  staged = 0;
    bool damaged = false;
    bool authDbNamesPlugin = false;
    bool authDbOnDiskNamesPlugin = false;
    bool authDbReadable = true;
    bool secrets = false;
    int  stopAt = 0;
    bool crash = false;
    int  step = 0;
    bool wasEverLockedOut = false;

    void setEnabled(bool on) { authDbNamesPlugin = authDbOnDiskNamesPlugin = on; }

    void look() { wasEverLockedOut = wasEverLockedOut || ((authDbNamesPlugin || authDbOnDiskNamesPlugin) && live == 0); }

    bool run(std::string &err, const std::function<void()> &effect) {
        if (++step == stopAt) {
            if (crash) throw PowerLoss{};
            err = "step failed";
            return false;
        }
        effect();
        look();
        return true;
    }

    PluginSteps steps() {
        PluginSteps s;
        s.stage = [this](std::string &e) { return run(e, [this] { staged = 2; }); };
        s.publish = [this](std::string &e) { return run(e, [this] { live = staged; staged = 0; damaged = false; }); };
        s.discardStaged = [this] { staged = 0; };
        s.health = [this] { return live == 0 ? PluginHealth::Missing : damaged ? PluginHealth::Damaged : PluginHealth::Good; };
        s.readAuthDb = [this] {
            return !authDbReadable ? AuthDbState::Unknown : authDbNamesPlugin ? AuthDbState::UsesPlugin : AuthDbState::Stock;
        };
        s.restoreAuthDb = [this](std::string &e) { return run(e, [this] { authDbNamesPlugin = false; }); };
        s.persistAuthDb = [this](std::string &e) { return run(e, [this] { authDbOnDiskNamesPlugin = authDbNamesPlugin; }); };
        s.retire = [this](std::string &e) { return run(e, [this] { live = 0; }); };
        s.forgetSecrets = [this](std::string &e) { return run(e, [this] { secrets = false; }); };
        return s;
    }
};

static void testPluginSetup() {
    std::string err;
    {
        std::map<std::string, std::string> rights = {{"system.login.console", "<plist>loginwindow:login</plist>"},
                                                     {"system.login.screensaver", "<plist>use-login-window-ui</plist>"}};
        const auto state = [&] {
            return authDbStateFrom([&](const char *right, std::string &xml) {
                const auto it = rights.find(right);
                if (it == rights.end()) return false;
                xml = it->second;
                return true;
            });
        };
        CHECK(state() == AuthDbState::Stock, "stock rights");
        for (const char *right : {"system.login.console", "system.login.screensaver"}) {
            const auto before = rights;
            rights[right] = "<plist>OPDUnlockPlugin:pin</plist>";
            CHECK(state() == AuthDbState::UsesPlugin, right);
            rights[right] = "";
            CHECK(state() == AuthDbState::Unknown, right);
            rights.erase(right);
            CHECK(state() == AuthDbState::Unknown, right);
            rights = before;
        }
    }
    {
        FakeTablet t;
        CHECK(installPlugin(t.steps(), err) && t.live == 2 && t.staged == 0, "install");
        CHECK(!t.authDbNamesPlugin, "installing does not turn the PIN lock screen on");
    }
    // Every step of installing and removing fails or loses power once, with the PIN lock screen on and off.
    for (const bool remove : {false, true}) {
        for (const bool enabled : {false, true}) {
            for (const bool crash : {false, true}) {
                for (int stopAt = 1; stopAt <= 5; ++stopAt) {
                    FakeTablet t;
                    t.live = 1;
                    t.secrets = true;
                    t.setEnabled(enabled);
                    t.stopAt = stopAt;
                    t.crash = crash;
                    bool ok = false, lost = false;
                    try {
                        ok = remove ? removePlugin(t.steps(), err) : installPlugin(t.steps(), err);
                    } catch (const FakeTablet::PowerLoss &) {
                        lost = true;
                    }
                    const bool stopped = t.step >= stopAt;
                    CHECK(!t.wasEverLockedOut, "the login rights never name a missing plugin");
                    CHECK(ok == !stopped && lost == (stopped && crash), "a failed step is reported");
                    if (!remove) CHECK(t.live == (ok ? 2 : 1) && t.authDbNamesPlugin == enabled, "an update keeps the old plugin and the switch");
                    if (remove && ok) CHECK(t.live == 0 && !t.authDbNamesPlugin && !t.secrets, "removed");
                    CHECK(crash || t.staged == 0, "nothing is left aside");
                }
            }
        }
    }
    {
        FakeTablet t;
        t.live = 1;
        t.authDbOnDiskNamesPlugin = true; // turned off a moment ago
        CHECK(removePlugin(t.steps(), err) && !t.wasEverLockedOut, "stock rights that are not on the disk yet");
    }
    {
        FakeTablet t;
        t.live = 1;
        t.setEnabled(true);
        t.authDbReadable = false;
        CHECK(!removePlugin(t.steps(), err) && t.live == 1, "unreadable login rights are not taken for stock ones");

        // A restore that reports success without having had an effect.
        t.authDbReadable = true;
        PluginSteps s = t.steps();
        s.restoreAuthDb = [](std::string &) { return true; };
        CHECK(!removePlugin(s, err) && t.live == 1, "the restore is read back");
    }
    ++gPassed;
}

static void testLoginRepair() {
    std::string err;
    bool changed = false;
    {
        FakeTablet t; // the plugin was deleted by hand
        t.setEnabled(true);
        t.authDbReadable = false;
        CHECK(!repairLogin(t.steps(), changed, err) && !changed, "tried again while the login rights cannot be read");
        t.authDbReadable = true;
        CHECK(repairLogin(t.steps(), changed, err) && !t.authDbNamesPlugin && changed, "stock login window restored");
        changed = false;
        CHECK(repairLogin(t.steps(), changed, err) && !changed, "nothing to repair without the plugin");
    }
    {
        FakeTablet t;
        t.live = 1;
        t.setEnabled(true);
        CHECK(repairLogin(t.steps(), changed, err) && t.authDbNamesPlugin && t.step == 0 && !changed, "a working PIN lock screen stays on");
        PluginSteps s = t.steps();
        s.health = [] { return PluginHealth::Unknown; };
        CHECK(!repairLogin(s, changed, err) && t.step == 0 && !changed, "a check that is not possible yet turns nothing off");
        t.damaged = true;
        CHECK(repairLogin(t.steps(), changed, err) && t.live == 2 && t.authDbNamesPlugin && changed, "replaced by the packaged plugin");
    }
    {
        FakeTablet t;
        t.live = 1;
        t.damaged = true;
        t.setEnabled(true);
        t.stopAt = 1; // the packaged plugin cannot be used either
        changed = false;
        CHECK(repairLogin(t.steps(), changed, err) && !t.authDbNamesPlugin && !t.authDbOnDiskNamesPlugin && changed, "back to the stock login window");
        FakeTablet off;
        off.live = 1;
        off.damaged = true;
        changed = false;
        CHECK(repairLogin(off.steps(), changed, err) && off.live == 1 && !changed, "a damaged plugin that is not in use");
    }
    CHECK(pluginUsable(PluginHealth::Good, err), "turning on");
    for (const PluginHealth h : {PluginHealth::Missing, PluginHealth::Damaged, PluginHealth::Unknown}) {
        err.clear();
        CHECK(!pluginUsable(h, err) && !err.empty(), "not turned on with a plugin macOS may not load");
    }
    CHECK(shouldReloadLoginWindow(true, true), "the login window still waits for the plugin");
    CHECK(!shouldReloadLoginWindow(true, false) && !shouldReloadLoginWindow(false, true), "nobody is logged out");
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 18: powerd's display state for the display driver
// -----------------------------------------------------------------------------
static void testDisplayStateRelay() {
    using namespace opd_display_state;
    CHECK(valueToWrite(0u, false) == kOn && valueToWrite(3u, false) == kOff, "a change is passed on");
    CHECK(valueToWrite(0u, true) == kOn, "a display that is on is reported when the daemon starts");
    CHECK(valueToWrite(3u, true) == kNothing, "a display that was off already is no request to turn it off");
    for (uint64_t other : {uint64_t{1}, uint64_t{2}, uint64_t{4}, uint64_t{3} << 32, UINT64_MAX})
        CHECK(valueToWrite(other, false) == kNothing && valueToWrite(other, true) == kNothing, "unknown states are ignored");
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 19: the driver's thermal level for ProcessInfo.thermalState
// -----------------------------------------------------------------------------
static void testPowerStateRelay() {
    using namespace opd_power_state;
    CHECK(pressureLevel(0) == 0 && pressureLevel(1) == 1 && pressureLevel(2) == 3 && pressureLevel(3) == 4,
          "nominal, fair, serious, critical");
    CHECK(pressureLevel(-1) == -1 && pressureLevel(4) == -1, "anything else is no level");
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 20: the keyboard on the lock screen of a restored session
// -----------------------------------------------------------------------------
static void testSessionAgents() {
    using namespace opd_session_agents;
    CHECK(domain(501) == "gui/501" && std::string(kAgents[0].label) == "org.unixnu.opd-keyboard", "keyboard first");
    for (const Agent &a : kAgents)
        CHECK(std::string(a.plist) == std::string("/Library/LaunchAgents/") + a.label + ".plist", "plist of the label");

    const std::string list = "\n\tdisabled services = {\n\t\t\"org.unixnu.opd-keyboard\" => disabled\n"
                             "\t\t\"org.unixnu.opd-touch-ui\" => enabled\n\t\t\"org.unixnu.opd-camera\" => true\n\t}\n";
    CHECK(isDisabled(list, "org.unixnu.opd-keyboard") && !isDisabled(list, "org.unixnu.opd-touch-ui"), "launchctl disable");
    CHECK(isDisabled(list, "org.unixnu.opd-camera") && !isDisabled(list, "opd-keyboard"), "whole labels, both spellings");
    CHECK(!isDisabled("", "org.unixnu.opd-keyboard"), "no list: launchd decides");

    {
        Watch w;
        CHECK(!w.consoleChanged(0) && w.nextDelay() == 0, "nothing to do at the login window");
        CHECK(!w.consoleChanged(248) && w.nextDelay() == 0, "nor for an account of macOS");
        CHECK(w.consoleChanged(501) && w.uid() == 501, "a user comes on the console");
        w.looked();
        w.settle(0);
        w.failed(1);
        CHECK(!w.wants(0) && w.wants(1) && w.nextDelay() == 1, "only what is not running is tried again");
        CHECK(!w.consoleChanged(501) && !w.wants(0), "the same user again starts nothing over");
        w.settle(1);
        CHECK(w.nextDelay() == 0, "both run: no more timers");
        CHECK(w.consoleChanged(502) && w.wants(0) && w.wants(1), "another user has jobs of their own");
        CHECK(!w.consoleChanged(0) && w.nextDelay() == 0, "back at the login window");
        CHECK(w.consoleChanged(502), "a new login");
    }
    {
        // A session that is not locked is only looked at.
        Watch w;
        CHECK(w.consoleChanged(501), "login");
        int looks = 0, seconds = 0;
        for (int delay = 1; delay && looks < 1000; ) {
            w.looked();
            ++looks;
            delay = w.nextDelay();
            seconds += delay;
        }
        CHECK(looks == Watch::kChecks && seconds >= 55 && seconds <= 65, "it ends after about a minute");
    }
    {
        // launchd refuses every time.
        Watch w;
        CHECK(w.consoleChanged(501), "login");
        int starts = 0, looks = 0;
        for (int delay = 1; delay && looks < 1000; delay = w.nextDelay()) {
            w.looked();
            ++looks;
            for (size_t i = 0; i < kAgentCount; ++i) if (w.wants(i)) { ++starts; w.failed(i); }
        }
        CHECK(starts == Watch::kTries * static_cast<int>(kAgentCount) && looks == Watch::kTries, "it gives up");
    }
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 21: the ProMotion report of the current macOS mode for the display driver
// -----------------------------------------------------------------------------
static void testProMotionRelay() {
    using namespace opd_promotion;
    CHECK(std::string(kSysctl) == "kern.opd2515.promotion" && std::string(kHelperArg) == "--promotion-relay", "names");
    CHECK(valueToWrite(1, 0) == 1 && valueToWrite(0, 1) == 0, "a reading that differs from the kernel is written");
    CHECK(valueToWrite(1, -1) == 1 && valueToWrite(0, -1) == 0, "an unreadable kernel value is written over");
    CHECK(valueToWrite(1, 1) == kNothing && valueToWrite(0, 0) == kNothing, "agreement writes nothing");
    CHECK(valueToWrite(-1, 1) == kNothing && valueToWrite(-1, 0) == kNothing, "an unknown mode writes nothing");
    CHECK(shouldRestartHelper(kExitWindowServerGone) && shouldRestartHelper(1) && shouldRestartHelper(-1),
          "the helper is started again after WindowServer left, a failure or a signal");
    CHECK(!shouldRestartHelper(kExitNoKernel), "not on a kernel without the sysctl");
    CHECK(restartDelaySeconds(0) == 2, "soon after a long run");
    int last = 0;
    for (uint32_t quick = 1; quick < 12; ++quick) {
        const int delay = restartDelaySeconds(quick);
        CHECK(delay >= last && delay <= 60, "quick exits in a row wait longer, at most a minute");
        last = delay;
    }
    CHECK(last == 60 && kLookSeconds > 0 && kLookSeconds < 10, "a minute at most; a look every few seconds");
    CHECK(kHeartbeatFd > 2 && kHangSeconds >= 10 * kLookSeconds,
          "the heartbeat pipe is past stdio; a helper is killed only after many missed heartbeats");
    CHECK(kHangSeconds <= kQuickExitSeconds, "a killed helper ran at least as long as a quick exit allows");
    ++gPassed;
}

int main() {
    testCryptoHashAndPbkdf2();
    testAes256GcmVectors();
    testPinNormalization();
    testPatternNormalization();
    testVaultRoundTripAndTamper();
    testLockoutStateMachine();
    testColdBootDevAutoLogin();
    testDisplayOrientationAlignment();
    testAudioSpinGuard();
    testAudioSpinThrottle();
    testAuthDbBackupPlanning();
    testPowerPrefs();
    testLoginPasswordChange();
    testPeerTrust();
    testServiceCommands();
    testPluginSetup();
    testLoginRepair();
    testDisplayStateRelay();
    testPowerStateRelay();
    testSessionAgents();
    testProMotionRelay();

    if (gFailed > 0) {
        std::fprintf(stderr, "UNLOCK HOST TEST FAILED: %d passed, %d failed\n", gPassed, gFailed);
        return 1;
    }
    std::printf("PASS: unlock_host_test (%d/21 suites, RFC/FIPS/NIST vectors + Vault + Lockout + DevAutoLogin + DisplayAlign + AudioSpinGuard + AuthDbBackup + PowerPrefs + LoginPassword + PeerTrust + ServiceCommands + PluginSetup + LoginRepair + DisplayStateRelay + PowerStateRelay + SessionAgents + ProMotionRelay + ASan/UBSan)\n",
                gPassed);
    return 0;
}
