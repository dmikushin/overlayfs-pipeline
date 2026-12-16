// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace ws::supervisor {

/// `request-supervisor SECONDS EXTRA COMMAND...`, the process boundary for one
/// control request.  The outer invocation creates the request's user, PID and
/// mount namespaces; its re-exec is PID 1 and reaps the command's descendants.
int supervise_request(int argc, char **argv);

/// jobcgroup.go's killableByOOM: raise a negative inherited oom_score_adj to
/// zero so memory.max can select the daemon for OOM kill.
void killable_by_oom();

} // namespace ws::supervisor
