// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/prctl.h>

#include <poll.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <memory>
#include <mutex>
#include <sstream>

#include <cstdio>
#include <cstring>
#include <string>

extern char **environ;

namespace ws::test {

bool set_parent_death_signal(int signal) {
    return ::prctl(PR_SET_PDEATHSIG, signal) == 0;
}

std::vector<std::string> strings_of(const std::string &path) {
    const std::string bytes = read_file(path);
    std::vector<std::string> out;
    std::string run;
    for (const char c : bytes) {
        const bool printable = c >= 0x20 && c < 0x7f;
        if (printable) {
            run.push_back(c);
        } else {
            if (run.size() >= 4) {
                out.push_back(run);
            }
            run.clear();
        }
    }
    if (run.size() >= 4) {
        out.push_back(run);
    }
    return out;
}

long proc_stat_field(pid_t pid, int number) {
    const std::string raw = read_file("/proc/" + std::to_string(pid) + "/stat");
    // comm may hold spaces and parentheses: it ends at the LAST ')'.
    const std::size_t close = raw.rfind(')');
    if (close == std::string::npos) {
        return 0;
    }
    std::istringstream fields(raw.substr(close + 1));
    std::string field;
    for (int i = 3; i <= number; ++i) {
        if (!(fields >> field)) {
            return 0;
        }
    }
    try {
        return std::stol(field);
    } catch (const std::exception &) {
        return 0;
    }
}

long proc_sid(pid_t pid) {
    if (pid <= 0) {
        return -1;
    }
    const long sid = proc_stat_field(pid, 6);
    return sid <= 0 ? -1 : sid;
}

std::chrono::steady_clock::time_point boot_origin() {
    // steady_clock and the tick counter of /proc both start at boot with
    // CLK_TCK ticks; the offset is measured once, here.
    static const std::chrono::steady_clock::time_point origin = [] {
        const long ticks = proc_stat_field(::getpid(), 22);
        return std::chrono::steady_clock::now() - std::chrono::seconds(ticks / ::sysconf(_SC_CLK_TCK));
    }();
    return origin;
}

StartWindow start_window(pid_t pid) {
    StartWindow window;
    window.start_clk = proc_stat_field(pid, 22);
    const long end_clk = proc_stat_field(pid, 24);
    if (window.start_clk <= 0) {
        return window;
    }
    const auto ticks = std::chrono::seconds(1) / ::sysconf(_SC_CLK_TCK);
    window.start = boot_origin() + ticks * window.start_clk;
    window.end = end_clk <= 0 ? std::chrono::steady_clock::time_point::max() : boot_origin() + ticks * end_clk;
    return window;
}

long long steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::chrono::steady_clock::time_point from_steady_ms(long long ms) {
    return std::chrono::steady_clock::time_point(std::chrono::milliseconds(ms));
}

std::string processes_naming(const std::string &mark) {
    std::string found;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator("/proc", ec)) {
        const std::string name = entry.path().filename().string();
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) {
            continue;
        }
        const pid_t pid = static_cast<pid_t>(std::stol(name));
        if (pid == ::getpid()) {
            continue;
        }
        std::string cmdline = read_file(entry.path() / "cmdline");
        cmdline += read_file(entry.path() / "comm");
        if (cmdline.find(mark) == std::string::npos) {
            continue;
        }
        std::string argv = cmdline;
        std::replace(argv.begin(), argv.end(), '\0', ' ');
        const StartWindow window = start_window(pid);
        const long long start = std::chrono::duration_cast<std::chrono::milliseconds>(window.start.time_since_epoch()).count();
        const long long end = window.end == std::chrono::steady_clock::time_point::max()
                                  ? std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::time_point::max().time_since_epoch())
                                        .count()
                                  : std::chrono::duration_cast<std::chrono::milliseconds>(window.end.time_since_epoch())
                                        .count();
        found += "pid " + std::to_string(pid) + " start " + std::to_string(start) + " end " +
                 std::to_string(end) + " start_clk " + std::to_string(window.start_clk) + " cmdline " + argv + "\n";
    }
    return found;
}

/// PIDs this test process started and has not stopped yet, with their start
/// time from /proc/<pid>/stat field 22.
struct Started {
    pid_t pid = -1;
    unsigned long long start = 0;
    pid_t parent = -1;
};
std::mutex &started_mutex() {
    static std::mutex m; // NOLINT: written from the test thread, read at exit
    return m;
}
std::vector<Started> &started() {
    static std::vector<Started> table;
    return table;
}

unsigned long long start_time(pid_t pid) {
    const long field = proc_stat_field(pid, 22);
    return field < 0 ? 0 : static_cast<unsigned long long>(field);
}

char process_state(pid_t pid) {
    const std::string raw = read_file("/proc/" + std::to_string(pid) + "/stat");
    const std::size_t close = raw.rfind(')');
    if (close == std::string::npos || close + 2 >= raw.size()) {
        return '?';
    }
    return raw[close + 2];
}

/// Writes an entry to the record file as "pid start parent\n", which the next
/// handover test reads in the fork of its first TempDir.
void record_entry(FILE *out, pid_t pid) {
    std::fprintf(out, "%d %llu %d\n", static_cast<int>(pid), start_time(pid), static_cast<int>(::getpid()));
    std::fflush(out);
}

namespace {

/// Stops PID and waits for it when this process is its parent. SIGTERM first,
/// so a daemon removes its readiness file and socket; SIGKILL after 500 ms.
void stop_and_reap(pid_t pid, pid_t parent, unsigned long long start) {
    if (pid <= 0) {
        return;
    }
    if (start != 0 && start_time(pid) != start) {
        return; // the pid now names another process
    }
    ::kill(pid, SIGTERM);
    for (int i = 0; i < 50; ++i) {
        const long state = process_state(pid);
        if (state == '?' || state == 'Z' || state == 'X') {
            break;
        }
        ::poll(nullptr, 0, 10);
    }
    const long state = process_state(pid);
    if (state != '?' && state != 'Z' && state != 'X') {
        ::kill(pid, SIGKILL);
    }
    if (parent == ::getpid()) {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
}

} // namespace

int TestStarted::record_fd() {
#ifdef WS_STARTED_RECORD
    // Opened once per process and left open: a process started later by the
    // library or a child never holds it (O_CLOEXEC), and the record of a test
    // that dies without unwinding stays on disk.
    static const int fd = ::open(WS_STARTED_RECORD, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0600);
    return fd;
#else
    return -1;
#endif
}

TestStarted::TestStarted() {
    std::lock_guard lock(started_mutex());
    from_ = started().size();
    // The record belongs to one handover test: the entries of the previous one
    // were stopped by its guard.
    const int fd = record_fd();
    if (fd >= 0) {
        ::ftruncate(fd, 0);
    }
}

TestStarted::~TestStarted() {
    if (::getpid() != parent_) {
        return; // a fork's copy of the guard: its PIDs are the parent's
    }
    std::vector<Started> mine;
    {
        std::lock_guard lock(started_mutex());
        mine.assign(started().begin() + static_cast<std::ptrdiff_t>(from_), started().end());
        started().resize(from_);
    }
    const int fd = record_fd();
    std::unique_ptr<FILE, int (*)(FILE *)> out(fd >= 0 ? ::fdopen(fd, "a") : nullptr, &::fclose);
    for (const Started &s : mine) {
        if (alive(s.pid) && (s.start == 0 || start_time(s.pid) == s.start)) {
            if (out) {
                std::fprintf(out.get(), "leaked %d %llu %d\n", static_cast<int>(s.pid), s.start,
                             static_cast<int>(s.parent));
                std::fflush(out.get());
            }
        }
        stop_and_reap(s.pid, s.parent, s.start);
    }
}

void TestStarted::begin() {
    std::lock_guard lock(started_mutex());
    from_ = started().size();
}

void TestStarted::add(pid_t pid) {
    if (pid <= 0) {
        return;
    }
    Started s;
    s.pid = pid;
    s.start = start_time(pid);
    s.parent = ::getpid();
    {
        std::lock_guard lock(started_mutex());
        started().push_back(s);
    }
    const int fd = record_fd();
    std::unique_ptr<FILE, int (*)(FILE *)> out(fd >= 0 ? ::fdopen(fd, "a") : nullptr, &::fclose);
    if (out) {
        record_entry(out.get(), pid);
    }
}

void TestStarted::stop(pid_t pid) {
    Started s;
    {
        std::lock_guard lock(started_mutex());
        for (auto it = started().begin(); it != started().end(); ++it) {
            if (it->pid == pid) {
                s = *it;
                started().erase(it);
                break;
            }
        }
    }
    stop_and_reap(pid, s.parent >= 0 ? s.parent : ::getpid(), s.start);
}

std::vector<pid_t> TestStarted::live() const {
    std::vector<pid_t> out;
    std::lock_guard lock(started_mutex());
    for (std::size_t i = from_; i < started().size(); ++i) {
        const Started &s = started()[i];
        if (alive(s.pid) && (s.start == 0 || start_time(s.pid) == s.start)) {
            out.push_back(s.pid);
        }
    }
    return out;
}

void TestStarted::forget_own_pid() {
    std::lock_guard lock(started_mutex());
    const pid_t self = ::getpid();
    started().erase(std::remove_if(started().begin() + static_cast<std::ptrdiff_t>(from_), started().end(),
                                   [self](const Started &s) { return s.pid == self; }),
                    started().end());
    parent_ = -1;
}

void TestStarted::stop_all_but(pid_t retire) {
    std::vector<Started> mine;
    {
        std::lock_guard lock(started_mutex());
        for (auto it = started().begin() + static_cast<std::ptrdiff_t>(from_); it != started().end(); ++it) {
            if (it->pid != retire) {
                mine.push_back(*it);
            }
        }
        started().erase(std::remove_if(started().begin() + static_cast<std::ptrdiff_t>(from_), started().end(),
                                       [retire](const Started &s) { return s.pid != retire; }),
                        started().end());
    }
    for (const Started &s : mine) {
        stop_and_reap(s.pid, s.parent, s.start);
    }
}

} // namespace ws::test
