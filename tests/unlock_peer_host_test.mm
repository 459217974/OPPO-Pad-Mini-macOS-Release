// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C macOS host test for OPDUnlockXpc.h, OPDPeerIdentity.h and the plugin files in OPDUnlockSystem.h, with real XPC
// messages, sockets, processes and code signatures: who is recognized as the control center, and that the plugin is only
// ever replaced or taken away as a whole. The callers are copies of this program, started with a role.

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <libproc.h>
#include <mach/mach.h>
#include <map>
#include <memory>
#include <set>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <thread>

#include "../tools/tablet/OPDUnlock/OPDUnlockSystem.h"
#include "../tools/tablet/OPDUnlock/OPDUnlockXpc.h"

// Exported by libxpc, not declared in the SDK. They hand the test's listener to a caller without registering a service.
extern "C" mach_port_t xpc_endpoint_copy_listener_port_4sim(xpc_endpoint_t endpoint);
extern "C" xpc_endpoint_t xpc_endpoint_create_mach_port_4sim(mach_port_t port) XPC_RETURNS_RETAINED;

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

static void waitForEnd() {
    char c;
    (void)read(STDIN_FILENO, &c, 1);
}

static xpc_connection_t connectToTest() {
    mach_port_array_t ports = nullptr;
    mach_msg_type_number_t count = 0;
    assert(mach_ports_lookup(mach_task_self(), &ports, &count) == KERN_SUCCESS && count > 0);
    return xpc_connection_create_from_endpoint(xpc_endpoint_create_mach_port_4sim(ports[0]));
}

// "ask" sends a request over XPC. "ask-exec" then becomes /bin/cat. "socket" gives its standard
// output, a socket to the service, to the program in argv[3], which only prints to it. All of them stay alive until the
// test closes their standard input.
static int callerMain(const std::string &role, const char *next) {
    if (role == "ask" || role == "ask-exec") {
        std::string response;
        assert(requestOverXpc(connectToTest(), "{\"cmd\":\"remove_plugin\"}", 30.0, response) == XpcResult::Answered);
        assert(response == "{\"ok\":true}");
        if (role == "ask-exec") execl("/bin/cat", "cat", nullptr);
        waitForEnd();
    } else if (role == "socket") {
        const std::string request = "{\"cmd\":\"remove_plugin\"}\n";
        assert(write(STDOUT_FILENO, request.data(), request.size()) == static_cast<ssize_t>(request.size()));
        execl(next, next, "--caller", "print", "", nullptr);
        return 1;
    } else if (role == "print") {
        assert(write(STDOUT_FILENO, "log\n", 4) == 4);
        waitForEnd();
    }
    return 0;
}

// ---- Service ----

struct Seen {
    std::string path;
    std::string hash; // of the running code when it satisfies the requirement asked for
    PeerRole    role = PeerRole::None;
};

static std::string pathOf(audit_token_t token) {
    char buf[PROC_PIDPATHINFO_MAXSIZE] = {};
    return proc_pidpath_audittoken(&token, buf, sizeof(buf)) > 0 ? buf : "";
}

static std::string pathOf(pid_t pid) {
    char buf[PROC_PIDPATHINFO_MAXSIZE] = {};
    return proc_pidpath(pid, buf, sizeof(buf)) > 0 ? buf : "";
}

static Seen look(const audit_token_t &token, bool namedByMessage, const std::string &requirement, bool needsLv) {
    Seen seen;
    seen.path = pathOf(token);
    seen.hash = runningCodeHash(token, requirement, needsLv);
    seen.role = classifyPeer({getuid(), namedByMessage}, requirement, [&](const std::string &wanted, bool) {
        return runningCodeSatisfies(token, wanted, needsLv);
    });
    return seen;
}

struct Caller {
    pid_t pid = -1;
    int   hold = -1;

    Caller(const std::string &program, const char *role, const char *next = "", int output = -1) {
        int fds[2];
        assert(pipe(fds) == 0);
        fcntl(fds[1], F_SETFD, FD_CLOEXEC);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, fds[0], STDIN_FILENO);
        if (output >= 0) posix_spawn_file_actions_adddup2(&actions, output, STDOUT_FILENO);
        char *argv[] = {const_cast<char *>(program.c_str()), const_cast<char *>("--caller"), const_cast<char *>(role),
                        const_cast<char *>(next), nullptr};
        assert(posix_spawn(&pid, program.c_str(), &actions, nullptr, argv, environ) == 0);
        posix_spawn_file_actions_destroy(&actions);
        close(fds[0]);
        hold = fds[1];
    }
    void waitUntil(const std::string &path) const {
        for (int i = 0; i < 2000 && pathOf(pid) != path; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        assert(pathOf(pid) == path);
    }
    void finish() {
        close(hold);
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
};

// One request over XPC, handled by the code opd-unlockd uses. With `becomes`, the caller is only looked at once it runs
// that program.
static Seen serve(const std::string &program, const char *role, const std::string &requirement, bool needsLv,
                  const char *becomes = nullptr) {
    __block xpc_connection_t listener = xpc_connection_create(nullptr, nullptr);
    dispatch_semaphore_t received = dispatch_semaphore_create(0);
    auto sender = std::make_shared<audit_token_t>();
    serveXpc(listener, [=](std::string &request, const audit_token_t &token) {
        assert(request == "{\"cmd\":\"remove_plugin\"}");
        *sender = token;
        dispatch_semaphore_signal(received);
        return std::string("{\"ok\":true}");
    }, ^(const char *) {});
    mach_port_t port = xpc_endpoint_copy_listener_port_4sim(xpc_endpoint_create(listener));
    assert(mach_ports_register(mach_task_self(), &port, 1) == KERN_SUCCESS);

    Caller caller(program, role);
    assert(dispatch_semaphore_wait(received, dispatch_time(DISPATCH_TIME_NOW, 60LL * NSEC_PER_SEC)) == 0);
    if (becomes) caller.waitUntil(becomes);
    const Seen seen = look(*sender, true, requirement, needsLv);
    caller.finish();
    xpc_connection_cancel(listener);
    return seen;
}

// opd-unlockd hands serveXpc a listener it keeps no reference to: the service still answers once that reference is gone.
static void testListenerOutlivesTheCaller() {
    xpc_connection_t listener = xpc_connection_create(nullptr, nullptr);
    xpc_endpoint_t endpoint = xpc_endpoint_create(listener);
    serveXpc(listener, [](std::string &request, const audit_token_t &) { return "{\"echo\":" + request + "}"; }, ^(const char *) {});
    listener = nil;
    @autoreleasepool {}
    usleep(100000);
    std::string response;
    const XpcResult result = requestOverXpc(xpc_connection_create_from_endpoint(endpoint), "{\"cmd\":\"status\"}", 5.0, response);
    assert(result == XpcResult::Answered && response == "{\"echo\":{\"cmd\":\"status\"}}");
}

// A caller that writes a request to a socket and then lets the program `trusted` print to the same socket.
static Seen serveSocket(const std::string &program, const std::string &trusted, const std::string &requirement) {
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    Caller caller(program, "socket", trusted.c_str(), fds[1]);
    close(fds[1]);
    std::string got;
    char c;
    while (got.find("log\n") == std::string::npos && read(fds[0], &c, 1) == 1) got.push_back(c);
    assert(got.find("remove_plugin") != std::string::npos);
    audit_token_t token;
    assert(readPeerToken(fds[0], token));
    const Seen seen = look(token, false, requirement, false);
    caller.finish();
    close(fds[0]);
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
    assert(s.hash == hash && s.role == PeerRole::ControlCenter);
    assert(serve(genuine, "ask", req, true).role == PeerRole::None); // code could be loaded into it
    assert(serve(genuine, "ask", controlCenterRequirement("ABCDE12345", ""), false).role == PeerRole::None);

    // The path of the control center says nothing about the program there, and neither does its identifier.
    const std::string other = programAt("fake/OPDTouchControl.app/Contents/MacOS/OPDTouchControl", "someone.else");
    s = serve(other, "ask", req, false);
    assert(s.path.find("/OPDTouchControl.app/") != std::string::npos && s.role == PeerRole::None);
    const std::string rebuilt = programAt("rebuilt/OPDTouchControl.app/Contents/MacOS/OPDTouchControl", "x");
    run({"/usr/bin/codesign", "--force", "--sign", "-", "--identifier", kControlCenterId, "--options", "kill", rebuilt});
    assert(serve(rebuilt, "ask", req, false).role == PeerRole::None);

    // A caller that turns into a trusted program, here /bin/cat, before it is looked at. The message still names the
    // program that sent it.
    const std::string cat = "anchor apple and identifier \"com.apple.cat\"";
    s = serve(other, "ask-exec", cat, false, "/bin/cat");
    assert(s.path != "/bin/cat" && s.hash.empty() && s.role == PeerRole::None);

    // On a socket the genuine control center is taken for the sender of a request it did not write, because it used the
    // socket last. That is why nobody is recognized as the control center there.
    s = serveSocket(other, genuine, req);
    assert(s.hash == hash && s.role == PeerRole::None);

    // The control center asks an opd-unlockd without the Mach service over the socket.
    std::string response;
    const std::string nobody = std::string(kMachService) + ".host-test-" + std::to_string(getpid());
    assert(requestOverXpc(xpc_connection_create_mach_service(nobody.c_str(), nullptr, 0), "{}", 10.0, response) == XpcResult::NoService);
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
        testListenerOutlivesTheCaller();
        testCallers();
        testPluginFiles();
        testLoginRights();
        testPersistAuthDb();
        testSetupLock();
        fs::remove_all(gDir);
    }
    std::printf("PASS: unlock_peer_host_test (listener kept; callers: signature, path, rebuilt, exec, shared socket; plugin: install, update, disk, damage, remove; login rights; lock)\n");
    return 0;
}
