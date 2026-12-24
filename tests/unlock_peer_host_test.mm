// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C macOS host test for OPDPeerIdentity.h and the plugin files in OPDUnlockSystem.h, with real sockets, processes
// and code signatures: who is recognized as the control center, and that the plugin is only ever replaced or taken away
// as a whole. The callers are copies of this program, started with a role.

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <libproc.h>
#include <map>
#include <set>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <thread>

#include "../tools/tablet/OPDUnlock/OPDUnlockSystem.h"

using namespace opd_unlock;
using namespace opd_unlock_sys;
namespace fs = std::filesystem;

extern char **environ;
static std::string gDir, gSelf;

static void run(const std::vector<std::string> &args) {
    NSMutableArray *rest = [NSMutableArray array];
    for (size_t i = 1; i < args.size(); ++i) [rest addObject:@(args[i].c_str())];
    assert(runTask(@(args[0].c_str()), rest, nil, nullptr));
}

static void sign(const std::string &path, const std::string &identifier, const std::string &options = "") {
    std::vector<std::string> args = {"/usr/bin/codesign", "--force", "--sign", "-", "--identifier", identifier};
    if (!options.empty()) args.insert(args.end(), {"--options", options});
    args.push_back(path);
    run(args);
}

// ---- Caller ----

static std::string readLine(int fd) {
    std::string line;
    char c;
    while (read(fd, &c, 1) == 1 && c != '\n') line.push_back(c);
    return line;
}

static void sendLine(int fd, const std::string &line) {
    const std::string l = line + "\n";
    assert(write(fd, l.data(), l.size()) == static_cast<ssize_t>(l.size()));
}

// "ask" follows the handshake. "exec-late" follows it and then becomes /bin/cat; "exec-early" becomes /bin/cat after
// hello and leaves the nonce to a child. "guess" sends a request without asking for a nonce and becomes /bin/cat.
// All of them stay alive until the test closes their standard input.
static int callerMain(const std::string &sock, const std::string &role) {
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, sock.c_str(), sizeof(addr.sun_path));
    assert(connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);
    const auto answer = [&] {
        std::string nonce;
        assert(json_detail::findJsonString(readLine(fd), "nonce", nonce));
        sendLine(fd, "{\"nonce\":\"" + nonce + "\",\"cmd\":\"remove_plugin\"}");
    };
    if (role == "guess") {
        sendLine(fd, "{\"nonce\":\"\",\"cmd\":\"remove_plugin\"}");
    } else {
        sendLine(fd, "{\"cmd\":\"hello\"}");
        if (role == "exec-early") {
            if (fork() == 0) {
                answer();
                (void)readLine(STDIN_FILENO);
                _exit(0);
            }
        } else {
            answer();
        }
    }
    if (role != "ask") execl("/bin/cat", "cat", nullptr);
    (void)readLine(STDIN_FILENO);
    return 0;
}

// ---- Service ----

struct Seen {
    bool        answered = false;
    std::string path;
    std::string hash; // of the running code when it satisfies the requirement asked for
    PeerRole    role = PeerRole::None;
};

static std::string pathOf(audit_token_t token) {
    char buf[PROC_PIDPATHINFO_MAXSIZE] = {};
    return proc_pidpath_audittoken(&token, buf, sizeof(buf)) > 0 ? buf : "";
}

// One connection the way opd-unlockd handles it. The token is read once the caller has become what it wants to be.
static Seen serve(const std::string &program, const char *role, const std::string &requirement, bool needsLv) {
    const std::string sock = gDir + "/s";
    unlink(sock.c_str());
    const int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, sock.c_str(), sizeof(addr.sun_path));
    assert(bind(listener, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0 && listen(listener, 1) == 0);

    int hold[2];
    assert(pipe(hold) == 0);
    fcntl(hold[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, hold[0], STDIN_FILENO);
    char *argv[] = {const_cast<char *>(program.c_str()), const_cast<char *>("--caller"),
                    const_cast<char *>(sock.c_str()), const_cast<char *>(role), nullptr};
    pid_t pid = -1;
    assert(posix_spawn(&pid, program.c_str(), &actions, nullptr, argv, environ) == 0);
    posix_spawn_file_actions_destroy(&actions);
    close(hold[0]);

    const int fd = accept(listener, nullptr, nullptr);
    assert(fd >= 0);
    PeerChallenge challenge;
    std::string req = readLine(fd), cmd;
    const auto waitForCat = [&] {
        audit_token_t t;
        for (int i = 0; i < 1000; ++i) {
            char buf[PROC_PIDPATHINFO_MAXSIZE] = {};
            if (proc_pidpath(pid, buf, sizeof(buf)) > 0 && std::string(buf) == "/bin/cat") return readPeerToken(fd, t);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };
    const std::string r = role;
    if (r == "exec-early") assert(waitForCat());
    if (json_detail::findJsonString(req, "cmd", cmd) && cmd == "hello") {
        const std::string nonce = challenge.issue(fd);
        assert(nonce.size() == 32u);
        sendLine(fd, "{\"ok\":true,\"nonce\":\"" + nonce + "\"}");
        req = readLine(fd);
    }
    if (r == "exec-late" || r == "guess") assert(waitForCat());

    Seen seen;
    audit_token_t token;
    assert(readPeerToken(fd, token));
    seen.answered = challenge.answered(req, token);
    seen.path = pathOf(token);
    seen.hash = runningCodeHash(token, requirement, needsLv);
    seen.role = classifyPeer({getuid(), seen.answered}, requirement, [&](const std::string &wanted, bool) {
        return runningCodeSatisfies(token, wanted, needsLv);
    });
    close(hold[1]);
    close(fd);
    close(listener);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return seen;
}

static std::string programAt(const std::string &relative, const std::string &identifier) {
    const std::string path = gDir + "/" + relative;
    fs::create_directories(fs::path(path).parent_path());
    fs::copy_file(gSelf, path, fs::copy_options::overwrite_existing);
    sign(path, identifier);
    return path;
}

static void testCallers() {
    // Sanitizer builds load an unsigned library, so these callers run without library validation; that check is
    // covered on files below.
    const std::string genuine = programAt("Applications/OPDTouchControl.app/Contents/MacOS/OPDTouchControl", kControlCenterId);
    const std::string hash = storedCodeHash(genuine, std::string("identifier \"") + kControlCenterId + "\"");
    assert(isCdHash(hash));
    const std::string req = controlCenterRequirement("", hash);

    Seen s = serve(genuine, "ask", req, false);
    assert(s.answered && s.hash == hash && s.role == PeerRole::ControlCenter);
    assert(serve(genuine, "ask", req, true).role == PeerRole::None); // code could be loaded into it
    assert(serve(genuine, "ask", controlCenterRequirement("ABCDE12345", ""), false).role == PeerRole::None);

    // The path of the control center says nothing about the program there, and neither does its identifier.
    const std::string other = programAt("fake/OPDTouchControl.app/Contents/MacOS/OPDTouchControl", "someone.else");
    s = serve(other, "ask", req, false);
    assert(s.path.find("/OPDTouchControl.app/") != std::string::npos && s.answered && s.role == PeerRole::None);
    const std::string rebuilt = programAt("rebuilt/OPDTouchControl.app/Contents/MacOS/OPDTouchControl", "x");
    run({"/usr/bin/codesign", "--force", "--sign", "-", "--identifier", kControlCenterId, "--options", "kill", rebuilt});
    assert(serve(rebuilt, "ask", req, false).role == PeerRole::None);

    // Callers that turn into the trusted program, here /bin/cat, once they have sent their request. The signature alone
    // would let them through.
    const std::string cat = "anchor apple and identifier \"com.apple.cat\"";
    for (const char *role : {"guess", "exec-late"}) {
        s = serve(other, role, cat, false);
        assert(s.path == "/bin/cat" && !s.hash.empty() && !s.answered && s.role == PeerRole::None);
    }
    // The program that connected is trusted by now, but a child of it speaks: the child is the one that is checked.
    s = serve(other, "exec-early", cat, false);
    assert(s.path != "/bin/cat" && s.role == PeerRole::None);
}

static std::string makePlugin(const std::string &path, const std::string &version, const std::string &identifier = kPluginId) {
    fs::remove_all(path);
    fs::create_directories(path + "/Contents/MacOS");
    fs::copy_file("/usr/bin/true", path + "/Contents/MacOS/OPDUnlockPlugin");
    std::ofstream(path + "/Contents/Info.plist")
        << "<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>OPDUnlockPlugin</string>"
           "<key>CFBundleIdentifier</key><string>" << identifier << "</string>"
           "<key>CFBundleVersion</key><string>" << version << "</string></dict></plist>";
    sign(path, identifier, "library");
    return storedCodeHash(path, "identifier \"" + identifier + "\"", true);
}

static void testPluginFiles() {
    PluginPaths p;
    p.packaged = gDir + "/base/plugin/OPDUnlockPlugin.bundle";
    p.live = gDir + "/SecurityAgentPlugins/OPDUnlockPlugin.bundle";
    p.staged = gDir + "/base/staged";
    p.retired = gDir + "/base/retired";
    p.uid = getuid();
    p.gid = getgid();
    const auto liveHash = [&] { return storedCodeHash(p.live, std::string("identifier \"") + kPluginId + "\""); };
    const PluginSteps steps = pluginSteps("", p);
    std::string err;

    assert(!installPlugin(steps, err) && steps.health() == PluginHealth::Missing); // nothing packaged
    const std::string v1 = makePlugin(p.packaged, "1");
    assert(!v1.empty() && installPlugin(steps, err) && steps.health() == PluginHealth::Good && liveHash() == v1);
    assert(!fs::exists(p.staged) && fs::exists(p.packaged));

    const std::string v2 = makePlugin(p.packaged, "2");
    assert(v2 != v1 && installPlugin(steps, err) && liveHash() == v2 && !fs::exists(p.staged));

    // A plugin that fails its check never gets into place.
    makePlugin(p.packaged, "3");
    { std::ofstream(p.packaged + "/Contents/Info.plist", std::ios::app) << " "; }
    assert(!installPlugin(steps, err) && liveHash() == v2 && !fs::exists(p.staged));
    makePlugin(p.packaged, "4", "someone.else");
    assert(!installPlugin(steps, err) && liveHash() == v2);
    makePlugin(p.packaged, "5");
    assert(!installPlugin(pluginSteps("ABCDE12345", p), err) && liveHash() == v2); // service signed by a team
    fs::remove(p.packaged + "/Contents/Info.plist");
    fs::create_symlink("/etc/hosts", p.packaged + "/Contents/Info.plist");
    assert(!installPlugin(steps, err) && liveHash() == v2);

    // Every file is on the disk before the plugin gets into place, and the change of place before the old one is deleted.
    makePlugin(p.packaged, "6");
    const std::string v6 = storedCodeHash(p.packaged, std::string("identifier \"") + kPluginId + "\"");
    std::set<std::string> synced;
    bool fullBefore = false, fullAfter = false;
    PluginPaths watched = p;
    watched.sync = [&](const std::string &path, bool full) {
        if (liveHash() == v2) {
            synced.insert(path);
            fullBefore = fullBefore || full;
        } else {
            assert(liveHash() == v6 && fs::exists(p.staged)); // the old plugin is still there
            fullAfter = fullAfter || full;
        }
        return syncPath(path, full);
    };
    assert(installPlugin(pluginSteps("", watched), err) && liveHash() == v6 && fullBefore && fullAfter);
    size_t files = 1;
    for (const auto &item : fs::recursive_directory_iterator(p.live)) {
        assert(synced.count(p.staged + item.path().string().substr(p.live.size())) == 1);
        ++files;
    }
    assert(files >= 6 && synced.count(p.staged) == 1);
    // A disk that does not take the data leaves the plugin as it is, also when that shows after the rename.
    makePlugin(p.packaged, "7");
    for (const bool afterwards : {false, true}) {
        watched.sync = [&](const std::string &, bool) { return afterwards && liveHash() == v6; };
        err.clear();
        assert(!installPlugin(pluginSteps("", watched), err) && err.rfind("not_saved:", 0) == 0);
        assert(liveHash() == v6 && !fs::exists(p.staged));
    }
    PluginPaths fresh = watched;
    fresh.live = gDir + "/OtherPlugins/OPDUnlockPlugin.bundle";
    fresh.sync = [&](const std::string &, bool) { return !fs::exists(fresh.live); };
    assert(!installPlugin(pluginSteps("", fresh), err) && !fs::exists(fresh.live) && !fs::exists(p.staged));

    // Damage is told apart from a plugin that is not there.
    const std::string binary = p.live + "/Contents/MacOS/OPDUnlockPlugin", plist = p.live + "/Contents/Info.plist";
    fs::copy(p.live, gDir + "/good", fs::copy_options::recursive);
    const auto damagedBy = [&](const std::function<void()> &damage) {
        fs::remove_all(p.live);
        fs::copy(gDir + "/good", p.live, fs::copy_options::recursive);
        assert(steps.health() == PluginHealth::Good);
        damage();
        return steps.health() == PluginHealth::Damaged;
    };
    assert(damagedBy([&] { fs::resize_file(binary, 0); fs::resize_file(plist, 0); }) && !isPluginBundle(p.live));
    assert(damagedBy([&] { fs::resize_file(binary, fs::file_size(binary) / 2); }));
    assert(damagedBy([&] {
        std::fstream f(binary, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(static_cast<std::streamoff>(fs::file_size(binary) / 4));
        f.write("damaged", 7);
    }));
    assert(damagedBy([&] { std::ofstream(plist, std::ios::app) << " "; }));
    assert(damagedBy([&] { fs::remove(plist); }));
    assert(damagedBy([&] { fs::remove_all(p.live + "/Contents/_CodeSignature"); }));
    makePlugin(p.packaged, "8");
    assert(installPlugin(steps, err) && steps.health() == PluginHealth::Good);
    const std::string v8 = liveHash();

    // A folder that cannot be written to keeps the plugin whole.
    const std::string dir = fs::path(p.live).parent_path();
    assert(chmod(dir.c_str(), 0555) == 0);
    assert(!steps.retire(err) && liveHash() == v8);
    assert(chmod(dir.c_str(), 0755) == 0);
    assert(steps.retire(err) && !fs::exists(p.live) && !fs::exists(p.retired));
    assert(steps.retire(err)); // nothing to take away
}

static void testLoginRights() {
    const auto right = [](const std::string &mechs) {
        return "<plist version=\"1.0\"><dict><key>class</key><string>evaluate-mechanisms</string><key>mechanisms</key><array>"
               "<string>builtin:prelogin</string>" + mechs + "<string>builtin:login-begin</string></array></dict></plist>";
    };
    const std::string stock = right("<string>loginwindow:login</string>");
    const std::string pin = right("<string>OPDUnlockPlugin:pin</string>");
    const std::string saver = "<plist version=\"1.0\"><dict><key>rule</key><array><string>use-login-window-ui</string></array></dict></plist>";
    std::map<std::string, std::string> rights, backups;
    bool accepts = true;
    const RightsAccess access = {
        [&](const char *name, std::string &xml) { xml = rights[name]; return !xml.empty(); },
        [&](const char *name, const std::string &xml) { if (accepts) rights[name] = xml; return true; },
        [&](const char *name, std::string &xml) { xml = backups[name]; },
    };
    const auto mechanisms = [&] { return (NSArray *)parseRight(rights["system.login.console"])[@"mechanisms"]; };
    NSArray *const wanted = @[@"builtin:prelogin", @"loginwindow:login", @"builtin:login-begin"];
    std::string err;

    rights = {{"system.login.console", pin}, {"system.login.screensaver", saver}};
    backups = {{"system.login.console", stock}, {"system.login.screensaver", saver}};
    assert(restoreLoginRights(err, access) && rights["system.login.console"] == stock);

    // Without a usable backup only the plugin is taken out of the current right.
    for (const std::string &backup : {std::string(), std::string("half a pl"), pin}) {
        rights["system.login.console"] = pin;
        backups = {{"system.login.console", backup}};
        assert(restoreLoginRights(err, access) && [mechanisms() isEqual:wanted] && rights["system.login.screensaver"] == saver);
    }
    rights["system.login.console"] = right("<string>loginwindow:login</string><string>OPDUnlockPlugin:pin</string>");
    assert(restoreLoginRights(err, access) && [mechanisms() isEqual:wanted]);

    rights["system.login.console"] = right("<string>OPDUnlockPlugin:other</string>");
    assert(!restoreLoginRights(err, access) && err.rfind("backup_missing:", 0) == 0);
    rights["system.login.console"] = "";
    assert(!restoreLoginRights(err, access));
    rights["system.login.console"] = pin;
    accepts = false;
    assert(!restoreLoginRights(err, access) && err.rfind("rights_unchanged:", 0) == 0);
}

static void testPersistAuthDb() {
    const std::string db = gDir + "/auth.db";
    std::vector<std::pair<std::string, bool>> calls;
    std::string failing, err;
    const auto sync = [&](const std::string &path, bool full) {
        calls.push_back({path, full});
        if (path == failing) { errno = EIO; return false; }
        return syncPath(path, full);
    };
    assert(!persistAuthDb(err, db, sync)); // no database
    std::ofstream(db) << "db";
    assert(persistAuthDb(err, db, sync)); // without a log
    std::ofstream(db + "-wal") << "log";
    calls.clear();
    assert(persistAuthDb(err, db, sync) && calls.size() == 3u && calls[0].first == db + "-wal" && calls.back() == std::make_pair(db, true));
    for (const std::string &path : {db, db + "-wal", gDir}) {
        failing = path;
        assert(!persistAuthDb(err, db, sync) && err.rfind("not_saved:", 0) == 0);
    }
}

static void testSetupLock() {
    const std::string path = gDir + "/setup.lock";
    std::string err;
    {
        const SetupLock first(err, path.c_str(), 0.0);
        assert(first);
        const SetupLock second(err, path.c_str(), 0.2);
        assert(!second && err.rfind("setup_busy:", 0) == 0);
    }
    assert(SetupLock(err, path.c_str(), 0.0));
    assert(!SetupLock(err, (gDir + "/missing/lock").c_str(), 0.0) && err.rfind("setup_lock:", 0) == 0);
}

int main(int argc, char **argv) {
    if (argc == 4 && std::string(argv[1]) == "--caller") return callerMain(argv[2], argv[3]);
    @autoreleasepool {
        char self[PROC_PIDPATHINFO_MAXSIZE] = {};
        assert(proc_pidpath(getpid(), self, sizeof(self)) > 0);
        gSelf = self;
        char tmpl[] = "/tmp/opd-peer-XXXXXX";
        assert(mkdtemp(tmpl));
        gDir = tmpl;
        testCallers();
        testPluginFiles();
        testLoginRights();
        testPersistAuthDb();
        testSetupLock();
        fs::remove_all(gDir);
    }
    std::printf("PASS: unlock_peer_host_test (callers: signature, path, rebuilt, exec races; plugin: install, update, disk, damage, remove; login rights; lock)\n");
    return 0;
}
