// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for the OPD2515 account credentials. Vectors come from FIPS 180-4, RFC 4231 and RFC 7914, request layouts
// from libaks of macOS 27.3, ACM packet layouts from AppleCredentialManager of 26C5035r.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../board/opd2515/package/Opd2515FvCredential.h"

using namespace opd2515_sec;
using Buffer = std::vector<uint8_t>;

static std::string hex(const uint8_t *p, size_t n) {
    std::string s;
    char b[3];
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof(b), "%02x", p[i]);
        s += b;
    }
    return s;
}
static const uint8_t *u8(const char *s) { return reinterpret_cast<const uint8_t *>(s); }

static void testCrypto() {
    uint8_t out[32];
    { Sha256 h; h.update("abc", 3); h.final(out); }
    assert(hex(out, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    { Sha256 h; h.final(out); }
    assert(hex(out, 32) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    { Sha256 h; for (int i = 0; i < 1000; ++i) h.update(std::string(1000, 'a').data(), 1000); h.final(out); }
    assert(hex(out, 32) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    { HmacSha256 m(u8("Jefe"), 4); m.update("what do ya want for nothing?", 28); m.final(out); }
    assert(hex(out, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    {
        const Buffer key(131, 0xaa);
        HmacSha256 m(key.data(), key.size());
        m.update("Test Using Larger Than Block-Size Key - Hash Key First", 54);
        m.final(out);
    }
    assert(hex(out, 32) == "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    pbkdf2(u8("passwd"), 6, u8("salt"), 4, 1, out);
    assert(hex(out, 32) == "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc");
    pbkdf2(u8("Password"), 8, u8("NaCl"), 4, 80000, out);
    assert(hex(out, 32) == "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56");
}

struct Device {
    uint8_t chip = 0x41, seed = 0;
    bool rootAvailable = true;
    uint64_t now = 1000;
    FvLimiter limiter = {};
    static Device &self(void *c) { return *static_cast<Device *>(c); }
    FvOps ops() {
        return {this,
                [](void *c, uint8_t out[32]) {
                    std::memset(out, self(c).chip, 32);
                    return self(c).rootAvailable;
                },
                [](void *c, uint8_t *out, size_t n) {
                    std::memset(out, ++self(c).seed, n);
                    return true;
                },
                [](void *c) { return self(c).now; }, &limiter};
    }
};

static void append(Buffer &out, uint8_t tag, const Buffer &body) {
    out.push_back(tag);
    if (body.size() >= 0x100) {
        out.push_back(0x82);
        out.push_back(uint8_t(body.size() >> 8));
    } else if (body.size() >= 0x80) {
        out.push_back(0x81);
    }
    out.push_back(uint8_t(body.size()));
    out.insert(out.end(), body.begin(), body.end());
}
static Buffer request(std::initializer_list<Buffer> fields) {
    Buffer body, out;
    for (const Buffer &f : fields) append(body, 0x04, f);
    append(out, 0x30, body);
    return out;
}
static Buffer text(const char *s) { return Buffer(s, s + std::strlen(s)); }
static int32_t call(Device &d, uint32_t selector, const Buffer &in, Buffer *out = nullptr, uint64_t scalar = 0,
                    FvReply *full = nullptr) {
    FvReply reply;
    const int32_t rc = handleFv(d.ops(), selector, scalar, {in.data(), in.size()}, reply);
    assert(!rc || !reply.authorize);  // no failure ever asks for an ACM credential
    if (!rc && out) *out = Buffer(reply.data, reply.data + reply.size);
    if (full) *full = reply;
    return rc;
}
static Buffer octets(const Buffer &reply) {
    assert(reply.size() > 4 && reply[0] == 0x30 && reply[1] == reply.size() - 2 && reply[2] == 0x04 &&
           reply[3] == reply.size() - 4);
    return Buffer(reply.begin() + 4, reply.end());
}

static std::map<std::string, uint32_t> state(Device &d, const Buffer &blob) {
    Buffer reply;
    assert(call(d, kFvBlobState, request({{}, blob}), &reply) == kFvOk);
    assert(reply[0] == 0x31 && reply[1] == 0x81 && reply[2] == reply.size() - 3 && reply[2] >= 0x80);
    std::map<std::string, uint32_t> values;
    Bytes set{reply.data(), reply.size()}, body, entry, name, value;
    assert(readDer(set, 0x31, body) && !set.size);
    while (body.size) {
        assert(readDer(body, 0x30, entry) && readDer(entry, 0x0c, name));
        const std::string key(name.data, name.data + name.size);
        assert(!values.count(key));
        if (key == "kid" || key == "id" || key == "sr") {  // libaks refuses the state if one is not an octet string
            assert(readDer(entry, 0x04, value) && value.size == (key == "sr" ? 8u : 16u));
            values[key] = 0;
        } else {
            assert(readDer(entry, 0x02, value) && value.size >= 1 && value.size <= 2 && !(value.data[0] & 0x80));
            for (size_t i = 0; i < value.size; ++i) values[key] = values[key] << 8 | value.data[i];
        }
        assert(!entry.size);
    }
    return values;
}

static const Buffer kNone, kUuid(16, 0xab), kTokenUuid(16, 0xcd), kAcm(16, 0xee);
static const Buffer kOld = text("old password"), kNew = text("新密码 2"), kWrong = text("old passwore");

struct Account {
    Buffer verifier, token;
};
static Account makeAccount(Device &d, const Buffer &password = kOld, const Buffer &uuid = kUuid) {
    Account a;
    Buffer reply;
    assert(call(d, kFvNewVerifier, request({{}, password, uuid}), &reply) == kFvOk);
    a.verifier = octets(reply);
    assert(a.verifier.size() == kVerifierBytes);
    assert(call(d, kFvNewToken, request({Buffer(24), password, a.verifier, kTokenUuid}), &reply) == kFvOk);
    a.token = octets(reply);
    assert(a.token.size() == kTokenBytes);
    return a;
}
static int32_t login(Device &d, const Buffer &password, const Buffer &verifier, const Buffer &token,
                     const Buffer &acm = {}, FvReply *full = nullptr) {
    return call(d, kFvVerify, request({{}, password, verifier, token, acm}), nullptr, 0, full);
}

static void testPasswords() {
    Device d;
    const Account a = makeAccount(d);
    Buffer reply;
    assert(call(d, kFvVerify, request({{}, kOld, a.verifier, a.token, {}}), &reply) == kFvOk);
    assert((reply == Buffer{0x30, 0x00}));
    assert(login(d, kWrong, a.verifier, a.token, kAcm) == kFvDenied);
    assert(login(d, kNone, a.verifier, a.token, kAcm) == kFvBadArgument);
    Buffer longer = kOld;
    longer.push_back(0);
    assert(login(d, longer, a.verifier, a.token) == kFvBadArgument);
    longer.back() = ' ';
    assert(login(d, longer, a.verifier, a.token) == kFvDenied);

    // The same password gives a different verifier each time, and none contains it.
    assert(makeAccount(d).verifier != a.verifier);
    assert(std::string(a.verifier.begin(), a.verifier.end()).find("old password") == std::string::npos);

    // Issuing and binding a token need the password.
    assert(call(d, kFvNewToken, request({Buffer(24), kWrong, a.verifier, kTokenUuid})) == kFvDenied);
    assert(call(d, kFvProtection, request({{}, kWrong, a.verifier, a.token}), nullptr, kFvBindToken) == kFvDenied);
    assert(call(d, kFvProtection, request({{}, kOld, a.verifier, a.token}), &reply, kFvBindToken) == kFvOk);
    assert(login(d, kOld, a.verifier, octets(reply)) == kFvOk);
    assert(call(d, kFvProtection, request({{}, {}, {}, {}}), nullptr, kFvOwnersExist) == kFvNoOwnership);
    for (uint64_t op : {0, 1, 2, 4, 16, 18})
        assert(call(d, kFvProtection, request({{}, kOld, a.verifier, a.token}), nullptr, op) == kFvUnsupported);

    // Changing the password needs the old one; afterwards only the new one works.
    assert(call(d, kFvRewrapVerifier, request({{}, kWrong, a.verifier, kUuid, kNew})) == kFvDenied);
    assert(call(d, kFvRewrapVerifier, request({{}, kOld, a.verifier, kUuid, {}})) == kFvBadArgument);
    assert(call(d, kFvRewrapVerifier, request({{}, kOld, a.verifier, kUuid, kNew}), &reply) == kFvOk);
    const Buffer changed = octets(reply);
    assert(login(d, kNew, changed, a.token) == kFvOk);
    assert(login(d, kOld, changed, a.token) == kFvDenied);
}

static void testDamagedVerifier() {
    Device d;
    const Account a = makeAccount(d);
    for (size_t i : {0, 4, 5, 6, 7, 12, 27, 28, 43, 44, 75}) {  // both ends of every field; iterations: below
        Buffer damaged = a.verifier;
        damaged[i] ^= 1;
        assert(login(d, kOld, damaged, a.token, kAcm) != kFvOk);
        d.limiter = {};
    }
    Buffer cheap = a.verifier;
    storeLe32(cheap.data() + 8, 1);
    assert(login(d, kOld, cheap, a.token) == kFvDenied);
    for (uint32_t n : {0u, kVerifierMaxIterations + 1, 0xffffffffu}) {
        storeLe32(cheap.data() + 8, n);
        assert(login(d, kOld, cheap, a.token) == kFvBadArgument);
    }
    assert(login(d, kOld, kNone, a.token) == kFvBadArgument);
    assert(login(d, kOld, a.token, a.token) == kFvBadArgument);

    Device other;  // the files copied to another tablet
    other.chip = 0x42;
    assert(login(other, kOld, a.verifier, a.token) == kFvDenied);
    d.limiter = {};
    d.rootAvailable = false;
    assert(login(d, kOld, a.verifier, a.token, kAcm) == kFvNotReady);
    assert(call(d, kFvNewVerifier, request({{}, kOld, kUuid})) == kFvNotReady);
    assert(d.limiter.failures(kUuid.data()) == 0);  // not the user's mistake
}

static void testToken() {
    Device d;
    const Account a = makeAccount(d);
    assert(login(d, kOld, a.verifier, kNone, kAcm) == kFvBadArgument);
    assert(login(d, kOld, a.verifier, Buffer(kTokenBytes), kAcm) == kFvBadArgument);
    assert(login(d, kOld, a.verifier, a.verifier, kAcm) == kFvBadArgument);
    for (size_t i = 0; i < kTokenBytes; ++i) {
        Buffer damaged = a.token;
        damaged[i] ^= 1;
        assert(checkToken(d.ops(), {damaged.data(), damaged.size()}) != kFvOk);
    }
    Buffer forged = a.token;
    forged[kTokenUuidAt] ^= 1;
    assert(login(d, kOld, a.verifier, forged, kAcm) == kFvDenied);
    assert(call(d, kFvProtection, request({{}, kOld, a.verifier, forged}), nullptr, kFvBindToken) == kFvDenied);
    Device other;
    other.chip = 0x42;
    assert(login(d, kOld, a.verifier, makeAccount(other).token, kAcm) == kFvDenied);

    // One token serves every account of the device.
    const Buffer second(16, 0x22);
    Buffer reply;
    assert(call(d, kFvNewVerifier, request({{}, kNew, second}), &reply) == kFvOk);
    assert(login(d, kNew, octets(reply), a.token, kAcm) == kFvOk);
    assert(login(d, kOld, octets(reply), a.token, kAcm) == kFvDenied);
}

static void testAuthorization() {
    Device d;
    const Account a = makeAccount(d);
    FvReply reply;
    assert(login(d, kOld, a.verifier, a.token, kNone, &reply) == kFvOk && !reply.authorize);
    for (size_t n : {1, 15, 17, 32})
        assert(login(d, kOld, a.verifier, a.token, Buffer(n, 0xee)) == kFvBadArgument);
    assert(login(d, kWrong, a.verifier, a.token, kAcm, &reply) == kFvDenied && !reply.authorize);
    assert(login(d, kOld, a.verifier, a.token, kAcm, &reply) == kFvOk && reply.authorize);
    assert(!std::memcmp(reply.acmHandle, kAcm.data(), 16) && !std::memcmp(reply.user, kUuid.data(), 16) &&
           !std::memcmp(reply.token, kTokenUuid.data(), 16));
    // No other call authorizes anything, however good the password.
    assert(call(d, kFvProtection, request({{}, kOld, a.verifier, a.token}), nullptr, kFvBindToken, &reply) == kFvOk);
    assert(!reply.authorize);

    std::string ee, ab, cd, zero;
    for (int i = 0; i < 16; ++i) ee += "ee", ab += "ab", cd += "cd", zero += "00";
    const std::string header = "4452435305000002" + ee;
    const std::string rest = "0100000000000000ffffffff" "0000000000000000" "00000000";
    uint8_t passcode[kAcmPasscodePacket + 1], secureToken[kAcmSecureTokenPacket + 1];
    passcode[kAcmPasscodePacket] = secureToken[kAcmSecureTokenPacket] = 0x5a;
    acmPasscodePacket(kAcm.data(), passcode);
    assert(hex(passcode, kAcmPasscodePacket) ==
           header + "01000000" + rest + "1c000000" "02000000" "0000000000000000" + zero + "01000000");
    acmSecureTokenPacket(kAcm.data(), kUuid.data(), kTokenUuid.data(), secureToken);
    assert(hex(secureToken, kAcmSecureTokenPacket) ==
           header + "0a000000" + rest + "34000000" "10000000" + ab + cd + zero + "01000000");
    assert(passcode[kAcmPasscodePacket] == 0x5a && secureToken[kAcmSecureTokenPacket] == 0x5a);
    assert(offsetof(AcmCommandContext, command) == 12 && offsetof(AcmCommandContext, reserved) == 13);
}

static void testLimiter() {
    Device d;
    const Account a = makeAccount(d);
    const Buffer otherUuid(16, 0x33);
    const Account other = makeAccount(d, kNew, otherUuid);
    for (uint32_t i = 1; i < kFvFreeFailures; ++i) assert(login(d, kWrong, a.verifier, a.token) == kFvDenied);
    assert(state(d, a.verifier)["sfa"] == kFvFreeFailures - 1 && state(d, a.verifier)["sb"] == 0);
    for (uint32_t delay : {30u, 60u, 300u, 900u, 900u}) {
        assert(login(d, kWrong, a.verifier, a.token) == kFvDenied);
        auto s = state(d, a.verifier);
        assert(s["sb"] == delay && s["sbo"] == delay && s["mua"] == 0);
        // Nothing is tried during the delay, not even the right password, and nothing is counted.
        const uint32_t failures = d.limiter.failures(kUuid.data());
        assert(login(d, kOld, a.verifier, a.token, kAcm) == kFvWait);
        assert(login(d, kWrong, a.verifier, a.token) == kFvWait);
        assert(call(d, kFvRewrapVerifier, request({{}, kOld, a.verifier, kUuid, kNew})) == kFvWait);
        assert(call(d, kFvNewToken, request({{}, kOld, a.verifier, kTokenUuid})) == kFvWait);
        assert(d.limiter.failures(kUuid.data()) == failures);
        assert(login(d, kNew, other.verifier, other.token) == kFvOk);  // other accounts are not held up
        d.now += delay - 1;
        assert(login(d, kOld, a.verifier, a.token) == kFvWait && state(d, a.verifier)["sb"] == 1);
        d.now += 1;
    }
    assert(login(d, kOld, a.verifier, a.token) == kFvOk);
    assert(state(d, a.verifier)["sfa"] == 0 && login(d, kWrong, a.verifier, a.token) == kFvDenied);
    assert(state(d, a.verifier)["sfa"] == 1 && state(d, a.verifier)["sb"] == 0);

    // More accounts than slots: the one with the most failures is kept.
    FvLimiter table = {};
    uint8_t id[16] = {99};
    for (uint32_t i = 0; i < kFvFreeFailures; ++i) table.failed(id, 5);
    for (uint8_t i = 1; i < 60; ++i) {
        const uint8_t extra[16] = {i};
        table.failed(extra, 5);
        assert(table.failures(extra) == 1);
    }
    assert(table.failures(id) == kFvFreeFailures && table.remaining(id, 5) == 30);
}

static void testState() {
    Device d;
    const Account a = makeAccount(d);
    const auto verifier = state(d, a.verifier), token = state(d, a.token);
    assert(verifier.size() == 14 && token.size() == 14);
    assert(verifier.at("f") == 1u << 12);  // an owner of the volume
    assert(token.at("f") == 0);            // bit 27 would mean unbound
    assert(token.at("kt") == 1 && verifier.at("kt") == 2);  // libaks refuses a token of any other kind
    assert(call(d, kFvBlobState, request({{}, kUuid})) == kFvBadArgument);
    assert(call(d, kFvBlobState, request({{}, {}})) == kFvBadArgument);
    FvReply size;
    assert(handleFv(d.ops(), kFvBlobSize, kFvSizeVerifier, {}, size) == kFvOk && size.scalar == kVerifierBytes);
    assert(handleFv(d.ops(), kFvBlobSize, kFvSizeToken, {}, size) == kFvOk && size.scalar == kTokenBytes);
    assert(handleFv(d.ops(), kFvBlobSize, 0, {}, size) == kFvUnsupported);
}

// The scalars as libaks of 26C5035r stores them before the call.
static void testScalars() {
    const uint64_t address = 0x16f000000, length = 0x130, options = 2;
    const struct {
        uint32_t selector;
        std::vector<uint64_t> scalars;
    } calls[] = {
        {kFvNewToken, {address, length}},
        {kFvVerify, {address, length, options}},
        {kFvNewVerifier, {options, address, length}},
        {kFvRewrapVerifier, {address, length}},
        {kFvProtection, {kFvBindToken, 0, address, length}},
    };
    for (const auto &c : calls) {
        assert(fvRequestByAddress(c.selector) && fvScalarCount(c.selector) == c.scalars.size());
        const uint32_t at = fvAddressScalar(c.selector);
        assert(at + 1 < c.scalars.size() && c.scalars[at] == address && c.scalars[at + 1] == length);
    }
    assert(!fvRequestByAddress(kFvBlobSize) && fvScalarCount(kFvBlobSize) == 1);
    assert(!fvRequestByAddress(kFvBlobState) && fvScalarCount(kFvBlobState) == 0);
}

static void testMalformedRequests() {
    Device store;
    const Buffer uuid(16, 1), password = text("p");
    const Buffer good = request({{}, password, uuid});
    assert(call(store, kFvNewVerifier, good) == kFvOk);
    for (size_t n = 0; n < good.size(); ++n)
        assert(call(store, kFvNewVerifier, Buffer(good.begin(), good.begin() + n)) == kFvBadArgument);
    Buffer trailing = good;
    trailing.push_back(0);
    assert(call(store, kFvNewVerifier, trailing) == kFvBadArgument);
    assert(call(store, kFvNewVerifier, request({{}, password, uuid, {}})) == kFvBadArgument);
    assert(call(store, kFvNewVerifier, request({{}, password, Buffer(15)})) == kFvBadArgument);
    assert(call(store, kFvNewVerifier, request({{}, Buffer(kFvMaxPassword, 'x'), uuid})) == kFvOk);
    assert(call(store, kFvNewVerifier, request({{}, Buffer(kFvMaxPassword + 1, 'x'), uuid})) == kFvBadArgument);
    assert(call(store, kFvNewVerifier, {0x30, 0x80, 0, 0}) == kFvBadArgument);           // indefinite length
    assert(call(store, kFvNewVerifier, {0x30, 0x84, 0xff, 0xff, 0xff, 0xff}) == kFvBadArgument);
    assert(call(store, 42, good) == kFvUnsupported);
}

// Every truncation and every single damaged length or tag byte of a login is refused.
static void testMalformedLogin() {
    Device d;
    const Account a = makeAccount(d);
    const Buffer good = request({{}, kOld, a.verifier, a.token, kAcm});
    assert(call(d, kFvVerify, good) == kFvOk);
    for (size_t n = 0; n < good.size(); ++n)
        assert(call(d, kFvVerify, Buffer(good.begin(), good.begin() + n)) == kFvBadArgument);
    const size_t headers[] = {0, 1, 2, 3, 4, 5, 6, 7 + kOld.size(), 8 + kOld.size()};
    for (size_t at : headers) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            Buffer damaged = good;
            damaged[at] ^= uint8_t(1u << bit);
            assert(call(d, kFvVerify, damaged) != kFvOk);
        }
    }
    assert(call(d, kFvVerify, request({{}, kOld, a.verifier, a.token})) == kFvBadArgument);
    assert(call(d, kFvVerify, request({{}, Buffer(kFvMaxPassword + 1, 'x'), a.verifier, a.token, kAcm})) ==
           kFvBadArgument);
}

static void testBootArguments() {
    assert(fvEnabled(false, 0, 1));   // no aks-fv: on
    assert(fvEnabled(true, 1, 1));    // aks-fv or aks-fv=1
    assert(fvEnabled(true, 2, 1));
    assert(!fvEnabled(true, 0, 1));   // aks-fv=0: off
    assert(!fvEnabled(false, 0, 0));  // no acm_fastsim
    assert(!fvEnabled(true, 1, 0));
    assert(!fvEnabled(false, 0, 2));
}

// The caller needs com.apple.keystore.filevault and nothing else, as in AppleSEPKeyStore's handle_filevault: coreautha
// draws the password dialogs as the logged-in user and holds it (codesign -d --entitlements on macOS 27.3).
static void testCallers() {
    struct Program { uint32_t uid; std::vector<std::string> rights; bool allowed; };
    const Program programs[] = {
        {0, {"com.apple.keystore.domain.select", "com.apple.keystore.filevault"}, true},   // opendirectoryd
        {501, {"com.apple.keystore.device", "com.apple.keystore.device.verify", "com.apple.keystore.filevault"}, true},
        {0, {"com.apple.keystore.config.set", "com.apple.keystore.device"}, false},         // loginwindow
        {0, {}, false},                                                                      // sysadminctl, any root tool
        {501, {}, false},                                                                    // any app
    };
    for (const Program &p : programs) {
        std::vector<std::string> asked;
        const bool allowed = fvCallerAllowed([&](const char *name) {
            asked.push_back(name);
            for (const std::string &r : p.rights) {
                if (r == name) return true;
            }
            return false;
        });
        assert(allowed == p.allowed && asked == std::vector<std::string>{"com.apple.keystore.filevault"});
    }
}

int main() {
    testBootArguments();
    testCallers();
    testCrypto();
    testPasswords();
    testDamagedVerifier();
    testToken();
    testAuthorization();
    testLimiter();
    testState();
    testScalars();
    testMalformedRequests();
    testMalformedLogin();
    std::puts("PASS: fv_credential_host_test (boot args, callers, crypto, passwords, token, ACM packets, delays, state, "
              "scalars)");
}
