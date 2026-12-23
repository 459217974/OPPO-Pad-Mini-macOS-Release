// SPDX-License-Identifier: BSD-2-Clause-Patent
// Local account name lookup shared by opd-unlockd, opd-unlock-ctl and OPDUnlockPlugin.
//
// The owner chooses the administrator's short name when the Data volume is built (prepare_runtime_inputs.py
// build-data-seed --user), so no component may assume a fixed name. libc only, no Apple frameworks:
// tests/unlock_host_test.cpp drives the pure selection rules directly.

#pragma once

#include <pwd.h>
#include <sys/types.h>
#include <cstdint>
#include <string>
#include <vector>

namespace opd_unlock {

struct LocalAccount {
    std::string name;
    uint32_t    uid = 0;
};

static constexpr uint32_t kFirstUserUid = 501u;
static constexpr uint32_t kLastUserUid  = 65533u;

// The account the tablet belongs to: the automatic-login user when it still exists, else the lowest user uid.
inline std::string pickOwnerAccount(const std::vector<LocalAccount> &accounts, const std::string &autoLoginUser) {
    const LocalAccount *best = nullptr;
    for (const LocalAccount &a : accounts) {
        if (a.uid < kFirstUserUid || a.uid > kLastUserUid || a.name.empty() || a.name[0] == '_') continue;
        if (!autoLoginUser.empty() && a.name == autoLoginUser) return a.name;
        if (!best || a.uid < best->uid) best = &a;
    }
    return best ? best->name : std::string();
}

inline std::vector<LocalAccount> listLocalAccounts() {
    std::vector<LocalAccount> out;
    setpwent();
    while (const struct passwd *pw = getpwent()) {
        if (pw->pw_name) out.push_back({pw->pw_name, static_cast<uint32_t>(pw->pw_uid)});
    }
    endpwent();
    return out;
}

inline std::string ownerAccountName(const std::string &autoLoginUser = std::string()) {
    return pickOwnerAccount(listLocalAccounts(), autoLoginUser);
}

}  // namespace opd_unlock
