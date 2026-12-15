// SPDX-License-Identifier: GPL-2.0-or-later
//
// The control-socket server up to the request boundary (daemon.go accept loop,
// peerCred, admission.connect/admit, readRequest, handle, and the fork/exec of
// one child per allowed request — R8). The child is a stub. Domain commands,
// the start gate, the lost-store gate and the space ledger are later slices.

#pragma once

#include <chrono>
#include <string>

#include "core/audit.hpp"

namespace ws::control {

struct ServerOptions {
    std::string socket_path;
    /// Touched after listen and chmod, so a driver can connect without polling
    /// a half-bound socket. Empty: no file.
    std::string ready_path;
    /// The audit log (`log_file` of the config in Go). Every request the
    /// server admits or refuses is recorded there and, with its command line,
    /// in the argv file next to it (daemon.go handle/runRequest). Empty: the
    /// daemon writes no audit log; a request process is then not told one
    /// either.
    std::string log_file;
    /// The state directory whose `.reserve/audit-dropped` counts refused
    /// records (reserve.go). Empty: no counter.
    std::string state_dir;
    /// Test hook: when set, every request record is also written to this
    /// file, one per line, as level, msg and the attributes' keys and values
    /// (a test states what the daemon records without reading the log bytes).
    /// Empty in production.
    std::string request_audit_record;
    /// How long the daemon waits for a refusal's record to reach the log
    /// before it answers the client (flushAudit; the sink's own bound).
    std::chrono::milliseconds audit_bound{7000};
    /// This server's own request id, used where the request line could not be
    /// read and its id is still the one the request has in the reply
    /// (daemon.go handle: the id is chosen before the line is read). Empty:
    /// a fresh one.
    std::string request_id;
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
    /// Where the start's own logger lines go (store recovery, the recovery
    /// pass): Go's daemon stderr. Appended. Empty: discarded, as Go's service
    /// unit does. Never the server's stderr, which tests read as its own log.
    std::string lines_path;
    /// Engine config. When set, status/ps/list/head run in the request child.
    /// Empty: every allowed request stays the stub (tests that only frame).
    std::string config_path;
};

/// Listen, answer, and return when the process is asked to stop (SIGTERM or
/// SIGINT on the self-pipe). Returns 0 on a clean stop, 1 if the instance lock
/// or listen failed, 2 if it refused to bind (the live socket, or a path that
/// is not absolute). The socket file is left in place: a successor may already
/// have the name (daemon.go SetUnlinkOnClose(false)).
int serve(const ServerOptions &options);

/// `--request-stub` / `--request-stub-hold`. Returns the process exit code.
int stub_main(int argc, char **argv);

/// The process exit code of the request stub: what a request child exits
/// with once its command has run. The default is 0 (the command succeeded).
/// A test sets it so two daemons can be compared on the record of a request
/// that failed; nothing in the server reads it (the daemon only relays what
/// the child reports).
inline constexpr int kStubExit = 0;
} // namespace ws::control
