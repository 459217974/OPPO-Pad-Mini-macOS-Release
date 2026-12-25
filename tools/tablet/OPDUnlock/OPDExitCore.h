// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which programs opd-exit ends while the tablet shuts down, and when. System is the running macOS in opd-exit.cpp and a
// made-up one in tests/exit_host_test.cpp.
#pragma once
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace opd_exit {

struct Target {
    const char *path; // the whole path of the executable
    bool fileSystem;  // keeps the data of a volume
};

// These do not react to SIGTERM, so launchd waits for its own SIGKILL and writes a shutdown stall report after 2 s.
constexpr Target kTargets[] = {
    { "/System/Library/DriverExtensions/com.apple.AppleUserHIDDrivers.dext/com.apple.AppleUserHIDDrivers", false },
    { "/System/Library/DriverExtensions/com.apple.DriverKit-IOUserDockChannelSerial.dext/"
      "com.apple.DriverKit-IOUserDockChannelSerial", false },
    { "/System/Library/ExtensionKit/Extensions/com.apple.fskit.msdos.appex/Contents/MacOS/com.apple.fskit.msdos", true },
    { "/System/Library/ExtensionKit/Extensions/com.apple.fskit.exfat.appex/Contents/MacOS/com.apple.fskit.exfat", true },
};

inline const Target *findTarget(const std::string &path) {
    for (const Target &t : kTargets) {
        if (path == t.path) return &t;
    }
    return nullptr;
}

// Matched by file name alone: taking another program for the desktop only means that nothing is ended.
inline bool isDesktop(const std::string &path) {
    static const std::string name = "/WindowServer";
    return path.size() >= name.size() && path.compare(path.size() - name.size(), name.size(), name) == 0;
}

struct Process {
    int pid;
    std::string path;
};

enum class Volume { none, writable, unknown };

struct Result {
    bool desktopGone = false;
    int waitedMs = 0;
    std::vector<Process> ended, kept, refused;
};

constexpr int kDesktopWaitMs = 1500, kStepMs = 100, kRounds = 3;

inline void addOnce(std::vector<Process> &list, const Process &p) {
    if (std::none_of(list.begin(), list.end(), [&](const Process &q) { return q.pid == p.pid; })) list.push_back(p);
}

// Called once launchd has asked opd-exit to end. That also happens when the job is updated or removed; then the desktop
// stays and nothing else is ended.
template <class System> Result finish(System &sys) {
    Result r;
    std::vector<Process> running;
    for (;;) {
        if (!sys.processes(running) || running.empty()) return r;
        if (std::none_of(running.begin(), running.end(), [](const Process &p) { return isDesktop(p.path); })) break;
        if (r.waitedMs >= kDesktopWaitMs) return r;
        sys.sleepMs(kStepMs);
        r.waitedMs += kStepMs;
    }
    r.desktopGone = true;

    bool volumesAnswer = true; // asking again after no answer would only wait again
    for (int round = 0; round < kRounds; ++round) {
        bool ended = false;
        for (const Process &p : running) {
            const Target *t = findTarget(p.path);
            if (!t) continue;
            if (t->fileSystem) {
                const Volume v = volumesAnswer ? sys.volume(p.pid) : Volume::unknown;
                if (v == Volume::unknown) volumesAnswer = false;
                if (v != Volume::none) {
                    addOnce(r.kept, p);
                    continue;
                }
            }
            // The number may belong to another program by now.
            if (sys.path(p.pid) != t->path) continue;
            if (sys.end(p.pid)) {
                addOnce(r.ended, p);
                ended = true;
            } else {
                addOnce(r.refused, p);
            }
        }
        if (!ended || round + 1 == kRounds) break;
        sys.sleepMs(kStepMs);
        if (!sys.processes(running)) break;
    }
    return r;
}

inline std::string describe(const Result &r) {
    std::string s = r.desktopGone ? "desktop gone" : "desktop still there";
    s += " after " + std::to_string(r.waitedMs) + " ms";
    const auto add = [&s](const char *what, const std::vector<Process> &list) {
        if (list.empty()) return;
        s += std::string("; ") + what + ":";
        for (const Process &p : list) s += " " + p.path.substr(p.path.rfind('/') + 1) + "[" + std::to_string(p.pid) + "]";
    };
    add("ended", r.ended);
    add("kept", r.kept);
    add("refused", r.refused);
    return s;
}

} // namespace opd_exit
