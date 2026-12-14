// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/prctl.h>

#include <poll.h>
#include <sys/stat.h>

#include <cerrno>
#include <chrono>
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

char process_state(pid_t pid) {
    const std::string raw = read_file("/proc/" + std::to_string(pid) + "/stat");
    // comm may hold spaces and parentheses: it ends at the LAST ')'.
    const std::size_t close = raw.rfind(')');
    if (close == std::string::npos || close + 2 >= raw.size()) {
        return '?';
    }
    return raw[close + 2];
}

namespace {

/// Whether PID is still the process recorded with start clock START and is
/// running: a zombie is dead (a killed process is a zombie until its parent
/// reaps it, and its start clock still matches), and a number that no longer
/// matches START names another process and is never signalled.
bool same_run(pid_t pid, long start) {
    if (!alive(pid)) {
        return false;
    }
    const char state = process_state(pid);
    if (state == 'Z' || state == 'X') {
        return false;
    }
    return proc_stat_field(pid, 22) == start;
}

} // namespace

TestStarted::~TestStarted() {
    // A fork's copy of the guard is not the guard: its PIDs are the parent's.
    if (::getpid() != parent_) {
        return;
    }
    stop_all();
}

bool TestStarted::add(pid_t pid) {
    if (pid <= 0 || pid == ::getpid()) {
        return false;
    }
    if (!alive(pid)) {
        return false;
    }
    pids_.emplace_back(pid, proc_stat_field(pid, 22));
    return true;
}

std::vector<pid_t> TestStarted::leftover() const {
    std::vector<pid_t> left;
    for (const auto &[pid, start] : pids_) {
        if (same_run(pid, start)) {
            left.push_back(pid);
        }
    }
    return left;
}

std::vector<pid_t> TestStarted::stop_all() {
    const std::vector<pid_t> left = leftover(); // what was running when the stop looked
    for (const auto &[pid, start] : pids_) {
        if (same_run(pid, start)) {
            ::kill(pid, SIGKILL);
        }
    }
    // SIGKILL cannot be caught, so each process is a zombie at once at the
    // latest. A child of this process is reaped here (waitpid); one it did not
    // fork (a successor its predecessor started) is reaped by that parent,
    // which is gone or about to be, so it answers ESRCH once the kernel is
    // done. Give both a bounded moment to reach ESRCH.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        bool any = false;
        for (const auto &[pid, start] : pids_) {
            int status = 0;
            ::waitpid(pid, &status, WNOHANG);
            // Not same_run(): a zombie of this process is dead to it, and its
            // number must not be signalled again, but it answers kill(pid, 0)
            // until it is reaped, and reaping is the waitpid above. A number
            // that no longer matches START is another process, never lost.
            if (proc_stat_field(pid, 22) == start && alive(pid)) {
                any = true;
            }
        }
        if (!any || std::chrono::steady_clock::now() > deadline) {
            break;
        }
        ::poll(nullptr, 0, 1);
    }
    pids_.clear();
    return left; // the processes the stop caught: running when it looked
}

TestStarted &nowhere() {
    static TestStarted no_owner(nullptr);
    return no_owner;
}

} // namespace ws::test
