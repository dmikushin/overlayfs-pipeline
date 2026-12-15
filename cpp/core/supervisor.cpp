// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/supervisor.hpp"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/sched.h>
#include <optional>
#include <sched.h>
#include <string>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace ws::supervisor {
namespace {
constexpr char kInitEnv[] = "BUILD_SNAPSHOTTER_SUPERVISOR_INIT";
constexpr char kReportEnv[] = "BUILD_SNAPSHOTTER_SUPERVISOR_REPORT_FD";
volatile sig_atomic_t g_terminated = 0;
volatile sig_atomic_t g_expired = 0;

void on_terminate(int) { g_terminated = 1; }
void on_alarm(int) { g_expired = 1; }
void on_child(int) {}

int status_of(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

std::string errno_text(int err) {
    const char *raw = std::strerror(err);
    std::string text = raw == nullptr ? "unknown error" : raw;
    if (!text.empty() && text[0] >= 'A' && text[0] <= 'Z') {
        text[0] = static_cast<char>(text[0] - 'A' + 'a');
    }
    return text;
}

std::string slog_time() {
    const auto now = std::chrono::system_clock::now();
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    std::tm local {};
    ::localtime_r(&seconds, &local);
    char date[64];
    std::strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", &local);
    char zone[16];
    std::strftime(zone, sizeof zone, "%z", &local);
    std::string offset(zone);
    if (offset.size() == 5) offset.insert(3, ":");
    char fraction[8];
    std::snprintf(fraction, sizeof fraction, ".%03lld", static_cast<long long>(millis));
    return std::string(date) + fraction + offset;
}

std::string slog_quote(std::string_view text) {
    std::string out{"\""};
    for (char c : text) {
        if (c == '\\' || c == '\"') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out.push_back(c);
        }
    }
    return out + "\"";
}

void log_error(std::string_view message, int code) {
    std::fprintf(stderr, "time=%s level=ERROR msg=%s component=workspaced exit=%d\n", slog_time().c_str(),
                 slog_quote(message).c_str(), code);
}

void write_all(int fd, const std::string &text) {
    for (size_t at = 0; at < text.size();) {
        const ssize_t n = ::write(fd, text.data() + at, text.size() - at);
        if (n > 0) at += static_cast<size_t>(n);
        else if (n < 0 && errno == EINTR) continue;
        else return;
    }
}

int report_fd(int extra) {
    const char *raw = std::getenv(kReportEnv);
    if (raw == nullptr) return -1;
    char *end = nullptr;
    const long fd = std::strtol(raw, &end, 10);
    if (*raw == '\0' || *end != '\0' || fd != 3 + extra) return -1;
    ::fcntl(static_cast<int>(fd), F_SETFD, FD_CLOEXEC);
    return static_cast<int>(fd);
}

void make_killable_by_oom() {
    const int read_fd = ::open("/proc/self/oom_score_adj", O_RDONLY | O_CLOEXEC);
    if (read_fd < 0) return;
    char text[32]{};
    const ssize_t bytes = ::read(read_fd, text, sizeof(text) - 1);
    ::close(read_fd);
    const int value = bytes > 0 ? std::strtol(text, nullptr, 10) : 0;
    if (bytes <= 0 || value >= 0) return;
    const int write_fd = ::open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (write_fd >= 0) {
        const ssize_t written = ::write(write_fd, "0", 1);
        const int error = written == 1 ? 0 : errno;
        ::close(write_fd);
        if (written == 1) return;
        std::fprintf(stderr,
                     "time=%s level=WARN msg=\"oom_score_adj stays negative: a memory.max cannot kill this process\" "
                     "component=workspaced value=%d error=%s\n",
                     slog_time().c_str(), value,
                     slog_quote("write /proc/self/oom_score_adj: " + errno_text(error)).c_str());
        return;
    }
    std::fprintf(stderr,
                 "time=%s level=WARN msg=\"oom_score_adj stays negative: a memory.max cannot kill this process\" "
                 "component=workspaced value=%d error=%s\n",
                 slog_time().c_str(), value,
                 slog_quote("open /proc/self/oom_score_adj: " + errno_text(errno)).c_str());
}

void close_extra_fds(int extra) {
    for (int fd = 3; fd < 3 + extra; ++fd) {
        ::close(fd);
    }
}

std::string self_path() {
    char path[4096];
    const ssize_t n = ::readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n > 0) return std::string(path, static_cast<std::size_t>(n));
    return {};
}

std::string look_path(const char *name) {
    if (std::strchr(name, '/') != nullptr) return name;
    const char *path = std::getenv("PATH");
    if (path == nullptr) return name;
    std::string paths(path);
    size_t at = 0;
    while (at <= paths.size()) {
        const size_t next = paths.find(':', at);
        const std::string candidate = paths.substr(at, next == std::string::npos ? next : next - at) + "/" + name;
        if (::access(candidate.c_str(), X_OK) == 0) return candidate;
        if (next == std::string::npos) break;
        at = next + 1;
    }
    return name;
}

[[noreturn]] void inner(int seconds, int extra, char **command) {
    if (::getpid() != 1) {
        std::fprintf(stderr, "request-supervisor: inner supervisor is pid %d, not the init of its own PID namespace; refusing to run\n", static_cast<int>(::getpid()));
        _exit(1);
    }
    ::unsetenv(kInitEnv);
    if (::mount("", "/", "", MS_REC | MS_SLAVE, nullptr) != 0) {
        std::fprintf(stderr, "request-supervisor: make mounts slaves of the host: %s\n", std::strerror(errno));
        _exit(1);
    }
    if (::mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, nullptr) != 0) {
        std::fprintf(stderr, "request-supervisor: mount the request's /proc: %s\n", std::strerror(errno));
        _exit(1);
    }
    if (::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) != 0) {
        std::fprintf(stderr, "request-supervisor: clear ambient capabilities: %s\n", errno_text(errno).c_str());
        _exit(1);
    }
    const int report = report_fd(extra);
    ::unsetenv(kReportEnv);
    // This clone does not exec before reaching inner(), so a SIGTERM forwarded
    // while it waits on READY is already recorded in the inherited pending
    // bits. Do not erase either bit before the child wait loop consumes it.
    struct sigaction terminate_action {};
    terminate_action.sa_handler = on_terminate;
    ::sigaction(SIGTERM, &terminate_action, nullptr);
    ::sigaction(SIGINT, &terminate_action, nullptr);
    ::sigaction(SIGHUP, &terminate_action, nullptr);
    struct sigaction alarm_action {};
    alarm_action.sa_handler = on_alarm;
    ::sigaction(SIGALRM, &alarm_action, nullptr);
    struct sigaction child_action {};
    child_action.sa_handler = on_child;
    ::sigaction(SIGCHLD, &child_action, nullptr);
    int exec_result[2];
    if (::pipe2(exec_result, O_CLOEXEC) != 0) {
        std::fprintf(stderr, "request-supervisor: start %s: pipe: %s\n", command[0], errno_text(errno).c_str());
        _exit(1);
    }
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::close(exec_result[0]);
        // The supervisor's Notify handlers are process-local in Go's exec'd
        // command. Reset both dispositions and the inherited blocked mask so a
        // forwarded signal reaches the new program, never a stale C++ handler.
        const int signals[] = {SIGTERM, SIGINT, SIGHUP, SIGALRM, SIGCHLD};
        for (const int signal : signals) {
            struct sigaction reset {};
            reset.sa_handler = SIG_DFL;
            ::sigaction(signal, &reset, nullptr);
        }
        sigset_t empty;
        sigemptyset(&empty);
        (void)::sigprocmask(SIG_SETMASK, &empty, nullptr);
        ::setsid();
        std::string path = look_path(command[0]);
        ::execvp(path.c_str(), command);
        const int error = errno;
        (void)::write(exec_result[1], &error, sizeof(error));
        _exit(127);
    }
    ::close(exec_result[1]);
    if (pid < 0) {
        ::close(exec_result[0]);
        std::fprintf(stderr, "request-supervisor: start %s: fork: %s\n", command[0], errno_text(errno).c_str());
        _exit(1);
    }
    // A CLOEXEC pipe closes only after execvp succeeded. This is the
    // StartProcess completion point before Go sends a pending termination.
    int exec_error = 0;
    const ssize_t exec_state = ::read(exec_result[0], &exec_error, sizeof(exec_error));
    ::close(exec_result[0]);
    if (exec_state != 0) {
        if (exec_state < 0) exec_error = errno;
        int status;
        (void)::waitpid(pid, &status, 0);
        std::fprintf(stderr, "request-supervisor: start %s: fork/exec %s: %s\n", command[0], command[0],
                     errno_text(exec_error).c_str());
        _exit(1);
    }
    // os.StartProcess duplicates the files into the command, then Go closes its
    // own ExtraFiles. The command alone now owns these client descriptors.
    close_extra_fds(extra);
    int command_status = 1;
    bool command_done = false;
    bool terminating = false;
    sigset_t watched;
    sigemptyset(&watched);
    sigaddset(&watched, SIGTERM);
    sigaddset(&watched, SIGINT);
    sigaddset(&watched, SIGHUP);
    sigaddset(&watched, SIGALRM);
    sigaddset(&watched, SIGCHLD);
    sigset_t old_mask;
    (void)::sigprocmask(SIG_BLOCK, &watched, &old_mask);
    for (;;) {
        if (g_terminated && !terminating) {
            ::kill(pid, SIGTERM);
            ::alarm(static_cast<unsigned>(seconds));
            terminating = true;
        }
        if (g_expired) { command_status = 128 + SIGKILL; break; }
        int status = 0;
        const pid_t got = ::waitpid(-1, &status, WNOHANG);
        if (got == pid) { command_status = status_of(status); command_done = true; break; }
        if (got > 0) continue; // reaped an orphan: probe every child again
        if (got < 0 && errno == ECHILD) break;
        // Signals stay blocked from the no-child observation through this
        // atomic unblock-and-sleep, so none can land in a lost wait window.
        (void)::sigsuspend(&old_mask);
    }
    (void)::sigprocmask(SIG_SETMASK, &old_mask, nullptr);
    ::alarm(0);
    ::kill(-1, SIGKILL);
    if (report >= 0) { write_all(report, std::to_string(command_status) + "\n"); ::close(report); }
    _exit(command_done ? command_status : 128 + SIGKILL);
}

[[noreturn]] void outer(int seconds, int extra, char **command) {
    // signal.Notify is installed before exec.Start in supervisor.go.  The
    // pending bit is checked before every wait so a SIGTERM delivered before
    // clone, or between waitpid calls, reaches the namespace init exactly once.
    g_terminated = 0;
    struct sigaction terminate_action {};
    terminate_action.sa_handler = on_terminate;
    ::sigaction(SIGTERM, &terminate_action, nullptr);
    ::sigaction(SIGINT, &terminate_action, nullptr);
    ::sigaction(SIGHUP, &terminate_action, nullptr);
    int ready[2];
    if (::pipe2(ready, O_CLOEXEC) != 0) {
        std::fprintf(stderr, "request-supervisor: start the request's namespace: %s\n", errno_text(errno).c_str());
        _exit(1);
    }
    const pid_t child = static_cast<pid_t>(::syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNS | SIGCHLD, nullptr));
    if (child == 0) {
        ::close(ready[1]);
        if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::setsid() < 0) _exit(1);
        char go;
        (void)::read(ready[0], &go, 1);
        inner(seconds, extra, command);
    }
    if (child < 0) {
        const std::string self = self_path();
        const std::string message = "request-supervisor: start the request's namespace: fork/exec " +
                                    (self.empty() ? std::string(command[0]) : self) + ": " + errno_text(errno);
        log_error(message, 1);
        _exit(1);
    }
    // The inner owns the report pipe; retaining it here would make the daemon
    // wait for this namespace init and its stuck descendants before replying.
    const int report = report_fd(extra);
    if (report >= 0) ::close(report);
    // Forward daemon cancellation to the PID-namespace init, which gives its
    // command the cleanup interval before killing the namespace.
    ::close(ready[0]);
    const std::string base = "/proc/" + std::to_string(child) + "/";
    const std::string uid = std::to_string(::getuid()) + " " + std::to_string(::getuid()) + " 1\n";
    const std::string gid = std::to_string(::getgid()) + " " + std::to_string(::getgid()) + " 1\n";
    auto put = [&](const char *leaf, const std::string &value) { int fd = ::open((base + leaf).c_str(), O_WRONLY); if (fd < 0) return false; const bool ok = ::write(fd, value.data(), value.size()) == static_cast<ssize_t>(value.size()); ::close(fd); return ok; };
    if (!put("uid_map", uid) || !put("setgroups", "deny\n") || !put("gid_map", gid)) {
        const int err = errno;
        ::kill(child, SIGKILL);
        int status;
        ::waitpid(child, &status, 0);
        std::fprintf(stderr, "request-supervisor: start the request's namespace: %s\n", errno_text(err).c_str());
        _exit(1);
    }
    const char go = 1;
    if (::write(ready[1], &go, 1) != 1) {
        const int err = errno;
        ::close(ready[1]);
        ::kill(child, SIGKILL);
        int status;
        ::waitpid(child, &status, 0);
        std::fprintf(stderr, "request-supervisor: start the request's namespace: %s\n", errno_text(err).c_str());
        _exit(1);
    }
    ::close(ready[1]);
    // exec.Command has duplicated ExtraFiles into the inner process.  Closing
    // this outer copy lets a client observe EOF as soon as the command closes
    // the descriptor, rather than when the namespace init exits.
    close_extra_fds(extra);
    struct sigaction child_action {};
    child_action.sa_handler = on_child;
    ::sigaction(SIGCHLD, &child_action, nullptr);
    sigset_t watched;
    sigemptyset(&watched);
    sigaddset(&watched, SIGTERM);
    sigaddset(&watched, SIGINT);
    sigaddset(&watched, SIGHUP);
    sigaddset(&watched, SIGCHLD);
    sigset_t old_mask;
    (void)::sigprocmask(SIG_BLOCK, &watched, &old_mask);
    int status = 0;
    bool forwarded = false;
    for (;;) {
        if (g_terminated != 0 && !forwarded) {
            (void)::kill(child, SIGTERM);
            forwarded = true;
        }
        const pid_t got = ::waitpid(child, &status, WNOHANG);
        if (got == child) break;
        if (got < 0) _exit(1);
        // sigsuspend atomically restores OLD_MASK and sleeps; a signal cannot
        // arrive after the WNOHANG probe yet before this wait is armed.
        (void)::sigsuspend(&old_mask);
    }
    (void)::sigprocmask(SIG_SETMASK, &old_mask, nullptr);
    _exit(status_of(status));
}
} // namespace

void killable_by_oom() { make_killable_by_oom(); }

int supervise_request(int argc, char **argv) {
    if (argc < 4) {
        log_error("request-supervisor SECONDS EXTRA COMMAND...", 2);
        return 2;
    }
    const auto atoi_go = [](std::string_view text) -> std::pair<int, std::optional<std::string>> {
        int value = 0;
        const auto [end, error] = std::from_chars(text.begin(), text.end(), value);
        if (error == std::errc{} && end == text.end()) return {value, std::nullopt};
        const char *why = error == std::errc::result_out_of_range ? "value out of range" : "invalid syntax";
        return {0, "strconv.Atoi: parsing " + slog_quote(text) + ": " + why};
    };
    const auto [seconds, seconds_error] = atoi_go(argv[1]);
    const auto [extra, extra_error] = atoi_go(argv[2]);
    if (seconds_error || extra_error || seconds < 1 || extra < 0) {
        // errors.Join omits nil operands. Go prints <nil> only when both Atoi
        // calls succeeded and the subsequent range check caused the refusal.
        std::string errors;
        if (seconds_error) errors = *seconds_error;
        if (extra_error) errors += (errors.empty() ? "" : "\n") + *extra_error;
        if (errors.empty()) errors = "<nil>";
        log_error("request-supervisor: bad SECONDS or EXTRA: " + errors, 2);
        return 2;
    }
    if (std::getenv(kInitEnv) == nullptr) make_killable_by_oom();
    if (std::getenv(kInitEnv) != nullptr) inner(seconds, extra, argv + 3);
    outer(seconds, extra, argv + 3);
}

} // namespace ws::supervisor
