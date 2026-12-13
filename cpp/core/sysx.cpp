// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/sysx.hpp"

#include <fcntl.h>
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

std::vector<std::string> env_with(const std::vector<std::pair<std::string, std::string>> &env_add) {
    std::vector<std::string> env;
    std::vector<std::string> prefixes;
    prefixes.reserve(env_add.size());
    for (const auto &[key, value] : env_add) {
        (void)value;
        prefixes.push_back(key + "=");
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
    for (const auto &[key, value] : env_add) {
        env.push_back(key + "=" + value);
    }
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

std::expected<ovl::sys::Spawned, int>
spawn_piped_session(std::string_view program, const std::vector<std::string> &args,
                    const std::vector<std::pair<std::string, std::string>> &env_add,
                    std::string_view cwd) {
    int stdin_pipe[2] = {-1, -1};
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    int status_pipe[2] = {-1, -1};
    if (::pipe2(stdin_pipe, O_CLOEXEC) < 0) {
        return std::unexpected(errno);
    }
    if (::pipe2(stdout_pipe, O_CLOEXEC) < 0) {
        const int saved = errno;
        ::close(stdin_pipe[0]);
        ::close(stdin_pipe[1]);
        return std::unexpected(saved);
    }
    if (::pipe2(stderr_pipe, O_CLOEXEC) < 0) {
        const int saved = errno;
        ::close(stdin_pipe[0]);
        ::close(stdin_pipe[1]);
        ::close(stdout_pipe[0]);
        ::close(stdout_pipe[1]);
        return std::unexpected(saved);
    }
    if (::pipe2(status_pipe, O_CLOEXEC) < 0) {
        const int saved = errno;
        ::close(stdin_pipe[0]);
        ::close(stdin_pipe[1]);
        ::close(stdout_pipe[0]);
        ::close(stdout_pipe[1]);
        ::close(stderr_pipe[0]);
        ::close(stderr_pipe[1]);
        return std::unexpected(saved);
    }

    const std::string program_str(program);
    const std::string cwd_str(cwd);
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
    std::vector<std::string> env_strings = env_with(env_add);
    std::vector<char *> envp;
    envp.reserve(env_strings.size() + 1);
    for (std::string &entry : env_strings) {
        envp.push_back(entry.data());
    }
    envp.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int saved = errno;
        for (int fd : {stdin_pipe[0], stdin_pipe[1], stdout_pipe[0], stdout_pipe[1], stderr_pipe[0],
                       stderr_pipe[1], status_pipe[0], status_pipe[1]}) {
            ::close(fd);
        }
        return std::unexpected(saved);
    }
    if (pid == 0) {
        // setsid before dup2/exec (R13, control_server.cpp and folder_repo.cpp).
        // A failure is the status-pipe errno, the same channel a failed exec uses.
        if (::setsid() < 0) {
            const int err = errno;
            const ssize_t written = ::write(status_pipe[1], &err, sizeof(err));
            (void)written;
            ::_exit(127);
        }
        ::dup2(stdin_pipe[0], 0);
        ::dup2(stdout_pipe[1], 1);
        ::dup2(stderr_pipe[1], 2);
        close_if_not_std(stdin_pipe[0]);
        close_if_not_std(stdin_pipe[1]);
        close_if_not_std(stdout_pipe[0]);
        close_if_not_std(stdout_pipe[1]);
        close_if_not_std(stderr_pipe[0]);
        close_if_not_std(stderr_pipe[1]);
        close_if_not_std(status_pipe[0]);
        if (!cwd_str.empty() && ::chdir(cwd_str.c_str()) < 0) {
            const int err = errno;
            const ssize_t written = ::write(status_pipe[1], &err, sizeof(err));
            (void)written;
            ::_exit(127);
        }
        ::execvpe(program_str.c_str(), argv.data(), envp.data());
        const int err = errno;
        const ssize_t written = ::write(status_pipe[1], &err, sizeof(err));
        (void)written;
        ::_exit(127);
    }

    ::close(stdin_pipe[0]);
    ::close(stdout_pipe[1]);
    ::close(stderr_pipe[1]);
    ::close(status_pipe[1]);
    int child_errno = 0;
    ssize_t got = 0;
    do {
        got = ::read(status_pipe[0], &child_errno, sizeof(child_errno));
    } while (got < 0 && errno == EINTR);
    ::close(status_pipe[0]);
    if (got == static_cast<ssize_t>(sizeof(child_errno))) {
        int status = 0;
        pid_t reaped = 0;
        do {
            reaped = ::waitpid(pid, &status, 0);
        } while (reaped < 0 && errno == EINTR);
        ::close(stdin_pipe[1]);
        ::close(stdout_pipe[0]);
        ::close(stderr_pipe[0]);
        return std::unexpected(child_errno);
    }
    ovl::sys::Spawned out;
    out.pid = static_cast<int>(pid);
    out.stdin_write.reset(stdin_pipe[1]);
    out.stdout_read.reset(stdout_pipe[0]);
    out.stderr_read.reset(stderr_pipe[0]);
    return out;
}

} // namespace ws::sysx
