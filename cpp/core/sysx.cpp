// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/sysx.hpp"
#include "core/path_util.hpp"

#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

// The fork's env_with: environ without the entries whose name is in ENV_ADD,
// then the name=value entries of ENV_ADD. execvpe takes the first match, so a
// duplicate inherited key would hide the addition.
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

std::vector<char *> pointers_of(std::vector<std::string> &strings) {
    std::vector<char *> out;
    out.reserve(strings.size() + 1);
    for (std::string &s : strings) {
        out.push_back(s.data());
    }
    out.push_back(nullptr);
    return out;
}

void close_all(const int *fds, int n) {
    for (int i = 0; i < n; ++i) {
        if (fds[i] >= 0) {
            ::close(fds[i]);
        }
    }
}

// setsid before anything else the child does (R13). A failure is exit 127:
// execing in the parent's session is the outcome this wrapper exists to refuse.
void child_setsid_or_exit() {
    if (::setsid() < 0) {
        ::_exit(127);
    }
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

int quotactl_fd_getquota(int fd, uint32_t uid, Dqblk &q) noexcept {
    // QCMD(Q_GETQUOTA, USRQUOTA) of <linux/quota.h>.
    constexpr unsigned long kCmd = static_cast<unsigned long>(0x800007u << 8);
    q = Dqblk{};
    // Go's unix.Syscall6(SYS_QUOTACTL_FD, fd, cmd, uid, &dqblk, 0, 0).
    const long rc = ::syscall(SYS_quotactl_fd, fd, kCmd, static_cast<unsigned long>(uid),
                              reinterpret_cast<unsigned long>(&q), 0UL, 0UL);
    if (rc == -1) {
        return errno;
    }
    return 0;
}

std::expected<pid_t, int> spawn_inherited_session(std::string_view program,
                                                   const std::vector<std::string> &args) {
    int status_pipe[2] = {-1, -1};
    if (::pipe2(status_pipe, O_CLOEXEC) < 0) {
        return std::unexpected(errno);
    }
    const std::string program_str(program);
    std::vector<std::string> argv_strings;
    argv_strings.reserve(args.size() + 1);
    argv_strings.push_back(program_str);
    for (const std::string &arg : args) {
        argv_strings.push_back(arg);
    }
    std::vector<char *> argv = pointers_of(argv_strings);
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int err = errno;
        ::close(status_pipe[0]);
        ::close(status_pipe[1]);
        return std::unexpected(err);
    }
    if (pid == 0) {
        ::close(status_pipe[0]);
        if (::setsid() < 0) {
            const int err = errno;
            (void)::write(status_pipe[1], &err, sizeof(err));
            ::_exit(127);
        }
        ::execvp(program_str.c_str(), argv.data());
        const int err = errno;
        (void)::write(status_pipe[1], &err, sizeof(err));
        ::_exit(127);
    }
    ::close(status_pipe[1]);
    int child_err = 0;
    ssize_t got = 0;
    do {
        got = ::read(status_pipe[0], &child_err, sizeof(child_err));
    } while (got < 0 && errno == EINTR);
    ::close(status_pipe[0]);
    if (got == static_cast<ssize_t>(sizeof(child_err))) {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return std::unexpected(child_err);
    }
    if (got < 0) {
        const int err = errno;
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return std::unexpected(err);
    }
    return pid;
}

namespace {
std::expected<ovl::sys::Spawned, int>
spawn_piped_session_with_env(std::string_view program, const std::vector<std::string> &args,
                             std::vector<std::string> env_strings, std::string_view cwd,
                             bool merge_stderr) {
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
    std::vector<char *> argv = pointers_of(argv_strings);
    std::vector<char *> envp = pointers_of(env_strings);

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int saved = errno;
        const int opened[] = {stdin_pipe[0], stdin_pipe[1], stdout_pipe[0], stdout_pipe[1], stderr_pipe[0],
                              stderr_pipe[1], status_pipe[0], status_pipe[1]};
        close_all(opened, 8);
        return std::unexpected(saved);
    }
    if (pid == 0) {
        // setsid before dup2/exec (R13). A failure uses the status pipe, the
        // same channel a failed exec uses.
        if (::setsid() < 0) {
            const int err = errno;
            const ssize_t written = ::write(status_pipe[1], &err, sizeof(err));
            (void)written;
            ::_exit(127);
        }
        // A caller may block signals (folder-job's canceller): not its child.
        sigset_t none;
        ::sigemptyset(&none);
        (void)::pthread_sigmask(SIG_SETMASK, &none, nullptr);
        ::dup2(stdin_pipe[0], 0);
        ::dup2(stdout_pipe[1], 1);
        ::dup2(merge_stderr ? stdout_pipe[1] : stderr_pipe[1], 2);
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
} // namespace

std::expected<ovl::sys::Spawned, int>
spawn_piped_session(std::string_view program, const std::vector<std::string> &args,
                    const std::vector<std::pair<std::string, std::string>> &env_add,
                    std::string_view cwd, bool merge_stderr) {
    return spawn_piped_session_with_env(program, args, env_with(env_add), cwd, merge_stderr);
}

std::expected<ovl::sys::Spawned, int>
spawn_piped_session_env(std::string_view program, const std::vector<std::string> &args,
                        const std::vector<std::string> &env, std::string_view cwd, bool merge_stderr) {
    return spawn_piped_session_with_env(program, args, env, cwd, merge_stderr);
}

std::expected<ovl::sys::Spawned, int>
spawn_replaced_env_session(std::string_view program, const std::vector<std::string> &args,
                           const std::vector<std::string> &env, std::string_view cwd, bool perror_exec,
                           bool require_chdir) {
    int stdin_pipe[2] = {-1, -1};
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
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

    const std::string program_str(program);
    const std::string cwd_str(cwd);
    std::vector<std::string> argv_strings;
    argv_strings.reserve(args.size() + 1);
    argv_strings.push_back(program_str);
    for (const std::string &a : args) {
        argv_strings.push_back(a);
    }
    std::vector<char *> argv = pointers_of(argv_strings);
    // ENV is the whole environment. Copying it keeps the pointers alive until exec.
    std::vector<std::string> env_strings = env;
    std::vector<char *> envp = pointers_of(env_strings);

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int saved = errno;
        const int opened[] = {stdin_pipe[0], stdin_pipe[1], stdout_pipe[0], stdout_pipe[1], stderr_pipe[0],
                              stderr_pipe[1]};
        close_all(opened, 6);
        return std::unexpected(saved);
    }
    if (pid == 0) {
        child_setsid_or_exit();
        ::dup2(stdin_pipe[0], 0);
        ::dup2(stdout_pipe[1], 1);
        ::dup2(stderr_pipe[1], 2);
        close_if_not_std(stdin_pipe[0]);
        close_if_not_std(stdin_pipe[1]);
        close_if_not_std(stdout_pipe[0]);
        close_if_not_std(stdout_pipe[1]);
        close_if_not_std(stderr_pipe[0]);
        close_if_not_std(stderr_pipe[1]);
        if (!cwd_str.empty() && ::chdir(cwd_str.c_str()) < 0 && require_chdir) {
            ::_exit(127);
        }
        ::execvpe(program_str.c_str(), argv.data(), envp.data());
        if (perror_exec) {
            std::perror("exec");
        }
        ::_exit(127);
    }

    ::close(stdin_pipe[0]);
    ::close(stdout_pipe[1]);
    ::close(stderr_pipe[1]);
    ovl::sys::Spawned out;
    out.pid = static_cast<int>(pid);
    out.stdin_write.reset(stdin_pipe[1]);
    out.stdout_read.reset(stdout_pipe[0]);
    out.stderr_read.reset(stderr_pipe[0]);
    return out;
}

std::expected<ovl::sys::Spawned, int> spawn_scrubbed_session(const std::vector<std::string> &argv,
                                                            const std::vector<std::string> &env) {
    if (argv.empty() || argv[0].empty()) {
        return std::unexpected(EINVAL);
    }
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe2(out_pipe, O_CLOEXEC) < 0) {
        return std::unexpected(errno);
    }
    if (::pipe2(err_pipe, O_CLOEXEC) < 0) {
        const int saved = errno;
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        return std::unexpected(saved);
    }

    // Built before the fork: the child must not allocate, and the pointers must
    // outlive execve. ENV is the scrubbed list as given, not environ plus it.
    std::vector<std::string> argv_strings = argv;
    std::vector<std::string> env_strings = env;
    std::vector<char *> args = pointers_of(argv_strings);
    std::vector<char *> envp = pointers_of(env_strings);
    const std::string program = argv_strings[0];

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int saved = errno;
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        return std::unexpected(saved);
    }
    if (pid == 0) {
        child_setsid_or_exit();
        sigset_t empty;
        ::sigemptyset(&empty);
        (void)::pthread_sigmask(SIG_SETMASK, &empty, nullptr);
        // dup2 before close_range. close_range first would close the pipes.
        if (::dup2(out_pipe[1], STDOUT_FILENO) < 0 || ::dup2(err_pipe[1], STDERR_FILENO) < 0) {
            ::_exit(127);
        }
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        // Nothing of the caller's descriptors reaches the daemon. A failure
        // still execs; the fork's daemonize redirects 0, 1 and 2 itself.
        ::syscall(SYS_close_range, 3, ~0U, 0);
        if (::chdir("/") != 0) {
            const std::string error = ws::go_errno_text(errno);
            std::fprintf(stderr, "folder_fuse: chdir / failed (%s)\n", error.c_str());
            ::_exit(127);
        }
        ::execve(program.c_str(), args.data(), envp.data());
        const std::string error = ws::go_errno_text(errno);
        std::fprintf(stderr, "folder_fuse: execve %s failed (%s)\n", program.c_str(), error.c_str());
        ::_exit(127);
    }

    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    ovl::sys::Spawned out;
    out.pid = static_cast<int>(pid);
    out.stdout_read.reset(out_pipe[0]);
    out.stderr_read.reset(err_pipe[0]);
    return out;
}

std::expected<ovl::sys::Spawned, int> spawn_stdout_exec_session(std::string_view program,
                                                               const std::vector<std::string> &args) {
    // pipe(), not pipe2: capture_git's original pipe had no CLOEXEC, and the
    // child closes both ends itself. The parent's write end is closed below.
    int pipes[2] = {-1, -1};
    if (::pipe(pipes) != 0) {
        return std::unexpected(errno);
    }
    const std::string program_str(program);
    std::vector<std::string> argv_strings;
    argv_strings.reserve(args.size() + 1);
    argv_strings.push_back(program_str);
    for (const std::string &a : args) {
        argv_strings.push_back(a);
    }
    std::vector<char *> argv = pointers_of(argv_strings);

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int saved = errno;
        ::close(pipes[0]);
        ::close(pipes[1]);
        return std::unexpected(saved);
    }
    if (pid == 0) {
        child_setsid_or_exit();
        ::dup2(pipes[1], STDOUT_FILENO);
        ::close(pipes[0]);
        ::close(pipes[1]);
        ::execv(program_str.c_str(), argv.data());
        ::_exit(127);
    }
    ::close(pipes[1]);
    ovl::sys::Spawned out;
    out.pid = static_cast<int>(pid);
    out.stdout_read.reset(pipes[0]);
    return out;
}

} // namespace ws::sysx
