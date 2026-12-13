// SPDX-License-Identifier: GPL-2.0-or-later
//
// Option A (CPPD-CRASH 1.2): the rows are written here, and
// cpp/tests/journal_points_test.cpp fails unless every WS_KILL_POINT("...")
// literal under cpp/**/*.cpp is one of these points. A linker section
// (option B) would not give a reviewer that grep. The site is the qualified
// name of the function that holds the hook, not a regex over the signature.

#include "core/journal_points.hpp"

namespace ws {

std::vector<JournalPoint> journal_points() {
    const std::string env = journal_point_kill_env();
    // Subsequence of journalPoints() (journalpoints.go:57, :67, :71). The
    // dynamic per-base hook is one exported name, as in Go; the call site
    // builds "atomic-temp:" + basename and is not a WS_KILL_POINT literal,
    // which the scanner is not required to see.
    return {
        {"daemon-purge", "atomic-temp", env, "atomic_write.cpp:ws::atomic_write"},
        {"daemon-store", "atomic-temp:<base>", env, "atomic_write.cpp:ws::atomic_write"},
        {"daemon-rejection", "log-rotating", env, "audit.cpp:ws::open_rotating_path"},
    };
}

std::string format_journal_points() {
    std::string out;
    for (const JournalPoint &point : journal_points()) {
        out.append(point.family);
        out.push_back('\t');
        out.append(point.point);
        out.push_back('\t');
        out.append(point.env);
        out.push_back('\t');
        out.append(point.sites);
        out.push_back('\n');
    }
    return out;
}

} // namespace ws
