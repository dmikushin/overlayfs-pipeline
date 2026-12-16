// SPDX-License-Identifier: GPL-2.0-or-later
// Go internal/engine/main.go execute (877-915) and mounted (938-1044).

#include "core/mount_worker.hpp"

#include "core/json_go.hpp"
#include "core/path_util.hpp"

#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <dirent.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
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

std::string signal_exit(int signal, bool core_dumped) {
    std::string name = ::strsignal(signal);
    for (char &c : name) c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    if (core_dumped) name += " (core dumped)";
    return "signal: " + name;
}

int run_command(const std::vector<std::string> &argv, const std::string &cwd) {
    const pid_t child = ::fork();
    if (child < 0) return 1;
    if (child == 0) {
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
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

int worker(const std::string &target, const std::vector<SnapMount> &snapshot, const std::vector<std::string> &argv) {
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
    close_on_exec_above2();
    return run_command(argv, target);
}

} // namespace

int run_mount_worker(const std::string &target, const std::vector<SnapMount> &snapshot,
                     const std::vector<std::string> &argv, int lease_fd, volatile sig_atomic_t *child_pid) {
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
        std::vector<std::string> words{"mount-worker", target, mounts, "null"};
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
    if (argc < 4 || argv[0][0] != '/') {
        std::fprintf(stderr, "invalid mount-worker arguments\n");
        status = 2;
    } else if (std::string_view(argv[2]) != "null") {
        std::fprintf(stderr, "invalid character in isolation JSON\n");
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
        if (valid) {
            std::vector<std::string> command;
            for (int i = 3; i < argc; ++i) command.emplace_back(argv[i]);
            status = worker(argv[0], mounts, command);
        }
    }
    if (status != 0) {
        std::string exit = "exit status " + std::to_string(status);
        if (status >= 128) exit = signal_exit(status - 128, false);
        std::fputs(slog_text_line(exit, {{"component", "workspaced"},
                                  {"exit", std::to_string(status >= 128 ? 1 : status)}}).c_str(), stderr);
    }
    return status;
}

} // namespace ws
