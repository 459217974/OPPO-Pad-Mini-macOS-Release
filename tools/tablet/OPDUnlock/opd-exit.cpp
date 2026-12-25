// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-exit: a launchd job that makes shutdown and restart shorter. It sleeps until launchd asks it to end, and once the
// desktop is gone it ends the programs in OPDExitCore.h, which launchd would otherwise wait for.
//
//   opd-exit           run by launchd as root
//   opd-exit --check   only print what it would look at
//
// While the system goes down most services are gone, so this uses system calls only and writes its own log.

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <libproc.h>
#include <poll.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "OPDExitCore.h"

namespace {
using namespace opd_exit;

constexpr char kLog[] = "/var/log/opd-exit.log";
constexpr off_t kLogMax = 64 * 1024;
constexpr int kVolumeTimeoutMs = 500;

// Volumes of all file system helpers. MNT_NOWAIT: does not ask the file systems themselves.
Volume mountedVolumes() {
    const int count = getfsstat(nullptr, 0, MNT_NOWAIT);
    if (count <= 0) return Volume::unknown;
    std::vector<struct statfs> list(static_cast<size_t>(count) + 8);
    const int got = getfsstat(list.data(), static_cast<int>(list.size() * sizeof(list[0])), MNT_NOWAIT);
    if (got <= 0 || got >= static_cast<int>(list.size())) return Volume::unknown;
    for (int i = 0; i < got; ++i) {
        const struct statfs &fs = list[static_cast<size_t>(i)];
        if ((fs.f_flags_ext & MNT_EXT_FSKIT) && !(fs.f_flags & MNT_RDONLY)) return Volume::writable;
    }
    return Volume::none;
}

// Whether the helper has a disk open for writing. The kernel leaves a volume out of getfsstat() while it is being
// unmounted, which is when its last data is written; a volume being checked or formatted is not mounted either.
Volume openDisk(pid_t pid) {
    const int size = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, nullptr, 0);
    if (size <= 0) return Volume::unknown;
    std::vector<proc_fdinfo> fds(static_cast<size_t>(size) / sizeof(proc_fdinfo) + 16);
    const int room = static_cast<int>(fds.size() * sizeof(fds[0]));
    const int got = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds.data(), room);
    if (got <= 0 || got >= room) return Volume::unknown;
    for (int i = 0; i < got / static_cast<int>(sizeof(fds[0])); ++i) {
        const proc_fdinfo &fd = fds[static_cast<size_t>(i)];
        if (fd.proc_fdtype != PROX_FDTYPE_VNODE) continue;
        vnode_fdinfowithpath info = {};
        if (proc_pidfdinfo(pid, fd.proc_fd, PROC_PIDFDVNODEPATHINFO, &info, sizeof(info)) != sizeof(info)) return Volume::unknown;
        const mode_t mode = info.pvip.vip_vi.vi_stat.vst_mode;
        if ((S_ISCHR(mode) || S_ISBLK(mode)) && (info.pfi.fi_openflags & FWRITE) &&
            strcmp(info.pvip.vip_path, "/dev/null") != 0) return Volume::writable;
    }
    return Volume::none;
}

// Asks in a child process, so that a file system that hangs cannot hold this one.
template <class Question> Volume answerWithin(int timeoutMs, Question question) {
    int fds[2];
    if (pipe(fds) != 0) return Volume::unknown;
    const pid_t child = fork();
    if (child == 0) {
        close(fds[0]);
        const Volume v = question();
        const char c = v == Volume::none ? 'n' : v == Volume::writable ? 'w' : '?';
        (void)!write(fds[1], &c, 1);
        _exit(0);
    }
    close(fds[1]);
    char c = '?';
    if (child > 0) {
        struct pollfd p = { fds[0], POLLIN, 0 };
        const bool answered = poll(&p, 1, timeoutMs) == 1 && read(fds[0], &c, 1) == 1;
        if (!answered) (void)kill(child, SIGKILL);
        (void)waitpid(child, nullptr, answered ? 0 : WNOHANG);
    }
    close(fds[0]);
    return c == 'n' ? Volume::none : c == 'w' ? Volume::writable : Volume::unknown;
}

struct MacSystem {
    bool processes(std::vector<Process> &out) {
        out.clear();
        std::vector<pid_t> pids(8192);
        const int count = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
        if (count <= 0 || count >= static_cast<int>(pids.size())) return false;
        for (int i = 0; i < count; ++i) {
            const pid_t pid = pids[static_cast<size_t>(i)];
            if (pid <= 1 || pid == getpid()) continue;
            std::string p = path(pid);
            if (!p.empty()) out.push_back({ pid, std::move(p) });
        }
        return true;
    }

    // Empty for a program that has ended.
    std::string path(int pid) {
        char buf[PROC_PIDPATHINFO_MAXSIZE];
        const int n = proc_pidpath(pid, buf, sizeof(buf));
        return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
    }

    Volume volume(int pid) {
        return answerWithin(kVolumeTimeoutMs, [pid] {
            const Volume v = mountedVolumes();
            return v == Volume::none ? openDisk(pid) : v;
        });
    }

    bool end(int pid) { return kill(pid, SIGKILL) == 0 || errno == ESRCH; }

    void sleepMs(int ms) { usleep(static_cast<useconds_t>(ms) * 1000); }
};

void writeLog(const std::string &text) {
    const int fd = open(kLog, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > kLogMax) (void)ftruncate(fd, 0);
    // UTC: the local time zone comes from a service.
    const time_t now = time(nullptr);
    struct tm tm = {};
    char when[32] = "";
    if (gmtime_r(&now, &tm)) strftime(when, sizeof(when), "%F %TZ ", &tm);
    const std::string line = when + text + "\n";
    (void)!write(fd, line.data(), line.size());
    close(fd);
}

int check() {
    MacSystem sys;
    std::vector<Process> running;
    if (!sys.processes(running)) {
        fprintf(stderr, "cannot list the running programs\n");
        return 1;
    }
    for (const Process &p : running) {
        const Target *t = findTarget(p.path);
        if (!t && !isDesktop(p.path)) continue;
        const char *note = !t ? "desktop" : "would be ended";
        if (t && t->fileSystem) {
            const Volume v = sys.volume(p.pid);
            if (v != Volume::none) note = v == Volume::writable ? "kept: writable volume" : "kept: volumes unknown";
        }
        printf("%d %s: %s\n", p.pid, p.path.c_str(), note);
    }
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--check") == 0) return check();
    if (argc != 1 || getuid() != 0) {
        fprintf(stderr, "usage: opd-exit [--check]; without --check it is run by launchd as root\n");
        return 2;
    }
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigprocmask(SIG_BLOCK, &set, nullptr);
    int sig = 0;
    while (sigwait(&set, &sig) != 0) {}

    MacSystem sys;
    const Result r = finish(sys);
    if (r.desktopGone) writeLog(describe(r));
    return 0;
}
