// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_fuse.hpp"

#include "core/child_env.hpp"
#include "core/folder_rechain.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

extern char **environ;

namespace ws {

namespace {

IoError fail(int err, std::string text) { return IoError(err, std::move(text)); }

std::string go_clean(const std::string &path);

// filepath.Join of two elements: the non-empty ones joined by "/" and then
// Cleaned; both empty gives "". Join("/", "b") is "/b", Join("a", ".") is "a".
std::string go_join(std::string left, std::string_view right) {
    if (left.empty() && right.empty()) {
        return {};
    }
    if (!left.empty() && !right.empty()) {
        left.push_back('/');
    }
    left.append(right);
    return go_clean(left);
}

// filepath.Clean (path/path.go): no trailing slash (except "/"), no repeated
// slash, no "." element, and a ".." drops the element before it (it cannot
// climb above the root). Go's Dir applies Clean to the prefix it slices off;
// measured against go1.27: Dir("/a/folders/x.git/") is "/a/folders/x.git",
// Dir(Dir(...)) is "/a/folders", and Dir(Dir("/a/../b/c.git")) is "/".
std::string go_clean(const std::string &path) {
    const bool rooted = !path.empty() && path[0] == '/';
    std::vector<std::string_view> elements;
    std::size_t start = 0;
    while (start < path.size()) {
        const auto slash = path.find('/', start);
        const auto stop = slash == std::string::npos ? path.size() : slash;
        const std::string_view element(path.data() + start, stop - start);
        if (element.empty() || element == ".") {
            // A repeated separator or a "." drops on its own.
        } else if (element == "..") {
            if (!elements.empty() && elements.back() != "..") {
                elements.pop_back();
            } else if (!rooted) {
                elements.push_back(element);
            }
        } else {
            elements.push_back(element);
        }
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    std::string out = rooted ? "/" : "";
    for (std::size_t i = 0; i < elements.size(); ++i) {
        if (i != 0) {
            out.push_back('/');
        }
        out.append(elements[i]);
    }
    if (out.empty()) {
        return ".";
    }
    return out;
}

// filepath.Dir (internal/filepathlite/path.go): the separator scan starts at
// the LAST byte and walks back to a separator, so a trailing slash IS the
// separator that ends the last element: Dir("/a/b/") is "/a/b", and Dir twice
// on "/a/folders/x.git/" gives "/a/folders", not "/a". Popping the trailing
// slash first (the earlier form of this function) made the scan land on the
// separator before the element and removed two components in one call.
// Clean of the prefix (which also collapses "//" and "/./") is the second
// part of Go's Dir: the slice before the scan is cleaned.
// Go cleans path[:i+1], the slice INCLUDING the last separator, so a last
// separator at index 0 yields "/" and no separator yields Clean("") == ".".
std::string go_dir(std::string path) {
    const std::size_t sep = path.rfind('/');
    return go_clean(sep == std::string::npos ? std::string() : path.substr(0, sep + 1));
}

std::string join_colon(const std::vector<std::string> &parts) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) {
            out.push_back(':');
        }
        out += parts[i];
    }
    return out;
}

std::string shadow_repo(const std::string &repo, const std::string &id) {
    return go_join(go_join(go_dir(go_dir(repo)), "shadows"), id + ".git");
}

std::string unescape_mountinfo(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '\\' && i + 3 < in.size() && in[i + 1] >= '0' && in[i + 1] <= '7' &&
            in[i + 2] >= '0' && in[i + 2] <= '7' && in[i + 3] >= '0' && in[i + 3] <= '7') {
            const int value = (in[i + 1] - '0') * 64 + (in[i + 2] - '0') * 8 + (in[i + 3] - '0');
            out.push_back(static_cast<char>(value));
            i += 3;
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::string strip_slash(std::string path) {
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

bool mountinfo_has(std::string_view mountpoint) {
    const std::string want = strip_slash(std::string(mountpoint));
    std::ifstream in("/proc/self/mountinfo");
    std::string line;
    while (std::getline(in, line)) {
        std::vector<std::string> fields;
        std::size_t start = 0;
        while (start < line.size()) {
            const auto end = line.find(' ', start);
            const auto stop = end == std::string::npos ? line.size() : end;
            if (stop > start) {
                fields.push_back(line.substr(start, stop - start));
            }
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
        }
        // (1) id (2) parent (3) maj:min (4) root (5) mount point
        if (fields.size() >= 5 && unescape_mountinfo(fields[4]) == want) {
            return true;
        }
    }
    return false;
}

// folder_lease.go readProcStart: starttime is the 20th field after the last ')'.
std::expected<std::uint64_t, IoError> proc_start(pid_t pid) {
    const std::string path = "/proc/" + std::to_string(pid) + "/stat";
    std::ifstream in(path);
    if (!in) {
        return std::unexpected(fail(errno, "folder_fuse: read " + path + " failed (" + go_errno_text(errno) +
                                                "); the process is gone or /proc is unreadable"));
    }
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto paren = data.rfind(')');
    if (paren == std::string::npos) {
        return std::unexpected(fail(EINVAL, "folder_fuse: " + path + " has no command field"));
    }
    std::istringstream rest(data.substr(paren + 1));
    std::string field;
    for (int i = 0; i < 20; ++i) {
        if (!(rest >> field)) {
            return std::unexpected(fail(EINVAL, "folder_fuse: " + path + " has no starttime field"));
        }
    }
    try {
        return std::stoull(field);
    } catch (const std::exception &) {
        return std::unexpected(fail(EINVAL, "folder_fuse: starttime of " + path + " is not a number"));
    }
}

std::string proc_stack(pid_t pid) {
    const std::string path = "/proc/" + std::to_string(pid) + "/stack";
    std::ifstream in(path);
    if (!in) {
        return "folder_fuse: read " + path + " failed (" + go_errno_text(errno) + ")";
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool proc_alive(pid_t pid) { return pid > 0 && ::access(("/proc/" + std::to_string(pid)).c_str(), F_OK) == 0; }

} // namespace

std::string folder_classifier_options(std::string_view store, std::string_view git_repo, std::string_view id) {
    if (git_repo.empty()) {
        return ",git_dir=" + go_join(std::string(store), "no-git") + ",git_refs=HEAD";
    }
    return ",git_dir=" + shadow_repo(std::string(git_repo), std::string(id)) + ",git_refs=refs/overlayfs-pipeline/head/" +
           std::string(id);
}

std::string folder_mount_options(const FolderMountRequest &request) {
    std::string opts = "lowerdir=" + join_colon(request.lowers);
    opts += ",upperdir=" + go_join(request.store, "upper");
    opts += ",workdir=" + go_join(request.store, "work");
    opts += ",allow_other";
    opts += ",squash_to_uid=" + std::to_string(request.owner_uid);
    opts += ",squash_to_gid=" + std::to_string(request.owner_gid);
    opts += ",lockfile=" + go_join(request.store, "lock");
    opts += ",trash=" + go_join(request.store, "trash");
    opts += ",trash_max=" + std::to_string(request.trash_max_bytes);
    opts += ",max_upper_bytes=" + std::to_string(request.max_upper_bytes);
    opts += folder_classifier_options(request.store, request.git_repo, request.id);
    if (!request.build_dirs.empty()) {
        opts += ",trash_exclude=" + join_colon(request.build_dirs);
    }
    if (request.kind == "overlay") {
        opts += ",control=" + go_join(request.store, "control.sock");
    }
    return opts;
}

std::string go_exit_text(int exit_code) {
    if (exit_code >= 0) {
        return "exit status " + std::to_string(exit_code);
    }
    std::string name = ::strsignal(-exit_code);
    for (char &c : name) {
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    }
    return "signal: " + name;
}

std::vector<std::string> folder_mount_argv(const std::string &binary, const FolderMountRequest &request) {
    return {binary, "-o", folder_mount_options(request), request.mountpoint};
}

std::vector<pid_t> processes_holding(std::string_view path) {
    struct stat want {};
    if (::stat(std::string(path).c_str(), &want) != 0) {
        return {};
    }
    std::vector<pid_t> pids;
    const int proc = ::open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (proc < 0) {
        return {};
    }
    // readdir of /proc, then of each /proc/pid/fd. Numeric names only.
    DIR *dir = ::fdopendir(proc);
    if (dir == nullptr) {
        ::close(proc);
        return {};
    }
    while (const dirent *ent = ::readdir(dir)) {
        const char *name = ent->d_name;
        if (name[0] < '1' || name[0] > '9') {
            continue;
        }
        char *end = nullptr;
        const long pid = std::strtol(name, &end, 10);
        if (end == name || *end != '\0' || pid <= 0) {
            continue;
        }
        const std::string fd_dir = std::string("/proc/") + name + "/fd";
        DIR *fds = ::opendir(fd_dir.c_str());
        if (fds == nullptr) {
            continue;
        }
        bool holds = false;
        while (const dirent *fdent = ::readdir(fds)) {
            if (fdent->d_name[0] == '.') {
                continue;
            }
            const std::string fd_path = fd_dir + "/" + fdent->d_name;
            struct stat st {};
            if (::stat(fd_path.c_str(), &st) == 0 && st.st_dev == want.st_dev && st.st_ino == want.st_ino) {
                holds = true;
                break;
            }
        }
        ::closedir(fds);
        if (holds) {
            pids.push_back(static_cast<pid_t>(pid));
        }
    }
    ::closedir(dir);
    return pids;
}

namespace {

std::expected<LockfileView, IoError> read_locks(std::string_view lockfile) {
    LockfileView view;
    const std::string alive = std::string(lockfile) + ".alive";
    const std::string busy = std::string(lockfile) + ".busy";
    const int alive_fd = ::open(alive.c_str(), O_RDWR | O_CLOEXEC);
    if (alive_fd < 0) {
        if (errno != ENOENT) {
            return std::unexpected(fail(errno, "folder_fuse: open " + alive + " failed (" + go_errno_text(errno) +
                                                    "); liveness of this mount is unknown"));
        }
    } else {
        view.alive_file = true;
        if (::flock(alive_fd, LOCK_SH | LOCK_NB) != 0) {
            if (errno != EWOULDBLOCK && errno != EAGAIN) {
                const int err = errno;
                ::close(alive_fd);
                return std::unexpected(fail(err, "folder_fuse: flock LOCK_SH of " + alive + " failed (" +
                                                      go_errno_text(err) + ")"));
            }
            view.alive_held = true;
        } else {
            // The probe must not stay a holder. A shared lock we kept would
            // make the next daemon's LOCK_EX fail.
            if (::flock(alive_fd, LOCK_UN) != 0) {
                const int err = errno;
                ::close(alive_fd);
                return std::unexpected(fail(err, "folder_fuse: flock LOCK_UN of " + alive + " failed (" +
                                                      go_errno_text(err) + "); the probe would hold the lock"));
            }
        }
        ::close(alive_fd);
    }
    const int busy_fd = ::open(busy.c_str(), O_RDWR | O_CLOEXEC);
    if (busy_fd < 0) {
        if (errno != ENOENT) {
            return std::unexpected(fail(errno, "folder_fuse: open " + busy + " failed (" + go_errno_text(errno) +
                                                    "); the busy query is unknown"));
        }
    } else {
        view.busy_file = true;
        struct flock query {};
        query.l_type = F_WRLCK;
        query.l_whence = SEEK_SET;
        query.l_start = 0;
        query.l_len = 0;
        if (::fcntl(busy_fd, F_OFD_GETLK, &query) != 0) {
            const int err = errno;
            ::close(busy_fd);
            return std::unexpected(fail(err, "folder_fuse: F_OFD_GETLK on " + busy + " failed (" +
                                                  go_errno_text(err) + ")"));
        }
        view.busy = query.l_type != F_UNLCK;
        ::close(busy_fd);
    }
    return view;
}

} // namespace

namespace {

/// This process's environment, scrubbed as folderMount's unix.Exec third
/// argument: it lacks the test variables a release daemon must not see.
std::vector<std::string> scrubbed_environment() {
    std::vector<std::string> environment;
    if (environ != nullptr) {
        for (char **p = environ; *p != nullptr; ++p) {
            environment.emplace_back(*p);
        }
    }
    return scrub_env(environment);
}

std::expected<SpawnResult, IoError> wait_output(ovl::sys::Spawned &spawned) {
    const pid_t child = static_cast<pid_t>(spawned.pid);
    SpawnResult result;
    int status = 0;
    // Read both pipes. A single-pipe read deadlocks if the other fills. Go's
    // startFolderFuseDaemon uses CombinedOutput and waits for the child; its
    // folder-job SIGTERM handler owns cancellation, rather than a spawn timeout.
    for (;;) {
        // spawned's descriptors are released here: the child's end of each only
        // closes if this process drops it, and both EOFs mark the child's exit.
        ovl::sys::UniqueFd *fds[2] = {&spawned.stdout_read, &spawned.stderr_read};
        std::string *into[2] = {&result.out, &result.err};
        pollfd pfds[2] = {};
        nfds_t n = 0;
        int which[2] = {-1, -1};
        for (int i = 0; i < 2; ++i) {
            if (*fds[i]) {
                which[n] = i;
                pfds[n++] = pollfd {.fd = fds[i]->as_raw_fd(), .events = POLLIN, .revents = 0};
            }
        }
        if (n == 0) {
            break;
        }
        const int pr = ::poll(pfds, n, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            ::kill(child, SIGKILL);
            ::waitpid(child, &status, 0);
            spawned.stdout_read.reset();
            spawned.stderr_read.reset();
            return std::unexpected(fail(err, "folder_fuse: poll of pid " + std::to_string(child) + " failed"));
        }
        for (nfds_t i = 0; i < n; ++i) {
            if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                continue;
            }
            const int slot = which[i];
            char buf[4096];
            const ssize_t got = ::read(fds[slot]->as_raw_fd(), buf, sizeof buf);
            if (got > 0) {
                into[slot]->append(buf, static_cast<std::size_t>(got));
            } else if (got == 0 || (got < 0 && errno != EINTR)) {
                // Both ends of the pipe are closed once the child has exec'd
                // and this process has dropped its own copy.
                fds[slot]->reset();
            }
        }
    }
    while (::waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            return std::unexpected(fail(errno, "folder_fuse: waitpid " + std::to_string(child) + " failed"));
        }
    }
    if (WIFSIGNALED(status)) {
        result.exit_code = -WTERMSIG(status);
    } else {
        result.exit_code = WEXITSTATUS(status);
    }
    return result;
}

/// exec.LookPath: NAME with a slash is itself, else the first $PATH entry with
/// an executable. The error is *exec.Error's text.
std::expected<std::string, std::string> look_path(const std::string &name) {
    if (name.find('/') != std::string::npos) {
        return name;
    }
    const char *value = std::getenv("PATH");
    std::string_view dirs = value != nullptr ? value : "";
    for (bool more = !dirs.empty(); more;) {
        const std::size_t colon = dirs.find(':');
        const std::string path = go_join(std::string(dirs.substr(0, colon)), name);
        more = colon != std::string_view::npos;
        dirs.remove_prefix(more ? colon + 1 : 0);
        struct stat st {};
        if (::stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode) ||
            ::faccessat(AT_FDCWD, path.c_str(), X_OK, AT_EACCESS) != 0) {
            continue;
        }
        if (!path.starts_with('/')) {
            return std::unexpected("exec: " + go_quote(name) +
                                   ": cannot run executable found relative to current directory");
        }
        return path;
    }
    return std::unexpected("exec: " + go_quote(name) + ": executable file not found in $PATH");
}

} // namespace

std::expected<SpawnResult, IoError> spawn_scrubbed(const std::vector<std::string> &argv) {
    if (argv.empty() || argv[0].empty()) {
        return std::unexpected(fail(EINVAL, "folder_fuse: spawn_scrubbed called with an empty argv"));
    }
    // The child sets its stdout and stderr up, chdirs to /, gets the scrubbed
    // environment and closes every descriptor above 2 before the exec (R13:
    // in its own session, as Go's sessionCommand's Setsid, via sysx). Stdin
    // stays the inherited one: the daemon mounts before it daemonizes.
    auto spawned = sysx::spawn_scrubbed_session(argv, scrubbed_environment());
    if (!spawned) {
        const int err = spawned.error();
        const char *what = (err == ENOMEM || err == EAGAIN) ? "fork" : "pipe2";
        return std::unexpected(fail(err, std::string("folder_fuse: ") + what + " failed (" + go_errno_text(err) + ")"));
    }
    return wait_output(*spawned);
}

std::expected<SpawnResult, IoError> run_session_command(const std::vector<std::string> &argv, bool combined) {
    SpawnResult result;
    auto path = look_path(argv.at(0));
    if (!path) {
        result.start_error = path.error();
        return result;
    }
    auto spawned = sysx::spawn_piped_session_env(*path, {argv.begin() + 1, argv.end()}, scrubbed_environment(), {}, combined);
    if (!spawned) {
        result.start_error = "fork/exec " + *path + ": " + go_errno_text(spawned.error());
        return result;
    }
    spawned->stdin_write.reset();
    return wait_output(*spawned);
}

std::string go_run_error(const SpawnResult &ran) {
    if (!ran.start_error.empty()) {
        return ran.start_error;
    }
    return ran.exit_code == 0 ? std::string() : go_exit_text(ran.exit_code);
}

namespace {

std::expected<void, IoError> unmount(const std::string &mountpoint) {
    // The folder unit's ExecStopPost: fusermount3 -u -z MOUNTPOINT. A mount
    // that is already gone is not a failure.
    if (!mountinfo_has(mountpoint)) {
        return {};
    }
    const char *helper = "/usr/bin/fusermount3";
    if (::access(helper, X_OK) != 0) {
        helper = "/usr/bin/fusermount";
    }
    const auto ran = spawn_scrubbed({helper, "-u", "-z", mountpoint});
    if (!ran) {
        return std::unexpected(ran.error());
    }
    if (mountinfo_has(mountpoint)) {
        return std::unexpected(fail(ran->exit_code == 0 ? EBUSY : ran->exit_code,
                                     "folder_fuse: " + std::string(helper) + " -u -z " + mountpoint +
                                         " left the mount in mountinfo (exit " +
                                         std::to_string(ran->exit_code) + "): " + ran->err));
    }
    return {};
}

} // namespace

std::expected<FolderMountHealth, IoError> folder_mount_health(std::string_view lockfile,
                                                              std::string_view mountpoint) {
    auto locks = read_locks(lockfile);
    if (!locks) {
        return std::unexpected(locks.error());
    }
    FolderMountHealth health;
    health.locks = *locks;
    health.dead_daemon = !locks->alive_held;
    health.mount.in_mountinfo = mountinfo_has(mountpoint);
    struct statfs st {};
    if (::statfs(std::string(mountpoint).c_str(), &st) != 0) {
        health.mount.stat_errno = errno;
    } else if (st.f_type == static_cast<decltype(st.f_type)>(FUSE_SUPER_MAGIC)) {
        health.mount.fuse = true;
    }
    health.stale_mount = health.dead_daemon && (health.mount.in_mountinfo || health.mount.stat_errno == ENOTCONN);
    return health;
}

std::expected<SupervisedMount, IoError> start_folder_mount(const std::string &binary,
                                                           const FolderMountRequest &request) {
    // folderMount empties the workdir after folderDirs and before the exec
    // (folder.go:1990). The caller makes the store directories; this step
    // runs here, so that no daemon ever sees a workdir a previous mount left.
    // The one emptyDir (folder_rechain.hpp), as the rechain and the restore use.
    const auto emptied = empty_dir(go_join(request.store, "work"));
    if (!emptied) {
        return std::unexpected(emptied.error());
    }
    const std::vector<std::string> argv = folder_mount_argv(binary, request);
    auto ran = spawn_scrubbed(argv);
    if (!ran) {
        return std::unexpected(ran.error());
    }
    if (ran->exit_code != 0) {
        std::string text = ran->err;
        if (text.empty()) {
            text = ran->out;
        }
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
            text.pop_back();
        }
        return std::unexpected(fail(ran->exit_code < 0 ? EINTR : ECANCELED,
                                     "folder_fuse: " + binary + " exited " + std::to_string(ran->exit_code) +
                                         " without daemonizing: " + text));
    }
    const std::string lockfile = go_join(request.store, "lock");
    const std::vector<pid_t> holders = processes_holding(lockfile + ".alive");
    if (holders.size() != 1) {
        std::string listed;
        for (pid_t pid : holders) {
            listed += std::to_string(pid);
            listed += " ";
        }
        // The parent said the mount succeeded, but no single daemon holds the
        // lock. Detach whatever appeared so this call does not leave a mount.
        (void)unmount(request.mountpoint);
        return std::unexpected(fail(
            ESRCH, "folder_fuse: the fork's parent exited 0 but " + std::to_string(holders.size()) +
                       " processes hold " + lockfile + ".alive (" + listed +
                       "); expected the daemonized child. Any mount at " + request.mountpoint +
                       " was detached"));
    }
    auto start = proc_start(holders[0]);
    if (!start) {
        (void)unmount(request.mountpoint);
        return std::unexpected(start.error());
    }
    auto health = folder_mount_health(lockfile, request.mountpoint);
    if (!health) {
        (void)unmount(request.mountpoint);
        return std::unexpected(health.error());
    }
    if (!health->locks.alive_held || !health->mount.fuse) {
        (void)unmount(request.mountpoint);
        return std::unexpected(fail(
            EIO, "folder_fuse: pid " + std::to_string(holders[0]) + " holds " + lockfile +
                     ".alive but the mount at " + request.mountpoint +
                     " is not a live FUSE mount (alive_held=" + std::to_string(health->locks.alive_held) +
                     " fuse=" + std::to_string(health->mount.fuse) +
                     " stat_errno=" + std::to_string(health->mount.stat_errno) + ")"));
    }
    SupervisedMount mounted;
    mounted.id = request.id;
    mounted.pid = holders[0];
    mounted.start_ticks = *start;
    mounted.lockfile = lockfile;
    mounted.mountpoint = request.mountpoint;
    mounted.owner_uid = request.owner_uid;
    mounted.binary = binary;
    return mounted;
}

std::expected<void, IoError> stop_folder_mount(const SupervisedMount &mount) {
    if (mount.pid > 0 && proc_alive(mount.pid)) {
        auto start = proc_start(mount.pid);
        if (!start) {
            return std::unexpected(start.error());
        }
        if (*start != mount.start_ticks) {
            return std::unexpected(fail(
                ESRCH, "folder_fuse: pid " + std::to_string(mount.pid) +
                           " was reused (starttime " + std::to_string(*start) + ", recorded " +
                           std::to_string(mount.start_ticks) + "); not signalled. The mount at " +
                           mount.mountpoint + " was left for the caller"));
        }
        if (::kill(mount.pid, SIGTERM) != 0 && errno != ESRCH) {
            return std::unexpected(fail(errno, "folder_fuse: SIGTERM of pid " + std::to_string(mount.pid) +
                                                    " failed (" + go_errno_text(errno) + ")"));
        }
        // Measured: SIGTERM of this fork's daemon clears the pid in 20 ms.
        // 1 s is the bound after which the stack is read and that pid is
        // SIGKILL'd. No other pid is signalled.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (proc_alive(mount.pid) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (proc_alive(mount.pid)) {
            const std::string stack = proc_stack(mount.pid);
            if (::kill(mount.pid, SIGKILL) != 0 && errno != ESRCH) {
                return std::unexpected(fail(errno, "folder_fuse: pid " + std::to_string(mount.pid) +
                                                        " ignored SIGTERM. stack:\n" + stack +
                                                        "SIGKILL failed (" + go_errno_text(errno) + ")"));
            }
            const auto kill_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (proc_alive(mount.pid) && std::chrono::steady_clock::now() < kill_deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (proc_alive(mount.pid)) {
                return std::unexpected(fail(EAGAIN, "folder_fuse: pid " + std::to_string(mount.pid) +
                                                         " still exists after SIGKILL. stack:\n" + stack));
            }
        }
    }
    return unmount(mount.mountpoint);
}

} // namespace ws
