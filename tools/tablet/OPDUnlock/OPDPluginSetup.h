// SPDX-License-Identifier: BSD-2-Clause-Patent
// Order of the steps that add or remove OPDUnlockPlugin.bundle, the optional PIN and pattern lock screen.
//
// macOS cannot log anyone in while system.login.console names a plugin that is not there. Every step below therefore
// leaves either no reference to the plugin or a complete plugin, also when it fails or when the tablet loses power. For
// the latter, each step is on the disk before the next one relies on it.
//
// Errors read "code: explanation". The control center has a text for each code (opdUnlockReasonText); the explanation is
// for the log and opd-unlock-ctl.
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

// Any mention of the plugin counts, in either right. `read` gives the text of one right.
inline AuthDbState authDbStateFrom(const std::function<bool(const char *right, std::string &xml)> &read) {
    bool named = false;
    for (const char *right : {"system.login.console", "system.login.screensaver"}) {
        std::string xml;
        if (!read(right, xml) || xml.find("<plist") == std::string::npos) return AuthDbState::Unknown;
        named = named || xml.find("OPDUnlockPlugin:") != std::string::npos;
    }
    return named ? AuthDbState::UsesPlugin : AuthDbState::Stock;
}

enum class PluginHealth {
    Missing,
    Good,    // complete, and its signature is intact
    Damaged, // files are missing, or do not match the signature
    Unknown, // could not be checked; never treated as Damaged, which would turn a working lock screen off
};

struct PluginSteps {
    using Step = std::function<bool(std::string &err)>;

    Step                          stage;         // copy the packaged plugin aside, write it to the disk and verify it
    Step                          publish;       // swap the verified copy into place in one rename
    std::function<void()>         discardStaged; // drop whatever stage or publish left aside
    std::function<PluginHealth()> health;        // of the plugin in place
    std::function<AuthDbState()>  readAuthDb;
    Step                          restoreAuthDb; // write the stock login rights back
    Step                          persistAuthDb; // wait until the login rights are on the disk
    Step                          retire;        // take the plugin out of place in one rename; fine when there is none
    Step                          forgetSecrets; // delete the stored PIN and pattern
};

// Also replaces an installed plugin. The login rights are not touched: turning the lock screen on is a separate step.
inline bool installPlugin(const PluginSteps &s, std::string &err) {
    const bool ok = s.stage(err) && s.publish(err);
    s.discardStaged();
    return ok;
}

// Makes sure that no login right names the plugin, now and after a power loss.
inline bool detachAuthDb(const PluginSteps &s, std::string &err) {
    AuthDbState state = s.readAuthDb();
    if (state == AuthDbState::UsesPlugin) {
        if (!s.restoreAuthDb(err)) return false;
        state = s.readAuthDb();
    }
    if (state == AuthDbState::Stock) return s.persistAuthDb(err);
    err = state == AuthDbState::Unknown ? "rights_unreadable: the login rights could not be read"
                                        : "rights_unchanged: the login rights still name the plugin after the restore";
    return false;
}

inline bool removePlugin(const PluginSteps &s, std::string &err) {
    if (!detachAuthDb(s, err)) return false;
    if (!s.retire(err)) return false;
    return s.forgetSecrets(err);
}

// Turning the lock screen on requires a plugin that is known to be complete.
inline bool pluginUsable(PluginHealth health, std::string &err) {
    switch (health) {
    case PluginHealth::Good: return true;
    case PluginHealth::Missing: err = "not_installed: OPDUnlockPlugin.bundle is not installed"; break;
    case PluginHealth::Damaged: err = "damaged: OPDUnlockPlugin.bundle is incomplete or its signature is broken"; break;
    case PluginHealth::Unknown: err = "not_checked: the signature of OPDUnlockPlugin.bundle could not be checked"; break;
    }
    return false;
}

// Makes login possible again when the login rights name a plugin that is gone or damaged. A damaged one is replaced by
// the packaged one, which keeps the lock screen on; otherwise the stock login window comes back.
//
// False means that the state is not known to be safe and has to be tried again. `changed` is set when the login window
// on the screen may still be waiting for the plugin as it was.
inline bool repairLogin(const PluginSteps &s, bool &changed, std::string &err) {
    const PluginHealth health = s.health();
    if (health == PluginHealth::Good) return true;
    if (health == PluginHealth::Unknown) return pluginUsable(health, err);
    const AuthDbState before = s.readAuthDb();
    if (health == PluginHealth::Damaged && before == AuthDbState::UsesPlugin && installPlugin(s, err) &&
        s.health() == PluginHealth::Good) {
        changed = true;
        return true;
    }
    const bool ok = detachAuthDb(s, err);
    if (before == AuthDbState::UsesPlugin && s.readAuthDb() == AuthDbState::Stock) changed = true;
    return ok;
}

// A restart of the login window ends the session of whoever is logged in there, so it needs the login window on screen.
inline bool shouldReloadLoginWindow(bool changed, bool consoleAtLoginWindow) {
    return changed && consoleAtLoginWindow;
}

} // namespace opd_unlock
