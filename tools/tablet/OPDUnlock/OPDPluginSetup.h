// SPDX-License-Identifier: BSD-2-Clause-Patent
// Order of the steps that add or remove OPDUnlockPlugin.bundle, the optional PIN and pattern lock screen.
//
// macOS cannot log anyone in while system.login.console names a plugin that is not there. Every step below therefore
// leaves either no reference to the plugin or a complete plugin, also when it fails or when the tablet loses power.
//
// Compiled into opd-unlockd, opd-unlock-ctl and tests/unlock_host_test.cpp.

#pragma once

#include <functional>
#include <string>

namespace opd_unlock {

enum class AuthDbState {
    Stock,      // neither login right names the plugin
    UsesPlugin, // at least one of them does
    Unknown,    // could not be read; never treated as Stock
};

struct PluginSteps {
    using Step = std::function<bool(std::string &err)>;

    Step                         stage;         // copy the packaged plugin aside and verify it
    Step                         publish;       // swap the verified copy into place in one rename
    std::function<void()>        discardStaged; // drop whatever stage or publish left aside
    std::function<bool()>        isInstalled;
    std::function<AuthDbState()> readAuthDb;
    Step                         restoreAuthDb; // write the stock login rights back
    Step                         retire;        // take the plugin out of place in one rename; fine when there is none
    Step                         forgetSecrets; // delete the stored PIN and pattern
};

// Also replaces an installed plugin. The login rights are not touched: turning the lock screen on is a separate step.
inline bool installPlugin(const PluginSteps &s, std::string &err) {
    const bool ok = s.stage(err) && s.publish(err);
    s.discardStaged();
    return ok;
}

// Makes sure that no login right names the plugin.
inline bool detachAuthDb(const PluginSteps &s, std::string &err) {
    AuthDbState state = s.readAuthDb();
    if (state == AuthDbState::UsesPlugin) {
        if (!s.restoreAuthDb(err)) return false;
        state = s.readAuthDb();
    }
    if (state == AuthDbState::Stock) return true;
    err = state == AuthDbState::Unknown ? "the login rights could not be read"
                                        : "the login rights still name the plugin after the restore";
    return false;
}

inline bool removePlugin(const PluginSteps &s, std::string &err) {
    if (!detachAuthDb(s, err)) return false;
    if (!s.retire(err)) return false;
    return s.forgetSecrets(err);
}

// For a plugin that was deleted by hand. False means that the state is not known to be safe and has to be tried again.
inline bool repairLogin(const PluginSteps &s, std::string &err) {
    return s.isInstalled() || detachAuthDb(s, err);
}

} // namespace opd_unlock
