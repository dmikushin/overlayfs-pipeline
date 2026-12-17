// SPDX-License-Identifier: GPL-2.0-or-later
//
// The workspace program's control-socket client (daemon.go controlPath,
// dialControl, call, callRequestReply). One request, one connection. The
// daemon's reply exit is relayed as-is, including 75 and 128+signal
// (ops.go exitCode via exitStatus; daemon.go:1320-1323, daemon.go:1337).
// This file does not bind or connect to the live socket on its own: dial_control
// only names a path, and call connects only to the path dial_control returned.

#pragma once

#include "core/control_protocol.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace ws::control {

inline constexpr std::string_view kControlEnv = "BUILD_SNAPSHOTTER_CONTROL";

/// Which program is dialing. A testhooks build of Workspace refuses the live
/// default; Workspaced keeps it in every build (daemon.go:1513-1520, commit 6e530a1).
enum class Program { Workspace, Workspaced };

/// dialControl (daemon.go:1513-1520). Does not connect. An explicit
/// $BUILD_SNAPSHOTTER_CONTROL always wins, including when it names the live
/// socket. Empty string is the error text (a usage error, exit 2).
std::string dial_control(Program program, std::string &path);

/// How the bytes on the wire differ from a normal workspace request. Request is
/// what `workspace` sends. The other four are the corpus proofs about framing
/// (protocol_corpus_test.go corpusLine / busy); `workspace` does not send them.
enum class Framing { Request, Closed, Malformed, Truncated, Busy };

struct Call {
    Program program = Program::Workspace;
    /// Bound on reading the reply. Zero: no timer, as workspace's signal context
    /// has none (main.go:113). When it fires, call closes the connection — the
    /// daemon treats that as a hangup (daemon.go:1561-1565) — and returns no exit.
    std::chrono::milliseconds deadline{0};
    /// Where a daemon refusal is printed (daemon.go:1574-1575). -1 prints nothing.
    /// Go writes os.Stderr, which is not the stderr descriptor the request carries
    /// unless the caller passed the same fd.
    int refusal_fd = 2;
    Framing framing = Framing::Request;
    std::vector<std::string> argv;
    bool quiet = false;
    std::vector<std::string> tips;
    int stdin_fd = 0;
    int stdout_fd = 1;
    int stderr_fd = 2;
    /// After stdin, stdout, stderr, in the order the command's flags name them
    /// (daemon.go:1551-1554). Truncated is a corpus proof: the caller passes four
    /// extras so the message carries seven descriptors.
    std::vector<int> extra_fds;
    /// Go's callRequestReply arranges context.AfterFunc(ctx, conn.Close) and
    /// returns ctx.Err() = "context canceled" when the context ends while the
    /// reply is awaited (daemon.go:1561-1567). The workspace client passes its
    /// process-wide SIGINT/SIGTERM predicate here (main.go:113); null means no
    /// cancellation (a caller without a context).
    bool (*cancelled)() = nullptr;
};

struct Outcome {
    /// True when dial_control refused (exit 2). No connection was opened.
    bool usage = false;
    /// True when a reply line was parsed. exit_code is then reply.exit_code,
    /// including 75 and 128+signal. False: error is a transport failure (exit 1)
    /// or the usage text.
    bool replied = false;
    int exit_code = 0;
    Reply reply;
    std::string error;
};

/// call / callRequestReply (daemon.go:1526-1578).
Outcome call(const Call &request);

} // namespace ws::control
