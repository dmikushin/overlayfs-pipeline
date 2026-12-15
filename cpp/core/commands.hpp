// SPDX-License-Identifier: GPL-2.0-or-later
//
// Read-only domain commands the request child runs (one child per request,
// ruling R8): status, ps, list, head, config, logs. The Go sources are
// status.go, git_source.go ps, gc.go list, publication.go readHead,
// daemon.go's dispatch of config and logs (main.go:475-484), explain.go
// logsOfRequest and readAudit, and the request banner plus the failure record
// in ops.go setupLogging / main.go's deferred logger.Error. Other commands
// stay the stub child.

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/space_loop.hpp"

namespace ws {
class AuditRecordSink;
}

namespace ws::commands {

/// The paths and thresholds status/ps/list/head read. Field names are the Go
/// Config json tags. A missing numeric field is Go's zero, not the init flag
/// default: init writes the default into the file.
struct EngineConfig {
    std::string path;
    std::string root;
    std::string socket;
    std::string state;
    std::string view;
    std::string projects;
    std::string log_file;
    /// previous_log_file (Go's Config PreviousLogFile): where the audit log was
    /// before log_file moved; readAudit reads its rotations first.
    std::string previous_log_file;
    std::string user_quota;
    uint64_t min_free_bytes = 0;
    uint64_t max_backend_bytes = 0;
    /// log_max_bytes truncates the audit log and one request transcript (Go's
    /// LogMaxBytes); log_keep is how many rotated logs (and, multiplied by
    /// log_max_bytes, the budget of the request transcripts) the reader walks
    /// (Go's LogKeep).
    uint64_t log_max_bytes = 0;
    uint64_t log_keep = 0;
    /// reap_interval_seconds and lock_timeout_seconds (config.go): how often
    /// the recovery pass runs after the start, and the up lock and state lock
    /// its steps wait. 0 is a key the file does not name, which validate
    /// refuses (a document the loader refuses does not run the pass).
    int reap_interval_seconds = 0;
    int lock_timeout_seconds = 0;
    /// project_paths (Go's Config ProjectPaths): the directories a project
    /// file's path must lie under.
    std::vector<std::string> project_paths;
    /// error is the loader's own refusal (Go's "config loader: <path>: ...")
    /// when the document the daemon was given is not acceptable. The request
    /// child answers its own request with this text (exit 1 for a loader
    /// refusal). At the server's start a refused document stops the server
    /// before it listens, as Go's daemon start does (ruling R19). Empty when
    /// the document loaded.
    std::string error;
    /// error_record is stderr's text when `error` is the config loader's own
    /// record (slog text with time=, level=ERROR, msg=, component=, exit=);
    /// what the request child prints verbatim instead of wrapping it again.
    std::string error_record;
};

/// status, ps, list, head, config, logs. The request child runs these; every
/// other command stays the stub.
bool domain_command(std::string_view name);

/// Parse a config file. PATH is recorded so status can print it.
std::expected<EngineConfig, std::string> load_config(std::string path);

/// load_config without the raised floor, for a caller that must not lose the
/// document: a file that does not parse, and a document validate refuses,
/// become EngineConfig::error with the other fields still read; only a file
/// that cannot be read is an error.
std::expected<EngineConfig, std::string> load_config_or_refusal(std::string path);

/// What the Go daemon writes before it serves: daemon.json, the reserve pool
/// (fillReserve: counter and four spares), an empty snapshot store, the lease
/// directory, and a space view so status can copy daemon_memory_max out.
/// The sampler loop is not this slice; the view is the ledger's published
/// document with a zero sample, which is enough for the keys status copies.
std::expected<void, std::string> prepare_serving(const EngineConfig &cfg);

/// startSpaceLoop's inputs (spaceloop.go:1039-1079): the engine paths, the
/// store and its quota, the folder records' directory, the delegated service,
/// setupJobCgroups' refusal (read under inputs.cgroup_paths, the cgroup root a
/// caller may stand in for /sys/fs/cgroup) and the document's
/// service_memory_max_bytes.
ws::SpaceLoopInputs space_loop_inputs(const EngineConfig &cfg);

/// The running space loop: the ledger between iterations, its inputs and the
/// ticker thread. Held by whatever serves the daemon for as long as it serves;
/// destroying it stops the thread (SpaceLoopRunner's destructor).
struct SpaceLoopSession {
    SpaceLoopSession() = default;
    /// Neither copy nor move: the ticker thread holds POINTERS to
    /// input_storage and state, so another object would tie it to the wrong
    /// ones. start_space_loop builds it in the optional's storage in place.
    SpaceLoopSession(const SpaceLoopSession &) = delete;
    SpaceLoopSession &operator=(const SpaceLoopSession &) = delete;
    SpaceLoopSession(SpaceLoopSession &&) = delete;
    SpaceLoopSession &operator=(SpaceLoopSession &&) = delete;
    /// Declaration order matters: runner is destroyed first and joins on a
    /// state and inputs that are still alive.
    SpaceLoopInputs input_storage;
    SpaceLoopState state;
    std::unique_ptr<SpaceLoopRunner> runner;
};

/// startSpaceLoop (spaceloop.go:1039): publish_space_loop's ledger, and then
/// Go's `go l.loop(ctx)` -- one iteration every kSpaceSampleInterval until the
/// session is destroyed, which is the daemon's shutdown (ctx.Done). A document
/// the loader refuses (cfg.error set) starts no loop, as the daemon is refused
/// that document. The returned session owns the loop and is never moved or
/// copied (SpaceLoopSession); a unique_ptr keeps it in a fixed address.
std::optional<std::unique_ptr<SpaceLoopSession>> start_space_loop(const EngineConfig &cfg);

// --- the recovery pass (journal.go recoveryPass) -----------------------------
//
// Go runs recoveryPass at the daemon's start and every reap interval
// (daemon.go startMaintenance). The ten steps are journal.go:51-62:
// finishPurges finishArchives finishUps finishReleases sweepMountPoints
// sweepAtomicTemps sweepGitLocks sweepIncoming sweepQuarantines
// recoverFolders.
//
// Registered here: finish_purges, finish_archives, finish_ups,
// finish_releases, sweep_atomic_temps, sweep_incoming, sweep_quarantines --
// this port has those (project.cpp, overlay_base.cpp, journal.cpp,
// git_source.cpp) and they run in Go's positions. NOT registered, so they
// stay no-ops: sweepMountPoints, sweepGitLocks and recoverFolders have no
// C++ counterpart yet.

/// One pass over the config's layout. AUDIT is Go's auditLogger's sink (the
/// daemon's AuditSession); NEEDS_AUDIT is whether the start set this pass's
/// recovery config (set_project_recovery_config from the same document).
///
/// Without NEEDS_AUDIT, finish_ups does not roll a project forward: Go's
/// restoreProject is not registered in this port, so finish_existing_up
/// (project.cpp) would refuse and every pass would re-warn and leave the
/// journal. Go's step order keeps finish_ups before finishArchives; skipping
/// one step moves nothing else. Every other step runs exactly as Go's does.
void run_recovery_pass(const EngineConfig &cfg, AuditRecordSink *audit, bool needs_audit);

/// The pass the daemon runs: at the start attempt and every reap interval,
/// until PANIC returns (the server's stop pipe). It runs one pass at once,
/// before start() returns, as Go's startMaintenance calls recoveryPass before
/// it starts the ticker. Join it before the AuditSession it writes to closes.
class RecoveryRunner {
public:
    RecoveryRunner(EngineConfig cfg, AuditRecordSink *audit, bool needs_audit);
    ~RecoveryRunner();
    RecoveryRunner(const RecoveryRunner &) = delete;
    RecoveryRunner &operator=(const RecoveryRunner &) = delete;

    void start(std::function<bool()> panic, std::chrono::seconds interval);
    /// The first pass has ended and the thread is joined; a second call is a
    /// no-op. A stop (SIGTERM) does not wait out a pass in progress.
    void stop();

private:
    EngineConfig cfg_;
    AuditRecordSink *audit_ = nullptr;
    bool needs_audit_ = false;
    std::function<bool()> panic_;
    std::chrono::seconds interval_{0};
    std::mutex mu_;
    std::condition_variable wake_;
    bool stop_ = false;
    std::thread thread_;
};

/// `--request <command> [flags...]`. Config comes from BUILD_SNAPSHOTTER_CONFIG.
/// Returns the process exit code.
int request_main(int argc, char **argv);

/// The config loader's refusal as this program states it: one slog text record
/// at level=ERROR with the WHOLE sentence (Go's loader error reaches
/// main.go:134's logger.Error unclipped), the program as "component" and
/// exit=1, since Go's loader logs through the package logger before dispatch
/// runs; a sentence this program wrote itself (prefix "commands:") keeps its
/// plain line. Called by the request child and by the server's own start.
std::string config_refusal_text(const std::string &error);

/// load_serving_config reads the daemon's document at PATH. The server refuses
/// its start for any returned error or a config whose `error` is non-empty,
/// before it binds its control socket. After a successful start, each request
/// still reloads PATH and reports a later loader refusal with exit 1.
std::expected<EngineConfig, std::string> load_serving_config(const std::string &path);

} // namespace ws::commands
