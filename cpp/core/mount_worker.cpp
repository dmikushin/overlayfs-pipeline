// SPDX-License-Identifier: GPL-2.0-or-later
// Go internal/engine/main.go execute (877-915) and mounted (938-1044).

#include "core/mount_worker.hpp"

#include "core/json_go.hpp"

#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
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

int command_status(const std::vector<std::string> &argv, const std::string &cwd) {
    std::vector<char *> words;
    words.reserve(argv.size() + 1);
    for (const std::string &word : argv) words.push_back(const_cast<char *>(word.c_str()));
    words.push_back(nullptr);
    const pid_t child = ::fork();
    if (child < 0) return 127;
    if (child == 0) {
        (void)::setsid();
        (void)::chdir(cwd.c_str());
        ::execvp(words[0], words.data());
        ::_exit(127);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
}

int worker(const std::string &target, const std::vector<SnapMount> &snapshot, const std::vector<std::string> &argv) {
    if (::mount("", "/", "", MS_REC | MS_PRIVATE, "") != 0) return 127;
    for (const SnapMount &mount : snapshot) {
        if (mount.type == "bind") {
            unsigned long flags = MS_BIND;
            bool ro = false;
            for (const std::string &option : mount.options) {
                if (option == "rbind") flags |= MS_REC;
                if (option == "ro") ro = true;
            }
            if (::mount(mount.source.c_str(), target.c_str(), "bind", flags, "") != 0) return 127;
            if (ro && ::mount("", target.c_str(), "", flags | MS_REMOUNT | MS_RDONLY, "") != 0) return 127;
        } else if (mount.type == "fuse-overlayfs-fork") {
            std::string options;
            for (const std::string &option : mount.options) {
                if (!options.empty()) options.push_back(',');
                options += option;
            }
            const pid_t fuse = ::fork();
            if (fuse < 0) return 127;
            if (fuse == 0) {
                ::execl(mount.source.c_str(), mount.source.c_str(), "-o", options.c_str(), target.c_str(), nullptr);
                ::_exit(127);
            }
            int status = 0;
            while (::waitpid(fuse, &status, 0) < 0 && errno == EINTR) {}
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return 127;
        } else if (mount.type == "overlay") {
            std::string options;
            for (const std::string &option : mount.options) {
                if (!options.empty()) options.push_back(',');
                options += option;
            }
            if (::mount(mount.source.c_str(), target.c_str(), "overlay", 0, options.c_str()) != 0) return 127;
        } else return 127;
    }
    return command_status(argv, target);
}

} // namespace

int run_mount_worker(const std::string &target, const std::vector<SnapMount> &snapshot,
                     const std::vector<std::string> &argv) {
    if (argv.empty()) return 127;
    char self[4096];
    const ssize_t self_n = ::readlink("/proc/self/exe", self, sizeof self - 1);
    if (self_n <= 0 || self_n >= static_cast<ssize_t>(sizeof self - 1)) return 127;
    self[self_n] = '\0';
    std::string mounts = "[";
    for (std::size_t i = 0; i < snapshot.size(); ++i) {
        if (i != 0) mounts += ',';
        const SnapMount &mount = snapshot[i];
        mounts += "{\"Type\":" + json::Value::string(mount.type).dump() + ",\"Source\":" +
                  json::Value::string(mount.source).dump() + ",\"Target\":\"\",\"Options\":[";
        for (std::size_t j = 0; j < mount.options.size(); ++j) {
            if (j != 0) mounts += ',';
            mounts += json::Value::string(mount.options[j]).dump();
        }
        mounts += "]}";
    }
    mounts += "]";
    int ready[2];
    if (::pipe2(ready, O_CLOEXEC) != 0) return 127;
    const pid_t child = static_cast<pid_t>(::syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | SIGCHLD, nullptr));
    if (child < 0) { ::close(ready[0]); ::close(ready[1]); return 127; }
    if (child == 0) {
        ::close(ready[1]);
        char byte;
        while (::read(ready[0], &byte, 1) < 0 && errno == EINTR) {}
        ::close(ready[0]);
        (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
        ::_exit(worker(target, snapshot, argv));
    }
    ::close(ready[0]);
    const std::string id = std::to_string(::getuid()) + " 0 1\n";
    const std::string gid = std::to_string(::getgid()) + " 0 1\n";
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
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
}

int mount_worker_main(int argc, char **argv) {
    // mounted(ctx,args), Go main.go:938: PATH, json []Mount, json nil isolation,
    // then command and arguments. archiveSnapshot and restoreSnapshot always
    // pass nil isolation, so another JSON value is not accepted by this slice.
    if (argc < 4 || argv[0][0] != '/') return 2;
    auto parsed = json::parse(argv[1]);
    if (!parsed || !parsed->is_array() || std::string_view(argv[2]) != "null") return 1;
    std::vector<SnapMount> mounts;
    for (const json::Value &row : parsed->array()) {
        if (!row.is_object()) return 1;
        const json::Value *type = row.field("Type");
        const json::Value *source = row.field("Source");
        const json::Value *options = row.field("Options");
        if (type == nullptr || source == nullptr || options == nullptr || type->kind() != json::Value::Kind::String ||
            source->kind() != json::Value::Kind::String || options->kind() != json::Value::Kind::Array) return 1;
        SnapMount mount;
        mount.type = type->str();
        mount.source = source->str();
        for (const json::Value &option : options->array()) {
            if (option.kind() != json::Value::Kind::String) return 1;
            mount.options.push_back(option.str());
        }
        mounts.push_back(std::move(mount));
    }
    std::vector<std::string> command;
    for (int i = 3; i < argc; ++i) command.emplace_back(argv[i]);
    return run_mount_worker(argv[0], mounts, command);
}

} // namespace ws
