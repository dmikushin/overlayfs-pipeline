// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/prctl.h>
#include <dirent.h>

#include <poll.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>

#include <cstdio>
#include <exception>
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

long long steady_ms() { return steady_ms(std::chrono::steady_clock::now()); }

long long steady_ms(std::chrono::steady_clock::time_point at) {
    if (at == std::chrono::steady_clock::time_point::max()) {
        return std::numeric_limits<long long>::max();
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(at.time_since_epoch()).count();
}


std::string processes_naming(const std::string &mark) {
    std::string found;
    // readdir, not std::filesystem: the iteration there read /proc/<pid>/cmdline
    // and comm as empty for a live process of this uid that readdir showed,
    // through the same open/read calls (measured 2026-12-14 on this host).
    DIR *dir = ::opendir("/proc");
    if (dir == nullptr) {
        return found;
    }
    const pid_t self = ::getpid();
    while (const ::dirent *entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) {
            continue;
        }
        const pid_t pid = static_cast<pid_t>(std::stol(name));
        if (pid == self) {
            continue;
        }
        const std::string base = "/proc/" + name + "/";
        std::string body = read_file(base + "cmdline");
        body += read_file(base + "comm");
        if (body.find(mark) == std::string::npos) {
            continue;
        }
        std::replace(body.begin(), body.end(), '\0', ' ');
        const StartWindow window = start_window(pid);
        found += "pid " + name + " start " + std::to_string(steady_ms(window.start)) + " end " +
                 std::to_string(steady_ms(window.end)) + " start_clk " + std::to_string(window.start_clk) +
                 " cmdline " + body + "\n";
    }
    ::closedir(dir);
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
std::set<TestStarted *> &guards() {
    static std::set<TestStarted *> live;
    return live;
}
std::vector<TestStarted *> guards_of_process() {
    std::lock_guard lock(started_mutex());
    return {guards().begin(), guards().end()};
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

/// Writes an entry to WS_STARTED_RECORD (WS_STARTED_RECORD, cpp/CMakeLists.txt)
/// as "pid start parent\n": the first handover test of the next binary run
/// reads it and adopts what this one could not stop.
void record_entry(pid_t pid) {
#ifdef WS_STARTED_RECORD
    const int fd = ::open(WS_STARTED_RECORD, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;
    }
    std::unique_ptr<FILE, int (*)(FILE *)> out(::fdopen(fd, "a"), &::fclose);
    if (out) {
        std::fprintf(out.get(), "%d %llu %d\n", static_cast<int>(pid), start_time(pid), static_cast<int>(::getpid()));
        std::fflush(out.get());
    }
#else
    (void)pid;
#endif
}


void TestStarted::stop_and_reap(pid_t pid, pid_t parent, unsigned long long start) {
    if (pid <= 0) {
        return;
    }
    if (start != 0 && start_time(pid) != start) {
        return; // the pid now names another process
    }
    ::kill(pid, SIGTERM);
    for (int i = 0; i < 50; ++i) {
        const char state = process_state(pid);
        if (state == '?' || state == 'Z' || state == 'X') {
            break;
        }
        ::poll(nullptr, 0, 10);
    }
    const char state = process_state(pid);
    if (state != '?' && state != 'Z' && state != 'X') {
        ::kill(pid, SIGKILL);
    }
    if (parent == ::getpid()) {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    // A process this one did not fork (a successor its predecessor made) is
    // reaped by its own parent: the pid is gone when the kernel hands the
    // number out again, and that is what the check asks for.
    for (int i = 0; i < 500 && (::kill(pid, 0) == 0 || errno == EPERM); ++i) {
        ::poll(nullptr, 0, 1);
    }
}

TestStarted::TestStarted() {
    std::lock_guard lock(started_mutex());
    from_ = started().size();
    guards().insert(this);
    // The record belongs to one handover test's attention: what an earlier run
    // left was adopted by this run's first handover test.
#ifdef WS_STARTED_RECORD
    ::unlink(WS_STARTED_RECORD);
#endif
}

TestStarted::~TestStarted() {
    if (::getpid() != parent_) {
        return; // a fork's copy of the guard: its PIDs are the parent's
    }
    // A case ended by an ASSERT unwinds to here; one a std::terminate in its
    // thread takes down first is stopped by the process's terminate handler
    // (set here, once), which stops every guard of this process before it
    // reports that failure.
    static const bool terminates = [] {
        std::set_terminate([] {
            for (TestStarted *guard : guards_of_process()) {
                guard->stop_all_but(-1);
            }
            FAIL() << "an uncaught exception terminated the test process: every process a test started was "
                      "stopped here";
            std::abort();
        });
        return true;
    }();
    (void)terminates;
    stop_all_but(-1);
    guards().erase(this);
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
    // Before the test does anything else with the PID: a test binary that dies
    // (an ASSERT out of a non-main thread) leaves no destructor behind, and
    // the next run adopts what this line recorded.
    record_entry(pid);
}

std::vector<pid_t> TestStarted::stop_all_but(pid_t retire) {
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
    // What was still running when the stop looked: the PIDs a case fails on.
    std::vector<pid_t> left;
    for (const Started &s : mine) {
        if (s.pid > 0 && (::kill(s.pid, 0) == 0 || errno == EPERM) &&
            (s.start == 0 || start_time(s.pid) == s.start)) {
            left.push_back(s.pid);
        }
    }
    for (const Started &s : mine) {
        stop_and_reap(s.pid, s.parent, s.start);
    }
    return left;
}

std::vector<pid_t> TestStarted::leftovers_of(const std::vector<pid_t> &pids) const {
    std::vector<pid_t> left;
    for (pid_t pid : pids) {
        if (pid > 0 && (::kill(pid, 0) == 0 || errno == EPERM)) {
            left.push_back(pid);
        }
    }
    std::lock_guard lock(started_mutex());
    for (std::size_t i = from_; i < started().size(); ++i) {
        const Started &s = started()[i];
        if (s.pid > 0 && (::kill(s.pid, 0) == 0 || errno == EPERM)) {
            left.push_back(s.pid);
        }
    }
    return left;
}

void TestStarted::forget_own_pid() {
    {
        std::lock_guard lock(started_mutex());
        const pid_t self = ::getpid();
        started().erase(std::remove_if(started().begin() + static_cast<std::ptrdiff_t>(from_), started().end(),
                                       [self](const Started &s) { return s.pid == self; }),
                        started().end());
        guards().erase(this);
    }
    parent_ = -1;
}

} // namespace ws::test
