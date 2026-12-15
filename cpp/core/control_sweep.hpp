// SPDX-License-Identifier: GPL-2.0-or-later
//
// The `sweep` request a client sends through the control socket, run the way
// Go's request child runs it: the command line the daemon builds
// (daemon.go:1227-1232, `sweep -config FILE [arguments]`), main.go's dispatch
// of the sweep command (main.go:333-337, 349-420) and the command itself
// (main.go:537-546: the names, then the result line). The store work is
// gc_sweep (gc_sweep.hpp); this file is the command around it.
//
// Output this slice reproduces (tests/protocol/README.md, the byte-level
// contract the corpus records):
//   - the request line on stderr, `workspaced: request <id> (explain: ...)`,
//     unless the request is quiet (ops.go:99-106);
//   - the first batch's plan names on stdout, one per line (main.go:537-544;
//     the order gc_plan_sweep planned, sweep's show callback), and then the
//     result line,
//     `kept=.. eligible=.. removed=.. failed=.. left=.. leases_removed=.. apply=..`
//     (main.go:545). A socket sweep is a dry run (checkRequest, daemon.go:122)
//     over whatever store the config names, and the operator's
//     `sweep -apply -config FILE` removes what it names;
//   - a failure as one slog text line on stderr, `<time> level=ERROR msg=".."
//     component=workspaced op=sweep request=<id> invocation=<inv> pid=<pid>
//     exit=<code>` (main.go:409-418, ops.go:60-67, 137).
// Not reproduced: the audit log and the request transcript (setupLogging's
// cfg.log_file machinery), the async stderr writer's drop accounting, and
// reclaimOverlayArchives (gc.go:344-346): the sweep of a store with no
// overlay archives has nothing to reclaim.

#pragma once

#include <string>
#include <vector>

namespace ws {

/// What one run of the request child produced. The caller exits with CODE
/// after writing STDOUT and STDERR.
struct ControlSweepRun {
    int code = 0;
    std::string stdout_text;
    std::string stderr_text;
};

/// request argv as the daemon forwards it: argv[0] is the command name
/// ("sweep"), the rest its arguments ("-config FILE" prepended by the
/// daemon). PEER_UID is the peer's uid ($BUILD_SNAPSHOTTER_PEER_UID); the
/// command does not read it: the allow-list check (check_request, before any
/// process starts) is the whole uid check Go makes (daemon.go:133-139), and
/// `sweep -apply` from a request is that same exit 2.
ControlSweepRun control_sweep_run(const std::vector<std::string> &argv, long peer_uid);

/// strconv.Quote of TEXT, the toolchain's own strconv.IsPrint deciding which
/// code points print (go_tables.inc): the %q of every refusal these commands
/// state, the "invalid value %q" of the flag package, and the quoted default
/// PrintDefaults prints for a string flag. An invalid UTF-8 byte is \xNN.
std::string go_rune_quote(std::string_view text);

/// strconv.Atoi: optional sign, then digits only, int64's range. OUT is the
/// value; false on any other text (strconv's syntax and range errors).
bool atoi_go(std::string_view text, int64_t &out);

} // namespace ws
