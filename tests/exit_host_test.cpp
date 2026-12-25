// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test for OPDExitCore.h: which programs opd-exit ends when launchd asks it to end. On macOS it also runs the
// system calls of opd-exit.cpp, without ending any program.
#include <cassert>
#include <cstdio>
#include <functional>
#include <map>

#ifdef __APPLE__
#define main opdExitMain
#include "../tools/tablet/OPDUnlock/opd-exit.cpp"
#undef main
#else
#include "../tools/tablet/OPDUnlock/OPDExitCore.h"
#endif

using namespace opd_exit;

namespace {

const std::string kHid = kTargets[0].path, kDock = kTargets[1].path, kMsdos = kTargets[2].path, kExfat = kTargets[3].path;
const char kDesktop[] = "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer";

struct FakeSystem {
    std::map<int, std::string> live;
    std::map<int, Volume> volumes;
    std::map<int, std::string> replaced; // the number has another owner by the time it is looked at again
    bool listFails = false, endFails = false, survives = false;
    int desktopLeavesAt = 0, now = 0, asked = 0;
    std::vector<int> killed;

    bool processes(std::vector<Process> &out) {
        out.clear();
        if (now >= desktopLeavesAt) live.erase(1000);
        for (const auto &p : live) out.push_back({ p.first, p.second });
        return !listFails;
    }
    std::string path(int pid) {
        const auto r = replaced.find(pid);
        if (r != replaced.end()) return r->second;
        const auto p = live.find(pid);
        return p == live.end() ? "" : p->second;
    }
    Volume volume(int pid) {
        ++asked;
        const auto v = volumes.find(pid);
        return v == volumes.end() ? Volume::none : v->second;
    }
    bool end(int pid) {
        if (endFails) return false;
        killed.push_back(pid);
        if (!survives) live.erase(pid);
        return true;
    }
    void sleepMs(int ms) { now += ms; }
};

FakeSystem tablet() {
    FakeSystem s;
    s.live = { { 80, "/usr/libexec/fskitd" }, { 101, kHid }, { 102, kDock }, { 201, kMsdos }, { 202, kExfat }, { 1000, kDesktop } };
    return s;
}

void testShutdown() {
    FakeSystem s = tablet();
    s.desktopLeavesAt = 300;
    const Result r = finish(s);
    assert(r.desktopGone && r.waitedMs == 300);
    assert((s.killed == std::vector<int>{ 101, 102, 201, 202 }));
    assert(s.live.size() == 1 && s.live.count(80));
    assert(describe(r).find("ended: com.apple.AppleUserHIDDrivers[101]") != std::string::npos);
}

void testDesktopStays() {
    FakeSystem s = tablet();
    s.desktopLeavesAt = 1 << 30;
    const Result r = finish(s);
    assert(!r.desktopGone && r.waitedMs == kDesktopWaitMs && s.killed.empty() && s.asked == 0);
}

void testNoProcessList() {
    FakeSystem s = tablet();
    s.listFails = true;
    assert(!finish(s).desktopGone && s.killed.empty());
    FakeSystem empty;
    assert(!finish(empty).desktopGone);
}

void testVolumes() {
    FakeSystem s = tablet();
    s.volumes[201] = Volume::writable;
    Result r = finish(s);
    assert((s.killed == std::vector<int>{ 101, 102, 202 }));
    assert(r.kept.size() == 1 && r.kept[0].pid == 201);

    // No answer: every file system helper stays, and the question is not repeated.
    s = tablet();
    s.volumes[201] = Volume::unknown;
    r = finish(s);
    assert((s.killed == std::vector<int>{ 101, 102 }));
    assert(r.kept.size() == 2 && s.asked == 1);
}

void testOnlyWholePaths() {
    FakeSystem s;
    s.live = { { 11, "/tmp" + kHid }, { 12, kHid + ".old" }, { 13, "/bin/com.apple.fskit.msdos" },
               { 14, "/System/Library/DriverExtensions/AppleCentauriControl.dext/AppleCentauriControl" } };
    assert(finish(s).desktopGone && s.killed.empty());

    s = tablet();
    s.replaced[101] = "/usr/libexec/logd";
    s.replaced[102] = "";
    finish(s);
    assert((s.killed == std::vector<int>{ 201, 202 }));
}

void testRoundsAreLimited() {
    FakeSystem s = tablet();
    s.survives = true;
    Result r = finish(s);
    assert(s.killed.size() == 4u * kRounds && r.ended.size() == 4 && s.now == (kRounds - 1) * kStepMs);

    s = tablet();
    s.endFails = true;
    r = finish(s);
    assert(r.ended.empty() && r.refused.size() == 4 && s.now == 0);
}

#ifdef __APPLE__
// Runs in a child process with only /dev/null open. Returns 0, or the number of the check that failed.
int checkOpenDisk() {
    const int null = open("/dev/null", O_RDWR);
    if (null < 0) return 1;
    for (int fd = 0; fd < 3; ++fd)
        if (dup2(null, fd) != fd) return 1;
    for (int fd = 3; fd < getdtablesize(); ++fd) close(fd);

    if (openDisk(getpid()) != Volume::none) return 2;
    const int device = open("/dev/zero", O_RDWR); // stands in for a disk
    if (device < 0 || openDisk(getpid()) != Volume::writable) return 3;
    close(device);
    const int readOnly = open("/dev/zero", O_RDONLY);
    if (readOnly < 0 || openDisk(getpid()) != Volume::none) return 4;
    close(readOnly);

    // The answer reaches the parent; a USB stick in the computer running the test makes it writable for every program.
    MacSystem sys;
    return sys.volume(getpid()) == mountedVolumes() ? 0 : 5;
}

void testMacSystem(const char *self) {
    MacSystem sys;
    std::vector<Process> running;
    assert(sys.processes(running) && !running.empty());
    const std::string own = sys.path(getpid());
    assert(!own.empty() && own.substr(own.rfind('/')) == std::string(self).substr(std::string(self).rfind('/')));
    assert(sys.path(999999999).empty());

    // Whatever starts the test may hand it a terminal, which is a writable device too: ask about a child without one.
    fflush(nullptr);
    const pid_t child = fork();
    if (child == 0) _exit(checkOpenDisk());
    int status = 0;
    assert(child > 0 && waitpid(child, &status, 0) == child);
    if (status != 0) fprintf(stderr, "checkOpenDisk: wait status 0x%x, exit code %d\n", status, WEXITSTATUS(status));
    assert(status == 0);
    assert(openDisk(999999999) == Volume::unknown);

    assert(answerWithin(200, [] { usleep(30 * 1000 * 1000); return Volume::none; }) == Volume::unknown);
}
#endif

} // namespace

int main(int, char **argv) {
    testShutdown();
    testDesktopStays();
    testNoProcessList();
    testVolumes();
    testOnlyWholePaths();
    testRoundsAreLimited();
#ifdef __APPLE__
    testMacSystem(argv[0]);
#else
    (void)argv;
#endif
    puts("PASS: opd-exit ends only its own targets, once the desktop is gone, and leaves writable volumes alone");
    return 0;
}
