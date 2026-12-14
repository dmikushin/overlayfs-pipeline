// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/prctl.h>

#include <poll.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <exception>
#include <sstream>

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

char process_state(pid_t pid) {
    const std::string raw = read_file("/proc/" + std::to_string(pid) + "/stat");
    const std::size_t close = raw.rfind(')');
    if (close == std::string::npos || close + 2 >= raw.size()) {
        return '?';
    }
    return raw[close + 2];
}

TestStarted::TestStarted() = default;

TestStarted::~TestStarted() {
    if (parent_ == 0) {
        return; // nowhere(): a process no guard owns
    }
    if (::getpid() != parent_) {
        return; // a fork's copy of the guard: its PIDs are the parent's
    }
    stop_all();
}

void TestStarted::add(pid_t pid, const std::string &record) {
    if (pid <= 0 || pid == ::getpid()) {
        return;
    }
    if (!alive(pid)) {
        return;
    }
    const long start = proc_stat_field(pid, 22);
    pids_.emplace_back(pid, start);
    // Persisted before the test does anything else with the PID, so that the
    // binary being killed (the one exit path no destructor covers) is still
    // found by the next test binary run: it takes the file, sees this PID
    // alive, and stops it (main.cpp, CTest.NoProcessLeftFromAnEarlierRun).
    const std::string path = record.empty() ? std::string(WS_STARTED_RECORD) : record;
    const int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0600);
    if (fd >= 0) {
        ::dprintf(fd, "%d %ld\n", static_cast<int>(pid), start);
        ::close(fd);
    }
}

std::vector<pid_t> TestStarted::leftovers() const {
    std::vector<pid_t> left;
    for (const auto &[pid, start] : pids_) {
        if (!alive(pid)) {
            continue; // gone, and a zombie is not alive either
        }
        if (proc_stat_field(pid, 22) != start) {
            continue; // the number now names another process
        }
        left.push_back(pid);
    }
    return left;
}

std::vector<pid_t> TestStarted::stop_all() {
    const std::vector<pid_t> left = leftovers(); // what was running when the stop looked: what a case reports
    for (const auto &[pid, start] : pids_) {
        (void)start;
        ::kill(pid, SIGKILL);
    }
    // SIGKILL cannot be caught, so each process is a zombie at once or gone.
    // waitpid reaps the ones this test forked (any status); one it did not,
    // the successor of a handover whose parent was its predecessor, answers
    // ECHILD and is reaped by its own parent, so alive() reads its zombie as
    // gone once the kernel has returned it - which is the leak check's meaning
    // for a process the test did not fork. A PID now naming another process
    // (the start clock moved) is never signalled and never waited on. The
    // bound keeps a process stuck in exit for ever (uninterruptible I/O) from
    // hanging a test that is only waiting to report the leak.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        for (const auto &[pid, start] : pids_) {
            if (proc_stat_field(pid, 22) != start) {
                continue;
            }
            int status = 0;
            ::waitpid(pid, &status, WNOHANG);
        }
        if (leftovers().empty() || std::chrono::steady_clock::now() > deadline) {
            break;
        }
        ::poll(nullptr, 0, 1);
    }
    pids_.clear();
    return left;
}

std::vector<pid_t> leaked_from_record(const std::string &record) {
    std::vector<pid_t> leaked;
    std::istringstream lines(read_file(record));
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        pid_t pid = -1;
        long start = 0;
        if (!(fields >> pid >> start) || !alive(pid)) {
            continue;
        }
        if (start != 0 && proc_stat_field(pid, 22) != start) {
            continue; // the number names another process now
        }
        leaked.push_back(pid);
    }
    return leaked;
}

std::vector<pid_t> kill_and_reap(const std::vector<pid_t> &pids) {
    for (const pid_t pid : pids) {
        ::kill(pid, SIGKILL);
    }
    // SIGKILL cannot be caught: each process is a zombie at once or gone. One
    // this process forked is reaped by its own wait. One it did not answers
    // ECHILD and is reaped by its parent; alive() reads a zombie as gone once
    // the kernel has returned it to that parent. The bound keeps a process
    // stuck in exit for ever (uninterruptible I/O) from hanging the check.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (const pid_t pid : pids) {
        int status = 0;
        while (::waitpid(pid, &status, 0) == pid) {
        }
    }
    for (;;) {
        const bool any = std::any_of(pids.begin(), pids.end(), [](pid_t pid) { return alive(pid); });
        if (!any || std::chrono::steady_clock::now() > deadline) {
            break;
        }
        for (const pid_t pid : pids) {
            int status = 0;
            ::waitpid(pid, &status, WNOHANG);
        }
        ::poll(nullptr, 0, 1);
    }
    std::vector<pid_t> gone;
    for (const pid_t pid : pids) {
        if (!alive(pid)) {
            gone.push_back(pid);
        }
    }
    return gone;
}

TestStarted &nowhere() {
    static TestStarted nowhere(nullptr);
    return nowhere;
}

bool wait_alive(pid_t pid) {
    for (int i = 0; i < 200; ++i) {
        if (alive(pid)) {
            return true;
        }
        ::poll(nullptr, 0, 10);
    }
    return false;
}

void reap_left(pid_t dead_pid) {
    if (dead_pid <= 0) {
        return;
    }
    int status = 0;
    while (::waitpid(dead_pid, &status, 0) < 0 && errno == EINTR) {
    }
}

} // namespace ws::test
