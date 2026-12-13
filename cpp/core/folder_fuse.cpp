// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_fuse.hpp"

#include "core/child_env.hpp"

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

std::string errno_text(int err) { return std::strerror(err); }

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
        return std::unexpected(fail(errno, "folder_fuse: read " + path + " failed (" + errno_text(errno) +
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
        return "folder_fuse: read " + path + " failed (" + errno_text(errno) + ")";
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool proc_alive(pid_t pid) { return pid > 0 && ::access(("/proc/" + std::to_string(pid)).c_str(), F_OK) == 0; }

// emptyDir (folder.go:1887-1902): remove every entry below dir, keep dir. The
// fork at 0b11d53a8dab leaves every removed directory in the workdir as work/N
// and restarts N at each mount, so a mkdir after a remount fails with EEXIST
// (design D4); a workdir holds nothing between mounts. Go's os.RemoveAll is
// recursive, so a work/N that is a directory with contents goes whole.
std::expected<void, IoError> empty_dir(const std::string &dir) {
    const std::string name = go_clean(dir);
    const int fd = ::open(name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(fail(errno, "folder_fuse: empty " + name +
                                               " failed: the directory cannot be opened (" + errno_text(errno) + ")"));
    }
    DIR *listing = ::fdopendir(fd);
    if (listing == nullptr) {
        const int err = errno;
        ::close(fd);
        return std::unexpected(fail(err, "folder_fuse: empty " + name + " failed: fdopendir (" + errno_text(err) + ")"));
    }
    std::vector<std::string> entries;
    // The directory is read to the end before anything is removed, as Go's
    // ReadDir does; a readdir error would silently truncate the list. readdir
    // signals the end of the stream with NULL and sets nothing, so errno must
    // be cleared before each call: the only course that sets it is a failure.
    int read_err = 0;
    while (true) {
        errno = 0;
        const dirent *entry = ::readdir(listing);
        if (entry == nullptr) {
            read_err = errno;
            break;
        }
        const std::string_view entry_name = entry->d_name;
        if (entry_name == "." || entry_name == "..") {
            continue;
        }
        entries.emplace_back(entry_name);
    }
    ::closedir(listing);
    if (read_err != 0) {
        return std::unexpected(fail(read_err, "folder_fuse: empty " + name + " failed: readdir (" +
                                                 errno_text(read_err) + ")"));
    }
    for (const std::string &entry : entries) {
        const std::string path = go_join(name, entry);
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        if (ec) {
            return std::unexpected(fail(ec.value(), "folder_fuse: empty " + name + " failed: remove " + path +
                                                         " (" + ec.message() + ")"));
        }
    }
    return {};
}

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
    return opts;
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
            return std::unexpected(fail(errno, "folder_fuse: open " + alive + " failed (" + errno_text(errno) +
                                                    "); liveness of this mount is unknown"));
        }
    } else {
        view.alive_file = true;
        if (::flock(alive_fd, LOCK_SH | LOCK_NB) != 0) {
            if (errno != EWOULDBLOCK && errno != EAGAIN) {
                const int err = errno;
                ::close(alive_fd);
                return std::unexpected(fail(err, "folder_fuse: flock LOCK_SH of " + alive + " failed (" +
                                                      errno_text(err) + ")"));
            }
            view.alive_held = true;
        } else {
            // The probe must not stay a holder. A shared lock we kept would
            // make the next daemon's LOCK_EX fail.
            if (::flock(alive_fd, LOCK_UN) != 0) {
                const int err = errno;
                ::close(alive_fd);
                return std::unexpected(fail(err, "folder_fuse: flock LOCK_UN of " + alive + " failed (" +
                                                      errno_text(err) + "); the probe would hold the lock"));
            }
        }
        ::close(alive_fd);
    }
    const int busy_fd = ::open(busy.c_str(), O_RDWR | O_CLOEXEC);
    if (busy_fd < 0) {
        if (errno != ENOENT) {
            return std::unexpected(fail(errno, "folder_fuse: open " + busy + " failed (" + errno_text(errno) +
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
                                                  errno_text(err) + ")"));
        }
        view.busy = query.l_type != F_UNLCK;
        ::close(busy_fd);
    }
    return view;
}

} // namespace

std::expected<SpawnResult, IoError> spawn_scrubbed(const std::vector<std::string> &argv) {
    if (argv.empty() || argv[0].empty()) {
        return std::unexpected(fail(EINVAL, "folder_fuse: spawn_scrubbed called with an empty argv"));
    }
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe2(out_pipe, O_CLOEXEC) != 0 || ::pipe2(err_pipe, O_CLOEXEC) != 0) {
        return std::unexpected(fail(errno, "folder_fuse: pipe2 failed (" + errno_text(errno) + ")"));
    }
    const pid_t child = ::fork();
    if (child < 0) {
        const int err = errno;
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        return std::unexpected(fail(err, "folder_fuse: fork failed (" + errno_text(err) + ")"));
    }
    if (child == 0) {
        if (::dup2(out_pipe[1], STDOUT_FILENO) < 0 || ::dup2(err_pipe[1], STDERR_FILENO) < 0) {
            ::_exit(127);
        }
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        // Nothing of the caller's descriptors reaches the daemon. close_range
        // is the Linux call; a failure still execs, and the daemonize path
        // redirects 0, 1 and 2 itself.
        ::syscall(SYS_close_range, 3, ~0U, 0);
        if (::chdir("/") != 0) {
            std::fprintf(stderr, "folder_fuse: chdir / failed (%s)\n", std::strerror(errno));
            ::_exit(127);
        }
        std::vector<std::string> env;
        if (environ != nullptr) {
            for (char **p = environ; *p != nullptr; ++p) {
                env.emplace_back(*p);
            }
        }
        const std::vector<std::string> scrubbed = scrub_env(env);
        std::vector<char *> envp;
        envp.reserve(scrubbed.size() + 1);
        for (const std::string &entry : scrubbed) {
            envp.push_back(const_cast<char *>(entry.c_str()));
        }
        envp.push_back(nullptr);
        std::vector<char *> args;
        args.reserve(argv.size() + 1);
        for (const std::string &arg : argv) {
            args.push_back(const_cast<char *>(arg.c_str()));
        }
        args.push_back(nullptr);
        ::execve(argv[0].c_str(), args.data(), envp.data());
        std::fprintf(stderr, "folder_fuse: execve %s failed (%s)\n", argv[0].c_str(), std::strerror(errno));
        ::_exit(127);
    }
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    SpawnResult result;
    int status = 0;
    // Read both pipes. A single-pipe read deadlocks if the other fills.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    bool out_eof = false;
    bool err_eof = false;
    while (!out_eof || !err_eof) {
        pollfd pfds[2] = {};
        nfds_t n = 0;
        int out_i = -1;
        int err_i = -1;
        if (!out_eof) {
            out_i = static_cast<int>(n);
            pfds[n++] = pollfd {.fd = out_pipe[0], .events = POLLIN, .revents = 0};
        }
        if (!err_eof) {
            err_i = static_cast<int>(n);
            pfds[n++] = pollfd {.fd = err_pipe[0], .events = POLLIN, .revents = 0};
        }
        const int left = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
                .count());
        if (left <= 0) {
            const std::string stack = proc_stack(child);
            ::kill(child, SIGKILL);
            ::waitpid(child, &status, 0);
            ::close(out_pipe[0]);
            ::close(err_pipe[0]);
            return std::unexpected(fail(
                ETIMEDOUT, "folder_fuse: pid " + std::to_string(child) +
                               " did not exit within 3s. The fork's daemonize parent exits once the mount "
                               "is up; this process did not. stack:\n" +
                               stack));
        }
        const int pr = ::poll(pfds, n, left);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::kill(child, SIGKILL);
            ::waitpid(child, &status, 0);
            ::close(out_pipe[0]);
            ::close(err_pipe[0]);
            return std::unexpected(fail(errno, "folder_fuse: poll of pid " + std::to_string(child) + " failed"));
        }
        auto take = [&](int index, int fd, std::string &into, bool &eof) {
            if (index < 0 || (pfds[index].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                return;
            }
            char buf[4096];
            const ssize_t got = ::read(fd, buf, sizeof buf);
            if (got > 0) {
                into.append(buf, static_cast<std::size_t>(got));
            } else if (got == 0 || (got < 0 && errno != EINTR)) {
                eof = true;
            }
        };
        take(out_i, out_pipe[0], result.out, out_eof);
        take(err_i, err_pipe[0], result.err, err_eof);
    }
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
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
                                                    " failed (" + errno_text(errno) + ")"));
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
                                                        "SIGKILL failed (" + errno_text(errno) + ")"));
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
