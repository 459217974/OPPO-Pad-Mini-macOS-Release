// SPDX-License-Identifier: BSD-2-Clause-Patent
// Starts the virtual keyboard and the control center as soon as a user session is on the console, for example when macOS
// restores a session after a restart with automatic login on. Whether the session is locked does not matter: the keyboard
// is needed wherever text can be typed.
//
// For about a minute after such a session appears, launchd keeps its gui/<uid> domain in on-demand-only mode: RunAtLoad
// and KeepAlive jobs stay "pending spawn", so nothing can type the password. `launchctl kickstart` is a demand.
// It leaves a job that is running alone, and the launch macOS does later finds the job running.
//
// This only starts two jobs that macOS has loaded for the user anyway. loginwindow still checks the password.
//
// Compiled into opd-unlockd and tests/unlock_host_test.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace opd_session_agents {

struct Agent {
    const char *label;
    const char *plist;
};

// The keyboard comes first. The control center draws the keyboard where that app is not installed.
constexpr Agent kAgents[] = {
    {"org.unixnu.opd-keyboard", "/Library/LaunchAgents/org.unixnu.opd-keyboard.plist"},
    {"org.unixnu.opd-touch-ui", "/Library/LaunchAgents/org.unixnu.opd-touch-ui.plist"},
};
constexpr size_t kAgentCount = sizeof(kAgents) / sizeof(kAgents[0]);

// Accounts below this are the login window and other parts of macOS.
constexpr uint32_t kFirstUserUid = 500;

inline std::string domain(uint32_t uid) { return "gui/" + std::to_string(uid); }

// `list` is what `launchctl print-disabled` prints: one `"label" => disabled` or `"label" => enabled` per line. A job
// that is not in it is enabled.
inline bool isDisabled(const std::string &list, const std::string &label) {
    const std::string key = "\"" + label + "\" => ";
    const size_t at = list.find(key);
    if (at == std::string::npos) return false;
    const size_t value = at + key.size();
    return list.compare(value, 8, "disabled") == 0 || list.compare(value, 4, "true") == 0;
}

// What to do after a user has come on the console. The session and the loaded jobs can follow a moment later, so it
// looks once a second for 10 s and then every 5 s until the minute is over. Then it is finished until the next time
// somebody comes on the console, whatever has happened.
class Watch {
public:
    static constexpr int kFastChecks = 10;
    static constexpr int kChecks = 20;
    static constexpr int kTries = 10;

    // `uid` is on the console now, 0 for the login window. True if a watch begins; otherwise the current one goes on.
    bool consoleChanged(uint32_t uid) {
        if (uid == uid_) return false;
        uid_ = uid;
        checks_ = 0;
        for (Job &job : jobs_) job = Job{};
        return uid_ >= kFirstUserUid;
    }

    uint32_t uid() const { return uid_; }

    // Counts one look at the session.
    void looked() { ++checks_; }

    bool wants(size_t agent) const { return !jobs_[agent].done && jobs_[agent].tries < kTries; }
    // It runs, or must not be started.
    void settle(size_t agent) { jobs_[agent].done = true; }
    void failed(size_t agent) { ++jobs_[agent].tries; }

    // Seconds until the next look, 0 for none.
    int nextDelay() const {
        if (uid_ < kFirstUserUid || checks_ >= kChecks) return 0;
        bool open = false;
        for (size_t i = 0; i < kAgentCount; ++i) open = open || wants(i);
        if (!open) return 0;
        return checks_ < kFastChecks ? 1 : 5;
    }

private:
    struct Job {
        bool done = false;
        int tries = 0;
    };
    uint32_t uid_ = 0;
    int checks_ = 0;
    Job jobs_[kAgentCount];
};

void start();

#ifdef __OBJC__
// `sessions` is IOConsoleUsers of the I/O Registry root, which WindowServer keeps up to date. True once WindowServer
// reports the session of `uid` on the console.
bool isOnConsole(id sessions, uint32_t uid);
#endif

} // namespace opd_session_agents
