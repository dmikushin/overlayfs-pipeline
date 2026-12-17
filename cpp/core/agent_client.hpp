// SPDX-License-Identifier: GPL-2.0-or-later
//
// Client of a folder's agent channel (folder_agent.go agentClient).
#pragma once

#include "core/control_client.hpp"

#include <string>
#include <vector>

namespace ws::agent {

/// agentClient's outcome after its flag parse (folder_agent.go:691-744): the
/// process's exit code, and the error text the caller logs through its own
/// program logger (empty for a plain daemon exit status, which Go returns as
/// exitStatus and does not log).
struct Outcome {
    int exit_code = 0;
    std::string error;
};

/// Runs agentClient after `flag.FlagSet("agent").Parse`: resolves an explain
/// revision with git, sends one request (and a pack for explain and sync) to
/// the folder's agent channel ($BUILD_SNAPSHOTTER_AGENT, default
/// /run/agent.sock), records the folder head, and returns the reply's exit
/// status. PROGRAM names the dialing program in control-socket errors.
/// CANCELLED is Go's process-wide ctx predicate for callRequestReply
/// (folder_agent.go:733); null means no cancellation.
Outcome run(control::Program program, std::vector<std::string> args, bool (*cancelled)() = nullptr);

/// `workspaced agent OP ...`: the daemon's own program name and logger on top
/// of run().
int main(int argc, char **argv);

} // namespace ws::agent
