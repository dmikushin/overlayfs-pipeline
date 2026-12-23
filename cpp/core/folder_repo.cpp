// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/folder_repo.go and folder_gitview.go. Git is exec'd,
// never linked. Paths the client can write are opened with openat2
// RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS, the flags Go's
// resolveSafe uses.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "core/folder_repo.hpp"

#include "core/child_env.hpp"
#include "core/killpoint.hpp"
#include "core/sysx.hpp"

#include "sys/stdfs.hpp"
#include "sys/xattr.hpp"

#include <cstdio>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <dirent.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <functional>
#include <sstream>
#include <utility>

extern char **environ;

namespace ws {

std::string trim_space(std::string_view text);

namespace {

IoError fail(int err, std::string text) { return IoError(err, std::move(text)); }

std::string join_path(std::string_view a, std::string_view b) {
    if (a.empty() || a == ".") {
        return std::string(b);
    }
    if (b.empty() || b == ".") {
        return std::string(a);
    }
    std::string out(a);
    if (out.back() != '/') {
        out.push_back('/');
    }
    out.append(b);
    return out;
}

std::string parent_path(std::string_view path) {
    const auto slash = path.find_last_of('/');
    if (slash == std::string_view::npos) {
        return {};
    }
    if (slash == 0) {
        return "/";
    }
    return std::string(path.substr(0, slash));
}

std::string base_name(std::string_view path) {
    const auto slash = path.find_last_of('/');
    if (slash == std::string_view::npos) {
        return std::string(path);
    }
    return std::string(path.substr(slash + 1));
}

bool file_exists(std::string_view path) {
    struct stat st {};
    return ::stat(std::string(path).c_str(), &st) == 0;
}

bool is_oid(std::string_view v) {
    if (v.size() != 40 && v.size() != 64) {
        return false;
    }
    return std::all_of(v.begin(), v.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

int openat2_how(int dirfd, const char *path, const open_how &how) {
    return static_cast<int>(::syscall(SYS_openat2, dirfd, path, &how, sizeof(how)));
}

constexpr uint64_t kResolveSafe = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;

int open_beneath(int dirfd, std::string_view rel, int flags, uint32_t mode) {
    open_how how {};
    how.flags = static_cast<uint64_t>(flags | O_CLOEXEC);
    how.mode = mode;
    how.resolve = kResolveSafe;
    return openat2_how(dirfd, std::string(rel).c_str(), how);
}

IoError err_symlink(std::string_view root, std::string_view rel, int err) {
    if (err == ENOTDIR) {
        struct stat st {};
        if (::lstat(join_path(root, rel).c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
            err = ELOOP;
        }
    }
    if (err == ELOOP || err == EXDEV) {
        return fail(err, "folder repository " + std::string(root) + ": " + std::string(rel) +
                             " is or passes through a symbolic link; the engine does not follow it");
    }
    return fail(err, "folder repository " + std::string(root) + ": open " + std::string(rel) + ": " +
                         std::strerror(err));
}

std::string or_dot(std::string_view rel) {
    return rel.empty() ? std::string(".") : std::string(rel);
}

struct Fd {
    int fd = -1;
    explicit Fd(int f = -1) : fd(f) {}
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    Fd(Fd &&o) noexcept : fd(o.fd) { o.fd = -1; }
    Fd &operator=(Fd &&o) noexcept {
        if (this != &o) {
            reset();
            fd = o.fd;
            o.fd = -1;
        }
        return *this;
    }
    ~Fd() { reset(); }
    void reset() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
    int get() const { return fd; }
};

std::expected<std::string, IoError> read_fd(int fd) {
    std::string out;
    char buf[8192];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(fail(errno, std::strerror(errno)));
        }
        if (n == 0) {
            return out;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
}

// (bytes, present). Absent or not a regular file is present=false, no error.
std::expected<std::pair<std::string, bool>, IoError> read_beneath(std::string_view root, int rootfd,
                                                                 std::string_view rel) {
    const int fd = open_beneath(rootfd, rel, O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return std::pair<std::string, bool>{{}, false};
        }
        return std::unexpected(err_symlink(root, rel, errno));
    }
    Fd owned(fd);
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        return std::unexpected(fail(errno, std::strerror(errno)));
    }
    if (!S_ISREG(st.st_mode)) {
        return std::pair<std::string, bool>{{}, false};
    }
    auto data = read_fd(fd);
    if (!data) {
        return std::unexpected(data.error());
    }
    return std::pair<std::string, bool>{std::move(*data), true};
}

std::expected<void, IoError> mkdir_at(std::string_view path, mode_t mode) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (ec) {
        return std::unexpected(fail(ec.value(), "mkdir " + std::string(path) + ": " + ec.message()));
    }
    if (::chmod(std::string(path).c_str(), mode) != 0) {
        return std::unexpected(fail(errno, "chmod " + std::string(path)));
    }
    return {};
}

std::expected<std::pair<int, std::string>, IoError> open_parent_nofollow(std::string_view root,
                                                                        std::string_view rel,
                                                                        uint32_t mkdir_mode) {
    std::vector<std::string> parts;
    std::string cur;
    for (std::size_t i = 0; i <= rel.size(); ++i) {
        if (i == rel.size() || rel[i] == '/') {
            if (cur == "..") {
                return std::unexpected(fail(EINVAL, "folder path \"" + std::string(rel) + "\": '..' is not allowed"));
            }
            if (!cur.empty() && cur != ".") {
                parts.push_back(cur);
            }
            cur.clear();
        } else {
            cur.push_back(rel[i]);
        }
    }
    if (parts.empty()) {
        return std::unexpected(fail(EINVAL, "folder path \"" + std::string(rel) + "\": empty"));
    }
    int fd = ::open(std::string(root).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(fail(errno, "open " + std::string(root) + ": " + std::strerror(errno)));
    }
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        int nfd = ::openat(fd, parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0 && errno == ENOENT && mkdir_mode != 0) {
            if (::mkdirat(fd, parts[i].c_str(), mkdir_mode) == 0 || errno == EEXIST) {
                nfd = ::openat(fd, parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            }
        }
        if (nfd < 0) {
            const int err = errno;
            ::close(fd);
            if (err == ELOOP || err == ENOTDIR) {
                return std::unexpected(fail(err, "refused " + join_path(root, parts[i]) +
                                                     ": a symlink; a service-side operation never follows a link the client placed (ruling F1)"));
            }
            return std::unexpected(fail(err, "open " + join_path(root, parts[i]) + ": " + std::strerror(err)));
        }
        ::close(fd);
        fd = nfd;
    }
    return std::pair<int, std::string>{fd, parts.back()};
}

std::expected<void, IoError> remove_nofollow(std::string_view root, std::string_view rel) {
    auto parent = open_parent_nofollow(root, rel, 0);
    if (!parent) {
        if (parent.error().errno_value == ENOENT) {
            return {};
        }
        return std::unexpected(parent.error());
    }
    Fd dir(parent->first);
    if (::unlinkat(dir.get(), parent->second.c_str(), 0) != 0 && errno != ENOENT) {
        return std::unexpected(fail(errno, "unlink " + join_path(root, rel) + ": " + std::strerror(errno)));
    }
    return {};
}

std::expected<void, IoError> write_file_nofollow(std::string_view root, std::string_view rel,
                                                std::string_view tmp_name, std::string_view data,
                                                mode_t perm, uint32_t mkdir_mode) {
    auto parent = open_parent_nofollow(root, rel, mkdir_mode);
    if (!parent) {
        return std::unexpected(parent.error());
    }
    Fd dir(parent->first);
    const std::string &name = parent->second;
    struct stat st {};
    if (::fstatat(dir.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode)) {
        return std::unexpected(fail(ELOOP, "refused " + join_path(root, rel) +
                                              ": a symlink; a service-side operation never follows a link the client placed (ruling F1)"));
    }
    if (::fstatat(dir.get(), std::string(tmp_name).c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(st.st_mode)) {
            return std::unexpected(fail(ELOOP, "refused " + join_path(parent_path(join_path(root, rel)), tmp_name) +
                                                  ": a symlink; a service-side operation never follows a link the client placed (ruling F1)"));
        }
        ::unlinkat(dir.get(), std::string(tmp_name).c_str(), 0);
    }
    const int tfd = ::openat(dir.get(), std::string(tmp_name).c_str(),
                             O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, perm);
    if (tfd < 0) {
        return std::unexpected(fail(errno, "create " + std::string(tmp_name) + ": " + std::strerror(errno)));
    }
    Fd file(tfd);
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(file.get(), data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::unlinkat(dir.get(), std::string(tmp_name).c_str(), 0);
            return std::unexpected(fail(errno, "write " + std::string(tmp_name)));
        }
        off += static_cast<std::size_t>(n);
    }
    if (::fchmod(file.get(), perm) != 0) { // the umask cut PERM at the open
        const int err = errno;
        ::unlinkat(dir.get(), std::string(tmp_name).c_str(), 0);
        return std::unexpected(fail(err, "chmod " + std::string(tmp_name) + ": " + std::strerror(err)));
    }
    if (::fsync(file.get()) != 0) {
        ::unlinkat(dir.get(), std::string(tmp_name).c_str(), 0);
        return std::unexpected(fail(errno, "fsync " + std::string(tmp_name)));
    }
    file.reset();
    if (::renameat(dir.get(), std::string(tmp_name).c_str(), dir.get(), name.c_str()) != 0) {
        ::unlinkat(dir.get(), std::string(tmp_name).c_str(), 0);
        return std::unexpected(fail(errno, "rename onto " + std::string(rel)));
    }
    if (::fsync(dir.get()) != 0) {
        return std::unexpected(fail(errno, "fsync dir of " + std::string(rel)));
    }
    return {};
}

/// ROOT/REL is a regular file of mode 0600 that holds exactly DATA
/// (folder_repo.go repoFileIs). sanitize_folder_repo then leaves it in place:
/// the repository may be mounted, and the fork keeps a name's inode for the
/// life of the mount. A replaced file's inode number is free, ext4 gives it to
/// the next file created through the mount, and the kernel then has one inode
/// for both: git's index.lock made objects/info/alternates read as empty
/// ("fatal: bad object HEAD"). Any failure here means "not right": the write
/// that follows reports it.
bool repo_file_is(std::string_view root, std::string_view rel, std::string_view data) {
    auto parent = open_parent_nofollow(root, rel, 0);
    if (!parent) {
        return false;
    }
    const Fd dir(parent->first);
    struct stat st {};
    if (::fstatat(dir.get(), parent->second.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 ||
        st.st_mode != (S_IFREG | 0600) || st.st_size != static_cast<off_t>(data.size())) {
        return false;
    }
    const Fd file(::openat(dir.get(), parent->second.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (file.get() < 0) {
        return false;
    }
    // One byte more than DATA: a file that grew since the stat is not right.
    std::string have(data.size() + 1, '\0');
    std::size_t len = 0;
    while (len < have.size()) {
        const ssize_t n = ::read(file.get(), have.data() + len, have.size() - len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            return false;
        }
        if (n == 0) {
            break;
        }
        len += static_cast<std::size_t>(n);
    }
    return std::string_view(have).substr(0, len) == data;
}

bool is_whiteout_stat(const struct stat &st) {
    return S_ISCHR(st.st_mode) && st.st_rdev == 0;
}

bool layer_hides(const std::string &layer, const std::string &rel) {
    struct stat st {};
    if (::lstat(join_path(layer, rel).c_str(), &st) == 0 && is_whiteout_stat(st)) {
        return true;
    }
    const std::string wh = join_path(join_path(layer, parent_path(rel)), ".wh." + base_name(rel));
    return ::lstat(wh.c_str(), &st) == 0;
}

bool is_opaque_dir(const std::string &dir) {
    for (const char *name : {"trusted.overlay.opaque", "user.overlay.opaque"}) {
        std::uint8_t buf[8] = {};
        auto n = ovl::sys::lgetxattr(dir, name, buf, sizeof(buf));
        if (n && *n == 1 && buf[0] == 'y') {
            return true;
        }
    }
    struct stat st {};
    return ::lstat(join_path(dir, ".wh..wh..opq").c_str(), &st) == 0;
}

std::expected<void, IoError> apply_layer_dir(const std::string &src, const std::string &dst);

std::expected<void, IoError> merge_layer_dir(const std::vector<std::string> &layers, std::string_view rel,
                                            const std::string &dst) {
    bool found = false;
    for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
        const std::string &layer = *it;
        bool hidden = false;
        for (std::string p(rel);;) {
            if (layer_hides(layer, p)) {
                hidden = true;
            }
            struct stat st {};
            if (::lstat(join_path(layer, p).c_str(), &st) == 0 &&
                (!S_ISDIR(st.st_mode) || (p != rel && is_opaque_dir(join_path(layer, p))))) {
                hidden = true;
            }
            const std::string up = parent_path(p);
            if (up.empty() || up == ".") {
                break;
            }
            p = up;
        }
        const std::string src = join_path(layer, rel);
        struct stat st {};
        const int lst = ::lstat(src.c_str(), &st);
        if (hidden && lst == 0 && S_ISDIR(st.st_mode)) {
            std::error_code ec;
            std::filesystem::remove_all(dst, ec);
            if (ec) {
                return std::unexpected(fail(ec.value(), ec.message()));
            }
            hidden = false;
        }
        if (hidden) {
            std::error_code ec;
            std::filesystem::remove_all(dst, ec);
            if (ec) {
                return std::unexpected(fail(ec.value(), ec.message()));
            }
            found = false;
            continue;
        }
        if (lst != 0) {
            continue;
        }
        if (is_opaque_dir(src)) {
            std::error_code ec;
            std::filesystem::remove_all(dst, ec);
            if (ec) {
                return std::unexpected(fail(ec.value(), ec.message()));
            }
        }
        if (auto applied = apply_layer_dir(src, dst); !applied) {
            return applied;
        }
        found = true;
    }
    if (!found) {
        std::error_code ec;
        std::filesystem::remove_all(dst, ec);
        if (ec) {
            return std::unexpected(fail(ec.value(), ec.message()));
        }
    }
    return {};
}

std::expected<void, IoError> apply_layer_dir(const std::string &src, const std::string &dst) {
    if (auto made = mkdir_at(dst, 0700); !made) {
        return made;
    }
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(src, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        const auto path = it->path().string();
        std::string rel = path.substr(src.size());
        if (!rel.empty() && rel.front() == '/') {
            rel.erase(rel.begin());
        }
        const std::string name = it->path().filename().string();
        const std::string target = join_path(dst, rel);
        if (name == ".wh..wh..opq") {
            continue;
        }
        if (name.rfind(".wh.", 0) == 0) {
            std::filesystem::remove_all(join_path(parent_path(target), name.substr(4)), ec);
            if (ec) {
                return std::unexpected(fail(ec.value(), ec.message()));
            }
            continue;
        }
        struct stat st {};
        if (::lstat(path.c_str(), &st) != 0) {
            return std::unexpected(fail(errno, "lstat " + path));
        }
        if (is_whiteout_stat(st)) {
            std::filesystem::remove_all(target, ec);
            continue;
        }
        struct stat old {};
        if (::lstat(target.c_str(), &old) == 0 && (!S_ISDIR(old.st_mode) || !S_ISDIR(st.st_mode))) {
            std::filesystem::remove_all(target, ec);
            if (ec) {
                return std::unexpected(fail(ec.value(), ec.message()));
            }
        }
        if (S_ISDIR(st.st_mode)) {
            if (is_opaque_dir(path)) {
                std::filesystem::remove_all(target, ec);
            }
            if (auto made = mkdir_at(target, 0700); !made) {
                return made;
            }
            continue;
        }
        if (S_ISLNK(st.st_mode)) {
            char buf[4096];
            const ssize_t n = ::readlink(path.c_str(), buf, sizeof(buf));
            if (n < 0) {
                return std::unexpected(fail(errno, "readlink " + path));
            }
            if (::symlink(std::string(buf, static_cast<std::size_t>(n)).c_str(), target.c_str()) != 0) {
                return std::unexpected(fail(errno, "symlink " + target));
            }
            continue;
        }
        if (S_ISREG(st.st_mode)) {
            auto bytes = ovl::sys::stdfs::read(path);
            if (!bytes) {
                return std::unexpected(fail(bytes.error(), "read " + path));
            }
            const mode_t mode = (st.st_mode & 0777) | 0600;
            const int fd = ::open(target.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
            if (fd < 0) {
                return std::unexpected(fail(errno, "write " + target));
            }
            Fd owned(fd);
            auto wrote = ovl::sys::stdfs::write_all(fd, std::string_view(reinterpret_cast<const char *>(bytes->data()), bytes->size()));
            if (!wrote) {
                return std::unexpected(fail(wrote.error(), "write " + target));
            }
        }
    }
    if (ec) {
        return std::unexpected(fail(ec.value(), ec.message()));
    }
    return {};
}

std::expected<void, IoError> copy_objects(const std::string &src, const std::string &dst) {
    if (!file_exists(src)) {
        return std::unexpected(fail(ENOENT, "copy objects: " + src + " is absent"));
    }
    std::error_code ec;
    auto it = std::filesystem::recursive_directory_iterator(src, ec);
    if (ec) {
        return std::unexpected(fail(ec.value(), ec.message()));
    }
    for (; it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
            return std::unexpected(fail(ec.value(), ec.message()));
        }
        std::string rel = it->path().string().substr(src.size());
        if (!rel.empty() && rel.front() == '/') {
            rel.erase(rel.begin());
        }
        if (rel == "info" || rel.rfind("info/", 0) == 0 || rel.find("incoming-") != std::string::npos) {
            if (it->is_directory()) {
                it.disable_recursion_pending();
            }
            continue;
        }
        const std::string target = join_path(dst, rel);
        if (it->is_directory()) {
            if (auto made = mkdir_at(target, 0700); !made) {
                return made;
            }
            continue;
        }
        if (file_exists(target)) {
            continue;
        }
        auto bytes = ovl::sys::stdfs::read(it->path().string());
        if (!bytes) {
            return std::unexpected(fail(bytes.error(), "read " + it->path().string()));
        }
        if (auto wrote = atomic_write(target, std::string_view(reinterpret_cast<const char *>(bytes->data()), bytes->size()));
            !wrote) {
            return wrote;
        }
    }
    return {};
}

std::vector<std::string> &git_argv_slot() {
    static std::vector<std::string> slot;
    return slot;
}

} // namespace

// run_git's body, reachable by the tests so that the process the service
// really starts is the one they look at (R13).
GitRan service_git_run(const std::vector<std::string> &argv_after, const std::vector<std::string> &env,
                       std::string_view stdin_bytes) {
    GitRan ran;
    std::vector<std::string> argv;
    argv.emplace_back("git");
    argv.insert(argv.end(), argv_after.begin(), argv_after.end());
    git_argv_slot() = argv;
    // R13: the child is in its own session and process group, as Go's
    // sessionCommand (folder_repo.go:156 serviceGit, 279). It chdirs to / and
    // gets ENV as it is, without the inherited environ. A failed chdir or exec
    // is the child's exit 127, which the wait below reports.
    auto spawned = sysx::spawn_replaced_env_session("git", argv_after, env, "/", false, true);
    if (!spawned) {
        ran.err = (spawned.error() == ENOMEM || spawned.error() == EAGAIN) ? "fork failed" : "pipe2 failed";
        return ran;
    }
    std::size_t off = 0;
    while (off < stdin_bytes.size()) {
        const ssize_t n = ::write(spawned->stdin_write.as_raw_fd(), stdin_bytes.data() + off, stdin_bytes.size() - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        off += static_cast<std::size_t>(n);
    }
    spawned->stdin_write.reset();
    auto out = read_fd(spawned->stdout_read.as_raw_fd());
    auto err = read_fd(spawned->stderr_read.as_raw_fd());
    spawned->stdout_read.reset();
    spawned->stderr_read.reset();
    int status = 0;
    while (::waitpid(static_cast<pid_t>(spawned->pid), &status, 0) < 0 && errno == EINTR) {
    }
    ran.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (out) {
        ran.out = std::move(*out);
    }
    if (err) {
        ran.err = std::move(*err);
    }
    return ran;
}

namespace {

GitRan run_git(const std::vector<std::string> &argv_after, const std::vector<std::string> &env,
               std::string_view stdin_bytes) {
    return service_git_run(argv_after, env, stdin_bytes);
}

std::vector<std::string> scrubbed_environ() {
    std::vector<std::string> env;
    if (environ != nullptr) {
        for (char **p = environ; *p != nullptr; ++p) {
            env.emplace_back(*p);
        }
    }
    return scrub_env(env);
}

std::expected<std::vector<std::string>, IoError> top_modules(std::string_view repo) {
    const std::string mods = join_path(repo, "modules");
    if (!file_exists(mods)) {
        return std::vector<std::string>{};
    }
    std::vector<std::string> paths;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(mods, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_directory()) {
            continue;
        }
        const std::string path = it->path().string();
        if (file_exists(join_path(path, "HEAD")) && file_exists(join_path(path, "config"))) {
            std::string rel = path.substr(mods.size());
            if (!rel.empty() && rel.front() == '/') {
                rel.erase(rel.begin());
            }
            paths.push_back(rel);
            it.disable_recursion_pending();
        }
    }
    if (ec) {
        return std::unexpected(fail(ec.value(), ec.message()));
    }
    return paths;
}

std::expected<void, IoError> unset_module_worktrees(const FolderRecord &, std::string_view tmp) {
    auto paths = top_modules(tmp);
    if (!paths) {
        return std::unexpected(paths.error());
    }
    for (const std::string &rel : *paths) {
        const std::string config = join_path(join_path(join_path(tmp, "modules"), rel), "config");
        const auto argv = unset_module_worktree_argv(config);
        const auto ran = run_git(argv, folder_git_env(tmp), {});
        if (ran.code != 0 && ran.code != 5) {
            return std::unexpected(fail(ran.code < 0 ? EIO : ran.code,
                                        "folder repository: unset core.worktree of module " + rel + ": exit status " +
                                            std::to_string(ran.code) + ": " + ran.out + ran.err));
        }
    }
    return {};
}

std::expected<void, IoError> link_submodules(const FolderRecord &folder) {
    auto paths = top_modules(folder.git->repo);
    if (!paths) {
        return std::unexpected(paths.error());
    }
    for (const std::string &rel : *paths) {
        const std::string gd = join_path(join_path(folder.git->repo, "modules"), rel);
        const std::string body = "gitdir: " + gd + "\n";
        if (auto wrote = write_file_nofollow(folder_upper(folder), join_path(rel, ".git"), ".git.tmp", body, 0600, 0755);
            !wrote) {
            return wrote;
        }
    }
    return {};
}

const std::vector<std::string> &git_state_files() {
    static const std::vector<std::string> files = {
        "HEAD", "ORIG_HEAD", "MERGE_HEAD", "MERGE_MSG", "MERGE_MODE", "CHERRY_PICK_HEAD", "REVERT_HEAD",
        "BISECT_LOG", "BISECT_START", "BISECT_TERMS", "BISECT_EXPECTED_REV", "AUTO_MERGE", "index",
        "packed-refs", "shallow", "logs/HEAD", "logs/refs/stash", "info/exclude", "info/sparse-checkout"};
    return files;
}

const std::vector<std::string> &git_state_dirs() {
    static const std::vector<std::string> dirs = {"refs", "rebase-merge", "rebase-apply", "sequencer"};
    return dirs;
}

std::expected<void, IoError> copy_state_dir(std::string_view root, int rootfd, std::string_view rel,
                                           std::string_view dst);

std::expected<void, IoError> copy_repo_state(std::string_view root, int rootfd, std::string_view rel,
                                            std::string_view dst, std::string_view empty_hooks,
                                            const std::vector<std::string> &alternates) {
    if (auto made = mkdir_at(join_path(join_path(join_path(dst, rel), "objects"), "info"), 0700); !made) {
        return made;
    }
    for (const std::string &name : git_state_files()) {
        const std::string from = join_path(rel, name);
        auto data = read_beneath(root, rootfd, from);
        if (!data) {
            return std::unexpected(data.error());
        }
        if (!data->second) {
            continue;
        }
        const std::string to = join_path(dst, from);
        if (auto made = mkdir_at(parent_path(to), 0700); !made) {
            return made;
        }
        const int fd = ::open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) {
            return std::unexpected(fail(errno, "write " + to));
        }
        Fd owned(fd);
        auto wrote = ovl::sys::stdfs::write_all(fd, data->first);
        if (!wrote) {
            return std::unexpected(fail(wrote.error(), "write " + to));
        }
    }
    const int dfd = open_beneath(rootfd, or_dot(rel), O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
    if (dfd < 0) {
        return std::unexpected(err_symlink(root, or_dot(rel), errno));
    }
    Fd dir(dfd);
    const int duped = ::dup(dfd);
    if (duped < 0) {
        return std::unexpected(fail(errno, "dup"));
    }
    DIR *listing = ::fdopendir(duped);
    if (listing == nullptr) {
        ::close(duped);
        return std::unexpected(fail(errno, "fdopendir"));
    }
    while (dirent *ent = ::readdir(listing)) {
        const std::string n = ent->d_name;
        if (n.rfind("sharedindex.", 0) != 0) {
            continue;
        }
        const std::string from = join_path(rel, n);
        auto data = read_beneath(root, rootfd, from);
        if (!data) {
            ::closedir(listing);
            return std::unexpected(data.error());
        }
        if (!data->second) {
            continue;
        }
        const std::string to = join_path(join_path(dst, rel), n);
        const int fd = ::open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) {
            ::closedir(listing);
            return std::unexpected(fail(errno, "write " + to));
        }
        Fd owned(fd);
        auto wrote = ovl::sys::stdfs::write_all(fd, data->first);
        if (!wrote) {
            ::closedir(listing);
            return std::unexpected(fail(wrote.error(), "write " + to));
        }
    }
    ::closedir(listing);
    for (const std::string &name : git_state_dirs()) {
        if (auto copied = copy_state_dir(root, rootfd, join_path(rel, name), dst); !copied) {
            return copied;
        }
    }
    if (auto made = mkdir_at(join_path(join_path(join_path(dst, rel), "refs"), "heads"), 0700); !made) {
        return made;
    }
    if (auto made = mkdir_at(join_path(join_path(join_path(dst, rel), "refs"), "tags"), 0700); !made) {
        return made;
    }
    const std::string config_path = join_path(join_path(dst, rel), "config");
    const std::string config = folder_repo_config(empty_hooks);
    const int cfd = ::open(config_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (cfd < 0) {
        return std::unexpected(fail(errno, "write " + config_path));
    }
    Fd cowned(cfd);
    if (auto wrote = ovl::sys::stdfs::write_all(cfd, config); !wrote) {
        return std::unexpected(fail(wrote.error(), "write " + config_path));
    }
    cowned.reset();
    if (alternates.empty()) {
        return {};
    }
    std::string body;
    for (std::size_t i = 0; i < alternates.size(); ++i) {
        if (i != 0) {
            body.push_back('\n');
        }
        body.append(alternates[i]);
    }
    body.push_back('\n');
    const std::string alt_path = join_path(join_path(join_path(join_path(dst, rel), "objects"), "info"), "alternates");
    const int afd = ::open(alt_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (afd < 0) {
        return std::unexpected(fail(errno, "write " + alt_path));
    }
    Fd aowned(afd);
    if (auto wrote = ovl::sys::stdfs::write_all(afd, body); !wrote) {
        return std::unexpected(fail(wrote.error(), "write " + alt_path));
    }
    return {};
}

std::expected<void, IoError> copy_state_dir(std::string_view root, int rootfd, std::string_view rel,
                                           std::string_view dst) {
    const int fd = open_beneath(rootfd, rel, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return {};
        }
        return std::unexpected(err_symlink(root, rel, errno));
    }
    Fd owned(fd);
    const int duped = ::dup(fd);
    if (duped < 0) {
        return std::unexpected(fail(errno, "dup"));
    }
    DIR *listing = ::fdopendir(duped);
    if (listing == nullptr) {
        ::close(duped);
        return std::unexpected(fail(errno, "fdopendir " + std::string(rel)));
    }
    struct Item {
        std::string name;
        unsigned char type;
    };
    std::vector<Item> items;
    while (dirent *ent = ::readdir(listing)) {
        const std::string n = ent->d_name;
        if (n == "." || n == "..") {
            continue;
        }
        items.push_back(Item{n, ent->d_type});
    }
    ::closedir(listing);
    if (auto made = mkdir_at(join_path(dst, rel), 0700); !made) {
        return made;
    }
    for (const Item &item : items) {
        const std::string sub = join_path(rel, item.name);
        unsigned char type = item.type;
        if (type == DT_UNKNOWN) {
            struct stat st {};
            if (::fstatat(owned.get(), item.name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
                return std::unexpected(fail(errno, "fstatat " + sub));
            }
            if (S_ISLNK(st.st_mode)) {
                type = DT_LNK;
            } else if (S_ISDIR(st.st_mode)) {
                type = DT_DIR;
            } else if (S_ISREG(st.st_mode)) {
                type = DT_REG;
            }
        }
        if (type == DT_LNK) {
            return std::unexpected(err_symlink(root, sub, ELOOP));
        }
        if (type == DT_DIR) {
            if (auto copied = copy_state_dir(root, rootfd, sub, dst); !copied) {
                return copied;
            }
            continue;
        }
        if (type == DT_REG) {
            auto data = read_beneath(root, rootfd, sub);
            if (!data) {
                return std::unexpected(data.error());
            }
            if (!data->second) {
                continue;
            }
            const std::string to = join_path(dst, sub);
            const int wfd = ::open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (wfd < 0) {
                return std::unexpected(fail(errno, "write " + to));
            }
            Fd w(wfd);
            if (auto wrote = ovl::sys::stdfs::write_all(wfd, data->first); !wrote) {
                return std::unexpected(fail(wrote.error(), "write " + to));
            }
        }
    }
    return {};
}

std::expected<std::vector<std::string>, IoError> module_dirs(std::string_view root, int rootfd,
                                                            std::string_view rel) {
    std::vector<std::string> out;
    const std::function<std::expected<void, IoError>(std::string)> walk =
        [&](std::string dir) -> std::expected<void, IoError> {
        const int fd = open_beneath(rootfd, dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
        if (fd < 0) {
            if (errno == ENOENT || errno == ENOTDIR) {
                return {};
            }
            return std::unexpected(err_symlink(root, dir, errno));
        }
        Fd owned(fd);
        const int duped = ::dup(fd);
        if (duped < 0) {
            return std::unexpected(fail(errno, "dup"));
        }
        DIR *listing = ::fdopendir(duped);
        if (listing == nullptr) {
            ::close(duped);
            return std::unexpected(fail(errno, "fdopendir"));
        }
        std::vector<std::string> names;
        while (dirent *ent = ::readdir(listing)) {
            const std::string n = ent->d_name;
            if (n == "." || n == "..") {
                continue;
            }
            if (ent->d_type == DT_DIR || ent->d_type == DT_UNKNOWN) {
                names.push_back(n);
            }
        }
        ::closedir(listing);
        for (const std::string &name : names) {
            const std::string sub = join_path(dir, name);
            struct stat st {};
            if (::fstatat(owned.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode)) {
                continue;
            }
            auto head = read_beneath(root, rootfd, join_path(sub, "HEAD"));
            if (!head) {
                return std::unexpected(head.error());
            }
            if (head->second) {
                out.push_back(sub);
                if (auto nested = module_dirs(root, rootfd, sub); !nested) {
                    return std::unexpected(nested.error());
                } else {
                    out.insert(out.end(), nested->begin(), nested->end());
                }
                continue;
            }
            if (auto deeper = walk(sub); !deeper) {
                return deeper;
            }
        }
        return {};
    };
    if (auto walked = walk(join_path(rel, "modules")); !walked) {
        return std::unexpected(walked.error());
    }
    return out;
}

std::expected<void, IoError> write_beneath(std::string_view root, int rootfd, std::string_view rel,
                                          std::string_view data) {
    const std::string dir_rel = or_dot(parent_path(rel));
    const int dfd = open_beneath(rootfd, dir_rel, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
    if (dfd < 0) {
        return std::unexpected(err_symlink(root, dir_rel, errno));
    }
    Fd dir(dfd);
    const std::string tmp = "." + base_name(rel) + ".engine-tmp";
    ::unlinkat(dir.get(), tmp.c_str(), 0);
    const int fd = ::openat(dir.get(), tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        return std::unexpected(fail(errno, "folder repository " + std::string(root) + ": create " +
                                              join_path(dir_rel, tmp) + ": " + std::strerror(errno)));
    }
    Fd file(fd);
    if (auto wrote = ovl::sys::stdfs::write_all(fd, data); !wrote) {
        ::unlinkat(dir.get(), tmp.c_str(), 0);
        return std::unexpected(fail(wrote.error(), "write " + tmp));
    }
    if (::fsync(fd) != 0) {
        ::unlinkat(dir.get(), tmp.c_str(), 0);
        return std::unexpected(fail(errno, "fsync " + tmp));
    }
    file.reset();
    if (::renameat(dir.get(), tmp.c_str(), dir.get(), base_name(rel).c_str()) != 0) {
        ::unlinkat(dir.get(), tmp.c_str(), 0);
        return std::unexpected(fail(errno, "folder repository " + std::string(root) + ": rename onto " +
                                              std::string(rel) + ": " + std::strerror(errno)));
    }
    if (::fsync(dir.get()) != 0) {
        return std::unexpected(fail(errno, "fsync dir"));
    }
    return {};
}

std::expected<void, IoError> mkdir_beneath(std::string_view root, int rootfd, std::string_view rel) {
    std::string cur;
    std::string part;
    for (std::size_t i = 0; i <= rel.size(); ++i) {
        if (i != rel.size() && rel[i] != '/') {
            part.push_back(rel[i]);
            continue;
        }
        if (!part.empty()) {
            const int pfd = open_beneath(rootfd, or_dot(cur), O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
            if (pfd < 0) {
                return std::unexpected(err_symlink(root, or_dot(cur), errno));
            }
            Fd parent(pfd);
            if (::mkdirat(parent.get(), part.c_str(), 0700) != 0 && errno != EEXIST) {
                return std::unexpected(fail(errno, "folder repository " + std::string(root) + ": mkdir " +
                                                      join_path(cur, part) + ": " + std::strerror(errno)));
            }
            cur = join_path(cur, part);
            part.clear();
        }
    }
    return {};
}

std::vector<std::string> lower_module_objects(const std::vector<std::string> &lowers, std::string_view rel) {
    std::vector<std::string> out;
    for (const std::string &layer : lowers) {
        const std::string dir = join_path(join_path(join_path(layer, ".git"), rel), "objects");
        open_how how {};
        how.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
        how.resolve = RESOLVE_NO_SYMLINKS;
        const int fd = openat2_how(AT_FDCWD, dir.c_str(), how);
        if (fd < 0) {
            continue;
        }
        ::close(fd);
        out.push_back(dir);
    }
    return out;
}

bool process_alive(int pid) {
    return pid > 0 && ::kill(pid, 0) == 0;
}

} // namespace

std::string shadow_repo(const FolderRecord &folder) {
    if (!folder.git || folder.git->repo.empty()) {
        return {};
    }
    return join_path(join_path(parent_path(parent_path(folder.git->repo)), "shadows"), folder.id + ".git");
}

std::string git_view_path(const FolderRecord &folder) {
    if (!folder.git || folder.git->repo.empty()) {
        return {};
    }
    return join_path(join_path(parent_path(parent_path(folder.git->repo)), "gitviews"), folder.id + ".git");
}

std::string folder_upper(const FolderRecord &folder) { return join_path(folder.store, "upper"); }

std::string folder_repo_config(std::string_view empty_hooks) {
    std::string out = "[core]\n"
                      "\trepositoryformatversion = 0\n"
                      "\tfilemode = true\n"
                      "\tbare = false\n"
                      "\tlogallrefupdates = true\n"
                      "\thooksPath = ";
    out.append(empty_hooks);
    out.append("\n"
               "\tfsmonitor = false\n"
               "[gc]\n"
               "\tauto = 0\n"
               "[submodule]\n"
               "\tactive = .\n");
    return out;
}

std::vector<std::string> folder_git_env(std::string_view repo, const std::vector<std::string> &alternates) {
    auto env = scrubbed_environ();
    env.push_back("GIT_DIR=" + std::string(repo));
    env.push_back("GIT_CONFIG_GLOBAL=/dev/null");
    env.push_back("GIT_CONFIG_SYSTEM=/dev/null");
    env.push_back("GIT_CONFIG_NOSYSTEM=1");
    env.push_back("GIT_OPTIONAL_LOCKS=0");
    env.push_back("GIT_AUTHOR_NAME=overlayfs-pipeline");
    env.push_back("GIT_AUTHOR_EMAIL=overlayfs-pipeline@localhost");
    env.push_back("GIT_COMMITTER_NAME=overlayfs-pipeline");
    env.push_back("GIT_COMMITTER_EMAIL=overlayfs-pipeline@localhost");
    if (!alternates.empty()) {
        std::string joined = "GIT_ALTERNATE_OBJECT_DIRECTORIES=";
        for (std::size_t i = 0; i < alternates.size(); ++i) {
            if (i != 0) {
                joined.push_back(':');
            }
            joined.append(alternates[i]);
        }
        env.push_back(std::move(joined));
    }
    return env;
}

std::vector<std::string> folder_alternates(const FolderRecord &folder) {
    std::vector<std::string> alt;
    alt.push_back(join_path(folder.git->canonical, "objects"));
    if (!folder.git->sent_objects.empty()) {
        alt.push_back(join_path(folder.git->sent_objects, "objects"));
    }
    return alt;
}

std::vector<std::string> service_git_argv(const FolderRecord &folder, const std::vector<std::string> &args) {
    std::vector<std::string> argv = {"-c", "core.hooksPath=" + folder.git->empty_hooks,
                                     "-c", "core.fsmonitor=false",
                                     "-c", "safe.directory=*",
                                     "-c", "protocol.allow=never"};
    argv.insert(argv.end(), args.begin(), args.end());
    return argv;
}

std::vector<std::string> shadow_git_argv(const std::vector<std::string> &args) {
    std::vector<std::string> argv = {"-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false"};
    argv.insert(argv.end(), args.begin(), args.end());
    return argv;
}

std::vector<std::string> unset_module_worktree_argv(std::string_view config_path) {
    return {"config", "-f", std::string(config_path), "--unset-all", "core.worktree"};
}

std::vector<std::string> folder_git_protect() {
    const std::string guard(kObjectsLinkGuard);
    return {"config",
            "config.worktree",
            "commondir",
            "hooks",
            "worktrees",
            "info/grafts",
            "objects/info/alternates",
            "objects/info/http-alternates",
            "objects/info/grafts",
            "modules/**/config",
            "modules/**/config.worktree",
            "modules/**/commondir",
            "modules/**/hooks",
            "modules/**/worktrees",
            "modules/**/info/grafts",
            "modules/**/objects/info/alternates",
            "modules/**/objects/info/http-alternates",
            "modules/**/objects/info/grafts",
            "objects/*/" + guard,
            "modules/**/objects/*/" + guard};
}

std::expected<void, IoError> sanitize_folder_repo(std::string_view repo, std::string_view empty_hooks) {
    std::vector<std::string> whiteouts;
    std::error_code ec;
    const std::string root(repo);
    if (!std::filesystem::is_directory(root, ec)) {
        return std::unexpected(fail(ec ? ec.value() : ENOTDIR, "folder repository " + root + ": not a directory"));
    }
    for (auto it = std::filesystem::recursive_directory_iterator(root, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        const std::string path = it->path().string();
        struct stat st {};
        if (::lstat(path.c_str(), &st) != 0) {
            return std::unexpected(fail(errno, "folder repository " + root + ": " + std::strerror(errno)));
        }
        if (S_ISLNK(st.st_mode)) {
            return std::unexpected(fail(ELOOP, "folder repository " + root + ": refused " + path +
                                                  ": a symlink in the folder's repository; the engine refuses to run git on it; "
                                                  "a service-side operation never follows a link the client placed (ruling F1)"));
        }
        if (S_ISCHR(st.st_mode) && is_whiteout_stat(st)) {
            std::string rel = path.substr(root.size());
            if (!rel.empty() && rel.front() == '/') {
                rel.erase(rel.begin());
            }
            whiteouts.push_back(rel);
        }
    }
    if (ec) {
        return std::unexpected(fail(ec.value(), "folder repository " + root + ": " + ec.message()));
    }
    for (const std::string &rel : whiteouts) {
        if (auto removed = remove_nofollow(root, rel); !removed) {
            return std::unexpected(fail(removed.error().errno_value,
                                        "folder repository " + root + ": remove whiteout " + rel + ": " +
                                            removed.error().to_string()));
        }
    }
    if (const std::string config = folder_repo_config(empty_hooks); !repo_file_is(root, "config", config)) {
        if (auto wrote = write_file_nofollow(root, "config", ".config.sanitize", config, 0600, 0); !wrote) {
            return std::unexpected(fail(wrote.error().errno_value, "folder repository " + root +
                                                                      ": rewrite config: " + wrote.error().to_string()));
        }
    }
    if (const std::string alternates = std::string(kGitStore) + "/objects\n";
        !repo_file_is(root, "objects/info/alternates", alternates)) {
        if (auto wrote = write_file_nofollow(root, "objects/info/alternates", ".alternates.sanitize", alternates,
                                            0600, 0700);
            !wrote) {
            return std::unexpected(fail(wrote.error().errno_value,
                                        "folder repository " + root + ": rewrite alternates: " +
                                            wrote.error().to_string()));
        }
    }
    for (const char *name : {"commondir", "info/grafts", "objects/info/grafts", "objects/info/http-alternates",
                             "config.worktree"}) {
        if (auto removed = remove_nofollow(root, name); !removed) {
            return std::unexpected(fail(removed.error().errno_value, "folder repository " + root + ": remove " +
                                                                        name + ": " + removed.error().to_string()));
        }
    }
    return {};
}

std::expected<ServiceGitRun, IoError> service_git_output_status(const FolderRecord &folder, std::string_view gitdir,
                                                               const std::vector<std::string> &alternates,
                                                               const std::vector<std::string> &args) {
    // The environment is set, not appended (as Go's exec.Cmd.Env replaces the
    // environment): a GIT_INDEX_FILE this process inherited -- the test binary
    // that seeds a fixture and then runs the job in it -- must not reach git,
    // or write-tree and read-tree act on the test's index instead of the
    // view's. Measured: FolderRestore.Differential failed every fixture with
    // "read index" (or git's "exit status 128") because the plan's git runs
    // read the test process's GIT_INDEX_FILE.
    auto env = folder_git_env(gitdir, alternates);
    env.push_back("GIT_NO_LAZY_FETCH=1");
    env.push_back("GIT_NO_REPLACE_OBJECTS=1");
    const auto argv = service_git_argv(folder, args);
    const auto ran = run_git(argv, env, {});
    if (ran.code < 0) {
        std::string joined;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (i != 0) {
                joined.push_back(' ');
            }
            joined.append(args[i]);
        }
        return std::unexpected(
            fail(EIO, "folder " + folder.id + ": git " + joined + ": exit status " + std::to_string(ran.code) + ": " +
                          trim_space(ran.err)));
    }
    return ServiceGitRun{ran.code, ran.out, ran.err};
}

std::expected<ServiceGitRun, IoError> service_git_output_status_at_objects(const FolderRecord &folder,
                                                                          std::string_view gitdir,
                                                                          const std::vector<std::string> &alternates,
                                                                          const std::string &object_dir,
                                                                          const std::vector<std::string> &args) {
    // service_git_output_status with Go's gitEnv object directory: git writes
    // what the run makes there, and reads it there too.
    auto env = folder_git_env(gitdir, alternates);
    env.push_back("GIT_NO_LAZY_FETCH=1");
    env.push_back("GIT_NO_REPLACE_OBJECTS=1");
    env.push_back("GIT_OBJECT_DIRECTORY=" + object_dir);
    const auto ran = run_git(service_git_argv(folder, args), env, {});
    if (ran.code < 0) {
        std::string joined;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (i != 0) {
                joined.push_back(' ');
            }
            joined.append(args[i]);
        }
        return std::unexpected(
            fail(EIO, "folder " + folder.id + ": git " + joined + ": exit status " + std::to_string(ran.code) + ": " +
                          trim_space(ran.err)));
    }
    return ServiceGitRun{ran.code, ran.out, ran.err};
}

std::expected<std::string, IoError> service_git_output_at_objects(const FolderRecord &folder, std::string_view gitdir,
                                                                 const std::vector<std::string> &alternates,
                                                                 const std::string &object_dir,
                                                                 const std::vector<std::string> &args) {
    auto env = folder_git_env(gitdir, alternates);
    env.push_back("GIT_NO_LAZY_FETCH=1");
    env.push_back("GIT_NO_REPLACE_OBJECTS=1");
    // Go's gitEnv: GIT_OBJECT_DIRECTORY is where git WRITES what the run makes
    // (the plan's commits and trees). An alternate alone only lets git READ
    // there, so the plan's objects stayed outside every store the view names.
    env.push_back("GIT_OBJECT_DIRECTORY=" + object_dir);
    const auto ran = run_git(service_git_argv(folder, args), env, {});
    if (ran.code != 0) {
        std::string joined;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (i != 0) {
                joined.push_back(' ');
            }
            joined.append(args[i]);
        }
        return std::unexpected(fail(ran.code < 0 ? EIO : ran.code,
                                    "folder " + folder.id + ": git " + joined + ": exit status " +
                                        std::to_string(ran.code) + ": " + trim_space(ran.err)));
    }
    // Raw, as Go's restoreRunner.git returns cmd.Output(): a blob's own
    // leading and trailing bytes are its content. The trim this returned used
    // to eat them, so a restored file "A2\n" was written as "A2".
    return ran.out;
}

std::expected<std::string, IoError> service_git_output_at(const FolderRecord &folder, std::string_view gitdir,
                                                         const std::vector<std::string> &alternates,
                                                         const std::vector<std::string> &args) {
    auto ran = service_git_output_status(folder, gitdir, alternates, args);
    if (!ran) {
        return std::unexpected(ran.error());
    }
    if (ran->code != 0) {
        std::string joined;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (i != 0) {
                joined.push_back(' ');
            }
            joined.append(args[i]);
        }
        return std::unexpected(fail(ran->code < 0 ? EIO : ran->code,
                                    "folder " + folder.id + ": git " + joined + ": exit status " +
                                        std::to_string(ran->code) + ": " + trim_space(ran->err)));
    }
    return trim_space(ran->out);
}

std::expected<std::string, IoError> service_git_output(const FolderRecord &folder, std::string_view gitdir,
                                                      const std::vector<std::string> &args) {
    return service_git_output_at(folder, gitdir, folder_alternates(folder), args);
}

std::expected<void, IoError> copy_objects_to(std::string_view src, std::string_view dst) {
    return copy_objects(std::string(src), std::string(dst));
}

std::expected<ObjectsLock, IoError> lock_objects(const std::string &repo) {
    const std::string path = repo + ".objects-lock";
    for (;;) {
        const int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0) {
            return std::unexpected(fail(errno, "lock " + path));
        }
        if (::flock(fd, LOCK_EX) != 0) {
            const int e = errno;
            ::close(fd);
            return std::unexpected(fail(e, "lock " + path));
        }
        struct stat held {};
        struct stat current {};
        if (::fstat(fd, &held) == 0 && ::stat(path.c_str(), &current) == 0 && held.st_ino == current.st_ino) {
            return ObjectsLock{fd};
        }
        ::close(fd);
    }
}

std::expected<void, IoError> keep_plan_objects(const FolderRecord &folder) {
    const std::string src = join_path(join_path(folder.store, "rechain-plan"), "objects");
    if (!file_exists(src)) {
        return {};
    }
    if (auto ensured = ensure_shadow_repo(folder); !ensured) {
        return ensured;
    }
    // lockShadowObjects, held to the end of the copy and no longer: the
    // retry loop is Go's, because removeShadowRepo unlinks the file under the
    // lock and a copy still holding the unlinked inode's flock would not
    // exclude a collector that re-created it.
    auto lock = lock_objects(shadow_repo(folder));
    if (!lock) {
        return std::unexpected(lock.error());
    }
    return copy_objects(src, join_path(shadow_repo(folder), "objects"));
}

std::expected<void, IoError> build_folder_repo(const FolderRecord &folder, std::string_view base) {
    const std::string repo_parent = parent_path(folder.git->repo);
    const std::vector<std::string> dirs = {parent_path(repo_parent), repo_parent, folder.git->empty_hooks,
                                           join_path(folder.store, "git-lower"), folder.git->repo + "-work"};
    for (const std::string &dir : dirs) {
        if (auto made = mkdir_at(dir, 0700); !made) {
            return made;
        }
    }
    if (!file_exists(folder.git->repo)) {
        const std::string tmp = folder.git->repo + ".tmp";
        std::error_code ec;
        std::filesystem::remove_all(tmp, ec);
        if (ec) {
            return std::unexpected(fail(ec.value(), ec.message()));
        }
        for (const char *sub : {"", "/objects/info", "/objects/pack", "/refs/heads", "/refs/tags", "/hooks", "/info"}) {
            if (auto made = mkdir_at(tmp + sub, 0700); !made) {
                return made;
            }
        }
        const std::string head = std::string(base) + "\n";
        const int hfd = ::open(join_path(tmp, "HEAD").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (hfd < 0) {
            return std::unexpected(fail(errno, "write HEAD"));
        }
        Fd howned(hfd);
        if (auto wrote = ovl::sys::stdfs::write_all(hfd, head); !wrote) {
            return std::unexpected(fail(wrote.error(), "write HEAD"));
        }
        howned.reset();
        if (auto sanitized = sanitize_folder_repo(tmp, folder.git->empty_hooks); !sanitized) {
            return sanitized;
        }
        if (auto merged = merge_layer_dir(folder.lowers, ".git/modules", join_path(tmp, "modules")); !merged) {
            return std::unexpected(fail(merged.error().errno_value,
                                        "folder repository: assemble .git/modules from the chain: " +
                                            merged.error().to_string()));
        }
        if (!folder.git->sent_objects.empty()) {
            if (auto copied = copy_objects(join_path(folder.git->sent_objects, "objects"), join_path(tmp, "objects"));
                !copied) {
                return copied;
            }
        }
        if (auto read_tree = service_git_output(folder, tmp, {"read-tree", std::string(base)}); !read_tree) {
            return std::unexpected(read_tree.error());
        }
        if (auto unset = unset_module_worktrees(folder, tmp); !unset) {
            return unset;
        }
        WS_KILL_POINT("folder-create-repo");
        if (::rename(tmp.c_str(), folder.git->repo.c_str()) != 0) {
            return std::unexpected(fail(errno, "rename " + tmp));
        }
    }
    if (auto linked = link_submodules(folder); !linked) {
        return linked;
    }
    const std::string gitdir = "gitdir: " + folder.git->repo + "\n";
    return write_file_nofollow(folder_upper(folder), ".git", ".git.tmp", gitdir, 0600, 0);
}

std::expected<void, IoError> ensure_shadow_repo(const FolderRecord &folder) {
    const std::string repo = shadow_repo(folder);
    if (file_exists(repo)) {
        return {};
    }
    const std::string tmp = repo + ".tmp-" + std::to_string(sysx::get_pid());
    const std::string parent = parent_path(repo);
    std::error_code ec;
    if (std::filesystem::is_directory(parent, ec)) {
        for (const auto &ent : std::filesystem::directory_iterator(parent, ec)) {
            const std::string name = ent.path().filename().string();
            const std::string prefix = base_name(repo) + ".tmp-";
            if (name.rfind(prefix, 0) != 0) {
                continue;
            }
            const std::string pid_text = name.substr(prefix.size());
            int pid = 0;
            try {
                pid = std::stoi(pid_text);
            } catch (...) {
                pid = 0;
            }
            if (pid != 0 && pid != sysx::get_pid() && process_alive(pid)) {
                continue;
            }
            std::filesystem::remove_all(ent.path(), ec);
            if (ec) {
                return std::unexpected(fail(ec.value(), ec.message()));
            }
        }
    }
    if (auto made = mkdir_at(parent, 0700); !made) {
        return made;
    }
    auto env = scrubbed_environ();
    env.push_back("GIT_DIR=" + tmp);
    env.push_back("GIT_CONFIG_GLOBAL=/dev/null");
    env.push_back("GIT_CONFIG_SYSTEM=/dev/null");
    env.push_back("GIT_CONFIG_NOSYSTEM=1");
    env.push_back("GIT_NO_LAZY_FETCH=1");
    env.push_back("GIT_NO_REPLACE_OBJECTS=1");
    const auto init_argv = shadow_git_argv({"init", "-q", "--bare", tmp});
    const auto inited = run_git(init_argv, env, {});
    if (inited.code != 0) {
        std::filesystem::remove_all(tmp, ec);
        return std::unexpected(fail(inited.code < 0 ? EIO : inited.code,
                                    "shadow repository " + tmp + ": git init -q --bare " + tmp + ": exit status " +
                                        std::to_string(inited.code) + ": " + trim_space(inited.err)));
    }
    const std::string alt = join_path(folder.git->canonical, "objects") + "\n";
    const std::string alt_path = join_path(join_path(join_path(tmp, "objects"), "info"), "alternates");
    if (auto made = mkdir_at(parent_path(alt_path), 0700); !made) {
        std::filesystem::remove_all(tmp, ec);
        return made;
    }
    const int afd = ::open(alt_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (afd < 0) {
        std::filesystem::remove_all(tmp, ec);
        return std::unexpected(fail(errno, "write alternates"));
    }
    Fd aowned(afd);
    if (auto wrote = ovl::sys::stdfs::write_all(afd, alt); !wrote) {
        std::filesystem::remove_all(tmp, ec);
        return std::unexpected(fail(wrote.error(), "write alternates"));
    }
    aowned.reset();
    const auto cfg_argv = shadow_git_argv({"config", "gc.auto", "0"});
    auto cfg_env = env;
    // shadowGit sets GIT_DIR to the repo it was given, which is tmp.
    const auto configured = run_git(cfg_argv, cfg_env, {});
    if (configured.code != 0) {
        std::filesystem::remove_all(tmp, ec);
        return std::unexpected(fail(configured.code < 0 ? EIO : configured.code,
                                    "shadow repository " + tmp + ": git config gc.auto 0: exit status " +
                                        std::to_string(configured.code) + ": " + trim_space(configured.err)));
    }
    if (::chmod(tmp.c_str(), 0700) != 0) {
        std::filesystem::remove_all(tmp, ec);
        return std::unexpected(fail(errno, "chmod " + tmp));
    }
    if (::rename(tmp.c_str(), repo.c_str()) != 0 && !file_exists(repo)) {
        const int err = errno;
        std::filesystem::remove_all(tmp, ec);
        return std::unexpected(fail(err, "rename " + tmp));
    }
    std::filesystem::remove_all(tmp, ec);
    return {};
}

std::expected<std::string, IoError> build_folder_git_view_at(const FolderRecord &folder, std::string_view view) {
    if (auto ensured = ensure_shadow_repo(folder); !ensured) {
        return std::unexpected(ensured.error());
    }
    const std::string shadow_objs = join_path(shadow_repo(folder), "objects");
    if (auto made = mkdir_at(parent_path(view), 0700); !made) {
        return std::unexpected(made.error());
    }
    std::error_code ec;
    std::filesystem::remove_all(view, ec);
    if (ec) {
        return std::unexpected(fail(ec.value(), ec.message()));
    }
    const int rootfd = ::open(folder.git->repo.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (rootfd < 0) {
        return std::unexpected(fail(errno, "folder " + folder.id + ": open its repository " + folder.git->repo + ": " +
                                              std::strerror(errno)));
    }
    Fd root(rootfd);
    if (auto copied = copy_repo_state(folder.git->repo, rootfd, "", view, folder.git->empty_hooks, {shadow_objs});
        !copied) {
        return std::unexpected(copied.error());
    }
    auto mods = module_dirs(folder.git->repo, rootfd, "");
    if (!mods) {
        return std::unexpected(mods.error());
    }
    for (const std::string &mod : *mods) {
        auto alts = lower_module_objects(folder.lowers, mod);
        alts.push_back(shadow_objs);
        if (auto copied = copy_repo_state(folder.git->repo, rootfd, mod, view, folder.git->empty_hooks, alts); !copied) {
            return std::unexpected(copied.error());
        }
    }
    return std::string(view);
}

std::expected<std::string, IoError> build_folder_git_view(const FolderRecord &folder) {
    return build_folder_git_view_at(folder, git_view_path(folder));
}

std::expected<void, IoError> sync_back_folder_git_view(const FolderRecord &folder, std::string_view view) {
    const int rootfd = ::open(folder.git->repo.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (rootfd < 0) {
        return std::unexpected(fail(errno, "folder " + folder.id + ": open its repository " + folder.git->repo + ": " +
                                              std::strerror(errno)));
    }
    Fd root(rootfd);
    for (const char *name : {"HEAD", "index"}) {
        // Absent is read's ENOENT (Go's errors.Is(err, os.ErrNotExist)); read
        // is not read_to_string, whose EINVAL for a byte that is not UTF-8
        // would refuse an index git wrote.
        auto want = ovl::sys::stdfs::read(join_path(view, name));
        if (!want) {
            if (want.error() == ENOENT) {
                continue;
            }
            return std::unexpected(fail(want.error(), "read " + std::string(name)));
        }
        auto have = read_beneath(folder.git->repo, rootfd, name);
        if (!have) {
            return std::unexpected(have.error());
        }
        const std::string want_bytes(reinterpret_cast<const char *>(want->data()), want->size());
        if (have->second && have->first == want_bytes) {
            continue;
        }
        if (auto wrote = write_beneath(folder.git->repo, rootfd, name, want_bytes); !wrote) {
            return wrote;
        }
    }
    const std::string objs = join_path(view, "objects");
    if (!std::filesystem::exists(objs)) {
        return {};
    }
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(objs, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        std::string rel = it->path().string().substr(objs.size());
        if (!rel.empty() && rel.front() == '/') {
            rel.erase(rel.begin());
        }
        if (rel.empty() || rel == ".") {
            continue;
        }
        if (rel == "info" || rel.rfind("info/", 0) == 0 || rel.find("incoming-") != std::string::npos) {
            if (it->is_directory()) {
                it.disable_recursion_pending();
            }
            continue;
        }
        const std::string target = join_path("objects", rel);
        if (it->is_directory()) {
            if (auto made = mkdir_beneath(folder.git->repo, rootfd, target); !made) {
                return made;
            }
            continue;
        }
        if (!it->is_regular_file()) {
            continue;
        }
        const int existing = open_beneath(rootfd, target, O_RDONLY | O_NOFOLLOW, 0);
        if (existing >= 0) {
            ::close(existing);
            continue;
        }
        auto data = ovl::sys::stdfs::read(it->path().string());
        if (!data) {
            return std::unexpected(fail(data.error(), "read " + it->path().string()));
        }
        if (auto wrote = write_beneath(folder.git->repo, rootfd, target,
                                      std::string_view(reinterpret_cast<const char *>(data->data()), data->size()));
            !wrote) {
            return wrote;
        }
    }
    if (ec) {
        return std::unexpected(fail(ec.value(), ec.message()));
    }
    return {};
}

std::string folder_repo_head(std::string_view repo) {
    const int rootfd = ::open(std::string(repo).c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (rootfd < 0) {
        return {};
    }
    Fd root(rootfd);
    std::string name = "HEAD";
    for (int i = 0; i < 5; ++i) {
        auto data = read_beneath(repo, rootfd, name);
        if (!data) {
            return {};
        }
        if (!data->second) {
            break;
        }
        const std::string v = trim_space(data->first);
        if (v.rfind("ref: ", 0) == 0) {
            const std::string ref = v.substr(5);
            if (ref.rfind("refs/", 0) != 0 || ref.find("..") != std::string::npos) {
                return {};
            }
            name = ref;
            continue;
        }
        if (is_oid(v)) {
            return v;
        }
        return {};
    }
    auto packed = read_beneath(repo, rootfd, "packed-refs");
    if (!packed || !packed->second) {
        return {};
    }
    std::istringstream lines(packed->first);
    std::string line;
    while (std::getline(lines, line)) {
        const auto sp = line.find(' ');
        if (sp == std::string::npos) {
            continue;
        }
        const std::string oid = line.substr(0, sp);
        const std::string ref = line.substr(sp + 1);
        if (ref == name && is_oid(oid)) {
            return oid;
        }
    }
    return {};
}

const std::vector<std::string> &last_git_argv() { return git_argv_slot(); }

std::string folder_head_bytes(const std::vector<std::string> &oids) {
    std::string body;
    for (std::size_t i = 0; i < oids.size(); ++i) {
        if (i != 0) {
            body.push_back('\n');
        }
        body.append(oids[i]);
    }
    body.push_back('\n');
    return body;
}

std::expected<void, IoError> write_folder_head(const FolderRecord &folder, const std::vector<std::string> &oids) {
    if (auto ensured = ensure_shadow_repo(folder); !ensured) {
        return ensured;
    }
    return atomic_write(shadow_repo(folder) + "/overlayfs-pipeline-folder-head", folder_head_bytes(oids));
}

} // namespace ws
