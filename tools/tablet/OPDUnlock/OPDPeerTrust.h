// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure decision about who is calling opd-unlockd. The Security framework calls live in OPDPeerIdentity.h.
//
// Compiled into opd-unlockd and tests/unlock_host_test.cpp.

#pragma once

#include <cctype>
#include <cstdint>
#include <functional>
#include <string>

namespace opd_unlock {

static constexpr const char *kControlCenterId = "org.unixnu.OPDTouchControl";
static constexpr const char *kPluginId        = "org.unixnu.OPDUnlockPlugin";

// com.apple.security.agent.login.plist starts the SecurityAgent of the login window as _securityagent. Its helpers, which
// run non-privileged mechanisms such as OPDUnlockPlugin, are XPC services inside it and run as the same user.
static constexpr uint32_t kSecurityAgentUid = 92u;
static constexpr const char *kSecurityAgentHelperRequirement =
    "anchor apple and (identifier \"com.apple.SecurityAgentHelper.arm64\" or "
    "identifier \"com.apple.SecurityAgentHelper.x86_64\")";

inline bool isTeamId(const std::string &s) {
    if (s.size() != 10u) return false;
    for (char c : s) {
        if (!(c >= '0' && c <= '9') && !(c >= 'A' && c <= 'Z')) return false;
    }
    return true;
}

inline bool isCdHash(const std::string &s) {
    if (s.size() != 40u) return false;
    for (char c : s) {
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return false;
    }
    return true;
}

// Code with this identifier, signed by this Apple-issued team.
inline std::string teamRequirement(const char *identifier, const std::string &team) {
    if (!isTeamId(team)) return "";
    return std::string("identifier \"") + identifier +
           "\" and anchor apple generic and certificate leaf[subject.OU] = \"" + team + "\"";
}

// What the control center has to satisfy. `team` is the one opd-unlockd itself is signed with. An ad-hoc signature
// names no signer, so a self-built opd-unlockd accepts only the exact build (`confirmedCdHash`) the user confirmed with
// an administrator's password. Empty when no control center can be accepted.
inline std::string controlCenterRequirement(const std::string &team, const std::string &confirmedCdHash) {
    if (!team.empty()) return teamRequirement(kControlCenterId, team);
    if (!isCdHash(confirmedCdHash)) return "";
    return std::string("identifier \"") + kControlCenterId + "\" and cdhash H\"" + confirmedCdHash + "\"";
}

enum class PeerRole { None, Root, SecurityAgentHelper, ControlCenter };

struct PeerFacts {
    uint32_t uid = 65534u; // effective user: of the message, or of the process that connected to the socket
    bool     namedByMessage = false; // the kernel attached the sender to this very request
};

// `satisfies(requirement, needsLibraryValidation)` checks the running code of the caller.
//
// The kernel attaches the sender to every XPC message. For a Unix socket it only knows which process used the other end
// last. That process need not have written the request: descriptors are shared with and inherited by other programs, and
// a program can start another one after writing. The control center is therefore only recognized over XPC.
//
// On the socket the user has to rule this out. Root may do everything anyway, and only macOS starts processes as
// _securityagent, so there the signature tells the helpers apart from other parts of macOS.
//
// Library validation keeps other code from being loaded into the control center through DYLD_INSERT_LIBRARIES.
inline PeerRole classifyPeer(const PeerFacts &peer,
                             const std::string &controlCenterReq,
                             const std::function<bool(const std::string &, bool)> &satisfies) {
    if (peer.uid == 0u) return PeerRole::Root;
    if (peer.uid == kSecurityAgentUid) {
        return satisfies(kSecurityAgentHelperRequirement, false) ? PeerRole::SecurityAgentHelper : PeerRole::None;
    }
    if (!peer.namedByMessage || controlCenterReq.empty()) return PeerRole::None;
    return satisfies(controlCenterReq, true) ? PeerRole::ControlCenter : PeerRole::None;
}

} // namespace opd_unlock
