// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/sysx.hpp"

#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <string>
#include <vector>

extern char **environ;

namespace ws::sysx {

namespace {

void close_if_not_std(int fd) {
    if (fd > 2) {
        ::close(fd);
    }
}

// The fork's env_with: environ without the entries whose name is in NAMES,
// then the name=value entries of ADD.
std::vector<std::string> env_with(const std::vector<std::string> &names, const std::vector<std::string> &add) {
    std::vector<std::string> env;
    std::vector<std::string> prefixes;
    prefixes.reserve(names.size());
    for (const std::string &name : names) {
        prefixes.push_back(name + "=");
    }
    for (char **e = environ; e != nullptr && *e != nullptr; ++e) {
        const std::string_view entry(*e);
        bool overridden = false;
        for (const std::string &prefix : prefixes) {
            if (entry.compare(0, prefix.size(), prefix) == 0) {
                overridden = true;
                break;
            }
        }
        if (!overridden) {
            env.emplace_back(entry);
        }
    }
    env.insert(env.end(), add.begin(), add.end());
    return env;
}

} // namespace

int get_pid() noexcept { return ::getpid(); }

std::string get_env(std::string_view name) {
    const std::string key(name);
    const char *value = std::getenv(key.c_str());
    return value == nullptr ? std::string() : std::string(value);
}

Realtime realtime_clock() noexcept {
    struct timespec ts {};
    if (::clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return {};
    }
    return {static_cast<int64_t>(ts.tv_sec), static_cast<int>(ts.tv_nsec)};
}

LocalTime local_time(int64_t sec) noexcept {
    const time_t t = static_cast<time_t>(sec);
    struct tm local {};
    if (::localtime_r(&t, &local) == nullptr) {
        return {};
    }
    LocalTime out;
    out.year = local.tm_year + 1900;
    out.month = local.tm_mon + 1;
    out.day = local.tm_mday;
    out.hour = local.tm_hour;
    out.minute = local.tm_min;
    out.second = local.tm_sec;
    out.offset_seconds = static_cast<int>(local.tm_gmtoff);
    out.ok = true;
    return out;
}

namespace {

// The child half of spawn_session between fork and exec: setsid first (R13),
// so a failure of everything after it is reported on the status pipe.
void spawn_session_child(int fd_count, const int (*fds)[2], int status_fd, int dup2_in, const int dup2_out[2],
                         bool close_all_fds, const char *program, const char *cwd, bool search_path,
                         char *const *argv, char *const *envp) {
    if (::setsid() < 0) {
        const int err = errno;
        const ssize_t written = ::write(status_fd, &err, sizeof(err));
        (void)written;
        ::_exit(127);
    }
    if (close_all_fds) {
        ::syscall(SYS_close_range, 3, ~0U, 0);
    }
    if (dup2_in >= 0 && ::dup2(fds[dup2_in][0], 0) < 0) {
        ::_exit(127);
    }
    if (::dup2(fds[dup2_out[0]][1], 1) < 0 || ::dup2(fds[dup2_out[1]][1], 2) < 0) {
        ::_exit(127);
    }
    for (int i = 0; i < fd_count; ++i) {
        close_if_not_std(fds[i][0]);
        close_if_not_std(fds[i][1]);
    }
    if (cwd[0] != '\0' && ::chdir(cwd) < 0) {
        const int err = errno;
        const ssize_t written = ::write(status_fd, &err, sizeof(err));
        (void)written;
        ::_exit(127);
    }
    if (search_path) {
        ::execvpe(program, argv, envp);
    } else {
        ::execv(program, argv);
    }
    const int err = errno;
    const ssize_t written = ::write(status_fd, &err, sizeof(err));
    (void)written;
    ::_exit(127);
}

} // namespace

std::expected<ovl::sys::Spawned, int>
spawn_session(std::string_view program, const std::vector<std::string> &args,
              const std::vector<std::string> &env_list, const SessionSpawn &spawn) {
    std::vector<int> opened;
    for (const auto &pipe : spawn.pipes) {
        opened.push_back(pipe[0]);
        opened.push_back(pipe[1]);
    }
    opened.push_back(spawn.status_pipe[0]);
    opened.push_back(spawn.status_pipe[1]);
    auto close_opened = [&] {
        for (int fd : opened) {
            close_if_not_std(fd);
        }
    };
    for (const auto &pipe : spawn.pipes) {
        if (::pipe2(const_cast<int *>(pipe), O_CLOEXEC) < 0) {
            const int saved = errno;
            close_opened();
            return std::unexpected(saved);
        }
    }
    const std::string program_str(program);
    const std::string cwd_str(spawn.cwd);
    std::vector<std::string> argv_strings;
    argv_strings.reserve(args.size() + 1);
    argv_strings.push_back(program_str);
    for (const std::string &a : args) {
        argv_strings.push_back(a);
    }
    std::vector<char *> argv;
    argv.reserve(argv_strings.size() + 1);
    for (std::string &a : argv_strings) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    std::vector<std::string> env_strings;
    if (spawn.env_is_list) {
        // environ plus env_list, as folder_fuse's scrub_env does.
        for (char **e = environ; e != nullptr && *e != nullptr; ++e) {
            env_strings.emplace_back(*e);
        }
        for (const std::string &entry : env_list) {
            env_strings.push_back(entry);
        }
    } else {
        std::vector<std::string> names;
        names.reserve(env_list.size());
        for (const std::string &entry : env_list) {
            names.push_back(entry.substr(0, entry.find('=')));
        }
        env_strings = env_with(names, env_list);
    }
    std::vector<char *> envp;
    envp.reserve(env_strings.size() + 1);
    for (std::string &entry : env_strings) {
        envp.push_back(entry.data());
    }
    envp.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int saved = errno;
        close_opened();
        return std::unexpected(saved);
    }
    if (pid == 0) {
        spawn_session_child(4, spawn.pipes, spawn.status_pipe[1], spawn.dup2_in, spawn.dup2_out,
                            spawn.close_all_fds, program_str.c_str(), cwd_str.c_str(), spawn.search_path,
                            argv.data(), envp.data());
    }

    for (const auto &pipe : spawn.pipes) {
        ::close(pipe[1]);
    }
    ::close(spawn.status_pipe[1]);
    int child_errno = 0;
    ssize_t got = 0;
    do {
        got = ::read(spawn.status_pipe[0], &child_errno, sizeof(child_errno));
    } while (got < 0 && errno == EINTR);
    ::close(spawn.status_pipe[0]);
    if (got == static_cast<ssize_t>(sizeof(child_errno))) {
        int status = 0;
        pid_t reaped = 0;
        do {
            reaped = ::waitpid(pid, &status, 0);
        } while (reaped < 0 && errno == EINTR);
        for (const auto &pipe : spawn.pipes) {
            ::close(pipe[0]);
        }
        return std::unexpected(child_errno);
    }
    ovl::sys::Spawned out;
    out.pid = static_cast<int>(pid);
    out.stdout_read.reset(spawn.pipes[spawn.dup2_out[0]][0]);
    out.stderr_read.reset(spawn.pipes[spawn.dup2_out[1]][0]);
    if (spawn.dup2_in >= 0) {
        out.stdin_write.reset(spawn.pipes[spawn.dup2_in][1]);
    }
    return out;
}

std::expected<ovl::sys::Spawned, int>
spawn_piped_session(std::string_view program, const std::vector<std::string> &args,
                    const std::vector<std::pair<std::string, std::string>> &env_add,
                    std::string_view cwd) {
    // The fork's spawn_piped: pipes[0] stdin, pipes[1] stdout, pipes[2] stderr,
    // status its own pipe; pipes[3] is unused.
    SessionSpawn spawn;
    spawn.dup2_in = 0;
    spawn.dup2_out[0] = 1;
    spawn.dup2_out[1] = 2;
    spawn.cwd = std::string(cwd);
    std::vector<std::string> env;
    env.reserve(env_add.size());
    for (const auto &[key, value] : env_add) {
        env.push_back(key + "=" + value);
    }
    return spawn_session(program, args, env, spawn);
}

} // namespace ws::sysx
