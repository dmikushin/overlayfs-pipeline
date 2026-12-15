// SPDX-License-Identifier: GPL-2.0-or-later
//
// Socket handover (internal/engine/handover.go, daemon.go ready/SIGUSR2 path).
//
// A predecessor passes five descriptors, in order, as fds 3..7:
//   3 control listener, 4 control lock, 5 plugin listener, 6 plugin lock,
//   7 pipe the successor writes "ready\n" on.
// FUSE daemons are not passed. A successor adopts a live mount by its .alive
// lock, which is a later slice; this one only keeps the plugin listener and
// lock open so closing them is not what drops the socket.
//
// control_server.cpp is not edited here (W3A3 owns that file). The calls a
// later serve() makes are take_inherited, report_ready, start_successor and
// write_record. wscore_handover is the process that calls them now. It answers
// one control-protocol line with {"exit":0}, so a client can count a cut.

#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "sys/mod.hpp"

namespace ws::handover {

inline constexpr std::string_view kEnv = "OVERLAYFS_PIPELINE_HANDOVER";
inline constexpr int kControlFd = 3;
inline constexpr int kControlLockFd = 4;
inline constexpr int kPluginFd = 5;
inline constexpr int kPluginLockFd = 6;
inline constexpr int kReadyFd = 7;
inline constexpr int kReadyTimeoutSeconds = 120;

/// What a successor received. Each fd is owned; the destructor closes them.
struct Inherited {
    int control = -1;
    int control_lock = -1;
    int plugin = -1;
    int plugin_lock = -1;
    int ready = -1;

    Inherited() = default;
    Inherited(const Inherited &) = delete;
    Inherited &operator=(const Inherited &) = delete;
    Inherited(Inherited &&other) noexcept;
    Inherited &operator=(Inherited &&other) noexcept;
    ~Inherited();

    void release() noexcept;
};

/// handoverRecord (handover.go:164-171). new_pid 0 and an empty new_exe are
/// omitted, as encoding/json omitempty does. in_flight is always present.
struct Record {
    int old_pid = 0;
    int new_pid = 0;
    std::string new_exe;
    int64_t in_flight = 0;
    std::string outcome;
    std::string time;
};

/// Compact encoding/json of RECORD, no trailing newline. Field order is the
/// Go struct order.
std::string record_body(const Record &record);

/// writeAtomic(control+".handover", body+"\n"), before the listener closes.
std::expected<void, IoError> write_record(std::string_view control_path, const Record &record);

/// OVERLAYFS_PIPELINE_HANDOVER unset: nullopt, not an error. Set: take fds
/// 3..7, unset the variable, mark the five close-on-exec. The error names the
/// descriptor, as inheritedFiles does.
std::expected<std::optional<Inherited>, std::string> take_inherited();

/// F_DUPFD_CLOEXEC of a listener. Not a path that switches the shared socket
/// to blocking (handover.go dupListener).
std::expected<int, std::string> dup_listener(int fd, std::string_view name);

/// sdNotify (handover.go:126-160). STATE, then BARRIER=1 with a pipe, then a
/// read until systemd closes the pipe. NOTIFY_SOCKET unset: success, nothing
/// sent. A leading '@' is the abstract namespace.
std::expected<void, std::string> sd_notify(std::string_view state);

/// The successor's ready(): pid file, MAINPID+READY=1 (BARRIER inside
/// sd_notify), then "ready\n" on READY, which READY owns: it closes when this
/// returns, on both outcomes, and the caller is not left with the number. A
/// notify failure is warned and does not skip the pipe: the predecessor is
/// what kills a successor that never writes it (daemon.go:387-395).
std::expected<void, std::string> report_ready(ovl::sys::UniqueFd ready, std::string_view control_path);

struct Successor {
    int pid = 0;
    std::string exe;
};

struct StartFailure {
    std::string error;
    int pid = 0;
    std::string exe;
};

struct StartRequest {
    /// Absolute path the predecessor was started as (os.Args[0]).
    std::string path;
    /// argv[1:], not including the program.
    std::vector<std::string> args;
    int control_fd = -1;
    int control_lock_fd = -1;
    int plugin_fd = -1;
    int plugin_lock_fd = -1;
    int ready_timeout_seconds = kReadyTimeoutSeconds;
};

/// startSuccessor. The child is a new session (Setsid, R13). A child that
/// does not write "ready\n" within the bound is killed. On "ready" the caller
/// does not wait for the child: it outlives this process.
std::expected<Successor, StartFailure> start_successor(const StartRequest &request);

/// The line checkRelease looks for. Always the installed name "workspaced",
/// not argv[0]: programNameForSelf(ProgramWorkspaced) is that string.
std::string usage_line();

/// SHA-256 of BYTES, 64 lowercase hex digits. Public so a release layout and
/// checkRelease hash the same bytes a test can pin against a known vector.
std::string sha256_hex(std::string_view bytes);

struct ServeOptions {
    std::string socket_path;
    std::string state_path;
    /// Touched after listen, so a driver connects to a bound socket. Empty: none.
    std::string ready_path;
    /// argv of this process, argv[0] included. The successor is exec'd with it.
    std::vector<std::string> argv;
};

/// Listen (or take the inherited listener) and answer until SIGTERM, SIGINT,
/// or a handover that reached "ready". Returns 0 when this process should
/// exit, 1 when the lock or listen failed, 2 when the path was refused.
int serve(const ServeOptions &options);

/// A pipe that a signal handler writes to, with one owner for both ends.
/// make() creates it and stores the write end in g_signal_pipe[WRITE] only
/// after both ends exist. After that the process keeps the write end open
/// until it exits: serve() closes neither pipe on any return path, so the
/// number the handler reads can never be one a later ::open or ::accept4
/// takes, and the handler needs no reset, no mask and no cooperation with
/// close. Role::Stop is the SIGTERM/SIGINT pipe, Role::Handover the SIGUSR2
/// pipe. A test closes its pipe with close(); the serving process never does.
class SignalPipe {
public:
    enum class Role { Stop, Handover };
    static constexpr int WRITE = 1;

    /// Creates the pipe and publishes the write end to the handler. On
    /// failure both numbers are -1 and the handler keeps what it had.
    void make(Role role);

    /// The test path: closes both ends (a forked child of a test blocks
    /// SIGPIPE and owns it, SignalPipeLocked). NOT for a serving process.
    void close();
    ~SignalPipe();

    SignalPipe() = default;
    SignalPipe(const SignalPipe &) = delete;
    SignalPipe &operator=(const SignalPipe &) = delete;

    int read_end() const noexcept { return read_; }
    int write_end() const noexcept { return write_; }

private:
    Role role_ = Role::Stop;
    int read_ = -1;
    int write_ = -1;
};

/// A SignalPipe under test: its constructor blocks SIGPIPE in this thread, so
/// a probe child can read the signal with sigwait instead of dying of it. The
/// destructor closes the pipe the test made (SignalPipe::close).
class SignalPipeLocked {
public:
    SignalPipeLocked();
    ~SignalPipeLocked();
    SignalPipeLocked(const SignalPipeLocked &) = delete;
    SignalPipeLocked &operator=(const SignalPipeLocked &) = delete;

    /// A pipe with its write end in g_signal_pipe[role][WRITE]; the read end
    /// is the test's.
    void make(SignalPipe::Role role);
    SignalPipe &pipe() noexcept { return pipe_; }

private:
    SignalPipe pipe_;
};

/// The slots the SIGTERM/SIGINT/SIGUSR2 handler reads: [Role][WRITE]. -1 means
/// this pipe is not live. A test reads the slot to check what the handler sees.
extern std::atomic<int> g_signal_pipe[2][2];


} // namespace ws::handover
