// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C macOS host test for the request handling of opd-unlockd, compiled from its own source: every command is checked
// against OPDServiceCommands.h, and what does not belong to the PIN lock screen is carried out without the plugin.
//
// The Mac has no OPDUnlock and the test does not run as root, so a request that gets past the checks ends at the first
// thing it needs from the tablet. Requests are incomplete where they would otherwise change something.

#define main opd_unlockd_main
#include "../tools/tablet/OPDUnlock/opd-unlockd.mm"
#undef main

#include <cassert>
#include <cstdio>

static PeerInfo peerWith(PeerRole role) {
    PeerInfo p;
    p.uid = getuid();
    setRole(p, role);
    return p;
}

static std::string errorOf(const std::string &request, PeerRole role) {
    const std::string answer = handleRequest(request, peerWith(role));
    std::string error;
    (void)json_detail::findJsonString(answer, "error", error);
    return error;
}

static std::string ask(const char *cmd, PeerRole role) {
    return errorOf(std::string("{\"cmd\":\"") + cmd + "\"}", role);
}

int main() {
    if (getuid() == 0 || access(kBaseDir, F_OK) == 0 || access(kPluginBundle, F_OK) == 0) {
        std::printf("SKIP: unlock_service_host_test needs a Mac without OPDUnlock and a normal user\n");
        return 0;
    }
    const PeerRole roles[] = {PeerRole::None, PeerRole::Root, PeerRole::SecurityAgentHelper, PeerRole::ControlCenter};
    for (const ServiceCommand &c : kServiceCommands) {
        for (const PeerRole role : roles) {
            const char *refusal = commandRefusal(c.name, role, false);
            if (refusal) assert(ask(c.name, role) == refusal);
        }
    }
    assert(ask("no_such_command", PeerRole::Root) == "unknown_cmd");
    // The screen goes off by macOS's display sleep alone; the daemon has no idle timer of its own to switch.
    assert(ask("set_idle_display_enable", PeerRole::Root) == "unknown_cmd");
    assert(ask("claim_idle_lock", PeerRole::ControlCenter) == "unknown_cmd");

    // Without the plugin these get as far as looking at their arguments.
    const PeerRole ui = PeerRole::ControlCenter;
    assert(ask("status", PeerRole::None).empty() && ask("get_display_state", PeerRole::None).empty());
    assert(handleRequest("{\"cmd\":\"status\"}", peerWith(ui)).find("\"savedSwitches\":{}") != std::string::npos);
    assert(ask("sync_display_state", ui) == "display_state_save_failed");
    assert(ask("set_power_prefs", ui) == "bad_request");
    assert(ask("sync_login_password", ui) == "bad_request");
    assert(ask("verify_native", PeerRole::None) == "bad_request");

    // Nothing is installed, removed or changed without the lock, which is out of reach here.
    for (const char *cmd : {"install_plugin", "remove_plugin", "disable_authdb"}) {
        const std::string answer = handleRequest(std::string("{\"cmd\":\"") + cmd + "\"}", peerWith(PeerRole::Root));
        std::string detail;
        assert(json_detail::findJsonString(answer, "detail", detail) && detail.rfind("setup_lock:", 0) == 0);
    }

    // The lock screen of a restored session, in the form of IOConsoleUsers.
    const auto session = [](int uid, bool console, bool locked) {
        NSMutableDictionary *d = [@{@"kCGSSessionUserIDKey": @(uid), @"kCGSSessionOnConsoleKey": @(console)} mutableCopy];
        if (locked) d[@"CGSSessionScreenIsLocked"] = @YES; // absent while unlocked
        return d;
    };
    using opd_session_agents::isLockedOnConsole;
    assert(isLockedOnConsole(@[session(501, true, true)], 501));
    assert(!isLockedOnConsole(@[session(501, true, false)], 501));
    assert(!isLockedOnConsole(@[session(501, false, true), session(502, true, false)], 501));
    assert(!isLockedOnConsole(@[session(501, false, true), session(502, true, true)], 501));
    assert(isLockedOnConsole(@[session(501, false, true), session(502, true, true)], 502));
    assert(!isLockedOnConsole(nil, 501) && !isLockedOnConsole(@{}, 501) && !isLockedOnConsole(@[@"x", @{}], 501));

    // The control center is not confirmed for a request that came over the socket.
    assert(ask("confirm_control_center", PeerRole::None) == "unauthorized");

    std::printf("PASS: unlock_service_host_test (%zu commands: callers, no plugin, setup lock, locked session)\n",
                sizeof(kServiceCommands) / sizeof(kServiceCommands[0]));
    return 0;
}
