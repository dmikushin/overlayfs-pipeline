// SPDX-License-Identifier: GPL-2.0-or-later
//
// The control-socket server up to the request boundary (daemon.go accept loop,
// peerCred, admission.connect/admit, readRequest, handle, and the fork/exec of
// one child per allowed request — R8). The child is a stub. Domain commands,
// the start gate, the lost-store gate and the space ledger are later slices.

#pragma once

#include <chrono>
#include <string>

namespace ws::control {

struct ServerOptions {
    std::string socket_path;
    /// Touched after listen and chmod, so a driver can connect without polling
    /// a half-bound socket. Empty: no file.
    std::string ready_path;
    int request_timeout_seconds = 5;
    int max_clients = 1;
    int max_clients_per_uid = 1;
    int read_only_clients = 1;
    /// cleanup_timeout_seconds before SIGKILL of a hung-up request's child.
    /// Zero means SIGKILL in the same turn as SIGTERM (a test that must not wait).
    int cleanup_timeout_seconds = 1;
    /// Program exec'd for an allowed request. Empty: the request is exit 1.
    std::string stub_path;
    /// When set, the child is `--request-stub-hold` (ignores SIGTERM, pauses)
    /// instead of a command child.
    bool stub_hold = false;
    /// Engine config. When set, status/ps/list/head run in the request child.
    /// Empty: every allowed request stays the stub (tests that only frame).
    std::string config_path;
    /// The loader's refusal of that document (EngineConfig::error), empty when
    /// it loaded. A daemon whose document cannot be read keeps serving, as Go's
    /// does, and every request is answered exit 1 with this sentence.
    std::string config_error;
};

/// Listen, answer, and return when the process is asked to stop (SIGTERM or
/// SIGINT on the self-pipe). Returns 0 on a clean stop, 1 if the instance lock
/// or listen failed, 2 if it refused to bind (the live socket, or a path that
/// is not absolute). The socket file is left in place: a successor may already
/// have the name (daemon.go SetUnlinkOnClose(false)).
int serve(const ServerOptions &options);

/// `--request-stub` / `--request-stub-hold`. Returns the process exit code.
int stub_main(int argc, char **argv);

} // namespace ws::control
