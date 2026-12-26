// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which caller may send which command to opd-unlockd, and which commands need OPDUnlockPlugin.bundle.
//
// Compiled into opd-unlockd and tests/unlock_host_test.cpp.

#pragma once

#include <cstdint>
#include <string>

#include "OPDPeerTrust.h"

namespace opd_unlock {

enum : uint8_t {
    kFromRoot          = 1u << 0,
    kFromHelper        = 1u << 1, // SecurityAgent helper, which runs the plugin
    kFromControlCenter = 1u << 2,
    kFromOthers        = 1u << 3,
    kFromTrusted       = kFromRoot | kFromHelper | kFromControlCenter,
    kFromAnyone        = kFromTrusted | kFromOthers,
};

struct ServiceCommand {
    const char *name;
    uint8_t     from;
    bool        needsPlugin;
};

// Commands open to anyone change nothing, or check a password, PIN or pattern themselves; confirm_control_center also
// checks the signature of its caller. set_prefs only moves things around on the lock screen. disable_authdb and
// remove_plugin take the PIN lock screen away: the control centre needs the macOS password for them as well.
static constexpr ServiceCommand kServiceCommands[] = {
    {"status", kFromAnyone, false},
    {"get_display_state", kFromAnyone, false},
    {"sync_display_state", kFromTrusted, false},
    {"set_power_prefs", kFromTrusted, false},
    {"set_idle_display_enable", kFromRoot | kFromControlCenter, false},
    {"claim_idle_lock", kFromControlCenter, false},
    {"sync_login_password", kFromTrusted, false},
    {"turn_off_autologin", kFromRoot | kFromControlCenter, false},
    {"confirm_control_center", kFromAnyone, false},
    {"install_plugin", kFromRoot | kFromControlCenter, false},
    {"remove_plugin", kFromRoot | kFromControlCenter, false},
    {"disable_authdb", kFromRoot | kFromControlCenter, false},
    {"enable_authdb", kFromAnyone, true},
    {"setup_pin", kFromAnyone, true},
    {"setup_pattern", kFromAnyone, true},
    {"set_prefs", kFromAnyone, false},
    {"reset_lockout", kFromAnyone, false},
    // The helper can still be running the plugin while it is being removed, so its commands do not depend on it.
    {"apply_kernel_rot", kFromRoot | kFromHelper, false},
    {"touch_acquire", kFromRoot | kFromHelper, false},
    {"touch_release", kFromRoot | kFromHelper, false},
    {"try_boot_autologin", kFromHelper, false},
    {"verify_pin", kFromAnyone, false},
    {"verify_pattern", kFromAnyone, false},
    {"verify_native", kFromAnyone, false},
};

inline uint8_t callerBit(PeerRole role) {
    switch (role) {
    case PeerRole::Root: return kFromRoot;
    case PeerRole::SecurityAgentHelper: return kFromHelper;
    case PeerRole::ControlCenter: return kFromControlCenter;
    case PeerRole::None: break;
    }
    return kFromOthers;
}

// The commands that take the PIN lock screen away: disable_authdb, and remove_plugin, which switches it off first.
inline bool takesLockScreenAway(const std::string &cmd) { return cmd == "disable_authdb" || cmd == "remove_plugin"; }

// Taking the PIN lock screen away, as switching it on, needs the password of the user from all but root.
inline bool mayTakeLockScreenAway(PeerRole role, bool passwordOk) {
    return role == PeerRole::Root || (role == PeerRole::ControlCenter && passwordOk);
}

// The error code for a command that is not carried out, or nullptr.
inline const char *commandRefusal(const std::string &cmd, PeerRole role, bool pluginInstalled) {
    for (const ServiceCommand &c : kServiceCommands) {
        if (cmd != c.name) continue;
        if (!(c.from & callerBit(role))) return "unauthorized";
        return c.needsPlugin && !pluginInstalled ? "plugin_missing" : nullptr;
    }
    return "unknown_cmd";
}

} // namespace opd_unlock
