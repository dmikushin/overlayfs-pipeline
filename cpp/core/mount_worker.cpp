// SPDX-License-Identifier: GPL-2.0-or-later
// Go internal/engine/main.go execute (877-915) and mounted (938-1044).

#include "core/mount_worker.hpp"

#include "core/json_go.hpp"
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

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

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

int run_command(const std::vector<std::string> &argv, const std::string &cwd, bool isolate) {
    int ready[2];
    if (::pipe2(ready, O_CLOEXEC) != 0) return 1;
    const int flags = isolate ? CLONE_NEWUSER | CLONE_NEWNS | SIGCHLD : SIGCHLD;
    const pid_t child = isolate ? static_cast<pid_t>(::syscall(SYS_clone, flags, nullptr)) : ::fork();
    if (child < 0) { ::close(ready[0]); ::close(ready[1]); return 1; }
    if (child == 0) {
        ::close(ready[1]);
        if (isolate) { char byte; while (::read(ready[0], &byte, 1) < 0 && errno == EINTR) {} }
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
    if (isolate) {
        const std::string base = "/proc/" + std::to_string(child) + "/";
        int setgroups = ::open((base + "setgroups").c_str(), O_WRONLY | O_CLOEXEC);
        if (setgroups >= 0) { (void)write_all(setgroups, "deny\n"); ::close(setgroups); }
        const std::string id = "0 " + std::to_string(::getuid()) + " 1\n";
        int uid_map = ::open((base + "uid_map").c_str(), O_WRONLY | O_CLOEXEC);
        int gid_map = ::open((base + "gid_map").c_str(), O_WRONLY | O_CLOEXEC);
        const bool mapped = uid_map >= 0 && gid_map >= 0 && write_all(uid_map, id) && write_all(gid_map, id);
        if (uid_map >= 0) ::close(uid_map);
        if (gid_map >= 0) ::close(gid_map);
        if (mapped) (void)write_all(ready[1], "1");
    }
    ::close(ready[1]);
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) return WEXITSTATUS(status);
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
};

bool path_under(std::string_view path, std::string_view parent) {
    return path.size() > parent.size() && path.starts_with(parent) && path[parent.size()] == '/';
}

bool parse_cover(const json::Value &value, Cover &cover) {
    if (!value.is_object()) return false;
    const json::Value *dir = value.field("dir");
    if (dir == nullptr || dir->kind() != json::Value::Kind::String) return false;
    cover.dir = dir->str();
    if (const json::Value *writable = value.field("writable")) {
        if (writable->kind() != json::Value::Kind::Bool) return false;
        cover.writable = writable->boolean();
    }
    if (const json::Value *single = value.field("single")) {
        if (single->kind() != json::Value::Kind::Bool) return false;
        cover.single = single->boolean();
    }
    return true;
}

bool parse_isolation(std::string_view text, Isolation &isolation, std::string &error) {
    auto parsed = json::parse(text);
    if (!parsed) {
        error = "unexpected end of JSON input";
        return false;
    }
    if (!parsed->is_object()) {
        error = "json: cannot unmarshal non-object into Go value of type engine.isolation";
        return false;
    }
    if (const json::Value *network = parsed->field("network")) {
        if (network->kind() != json::Value::Kind::Bool) {
            error = "json: cannot unmarshal string into Go struct field .network of type bool";
            return false;
        }
        isolation.network = network->boolean();
    }
    if (const json::Value *minimal_root = parsed->field("minimal_root")) {
        if (minimal_root->kind() != json::Value::Kind::Bool) {
            error = "json: cannot unmarshal string into Go struct field .minimal_root of type bool";
            return false;
        }
        isolation.minimal_root = minimal_root->boolean();
    }
    for (const auto &[key, into] : std::initializer_list<std::pair<const char *, std::vector<Cover> *>>{
             {"covers", &isolation.covers}, {"exposes", &isolation.exposes}}) {
        const json::Value *items = parsed->field(key);
        if (items == nullptr || items->kind() == json::Value::Kind::Null) continue;
        if (!items->is_array()) {
            error = std::string("json: cannot unmarshal string into Go struct field .") + key + " of type []engine.cover";
            return false;
        }
        for (const json::Value &item : items->array()) {
            Cover cover;
            if (!parse_cover(item, cover)) {
                error = std::string("json: cannot unmarshal invalid value into Go struct field .") + key;
                return false;
            }
            into->push_back(std::move(cover));
        }
    }
    return true;
}

bool remount_read_only(const std::string &path) {
    struct statfs st {};
    if (::statfs(path.c_str(), &st) != 0) return false;
    constexpr unsigned long locked = MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME | MS_NODIRATIME | MS_RELATIME;
    return ::mount("", path.c_str(), "", MS_BIND | MS_REMOUNT | MS_RDONLY | (st.f_flags & locked), "") == 0;
}

bool make_directories(const std::string &path) {
    std::error_code error;
    std::filesystem::create_directories(path, error);
    return !error;
}

bool bind_source(int fd, const Cover &cover, const std::string &target) {
    if (!make_directories(target)) return false;
    const std::string source = "/proc/self/fd/" + std::to_string(fd);
    if (::mount(source.c_str(), target.c_str(), "", MS_BIND | MS_REC, "") != 0) return false;
    return cover.writable || remount_read_only(target);
}

bool isolate_network() {
    if (::unshare(CLONE_NEWNET) != 0) return false;
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    ifreq request{};
    std::strncpy(request.ifr_name, "lo", IFNAMSIZ - 1);
    const bool ok = ::ioctl(fd, SIOCGIFFLAGS, &request) == 0 &&
                    ((request.ifr_flags |= IFF_UP), ::ioctl(fd, SIOCSIFFLAGS, &request) == 0);
    const int saved = errno;
    ::close(fd);
    errno = saved;
    return ok;
}

bool apply_isolation(const Isolation &isolation) {
    // Project minimal-root isolation requires Go's whole pivot/fork protocol;
    // operator workers never receive it.
    if (isolation.minimal_root) { errno = EINVAL; return false; }
    std::vector<std::pair<Cover, int>> exposes;
    for (const Cover &cover : isolation.exposes) {
        bool covered = false;
        for (const Cover &parent : isolation.covers) covered = covered || path_under(cover.dir, parent.dir);
        if (!covered) continue;
        const int fd = ::open(cover.dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0) exposes.emplace_back(cover, fd);
        else if (errno != ENOENT) return false;
    }
    if (::mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, "") != 0) return false;
    std::vector<Cover> covered;
    for (const Cover &cover : isolation.covers) {
        if (::access(cover.dir.c_str(), F_OK) != 0) { if (errno == ENOENT) continue; return false; }
        const char *mode = cover.dir == "/tmp" ? "mode=1777" : "mode=0755";
        if (::mount("build-snapshotter-cover", cover.dir.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, mode) != 0) return false;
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
        if (!cover.writable && ::mount("", cover.dir.c_str(), "", MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, "") != 0) return false;
    }
    return true;
}

int worker(const std::string &target, const std::vector<SnapMount> &snapshot, const Isolation *isolation,
           const std::vector<std::string> &argv) {
    if (::mount("", "/", "", MS_REC | MS_PRIVATE, "") != 0) {
        std::fprintf(stderr, "mount worker: make mounts private: %s\n", std::strerror(errno));
        return 1;
    }
    char resolved[PATH_MAX];
    if (::realpath(target.c_str(), resolved) == nullptr) {
        std::fprintf(stderr, "%s\n", std::strerror(errno));
        return 1;
    }
    if (target != resolved) {
        std::fprintf(stderr, "mount path %s cannot contain symlinks (resolves to %s)\n", target.c_str(), resolved);
        return 1;
    }
    DIR *dir = ::opendir(target.c_str());
    if (dir == nullptr) {
        std::fprintf(stderr, "%s\n", std::strerror(errno));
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
        std::fprintf(stderr, "mount path %s must be empty\n", target.c_str());
        return 1;
    }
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
    if (isolation != nullptr && !apply_isolation(*isolation)) {
        std::fprintf(stderr, "mount worker: apply isolation: %s\n", std::strerror(errno));
        return 1;
    }
    if (isolation != nullptr && !isolation->network && !isolate_network()) {
        std::fprintf(stderr, "mount worker: new network namespace: %s\n", std::strerror(errno));
        return 1;
    }
    close_on_exec_above2();
    return run_command(argv, target, isolation != nullptr);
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
    return 1;
}

int mount_worker_main(int argc, char **argv) {
    // mounted(ctx,args), Go main.go:938: PATH, JSON []Mount, JSON isolation,
    // then command and arguments. archiveSnapshot and restoreSnapshot pass null.
    int status = 1;
    if (argc < 4 || argv[0][0] != '/') {
        std::fprintf(stderr, "invalid mount-worker arguments\n");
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
            std::string error;
            valid = parse_isolation(argv[2], isolation, error);
            if (!valid) std::fprintf(stderr, "%s\n", error.c_str());
            else applied = &isolation;
        }
        if (valid) {
            std::vector<std::string> command;
            for (int i = 3; i < argc; ++i) command.emplace_back(argv[i]);
            status = worker(argv[0], mounts, applied, command);
        }
    }
    if (status != 0) {
        std::fputs(slog_text_line("exit status " + std::to_string(status),
                                  {{"component", "workspaced"}, {"exit", std::to_string(status)}}).c_str(), stderr);
    }
    return status;
}

} // namespace ws
