// SPDX-License-Identifier: GPL-2.0-or-later
//
// The `sweep` request a client sends through the control socket, run the way
// Go's request child runs it: the command line the daemon builds
// (daemon.go:1230-1231, `sweep -config FILE [arguments]`), main.go's dispatch
// of the sweep command (main.go:333-337, 349-420, 537-546) and the command
// itself (main.go:537-546: sweep then the result line). The store work is
// gc_sweep (gc_sweep.hpp); this file is the command around it.
//
// Output this slice reproduces (tests/protocol/README.md, the byte-level
// contract the corpus records):
//   - the request line on stderr, `workspaced: request <id> (explain: ...)`,
//     unless the request is quiet (ops.go:99-106);
//   - the result line on stdout,
//     `kept=.. eligible=.. removed=.. failed=.. left=.. leases_removed=.. apply=..`
//     (main.go:540-545). Dario deviation, recorded: Go also prints the
//     first batch's plan names before it, one per line, and checkRequest
//     refuses `sweep -apply` (daemon.go:122-123), so a socket sweep is
//     always a dry run over a store with no roots: empty names (the corpus
//     case) or a sweep that changes nothing. Names would need a store case
//     the corpus does not have; a socket request never removes anything;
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

} // namespace ws
