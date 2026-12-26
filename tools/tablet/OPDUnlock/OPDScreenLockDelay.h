// SPDX-License-Identifier: BSD-2-Clause-Patent
// "Require password after display is turned off": opd-unlockd checks the password for the kernel and keeps the value.
// It also checks the password that unlocks a locked session; nothing is stored for that.
// Opd2515KeyStoreGrace.h describes the kernel side. Everything here but start() also runs in the host tests.
//
// screen_lock_delay (0600 root:wheel) has a header line and one line "uid UUID seconds" per account. The UUID keeps a
// new account that gets the uid of a deleted one from inheriting its value.
#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "Opd2515KeyStoreGraceProto.h"

namespace opd_screen_lock {

struct Entry {
    uint32_t uid;
    std::string uuid;
    uint32_t seconds;
};
using Entries = std::vector<Entry>;

constexpr char kHeader[] = "OPDScreenLockDelay 1\n";

inline bool isUuid(const std::string &s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? c != '-' : !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}

inline bool readNumber(const std::string &s, size_t &at, char end, uint32_t &out) {
    uint64_t v = 0;
    const size_t begin = at;
    while (at < s.size() && s[at] >= '0' && s[at] <= '9' && at - begin < 10) v = v * 10 + static_cast<uint64_t>(s[at++] - '0');
    if (at == begin || at >= s.size() || s[at] != end || v > opd2515_grace::kGraceNever) return false;
    ++at;
    out = static_cast<uint32_t>(v);
    return true;
}

// A file with anything unexpected in it counts as empty: the password is then needed at once.
inline bool parse(const std::string &text, Entries &out) {
    out.clear();
    size_t at = sizeof(kHeader) - 1;
    if (text.compare(0, at, kHeader) != 0) return false;
    Entries found;
    while (at < text.size()) {
        Entry e;
        if (!readNumber(text, at, ' ', e.uid) || e.uid == 0) return false;
        e.uuid = text.substr(at, 36);
        at += 36;
        if (!isUuid(e.uuid) || at >= text.size() || text[at++] != ' ' || !readNumber(text, at, '\n', e.seconds)) return false;
        for (const Entry &other : found) {
            if (other.uid == e.uid) return false;
        }
        found.push_back(e);
    }
    out = found;
    return true;
}

inline std::string serialize(const Entries &entries) {
    std::string text = kHeader;
    for (const Entry &e : entries) text += std::to_string(e.uid) + " " + e.uuid + " " + std::to_string(e.seconds) + "\n";
    return text;
}

inline Entries with(Entries entries, const Entry &changed) {
    for (Entry &e : entries) {
        if (e.uid == changed.uid) {
            e = changed;
            return entries;
        }
    }
    entries.push_back(changed);
    return entries;
}

enum class Check { right, wrong, unknown };

struct Ops {
    std::function<Check(uint32_t uid, const uint8_t *password, size_t length)> check;
    std::function<std::string(uint32_t uid)> uuid;  // empty: no such account
    std::function<Entries()> load;
    std::function<bool(const Entries &)> save;
    std::function<int32_t(uint64_t id, uint32_t answer)> answer;  // 0: the kernel took it
    std::function<bool(uint32_t uid, uint32_t seconds)> restore;
};

enum class Outcome { changed, unlocked, wrongPassword, unchecked, notSaved, tooLate };

// The value is on disk before the kernel uses it. If the kernel does not take the answer, the file goes back to what the
// kernel has.
inline Outcome handle(const opd2515_grace::GraceRequest &r, const Ops &ops) {
    using namespace opd2515_grace;
    const bool known = r.kind == kGraceChange || r.kind == kGraceUnlock;
    const Check check = !known || r.passwordLength == 0 || r.passwordLength > kGraceMaxPassword || r.uid == 0
                            ? Check::unknown : ops.check(r.uid, r.password, r.passwordLength);
    if (check != Check::right) {
        (void)ops.answer(r.id, check == Check::wrong ? kGraceWrong : kGraceUnverified);
        return check == Check::wrong ? Outcome::wrongPassword : Outcome::unchecked;
    }
    if (r.kind == kGraceUnlock) return ops.answer(r.id, kGraceVerified) == 0 ? Outcome::unlocked : Outcome::tooLate;
    const std::string uuid = ops.uuid(r.uid);
    const Entries before = ops.load();
    if (!isUuid(uuid) || !ops.save(with(before, {r.uid, uuid, r.seconds}))) {
        (void)ops.answer(r.id, kGraceUnverified);
        return Outcome::notSaved;
    }
    if (ops.answer(r.id, kGraceVerified) == 0) return Outcome::changed;
    (void)ops.save(before);
    return Outcome::tooLate;
}

// A kernel without locked sessions does not know the selector for all requests, and still hands out changes.
inline uint32_t nextTakeSelector(uint32_t selector, int32_t error, int32_t unsupported) {
    using namespace opd2515_grace;
    return selector == kSelGraceTakeAny && error == unsupported ? kSelGraceTake : 0;
}

inline size_t restoreAll(const Ops &ops) {
    size_t restored = 0;
    for (const Entry &e : ops.load()) {
        if (ops.uuid(e.uid) == e.uuid && ops.restore(e.uid, e.seconds)) ++restored;
    }
    return restored;
}

void start();

} // namespace opd_screen_lock
