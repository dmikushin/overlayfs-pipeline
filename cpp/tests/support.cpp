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

} // namespace ws::test
