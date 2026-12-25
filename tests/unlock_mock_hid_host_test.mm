// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Gate C macOS host test for OPDUnlockSystem.h HidTouchModeGuard opt-in VM Mock Bridge
// (`OPD_UNLOCK_MOCK_HID_PATH`): verifies standard spaced/reordered JSON parsing, atomic
// read/write round-trip, symlink rejection (root safety), and non-ENOENT error propagation.
// Also covers replacing /etc/kcpassword, on a file in a temporary directory.

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>

#include "../tools/tablet/OPDUnlock/OPDUnlockSystem.h"

static std::string readAll(int fd) {
    char buf[64];
    const ssize_t n = pread(fd, buf, sizeof(buf), 0);
    return std::string(buf, n > 0 ? static_cast<size_t>(n) : 0u);
}

static void testReplaceKcPassword(const std::string &dir) {
    using opd_unlock_sys::writeKcPasswordFile;
    const std::string path = dir + "/kcpassword", staged = path + ".opd-new";
    { std::ofstream(path) << "old"; std::ofstream(staged) << "left by a crash"; }
    assert(chmod(path.c_str(), 0644) == 0);
    const int old = open(path.c_str(), O_RDONLY);
    assert(old >= 0);

    // A refused password leaves the file as it is.
    assert(!writeKcPasswordFile("", path.c_str(), getuid(), getgid()));
    assert(readAll(old) == "old" && access(path.c_str(), F_OK) == 0);

    assert(writeKcPasswordFile("macos", path.c_str(), getuid(), getgid()));
    const int fd = open(path.c_str(), O_RDONLY);
    assert(readAll(fd) == std::string("\x10\xe8\x31\x4c\xa1\xbc\xdd\xea\xa3\xb9\x1f\x7d", 12));
    assert(readAll(old) == "old"); // replaced by rename, never written in place
    struct stat st = {};
    assert(fstat(fd, &st) == 0 && (st.st_mode & 07777) == 0600);
    assert(access(staged.c_str(), F_OK) != 0);
    close(fd);
    close(old);
    unlink(path.c_str());
    assert(!writeKcPasswordFile("macos", (dir + "/missing/kcpassword").c_str(), getuid(), getgid()));

    if (getuid() != 0) { // the default owner is root:wheel, so another user must fail and leave nothing behind
        assert(!writeKcPasswordFile("macos", path.c_str()));
        assert(access(path.c_str(), F_OK) != 0 && access(staged.c_str(), F_OK) != 0);
    }
}

static void testNextBootAutoLoginUser(const std::string &dir) {
    using opd_unlock_sys::getNextBootAutoLoginUser;
    const std::string addon = dir + "/user", kc = dir + "/kcpassword";
    std::string user;
    { std::ofstream(addon) << "anna\n"; }
    assert(!getNextBootAutoLoginUser(user, addon.c_str(), kc.c_str())); // turned off by the user
    { std::ofstream(kc) << "x"; }
    assert(getNextBootAutoLoginUser(user, addon.c_str(), kc.c_str()) && user == "anna");
    unlink(addon.c_str());
    assert(!getNextBootAutoLoginUser(user, addon.c_str(), kc.c_str()) && user.empty());
    unlink(kc.c_str());
}

static void testAutoLoginAddonActive(const std::string &dir) {
    using opd_unlock_sys::isAutoLoginAddonActive;
    const std::string user = dir + "/addon-user", job = dir + "/job.plist", off = dir + "/disabled.plist";
    const auto active = [&] { return isAutoLoginAddonActive(user.c_str(), job.c_str(), off.c_str()); };
    assert(!active()); // no addon
    { std::ofstream(user) << "anna\n"; }
    assert(!active());
    { std::ofstream(job) << "x"; }
    assert(active()); // launchd has no list of disabled jobs
    assert(([@{@"com.apple.ftpd": @YES} writeToFile:@(off.c_str()) atomically:YES]) && active());
    assert(([@{@"org.unixnu.autologin": @NO} writeToFile:@(off.c_str()) atomically:YES]) && active());
    assert(([@{@"org.unixnu.autologin": @YES} writeToFile:@(off.c_str()) atomically:YES]) && !active());
    for (const std::string &p : {user, job, off}) unlink(p.c_str());
}

static void testTurnOffAutoLogin() {
    std::string steps, failing;
    bool addon = true;
    opd_unlock_sys::AutoLoginAccess access;
    const auto step = [&](const char *name) {
        steps += name;
        return failing != name;
    };
    access.addonActive = [&] { return addon; };
    access.disableAddon = [&] { return step("a"); };
    access.clearUser = [&] { return step("u"); };
    access.removePassword = [&] { return step("p"); };
    const auto run = [&](const char *fail, std::string &err) {
        steps.clear();
        err.clear();
        failing = fail;
        return opd_unlock_sys::turnOffAutoLogin(err, access);
    };
    std::string err;
    assert(run("", err) && steps == "aup");
    // While the addon is still active it would bring the password it was built with back.
    assert(!run("a", err) && steps == "a" && err.rfind("autologin_addon:", 0) == 0);
    assert(!run("u", err) && err.rfind("autologin_user:", 0) == 0);
    assert(!run("p", err) && err.rfind("autologin_password:", 0) == 0);
    addon = false;
    assert(run("", err) && steps == "up");
}

int main() {
    char dirTmpl[] = "/tmp/opd-unlock-mock-XXXXXX";
    char *td = mkdtemp(dirTmpl);
    assert(td != nullptr);
    const std::string dir(td);
    const std::string mockPath = dir + "/hid.json";
    const std::string symTarget = dir + "/target.txt";
    const std::string symPath = dir + "/evil_link.json";

    // 1. Fresh missing file (ENOENT) defaults cleanly to kModeTrackpad.
    assert(setenv("OPD_UNLOCK_MOCK_HID_PATH", mockPath.c_str(), 1) == 0);
    opd_unlock_sys::HidTouchModeGuard guard;
    uint32_t mode = 99u;
    opd2515_touch::GestureConfig cfg = {};
    assert(guard.readMode(mode, &cfg));
    assert(mode == opd2515_touch::kModeTrackpad);

    // 2. Standard Python-formatted JSON with spaces & reordered keys parses accurately!
    {
        std::ofstream f(mockPath);
        f << "{ \"dyn_vol\": 0, \"rot\": 270, \"mode\": 1, \"rot_lock\": 1, \"auto_rot\": 0 }\n";
    }
    assert(guard.readMode(mode, &cfg));
    assert(mode == 1u);
    assert(cfg.displayRotation == 3u); // 270 / 90
    assert(!cfg.autoRotateEnable);
    assert(cfg.rotationLocked);
    assert(!cfg.dynamicVolumeKeys);

    // 3. Atomic writeMode + writeRotation round-trip preserves fields.
    assert(guard.writeMode(opd2515_touch::kModeTouch));
    assert(guard.writeRotation(90u, true, false, true));
    assert(guard.readMode(mode, &cfg));
    assert(mode == opd2515_touch::kModeTouch);
    assert(cfg.displayRotation == 1u);
    assert(cfg.autoRotateEnable);
    assert(!cfg.rotationLocked);
    assert(cfg.dynamicVolumeKeys);

    // 4. Root symlink safety: symlink target MUST NOT be read or overwritten!
    {
        std::ofstream tf(symTarget);
        tf << "DO_NOT_TOUCH\n";
    }
    assert(symlink(symTarget.c_str(), symPath.c_str()) == 0);
    assert(setenv("OPD_UNLOCK_MOCK_HID_PATH", symPath.c_str(), 1) == 0);
    assert(!guard.readMode(mode, &cfg));
    assert(!guard.writeMode(opd2515_touch::kModeTouch));
    {
        std::ifstream tf(symTarget);
        std::string content;
        std::getline(tf, content);
        assert(content == "DO_NOT_TOUCH");
    }

    // 5. Directory path (EISDIR, non-ENOENT) MUST fail rather than silently returning defaults.
    assert(setenv("OPD_UNLOCK_MOCK_HID_PATH", dir.c_str(), 1) == 0);
    assert(!guard.readMode(mode, &cfg));

    testReplaceKcPassword(dir);
    testNextBootAutoLoginUser(dir);
    testAutoLoginAddonActive(dir);
    testTurnOffAutoLogin();

    unsetenv("OPD_UNLOCK_MOCK_HID_PATH");
    unlink(mockPath.c_str());
    unlink(symPath.c_str());
    unlink(symTarget.c_str());
    rmdir(dir.c_str());

    std::printf("PASS: unlock_mock_hid_host_test (6/6 suites: ENOENT, spaced/reordered JSON, atomic R/W, symlink block, EISDIR, kcpassword)\n");
    return 0;
}
