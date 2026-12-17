// SPDX-License-Identifier: GPL-2.0-or-later
// Go internal/engine/main.go execute (877-915) and mounted (938-1044).

#include "core/mount_worker.hpp"

#include "core/json_go.hpp"
#include "core/control_config.hpp"
#include "core/killpoint.hpp"
#include "core/path_util.hpp"

#include <fcntl.h>
#include <limits.h>
#include <linux/openat2.h>
#include <net/if.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <dirent.h>

#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

extern char **environ;

namespace ws {
namespace {

bool write_all(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const ssize_t n = ::write(fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

// Go's exec.Command with a nil Stdin opens os.DevNull for the child. The
// mount-worker's fork helper and inline fork daemon are both started that way
// (forkmount.go forkMountHelper through exec.Command, mountFork through
// sessionCommand), so their stdin is /dev/null, never the worker's.
bool redirect_stdin_to_dev_null() {
    const int fd = ::open("/dev/null", O_RDONLY);
    if (fd < 0) return false;
    if (fd != STDIN_FILENO) {
        if (::dup2(fd, STDIN_FILENO) != STDIN_FILENO) {
            (void)::close(fd);
            return false;
        }
        if (fd > STDERR_FILENO) (void)::close(fd);
    }
    return true;
}

void close_on_exec_above2() {
    DIR *fds = ::opendir("/proc/self/fd");
    if (fds == nullptr) return;
    const int directory_fd = ::dirfd(fds);
    while (dirent *entry = ::readdir(fds)) {
        char *end = nullptr;
        const long parsed = std::strtol(entry->d_name, &end, 10);
        if (*entry->d_name == '\0' || *end != '\0' || parsed <= 2 || parsed == directory_fd) continue;
        (void)::fcntl(static_cast<int>(parsed), F_SETFD, FD_CLOEXEC);
    }
    ::closedir(fds);
}

// syscall.writeIDMappings: open O_RDWR, write, close; the first failing call's
// errno (0 when all succeed).
int write_id_file(const std::string &path, std::string_view data) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return errno;
    if (::write(fd, data.data(), data.size()) < 0) {
        const int saved = errno;
        ::close(fd);
        return saved;
    }
    return ::close(fd) != 0 ? errno : 0;
}

// exec.LookPath for the path cmd.Run's fork/exec error names: a name with a
// slash is itself, else the first $PATH entry holding a regular executable.
std::string look_path(const std::string &name) {
    if (name.find('/') != std::string::npos) return name;
    const char *env = std::getenv("PATH");
    std::string_view dirs = env != nullptr ? env : "";
    for (;;) {
        const std::size_t colon = dirs.find(':');
        std::string dir(dirs.substr(0, colon));
        if (dir.empty()) dir = ".";
        const std::string path = dir + "/" + name;
        struct stat st {};
        if (::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0) return path;
        if (colon == std::string_view::npos) break;
        dirs.remove_prefix(colon + 1);
    }
    return name;
}

std::string signal_exit(int signal, bool core_dumped) {
    std::string name = ::strsignal(signal);
    for (char &c : name) c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    if (core_dumped) name += " (core dumped)";
    return "signal: " + name;
}

int run_command(const std::vector<std::string> &argv, const std::string &cwd, bool isolate, std::string &error) {
    int ready[2];
    if (::pipe2(ready, O_CLOEXEC) != 0) return 1;
    const int flags = isolate ? CLONE_NEWUSER | CLONE_NEWNS | SIGCHLD : SIGCHLD;
    const pid_t child = isolate ? static_cast<pid_t>(::syscall(SYS_clone, flags, nullptr)) : ::fork();
    if (child < 0) {
        const int saved = errno;
        error = "fork/exec " + look_path(argv[0]) + ": " + go_errno_text(saved);
        ::close(ready[0]);
        ::close(ready[1]);
        return 1;
    }
    if (child == 0) {
        ::close(ready[1]);
        if (isolate) {
            // Go's child reads the parent's mapping errno and execs only when
            // the maps were written; no byte means the parent refused.
            char byte = 0;
            ssize_t n;
            while ((n = ::read(ready[0], &byte, 1)) < 0 && errno == EINTR) {}
            if (n != 1) ::_exit(1);
        }
        ::close(ready[0]);
        (void)::setsid();
        std::vector<char *> words;
        words.reserve(argv.size() + 1);
        for (const std::string &word : argv) words.push_back(const_cast<char *>(word.c_str()));
        words.push_back(nullptr);
        if (::chdir(cwd.c_str()) != 0) {
            std::fprintf(stderr, "chdir %s: %s\n", cwd.c_str(), std::strerror(errno));
            ::_exit(1);
        }
        ::execvp(words[0], words.data());
        std::fprintf(stderr, "%s: %s\n", argv[0].c_str(), std::strerror(errno));
        ::_exit(1);
    }
    ::close(ready[0]);
    int mapping_error = 0;
    if (isolate) {
        // syscall.writeUidGidMappings' order: uid_map, setgroups (ENOENT is
        // no error), gid_map; root maps to root (Go's ContainerID 0 HostID 0).
        const std::string base = "/proc/" + std::to_string(child) + "/";
        const std::string id = "0 0 1\n";
        mapping_error = write_id_file(base + "uid_map", id);
        if (mapping_error == 0) {
            mapping_error = write_id_file(base + "setgroups", "deny");
            if (mapping_error == ENOENT) mapping_error = 0;
        }
        if (mapping_error == 0) mapping_error = write_id_file(base + "gid_map", id);
        if (mapping_error == 0) (void)write_all(ready[1], "1");
    }
    ::close(ready[1]);
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (mapping_error != 0) {
        // os.StartProcess's error for a child that failed before exec:
        // &PathError{Op: "fork/exec", Path: cmd.Path, Err: errno}.
        error = "fork/exec " + look_path(argv[0]) + ": " + go_errno_text(mapping_error);
        return 1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

struct Cover {
    std::string dir;
    bool writable = false;
    bool single = false;
};

struct Isolation {
    std::vector<Cover> covers;
    std::vector<Cover> exposes;
    bool network = false;
    bool minimal_root = false;
    // isolation.go ForkDevice/ForkLayers/ForkBinary: set by the mount worker
    // for a verification folder, never sent in the JSON payload.
    bool fork_device = false;
    std::vector<std::string> fork_layers;
    std::string fork_binary;
};

constexpr std::string_view kForkLayerDir = "/.overlayfs-pipeline/layers";
constexpr std::string_view kForkBinaryPath = "/.overlayfs-pipeline/fuse-overlayfs";
constexpr long kFuseSuperMagic = 0x65735546;

bool path_under(std::string_view path, std::string_view parent) {
    return path.size() > parent.size() && path.starts_with(parent) && path[parent.size()] == '/';
}

std::string json_kind(const json::Value &value) {
    switch (value.kind()) {
    case json::Value::Kind::Null: return "null";
    case json::Value::Kind::Bool: return "bool";
    case json::Value::Kind::Int: return "number";
    case json::Value::Kind::String: return "string";
    case json::Value::Kind::Array: return "array";
    case json::Value::Kind::Object: return "object";
    }
    return "null";
}

// encoding/json matches a key to a field name case-insensitively (ASCII here:
// the isolation struct's names are ASCII).
bool field_is(std::string_view key, std::string_view name) {
    if (key.size() != name.size()) return false;
    for (std::size_t i = 0; i < key.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(key[i])) != name[i]) return false;
    }
    return true;
}

// PATH is the element's Go path below the unnamed struct (".covers.0"). An
// element that is not an object is refused naming the path without "Go struct
// field" (Go: "json: cannot unmarshal number into .exposes.0 of type
// engine.cover"); a field inside it is a struct-field refusal at PATH.field.
bool parse_cover(const json::Value &value, Cover &cover, const std::string &path, std::string &error) {
    if (!value.is_object()) {
        error = "json: cannot unmarshal " + json_kind(value) + " into " + path + " of type engine.cover";
        return false;
    }
    for (const auto &[raw_key, member] : value.object()) {
        const std::string key = field_is(raw_key, "dir") ? "dir"
                                : field_is(raw_key, "writable") ? "writable"
                                : field_is(raw_key, "single") ? "single" : "";
        if (key == "dir") {
            if (member.kind() != json::Value::Kind::String && !member.is_null()) {
                error = go_json_field_type_error(json_kind(member), std::string(path), "dir", "string");
                return false;
            }
            if (member.kind() == json::Value::Kind::String) cover.dir = member.str();
        } else if (key == "writable" || key == "single") {
            if (member.kind() != json::Value::Kind::Bool && !member.is_null()) {
                error = go_json_field_type_error(json_kind(member), std::string(path), key, "bool");
                return false;
            }
            if (member.kind() == json::Value::Kind::Bool) {
                if (key == "writable") cover.writable = member.boolean();
                else cover.single = member.boolean();
            }
        }
    }
    return true;
}

bool parse_isolation(std::string_view text, Isolation &isolation, std::string &error) {
    std::vector<std::pair<std::string, JsonMember>> members;
    if (!go_json_members(text, "engine.isolation", members, error)) return false;
    const auto parsed = json::parse(text);
    if (!parsed) { error = parsed.error(); return false; }
    for (const auto &[raw_key, value] : parsed->object()) {
        std::string key;
        for (const char *name : {"covers", "exposes", "network", "minimal_root"}) {
            if (field_is(raw_key, name)) key = name;
        }
        if (key == "network" || key == "minimal_root") {
            if (value.kind() != json::Value::Kind::Bool && !value.is_null()) {
                error = go_json_field_type_error(json_kind(value), "", key, "bool");
                return false;
            }
            if (value.kind() == json::Value::Kind::Bool) {
                if (key == "network") isolation.network = value.boolean();
                else isolation.minimal_root = value.boolean();
            }
            continue;
        }
        if (key != "covers" && key != "exposes") continue;
        if (value.is_null()) continue;
        if (!value.is_array()) {
            error = go_json_field_type_error(json_kind(value), "", key, "[]engine.cover");
            return false;
        }
        std::vector<Cover> *into = key == "covers" ? &isolation.covers : &isolation.exposes;
        for (std::size_t i = 0; i < value.array().size(); ++i) {
            Cover cover;
            const std::string path = "." + key + "." + std::to_string(i);
            if (!parse_cover(value.array()[i], cover, path, error)) return false;
            into->push_back(std::move(cover));
        }
    }
    return true;
}

thread_local std::string isolation_step_error;

bool isolation_fail(std::string text) {
    isolation_step_error = std::move(text) + ": " + go_errno_text(errno);
    return false;
}

bool isolation_fail_errno(std::string text, int err) {
    isolation_step_error = std::move(text) + ": " + go_errno_text(err);
    return false;
}

int log_workspaced_error(const std::string &message, int code) {
    std::fputs(slog_text_line(message, {{"component", "workspaced"}, {"exit", std::to_string(code)}}).c_str(), stderr);
    return code;
}

bool remount_read_only(const std::string &path) {
    struct statfs st {};
    if (::statfs(path.c_str(), &st) != 0) return isolation_fail("mount worker: statfs " + path);
    constexpr unsigned long locked = MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME | MS_NODIRATIME | MS_RELATIME;
    if (::mount("", path.c_str(), "", MS_BIND | MS_REMOUNT | MS_RDONLY | (st.f_flags & locked), "") != 0) {
        return isolation_fail("mount worker: remount " + path + " read-only");
    }
    return true;
}

// os.MkdirAll(PATH, MODE): ERROR is its fs.PathError text ("mkdir P: errno").
bool make_directories(const std::string &path, std::string &error, mode_t mode = 0755) {
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0) {
        if (S_ISDIR(st.st_mode)) return true;
        error = go_path_error("mkdir", path, ENOTDIR);
        return false;
    }
    const std::size_t slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0 && !make_directories(path.substr(0, slash), error, mode)) return false;
    if (::mkdir(path.c_str(), mode) != 0) {
        const int saved = errno;
        if (::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return true;
        error = go_path_error("mkdir", path, saved);
        return false;
    }
    return true;
}

// os.WriteFile(PATH, nil, MODE): create or truncate; ERROR is its PathError.
bool create_file(const std::string &path, mode_t mode, std::string &error) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) {
        error = go_path_error("open", path, errno);
        return false;
    }
    if (::close(fd) != 0) {
        error = go_path_error("close", path, errno);
        return false;
    }
    return true;
}

bool read_link(const std::string &path, std::string &target) {
    char buffer[PATH_MAX];
    const ssize_t n = ::readlink(path.c_str(), buffer, sizeof buffer);
    if (n < 0) return false;
    target.assign(buffer, static_cast<std::size_t>(n));
    return true;
}

// openNoSymlinks (isolation.go:571-577): unix.Openat2 with RESOLVE_NO_SYMLINKS.
int open_no_symlinks(const std::string &dir, int &error) {
    struct open_how how {};
    how.flags = O_PATH | O_DIRECTORY | O_CLOEXEC;
    how.resolve = RESOLVE_NO_SYMLINKS;
    const long fd = ::syscall(SYS_openat2, AT_FDCWD, dir.c_str(), &how, sizeof how);
    if (fd < 0) {
        error = errno;
        return -1;
    }
    return static_cast<int>(fd);
}

std::string link_refusal(const std::string &dir) {
    return dir + " runs through a symlink; symlinks are refused in declared paths: " + go_errno_text(ELOOP);
}

// coverSubmounts (isolation.go:169-193): an empty read-only tmpfs over every
// mount below DIR; a parent cover already hides what is beneath it.
bool cover_submounts(const std::string &dir, std::string &error) {
    std::ifstream input("/proc/self/mountinfo");
    if (!input) {
        error = go_path_error("open", "/proc/self/mountinfo", errno);
        return false;
    }
    std::vector<std::string> below;
    std::string line;
    while (std::getline(input, line)) {
        std::vector<std::string> fields;
        for (std::size_t at = 0; at < line.size();) {
            const std::size_t end = line.find(' ', at);
            const std::size_t stop = end == std::string::npos ? line.size() : end;
            if (stop > at) fields.push_back(line.substr(at, stop - at));
            at = stop + 1;
        }
        if (fields.size() > 4 && path_under(fields[4], dir)) below.push_back(fields[4]);
    }
    std::sort(below.begin(), below.end());
    std::vector<std::string> covered;
    for (const std::string &point : below) {
        bool hidden = false;
        for (const std::string &done : covered) hidden = hidden || point == done || path_under(point, done);
        if (hidden) continue;
        if (::mount("build-snapshotter-cover", point.c_str(), "tmpfs", MS_RDONLY | MS_NOSUID | MS_NODEV,
                    "mode=0555") != 0) {
            error = "cover " + point + ": " + go_errno_text(errno);
            return false;
        }
        covered.push_back(point);
    }
    return true;
}

bool bind_source(int fd, const Cover &cover, const std::string &target) {
    if (std::string error; !make_directories(target, error)) {
        isolation_step_error = "mount worker: make the mount point " + target + ": " + error;
        return false;
    }
    const std::string source = "/proc/self/fd/" + std::to_string(fd);
    if (::mount(source.c_str(), target.c_str(), "", MS_BIND | MS_REC, "") != 0) {
        return isolation_fail("mount worker: bind " + target + " back");
    }
    return cover.writable || remount_read_only(target);
}

bool isolate_network() {
    if (::unshare(CLONE_NEWNET) != 0) return isolation_fail("mount worker: new network namespace");
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return isolation_fail("mount worker: socket for loopback");
    ifreq request{};
    std::strncpy(request.ifr_name, "lo", IFNAMSIZ - 1);
    if (::ioctl(fd, SIOCGIFFLAGS, &request) != 0) {
        const bool result = isolation_fail("mount worker: read loopback flags");
        ::close(fd);
        return result;
    }
    request.ifr_flags |= IFF_UP;
    if (::ioctl(fd, SIOCSIFFLAGS, &request) != 0) {
        const bool result = isolation_fail("mount worker: bring loopback up");
        ::close(fd);
        return result;
    }
    ::close(fd);
    return true;
}

// isolation.go pivot(): builds the project build's minimal root and makes it
// this mount namespace's root; the old root is detached.
bool apply_minimal_root(const Isolation &isolation) {
    constexpr const char *kSystemDirs[] = {"/usr", "/etc", "/opt", "/bin", "/sbin", "/lib", "/lib64", "/lib32"};
    constexpr const char *kDevices[] = {"null", "zero", "full", "random", "urandom", "tty"};
    constexpr const char *kWorkerBinary = "/.overlayfs-pipeline/workspaced";
    const auto at = [](std::string_view path) { return std::string("/tmp") + std::string(path); };
    const auto dir_of = [](const std::string &path) {
        const std::size_t slash = path.rfind('/');
        if (slash == std::string::npos) return std::string(".");
        return clean_path(path.substr(0, slash + 1));
    };
    struct PivotSource {
        std::string dir;
        bool writable = false;
        bool single = false;
        int fd = -1;
        std::string link;
        bool is_file = false;
    };
    std::vector<PivotSource> sources;
    std::vector<int> opened;
    // PivotSource.fd is a borrowed alias of an entry in opened, not an owner:
    // CloseFds below closes each descriptor once when the pivot scope ends.
    struct CloseFds {
        std::vector<int> *fds;
        explicit CloseFds(std::vector<int> &owned) : fds(&owned) {}
        CloseFds(const CloseFds &) = delete;
        CloseFds &operator=(const CloseFds &) = delete;
        CloseFds(CloseFds &&other) noexcept : fds(other.fds) { other.fds = nullptr; }
        CloseFds &operator=(CloseFds &&other) noexcept {
            if (this != &other) {
                release();
                fds = other.fds;
                other.fds = nullptr;
            }
            return *this;
        }
        ~CloseFds() { release(); }
        void release() noexcept {
            if (fds != nullptr) {
                for (const int fd : *fds) {
                    ::close(fd);
                }
                fds = nullptr;
            }
        }
    };
    static_assert(!std::is_copy_constructible_v<CloseFds>);
    static_assert(std::is_move_constructible_v<CloseFds>);
    CloseFds closer{opened};
    const auto add = [&](const std::string &dir, bool writable, bool single, bool file) {
        std::string link;
        if (!file && read_link(dir, link)) {
            sources.push_back({dir, writable, single, -1, link, false});
            return true;
        }
        int flags = O_PATH | O_CLOEXEC;
        if (!file) flags |= O_DIRECTORY;
        const int fd = ::open(dir.c_str(), flags);
        if (fd < 0) {
            const int saved = errno;
            if (saved == ENOENT) return true;
            return isolation_fail_errno("mount worker: open " + dir + " for the build's root", saved);
        }
        opened.push_back(fd);
        sources.push_back({dir, writable, single, fd, {}, file});
        return true;
    };
    for (const char *dir : kSystemDirs) {
        if (!add(dir, false, false, false)) return false;
    }
    for (const Cover &expose : isolation.exposes) {
        int err = 0;
        const int fd = open_no_symlinks(expose.dir, err);
        if (fd < 0) {
            if (err == ENOENT) continue;
            if (err == ELOOP) {
                isolation_step_error = "mount worker: " + expose.dir + " for the build: " + link_refusal(expose.dir);
                return false;
            }
            return isolation_fail_errno("mount worker: " + expose.dir + " for the build", err);
        }
        opened.push_back(fd);
        sources.push_back({expose.dir, expose.writable, expose.single, fd, {}, false});
    }
    for (const char *dev : kDevices) {
        if (!add(std::string("/dev/") + dev, true, false, true)) return false;
    }
    if (isolation.fork_device) {
        if (!add("/dev/fuse", true, false, true)) return false;
    }
    if (isolation.network) {
        const std::string dir = "/run/systemd/resolve";
        int err = 0;
        const int fd = open_no_symlinks(dir, err);
        if (fd < 0) {
            if (err != ENOENT) {
                if (err == ELOOP) {
                    isolation_step_error = "mount worker: " + dir + " for name resolution: " + link_refusal(dir);
                    return false;
                }
                return isolation_fail_errno("mount worker: " + dir + " for name resolution", err);
            }
        } else {
            opened.push_back(fd);
            sources.push_back({dir, false, false, fd, {}, false});
        }
    }
    std::vector<int> layer_fds;
    int fork_binary_fd = -1;
    for (const std::string &dir : isolation.fork_layers) {
        const int fd = ::open(dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) {
            const int saved = errno;
            return isolation_fail_errno("mount worker: open the layer " + dir, saved);
        }
        opened.push_back(fd);
        layer_fds.push_back(fd);
    }
    if (!isolation.fork_binary.empty()) {
        const int fd = ::open(isolation.fork_binary.c_str(), O_PATH | O_CLOEXEC);
        if (fd < 0) {
            const int saved = errno;
            return isolation_fail_errno("mount worker: open the fork " + isolation.fork_binary, saved);
        }
        opened.push_back(fd);
        fork_binary_fd = fd;
    }
    // The new root lives on a tmpfs mounted over /tmp of this namespace
    // (every source is already open).
    if (::mount("build-snapshotter-root", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") != 0) {
        const int saved = errno;
        return isolation_fail_errno("mount worker: new root", saved);
    }
    struct PrivateDir {
        const char *path;
        const char *mode;
    };
    for (const PrivateDir &dir : {PrivateDir{"/tmp", "1777"}, PrivateDir{"/run", "0755"}, PrivateDir{"/dev/shm", "1777"}}) {
        std::string error;
        if (!make_directories(at(dir.path), error, 0755)) {
            isolation_step_error = error;
            return false;
        }
        if (::mount("build-snapshotter-private", at(dir.path).c_str(), "tmpfs", MS_NOSUID | MS_NODEV,
                    (std::string("mode=") + dir.mode).c_str()) != 0) {
            const int saved = errno;
            return isolation_fail_errno(std::string("mount worker: private ") + dir.path, saved);
        }
    }
    for (const PivotSource &src : sources) {
        const std::string target = at(src.dir);
        std::string error;
        if (!make_directories(dir_of(target), error, 0755)) {
            isolation_step_error = error;
            return false;
        }
        if (!src.link.empty()) {
            if (::symlink(src.link.c_str(), target.c_str()) != 0) {
                const int saved = errno;
                return isolation_fail_errno("mount worker: link " + src.dir, saved);
            }
            continue;
        }
        if (src.is_file) {
            if (!create_file(target, 0666, error)) {
                isolation_step_error = error;
                return false;
            }
        } else if (!make_directories(target, error, 0755)) {
            isolation_step_error = error;
            return false;
        }
        const unsigned long flags = src.single ? MS_BIND : (MS_BIND | MS_REC);
        const std::string from = "/proc/self/fd/" + std::to_string(src.fd);
        int mount_err = 0;
        if (::mount(from.c_str(), target.c_str(), "", flags, "") != 0) {
            const int saved = errno;
            mount_err = saved;
            if (saved == EINVAL && src.single) {
                // Mounts under it are locked (they came from the host): bind
                // it with them and cover each with an empty read-only tmpfs.
                if (::mount(from.c_str(), target.c_str(), "", MS_BIND | MS_REC, "") == 0) {
                    mount_err = 0;
                    if (!cover_submounts(target, error)) {
                        isolation_step_error = "mount worker: bind " + src.dir + " into the build's root: " + error;
                        return false;
                    }
                } else {
                    mount_err = errno;
                }
            }
        }
        if (mount_err != 0) {
            return isolation_fail_errno("mount worker: bind " + src.dir + " into the build's root", mount_err);
        }
        if (!src.writable) {
            struct statfs st {};
            if (::statfs(target.c_str(), &st) != 0) {
                const int saved = errno;
                isolation_step_error = go_errno_text(saved);
                return false;
            }
            constexpr unsigned long locked = MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME | MS_NODIRATIME | MS_RELATIME;
            if (::mount("", target.c_str(), "", MS_BIND | MS_REMOUNT | MS_RDONLY | (st.f_flags & locked), "") != 0) {
                const int saved = errno;
                return isolation_fail_errno("mount worker: remount " + src.dir + " read-only", saved);
            }
        }
    }
    if (fork_binary_fd >= 0) {
        std::string error;
        if (!make_directories(at("/.overlayfs-pipeline"), error, 0755)) {
            isolation_step_error = error;
            return false;
        }
        if (!create_file(at(kForkBinaryPath), 0555, error)) {
            isolation_step_error = error;
            return false;
        }
        const std::string from = "/proc/self/fd/" + std::to_string(fork_binary_fd);
        if (::mount(from.c_str(), at(kForkBinaryPath).c_str(), "", MS_BIND, "") != 0) {
            const int saved = errno;
            return isolation_fail_errno("mount worker: bind the fork " + isolation.fork_binary, saved);
        }
    }
    for (std::size_t i = 0; i < layer_fds.size(); ++i) {
        const std::string target = at(std::string(kForkLayerDir) + "/" + std::to_string(i));
        std::string error;
        if (!make_directories(target, error, 0700)) {
            isolation_step_error = error;
            return false;
        }
        const std::string from = "/proc/self/fd/" + std::to_string(layer_fds[i]);
        if (::mount(from.c_str(), target.c_str(), "", MS_BIND, "") != 0) {
            const int saved = errno;
            return isolation_fail_errno(
                "mount worker: bind the layer " + isolation.fork_layers[i] + " for the verification folder", saved);
        }
    }
    // A /dev/pts of its own and the usual links.
    {
        std::string error;
        if (!make_directories(at("/dev/pts"), error, 0755)) {
            isolation_step_error = error;
            return false;
        }
        if (::mount("devpts", at("/dev/pts").c_str(), "devpts", MS_NOSUID | MS_NOEXEC,
                    "newinstance,ptmxmode=0666,mode=0620") == 0) {
            (void)::symlink("pts/ptmx", at("/dev/ptmx").c_str());
        }
    }
    for (const auto &[link, target] : {std::pair<const char *, const char *>{"/dev/fd", "/proc/self/fd"},
                                       {"/dev/stdin", "/proc/self/fd/0"},
                                       {"/dev/stdout", "/proc/self/fd/1"},
                                       {"/dev/stderr", "/proc/self/fd/2"}}) {
        (void)::symlink(target, at(link).c_str());
    }
    {
        std::string error;
        if (!make_directories(at("/proc"), error, 0555)) {
            isolation_step_error = error;
            return false;
        }
        if (::mount("proc", at("/proc").c_str(), "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, "") != 0) {
            const int saved = errno;
            return isolation_fail_errno("mount worker: mount the build's /proc", saved);
        }
    }
    // The worker's own binary, bound read-only into the new root.
    {
        std::string error;
        if (!make_directories(at("/.overlayfs-pipeline"), error, 0755)) {
            isolation_step_error = error;
            return false;
        }
        if (!create_file(at(kWorkerBinary), 0555, error)) {
            isolation_step_error = error;
            return false;
        }
        if (::mount("/proc/self/exe", at(kWorkerBinary).c_str(), "", MS_BIND, "") != 0) {
            const int saved = errno;
            return isolation_fail_errno("mount worker: bind its binary into the build's root", saved);
        }
        if (::mount("", at(kWorkerBinary).c_str(), "", MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, "") != 0) {
            const int saved = errno;
            return isolation_fail_errno("mount worker: remount its binary read-only", saved);
        }
    }
    // Into the new root; the old one is detached.
    {
        std::string error;
        if (!make_directories(at("/.oldroot"), error, 0700)) {
            isolation_step_error = error;
            return false;
        }
        if (::syscall(SYS_pivot_root, "/tmp", at("/.oldroot").c_str()) != 0) {
            const int saved = errno;
            return isolation_fail_errno("mount worker: pivot_root", saved);
        }
        if (::chdir("/") != 0) {
            const int saved = errno;
            isolation_step_error = go_errno_text(saved);
            return false;
        }
        if (::umount2("/.oldroot", MNT_DETACH) != 0) {
            const int saved = errno;
            return isolation_fail_errno("mount worker: detach the old root", saved);
        }
        (void)::rmdir("/.oldroot");
        if (::mount("", "/", "", MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, "") != 0) {
            const int saved = errno;
            return isolation_fail_errno("mount worker: make the build's root read-only", saved);
        }
    }
    return true;
}

bool apply_isolation(const Isolation &isolation) {
    if (isolation.minimal_root) return apply_minimal_root(isolation);
    std::vector<std::pair<Cover, int>> exposes;
    for (const Cover &cover : isolation.exposes) {
        bool covered = false;
        for (const Cover &parent : isolation.covers) covered = covered || path_under(cover.dir, parent.dir);
        if (!covered) continue;
        const int fd = ::open(cover.dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0) exposes.emplace_back(cover, fd);
        else if (errno != ENOENT) return isolation_fail("mount worker: open " + cover.dir + " to bind it back");
    }
    if (::mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, "") != 0) {
        return isolation_fail("mount worker: mount the build's /proc");
    }
    std::vector<Cover> covered;
    for (const Cover &cover : isolation.covers) {
        // Go skips only a directory os.Stat reports missing; any other stat
        // failure falls through to the mount, which reports its own error.
        if (::access(cover.dir.c_str(), F_OK) != 0 && errno == ENOENT) continue;
        const char *mode = cover.dir == "/tmp" ? "mode=1777" : "mode=0755";
        if (::mount("build-snapshotter-cover", cover.dir.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, mode) != 0) {
            return isolation_fail("mount worker: cover " + cover.dir);
        }
        covered.push_back(cover);
    }
    for (const auto &[cover, fd] : exposes) {
        if (!bind_source(fd, cover, cover.dir)) {
            ::close(fd);
            return false;
        }
        ::close(fd);
    }
    for (const Cover &cover : covered) {
        if (!cover.writable && ::mount("", cover.dir.c_str(), "", MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, "") != 0) {
            return isolation_fail("mount worker: make the cover of " + cover.dir + " read-only");
        }
    }
    return true;
}

// build-exec-gate's child (main.go:1046-1067): its own user/mount namespace
// (root mapped to root), a session of its own, the gate pipe as fd 3, cwd
// TARGET, and the command after `build-exec-gate --`.
int start_gated_child(const int gate_read, const std::string &target, const std::vector<std::string> &argv,
                      std::string &error) {
    constexpr const char *kWorkerBinary = "/.overlayfs-pipeline/workspaced";
    int ready[2];
    if (::pipe2(ready, O_CLOEXEC) != 0) {
        const int saved = errno;
        error = "mount worker: gate pipe: " + go_errno_text(saved);
        return -1;
    }
    int child_pipe[2];
    if (::pipe2(child_pipe, O_CLOEXEC) != 0) {
        const int saved = errno;
        ::close(ready[0]);
        ::close(ready[1]);
        error = "mount worker: gate pipe: " + go_errno_text(saved);
        return -1;
    }
    const int flags = CLONE_NEWUSER | CLONE_NEWNS | SIGCHLD;
    const pid_t child = static_cast<pid_t>(::syscall(SYS_clone, flags, nullptr));
    if (child < 0) {
        const int saved = errno;
        ::close(ready[0]);
        ::close(ready[1]);
        ::close(child_pipe[0]);
        ::close(child_pipe[1]);
        error = "fork/exec " + std::string(kWorkerBinary) + ": " + go_errno_text(saved);
        return -1;
    }
    if (child == 0) {
        ::close(ready[1]);
        ::close(child_pipe[0]);
        char byte = 0;
        ssize_t n;
        while ((n = ::read(ready[0], &byte, 1)) < 0 && errno == EINTR) {}
        if (n != 1) ::_exit(1);
        ::close(ready[0]);
        if (::setsid() < 0) {
            const int saved = errno;
            (void)::write(child_pipe[1], &saved, sizeof saved);
            ::_exit(127);
        }
        if (gate_read != 3) {
            if (::dup2(gate_read, 3) != 3) {
                const int saved = errno;
                (void)::write(child_pipe[1], &saved, sizeof saved);
                ::_exit(127);
            }
            ::close(gate_read);
        }
        // The gate pipe is O_CLOEXEC; fd 3 must survive the exec into
        // build-exec-gate (Go's ExtraFiles clears close-on-exec on it).
        (void)::fcntl(3, F_SETFD, 0);
        if (::chdir(target.c_str()) != 0) {
            const int saved = errno;
            (void)::write(child_pipe[1], &saved, sizeof saved);
            ::_exit(127);
        }
        std::vector<std::string> words{kWorkerBinary, "build-exec-gate", "--"};
        words.insert(words.end(), argv.begin(), argv.end());
        std::vector<char *> exec_argv;
        exec_argv.reserve(words.size() + 1);
        for (std::string &word : words) exec_argv.push_back(word.data());
        exec_argv.push_back(nullptr);
        ::execve(kWorkerBinary, exec_argv.data(), ::environ);
        const int saved = errno;
        (void)::write(child_pipe[1], &saved, sizeof saved);
        ::_exit(127);
    }
    ::close(ready[0]);
    ::close(child_pipe[1]);
    const std::string base = "/proc/" + std::to_string(child) + "/";
    const std::string id = "0 0 1\n";
    int mapping_error = write_id_file(base + "uid_map", id);
    if (mapping_error == 0) {
        mapping_error = write_id_file(base + "setgroups", "deny\n");
        if (mapping_error == ENOENT) mapping_error = 0;
    }
    if (mapping_error == 0) mapping_error = write_id_file(base + "gid_map", id);
    if (mapping_error == 0) (void)write_all(ready[1], "1");
    ::close(ready[1]);
    int child_errno = 0;
    ssize_t got;
    do {
        got = ::read(child_pipe[0], &child_errno, sizeof child_errno);
    } while (got < 0 && errno == EINTR);
    ::close(child_pipe[0]);
    if (mapping_error != 0 || got > 0) {
        int status = 0;
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        error = "fork/exec " + std::string(kWorkerBinary) + ": " +
                go_errno_text(mapping_error != 0 ? mapping_error : child_errno);
        return -1;
    }
    return child;
}

// leaveOldNamespace (main.go:1098-1121): nsenter into the gated child's mount
// namespace (a copy of the minimal root only), then re-exec this binary as
// mount-worker-wait, which writes the gate byte and reaps the build.
int run_project_build(const std::string &target, const std::vector<std::string> &argv, std::string &error) {
    constexpr const char *kWorkerBinary = "/.overlayfs-pipeline/workspaced";
    constexpr const char *kNsenter = "/usr/bin/nsenter";
    struct stat st {};
    if (::stat(kNsenter, &st) != 0) {
        const int saved = errno;
        error = std::string("mount worker: ") + kNsenter +
                " (util-linux) is required to run a project build: " + go_path_error("stat", kNsenter, saved);
        return 1;
    }
    int gate[2];
    if (::pipe2(gate, O_CLOEXEC) != 0) {
        const int saved = errno;
        error = "mount worker: gate pipe: " + go_errno_text(saved);
        return 1;
    }
    const pid_t child = start_gated_child(gate[0], target, argv, error);
    if (child < 0) {
        ::close(gate[0]);
        ::close(gate[1]);
        return 1;
    }
    ::close(gate[0]);
    // The write end crosses the exec into nsenter and mount-worker-wait (the
    // child must not hold it).
    if (::fcntl(gate[1], F_SETFD, 0) < 0) {
        const int saved = errno;
        error = "mount worker: gate pipe: " + go_errno_text(saved);
        return 1;
    }
    const std::string child_arg = std::to_string(child);
    const std::string gate_arg = std::to_string(gate[1]);
    std::vector<std::string> words{"nsenter", "--mount=/proc/" + child_arg + "/ns/mnt", "--", kWorkerBinary,
                                   "mount-worker-wait", child_arg, gate_arg};
    std::vector<char *> exec_argv;
    exec_argv.reserve(words.size() + 1);
    for (std::string &word : words) exec_argv.push_back(word.data());
    exec_argv.push_back(nullptr);
    ::execve(kNsenter, exec_argv.data(), ::environ);
    const int saved = errno;
    error = std::string("mount worker: exec nsenter into the build's mount namespace: ") + go_errno_text(saved);
    return 1;
}

std::string go_path_dir(const std::string &path) {
    if (path.empty()) return ".";
    const std::size_t slash = path.rfind('/');
    if (slash == std::string::npos) return ".";
    return clean_path(path.substr(0, slash + 1));
}

std::string go_base_name(const std::string &path) {
    if (path.empty()) return ".";
    const std::string clean = clean_path(path);
    if (clean == "/") return "/";
    const std::size_t slash = clean.rfind('/');
    return slash == std::string::npos ? clean : clean.substr(slash + 1);
}

// forkFiles and openForkFiles (forkmount.go:113-151): the verification
// folder's layers and fork binary, bound by the minimal-root pivot.
struct ForkFiles {
    std::string bin;
    std::vector<std::string> layers;
    std::vector<std::string> options;
};

bool open_fork_files(const SnapMount &mount, ForkFiles &out, std::string &error) {
    out = ForkFiles{};
    out.bin = mount.source;
    std::map<std::string, int> bound;
    const auto bind = [&](const std::string &dir) {
        const auto found = bound.find(dir);
        if (found != bound.end()) return found->second;
        const int index = static_cast<int>(out.layers.size());
        bound.emplace(dir, index);
        out.layers.push_back(dir);
        return index;
    };
    for (const std::string &option : mount.options) {
        const std::size_t eq = option.find('=');
        const std::string key = eq == std::string::npos ? option : option.substr(0, eq);
        const std::string value = eq == std::string::npos ? std::string() : option.substr(eq + 1);
        if (key != "lowerdir" && key != "upperdir" && key != "workdir") {
            out.options.push_back(option); // a flag (verify_cost): no path to bind
            continue;
        }
        std::vector<std::string> paths;
        for (std::size_t at = 0;;) {
            const std::size_t colon = value.find(':', at);
            const std::size_t stop = colon == std::string::npos ? value.size() : colon;
            const std::string dir = value.substr(at, stop - at);
            if (key == "lowerdir") {
                paths.push_back(std::string(kForkLayerDir) + "/" + std::to_string(bind(dir)));
            } else {
                paths.push_back(std::string(kForkLayerDir) + "/" + std::to_string(bind(go_path_dir(dir))) + "/" +
                                go_base_name(dir));
            }
            if (colon == std::string::npos) break;
            at = colon + 1;
        }
        std::string joined;
        for (std::size_t i = 0; i < paths.size(); ++i) {
            if (i != 0) joined.push_back(':');
            joined += paths[i];
        }
        out.options.push_back(key + "=" + joined);
    }
    (void)error;
    return true;
}

// forkFiles.mount (forkmount.go:158-189): after the pivot, the verification
// folder is mounted by fork-mount-helper in a copied mount namespace, its
// mount shared back into this one; /dev/fuse, the fork binary and the layer
// binds then leave the build's root.
bool mount_fork_files(const ForkFiles &f, const std::string &target, std::string &error, int &exit_code) {
    exit_code = 1;
    constexpr const char *kWorkerBinary = "/.overlayfs-pipeline/workspaced";
    if (::mount("", target.c_str(), "", MS_SHARED, "") != 0) {
        const int saved = errno;
        error = "mount worker: make " + target + " shared for the verification folder: " + go_errno_text(saved);
        return false;
    }
    std::string options;
    for (std::size_t i = 0; i < f.options.size(); ++i) {
        if (i != 0) options.push_back(',');
        options += f.options[i];
    }
    const pid_t helper = static_cast<pid_t>(::syscall(SYS_clone, CLONE_NEWNS | SIGCHLD, nullptr));
    if (helper < 0) {
        const int saved = errno;
        error = "mount worker: the fork did not mount the verification folder at " + target + ": fork/exec " +
                std::string(kWorkerBinary) + ": " + go_errno_text(saved);
        return false;
    }
    if (helper == 0) {
        if (!redirect_stdin_to_dev_null()) ::_exit(127);
        if (::setsid() < 0) ::_exit(127);
        (void)::dup2(STDERR_FILENO, STDOUT_FILENO);
        if (::chdir("/") != 0) ::_exit(127);
        std::vector<std::string> words{kWorkerBinary, "fork-mount-helper", target, options};
        std::vector<char *> args;
        args.reserve(words.size() + 1);
        for (std::string &word : words) args.push_back(word.data());
        args.push_back(nullptr);
        ::execve(kWorkerBinary, args.data(), ::environ);
        ::_exit(127);
    }
    int status = 0;
    while (::waitpid(helper, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::string why;
        if (WIFEXITED(status)) {
            why = "exit status " + std::to_string(WEXITSTATUS(status));
            if (WEXITSTATUS(status) > 0) exit_code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            why = signal_exit(WTERMSIG(status), false);
        } else why = "exit status 1";
        error = "mount worker: the fork did not mount the verification folder at " + target + ": " + why;
        return false;
    }
    // The mount worker (the PID namespace's init) killed with the daemon
    // serving: the namespace and the daemon go with it.
    WS_KILL_POINT("vfolder-mounted");
    if (::mount("", target.c_str(), "", MS_PRIVATE, "") != 0) {
        const int saved = errno;
        error = "mount worker: make " + target + " private again: " + go_errno_text(saved);
        return false;
    }
    std::vector<std::string> detach{"/dev/fuse", std::string(kForkBinaryPath)};
    for (std::size_t i = 0; i < f.layers.size(); ++i) {
        detach.push_back(std::string(kForkLayerDir) + "/" + std::to_string(i));
    }
    for (const std::string &dir : detach) {
        if (::umount2(dir.c_str(), MNT_DETACH) != 0) {
            const int saved = errno;
            error = "mount worker: detach " + dir + " from the build's root: " + go_errno_text(saved);
            return false;
        }
    }
    struct statfs st {};
    const int statfs_error = ::statfs(target.c_str(), &st) != 0 ? errno : 0;
    if (statfs_error != 0 || static_cast<long>(st.f_type) != kFuseSuperMagic) {
        char type[32];
        std::snprintf(type, sizeof type, "0x%llx", static_cast<unsigned long long>(st.f_type));
        error = "mount worker: " + target + " is not the fork's mount after the helper (statfs type " +
                std::string(type) + ", " +
                (statfs_error != 0 ? go_errno_text(statfs_error) : std::string("<nil>")) + ")";
        return false;
    }
    return true;
}

int worker(const std::string &target, const std::vector<SnapMount> &snapshot, const Isolation *isolation,
           const std::vector<std::string> &argv, std::string &error) {
    if (::mount("", "/", "", MS_REC | MS_PRIVATE, "") != 0) {
        const int saved = errno;
        error = "mount worker: make mounts private: " + go_errno_text(saved);
        return 1;
    }
    char resolved[PATH_MAX];
    if (::realpath(target.c_str(), resolved) == nullptr) {
        const int saved = errno;
        error = go_path_error("lstat", target, saved);
        return 1;
    }
    if (target != resolved) {
        error = "mount path " + target + " cannot contain symlinks (resolves to " + resolved + ")";
        return 1;
    }
    DIR *dir = ::opendir(target.c_str());
    if (dir == nullptr) {
        const int saved = errno;
        error = go_path_error("open", target, saved);
        return 1;
    }
    bool empty = true;
    while (dirent *entry = ::readdir(dir)) {
        if (std::string_view(entry->d_name) != "." && std::string_view(entry->d_name) != "..") {
            empty = false;
            break;
        }
    }
    ::closedir(dir);
    if (!empty) {
        error = "mount path " + target + " must be empty";
        return 1;
    }
    // Go mounted's first closeOnExecAbove2 (main.go:976), before the mounts:
    // the fork's daemon, the fork helper and the build command must not
    // inherit the build's lease on fd 3; the worker process itself holds it.
    close_on_exec_above2();
    std::optional<ForkFiles> deferred;
    for (const SnapMount &mount : snapshot) {
        if (mount.type == "bind") {
            unsigned long flags = MS_BIND;
            bool ro = false;
            for (const std::string &option : mount.options) {
                if (option == "rbind") flags |= MS_REC;
                if (option == "ro") ro = true;
            }
            if (::mount(mount.source.c_str(), target.c_str(), "bind", flags, "") != 0) return 1;
            if (ro && ::mount("", target.c_str(), "", flags | MS_REMOUNT | MS_RDONLY, "") != 0) return 1;
        } else if (mount.type == "fuse-overlayfs-fork") {
            if (isolation != nullptr && isolation->minimal_root) {
                // Mounted after the pivot, from a namespace that never held
                // the host tree (forkmount.go startForkInRoot).
                if (deferred.has_value()) {
                    error = "mount worker: more than one verification folder for " + target;
                    return 1;
                }
                ForkFiles files;
                if (!open_fork_files(mount, files, error)) return 1;
                deferred = std::move(files);
                continue;
            }
            std::string options;
            for (const std::string &option : mount.options) {
                if (!options.empty()) options.push_back(',');
                options += option;
            }
            const pid_t fuse = ::fork();
            if (fuse < 0) return 1;
            if (fuse == 0) {
                // Go mountFork uses sessionCommand then sets Cmd.Dir = "/".
                // The verification daemon must not keep the request's directory
                // as its cwd when it daemonizes, because the namespace's covers
                // may subsequently hide that path.
                if (!redirect_stdin_to_dev_null()) ::_exit(127);
                if (::setsid() < 0 || ::chdir("/") != 0) ::_exit(127);
                ::execl(mount.source.c_str(), mount.source.c_str(), "-o", options.c_str(), target.c_str(), nullptr);
                ::_exit(127);
            }
            int status = 0;
            while (::waitpid(fuse, &status, 0) < 0 && errno == EINTR) {}
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return 1;
        } else if (mount.type == "overlay") {
            std::string options;
            for (const std::string &option : mount.options) {
                if (!options.empty()) options.push_back(',');
                options += option;
            }
            if (::mount(mount.source.c_str(), target.c_str(), "overlay", 0, options.c_str()) != 0) return 1;
        } else return 1;
    }
    std::optional<Isolation> isolation_holder;
    const Isolation *iso = isolation;
    if (deferred.has_value() && isolation != nullptr) {
        isolation_holder = *isolation;
        isolation_holder->fork_device = true;
        isolation_holder->fork_layers = deferred->layers;
        isolation_holder->fork_binary = deferred->bin;
        iso = &*isolation_holder;
    }
    // Go's mounted returns these errors; main logs the error as its record.
    if (iso != nullptr && !apply_isolation(*iso)) {
        error = isolation_step_error;
        return 1;
    }
    if (deferred.has_value()) {
        int exit_code = 1;
        if (!mount_fork_files(*deferred, target, error, exit_code)) return exit_code;
    }
    close_on_exec_above2();
    if (iso != nullptr && !iso->network && !isolate_network()) {
        error = isolation_step_error;
        return 1;
    }
    if (iso != nullptr && iso->minimal_root) {
        return run_project_build(target, argv, error);
    }
    return run_command(argv, target, iso != nullptr, error);
}

} // namespace

int run_mount_worker(const std::string &target, const std::vector<SnapMount> &snapshot,
                     const std::vector<std::string> &argv, std::string isolation_json, int lease_fd,
                     volatile sig_atomic_t *child_pid) {
    if (argv.empty()) return 1;
    char self[4096];
    const ssize_t self_n = ::readlink("/proc/self/exe", self, sizeof self - 1);
    if (self_n <= 0 || self_n >= static_cast<ssize_t>(sizeof self - 1)) return 1;
    self[self_n] = '\0';
    std::string mounts = "[";
    for (std::size_t i = 0; i < snapshot.size(); ++i) {
        if (i != 0) mounts += ',';
        const SnapMount &mount = snapshot[i];
        mounts += "{\"Type\":" + json::Value::string(mount.type).dump() + ",\"Source\":" +
                  json::Value::string(mount.source).dump() + ",\"Target\":" +
                  json::Value::string(mount.target).dump() + ",\"Options\":[";
        for (std::size_t j = 0; j < mount.options.size(); ++j) {
            if (j != 0) mounts += ',';
            mounts += json::Value::string(mount.options[j]).dump();
        }
        mounts += "]}";
    }
    mounts += "]";
    int ready[2];
    if (::pipe2(ready, O_CLOEXEC) != 0) return 1;
    const pid_t child = static_cast<pid_t>(::syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | SIGCHLD, nullptr));
    if (child < 0) { ::close(ready[0]); ::close(ready[1]); return 1; }
    if (child_pid != nullptr) *child_pid = child;
    if (child == 0) {
        ::close(ready[1]);
        char byte;
        while (::read(ready[0], &byte, 1) < 0 && errno == EINTR) {}
        ::close(ready[0]);
        (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
        (void)::setsid();
        if (lease_fd >= 0 && ::dup2(lease_fd, 3) != 3) {
            ::_exit(127);
        }
        close_on_exec_above2();
        // Go's os/exec clears close-on-exec on ExtraFiles when it gives the
        // mount worker the lease as fd 3 (main.go:913); the mounting worker
        // starts with fd 3 inherited and closeOnExecAbove2 marks it again
        // before any child of the worker runs.
        if (lease_fd >= 0 && ::fcntl(3, F_SETFD, 0) < 0) {
            ::_exit(127);
        }
        std::vector<std::string> words{"mount-worker", target, mounts, std::move(isolation_json)};
        words.insert(words.end(), argv.begin(), argv.end());
        std::vector<char *> exec_argv;
        exec_argv.reserve(words.size() + 1);
        exec_argv.push_back(self);
        for (std::string &word : words) exec_argv.push_back(word.data());
        exec_argv.push_back(nullptr);
        ::execv(self, exec_argv.data());
        ::_exit(127);
    }
    ::close(ready[0]);
    const std::string id = "0 " + std::to_string(::getuid()) + " 1\n";
    const std::string gid = "0 " + std::to_string(::getgid()) + " 1\n";
    const std::string base = "/proc/" + std::to_string(child) + "/";
    int setgroups = ::open((base + "setgroups").c_str(), O_WRONLY | O_CLOEXEC);
    if (setgroups >= 0) { (void)write_all(setgroups, "deny\n"); ::close(setgroups); }
    int uid_map = ::open((base + "uid_map").c_str(), O_WRONLY | O_CLOEXEC);
    int gid_map = ::open((base + "gid_map").c_str(), O_WRONLY | O_CLOEXEC);
    const bool mapped = uid_map >= 0 && gid_map >= 0 && write_all(uid_map, id) && write_all(gid_map, gid);
    if (uid_map >= 0) ::close(uid_map);
    if (gid_map >= 0) ::close(gid_map);
    if (mapped) (void)write_all(ready[1], "1");
    ::close(ready[1]);
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (child_pid != nullptr) *child_pid = -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

int mount_worker_main(int argc, char **argv) {
    // mounted(ctx,args), Go main.go:938: PATH, JSON []Mount, JSON isolation,
    // then command and arguments. archiveSnapshot and restoreSnapshot pass null.
    int status = 1;
    std::string error;
    if (argc < 4 || argv[0][0] != '/') {
        error = "invalid mount-worker arguments";
        status = 2;
    } else if (auto parsed = json::parse(argv[1]); !parsed || !parsed->is_array()) {
        std::fprintf(stderr, "invalid mount JSON\n");
    } else {
        std::vector<SnapMount> mounts;
        bool valid = true;
        for (const json::Value &row : parsed->array()) {
            if (!row.is_object()) { valid = false; break; }
            const json::Value *type = row.field("Type");
            const json::Value *source = row.field("Source");
            const json::Value *options = row.field("Options");
            if (type == nullptr || source == nullptr || options == nullptr || type->kind() != json::Value::Kind::String ||
                source->kind() != json::Value::Kind::String || options->kind() != json::Value::Kind::Array) {
                valid = false;
                break;
            }
            SnapMount mount;
            mount.type = type->str();
            mount.source = source->str();
            for (const json::Value &option : options->array()) {
                if (option.kind() != json::Value::Kind::String) { valid = false; break; }
                mount.options.push_back(option.str());
            }
            if (!valid) break;
            mounts.push_back(std::move(mount));
        }
        Isolation isolation;
        const Isolation *applied = nullptr;
        if (valid && std::string_view(argv[2]) != "null") {
            valid = parse_isolation(argv[2], isolation, error);
            if (valid) applied = &isolation;
        }
        if (valid) {
            std::vector<std::string> command;
            for (int i = 3; i < argc; ++i) command.emplace_back(argv[i]);
            status = worker(argv[0], mounts, applied, command, error);
        }
    }
    // Go's main logs mounted's error as one ERROR record: the error's own
    // text (json, isolation step, fork/exec), else the command's "exit status N".
    if (status != 0) {
        const bool signalled = error.empty() && status >= 128;
        std::string msg = !error.empty() ? error
                          : signalled   ? signal_exit(status - 128, false)
                                        : "exit status " + std::to_string(status);
        const int exit_code = signalled ? 1 : status;
        std::fputs(slog_text_line(msg, {{"component", "workspaced"}, {"exit", std::to_string(exit_code)}}).c_str(), stderr);
        return exit_code;
    }
    return 0;
}

int mount_worker_wait(int argc, char **argv) {
    // mountWorkerWait (main.go:1127-1190): CHILD GATE-FD, run as pid 1 of the
    // build's PID namespace in the build's mount namespace.
    const auto log_error = [](const std::string &message, int code) {
        std::fputs(slog_text_line(message, {{"component", "workspaced"}, {"exit", std::to_string(code)}}).c_str(), stderr);
        return code;
    };
    if (argc != 3) return log_error("mount-worker-wait CHILD GATE-FD", 2);
    const auto atoi_go = [](std::string_view text) -> std::pair<int, std::optional<std::string>> {
        int value = 0;
        const auto [end, error] = std::from_chars(text.begin(), text.end(), value);
        if (error == std::errc{} && end == text.end()) return {value, std::nullopt};
        const char *why = error == std::errc::result_out_of_range ? "value out of range" : "invalid syntax";
        return {0, "strconv.Atoi: parsing " + go_quote(text) + ": " + why};
    };
    const auto [child, child_error] = atoi_go(argv[1]);
    if (child_error) return log_error(*child_error, 2);
    const auto [gate_fd, gate_error] = atoi_go(argv[2]);
    if (gate_error) return log_error(*gate_error, 2);
    static volatile sig_atomic_t forward_child = 0;
    forward_child = child;
    const auto forward = [](int) {
        const int pid = static_cast<int>(forward_child);
        if (pid > 0) (void)::kill(pid, SIGKILL);
    };
    struct sigaction action {};
    action.sa_handler = forward;
    ::sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    (void)::sigaction(SIGTERM, &action, nullptr);
    (void)::sigaction(SIGINT, &action, nullptr);
    (void)::sigaction(SIGHUP, &action, nullptr);
    if (::getpid() != 1) {
        return log_error("mount-worker-wait is pid " + std::to_string(::getpid()) +
                             ", not the init of the build's PID namespace; refusing to run",
                         1);
    }
    // In the build's mount namespace now: the command may start.
    const char byte = 1;
    ssize_t written;
    do {
        written = ::write(gate_fd, &byte, 1);
    } while (written < 0 && errno == EINTR);
    if (written != 1) {
        const int saved = errno;
        (void)::kill(child, SIGKILL);
        return log_error("mount-worker-wait: open the build's gate: " + go_path_error("write", "gate", saved), 1);
    }
    (void)::close(gate_fd);
    int status = -1;
    for (;;) {
        int ws = 0;
        const pid_t pid = ::wait4(-1, &ws, 0, nullptr);
        if (pid < 0 && errno == EINTR) continue;
        if (pid < 0) break; // ECHILD: nothing left
        if (pid != child) continue;
        if (WIFEXITED(ws)) status = WEXITSTATUS(ws);
        else if (WIFSIGNALED(ws)) status = 128 + WTERMSIG(ws);
        // Pid 1 of the build's PID namespace: -1 reaches every other process
        // of it, and nothing outside.
        (void)::kill(-1, SIGKILL);
    }
    if (status < 0) status = 1;
    ::_exit(status);
}

int fork_mount_helper(int argc, char **argv) {
    // forkMountHelper (forkmount.go:194-200): execs the fork bound into the
    // minimal root with the prepared options.
    if (argc != 3) return log_workspaced_error("fork-mount-helper TARGET OPTIONS", 2);
    std::vector<std::string> words{"fuse-overlayfs", "-o", argv[2], argv[1]};
    std::vector<char *> args;
    args.reserve(words.size() + 1);
    for (std::string &word : words) args.push_back(word.data());
    args.push_back(nullptr);
    ::execve(std::string(kForkBinaryPath).c_str(), args.data(), ::environ);
    const int saved = errno;
    return log_workspaced_error("fork-mount-helper: exec the fork: " + go_errno_text(saved), 1);
}

} // namespace ws
