// SPDX-License-Identifier: GPL-2.0-or-later
//
// journal-points for the points this tree owns (CPPD-CRASH section 1.2,
// the TSV of internal/engine/journalpoints.go printJournalPoints).
//
// Choice: option A, a declared table checked against the source text.
// Option B (a linker section of __FILE__/__func__) would make the export
// equal what the compiler emitted, which a reviewer cannot grep. The Go
// contract's value is that a reviewer greps the source and the test fails
// when a WS_KILL_POINT("literal") is missing from this table. The C++
// function-signature regex in section 1.2 is unnecessary here: the test
// matches the macro call, not the enclosing function, and the site column
// is the qualified name written in the row (file.cpp:ws::function), which
// a reviewer checks by reading that function. The dynamic hook
// atomic_write builds as "atomic-temp:" + basename is not a WS_KILL_POINT
// literal; it is exported as the one name Go exports, atomic-temp:<base>,
// so the table still names the hook the binary fires.

#pragma once

#include <string>
#include <vector>

namespace ws {

struct JournalPoint {
    std::string family;
    std::string point;
    std::string env;
    std::string sites; ///< FILE:function[,FILE:function], Go's strings.Join
};

/// The points this tree owns, in the order journalPoints() emits them
/// (a subsequence of that table, not a reordering).
std::vector<JournalPoint> journal_points();

/// FAMILY TAB POINT TAB ENV TAB SITES, one point per line, a newline after
/// each, none after a missing last line: every line ends in '\n', and there
/// is no extra blank line. Same four columns as printJournalPoints.
std::string format_journal_points();

/// The ENV column of a killPoint row. The release library returns
/// "none-in-release" and does not compile the variable name in (Go
/// hooks_release.go testHookEnv). The testhooks library returns
/// BUILD_SNAPSHOTTER_TEST_KILL_AT.
std::string journal_point_kill_env();

/// The ENV column of a storeKillPoint row. Release: "none-in-release", and
/// the variable name is not compiled in. Testhooks:
/// BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT (journalpoints.go envDaemon).
std::string journal_point_store_kill_env();

} // namespace ws
