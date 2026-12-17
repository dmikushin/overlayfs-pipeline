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
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/snapstore.hpp"
#include "core/space_loop.hpp"

namespace ws {
class AuditRecordSink;
struct CancelContext;
struct ControlConfig;
class SnapshotStore;
struct Attr;
}

namespace ws::commands {

/// The paths and thresholds status/ps/list/head read. Field names are the Go
/// Config json tags. A missing numeric field is Go's zero, not the init flag
/// default: init writes the default into the file.
struct EngineConfig {
    std::string path;
    /// Complete Config JSON sent to audit-append, as auditbound.go marshals it.
    std::string config_json;
    std::string root;
    std::string socket;
    std::string state;
    std::string view;
    std::string projects;
    std::string log_file;
    /// folders (Go's Config.Folders): where agent folders are mounted; empty
    /// is Go's foldersDir default (/run/<serviceName>-folders).
    std::string folders;
    /// shadow_root (Go's Config.ShadowRoot): per-project service-private
    /// repositories; empty is Go's computed default.
    std::string shadow_root;
    /// fuse_overlayfs (Go's Config.FuseOverlayfs): the fork binary.
    std::string fuse_overlayfs;
    /// previous_log_file (Go's Config PreviousLogFile): where the audit log was
    /// before log_file moved; readAudit reads its rotations first.
    std::string previous_log_file;
    std::string user_quota;
    /// control (Go's Config.Control): the daemon's control socket for
    /// clients. pipelineDirs (project.go:1189-1197) reads its directory, so
    /// a project file's path that lies there does not load.
    std::string control;
    /// line_max_bytes (Go's Config.LineMaxBytes, 0: 1 MiB): the bound of one
    /// pending stderr line (ops.go setupLogging:141-146).
    int64_t line_max_bytes = 0;
    /// request_timeout_seconds (Go's Config.RequestTimeoutSeconds): how long
    /// a client may go without sending a byte of its request's streams
    /// (readIdle, modules.go:285-329; validate requires at least 1).
    int64_t request_timeout_seconds = 0;
    uint64_t min_free_bytes = 0;
    uint64_t default_reservation_bytes = 0;
    uint64_t default_worktree_reservation_bytes = 0;
    uint64_t max_backend_bytes = 0;
    uint64_t quota_bytes = 0;
    /// log_max_bytes truncates the audit log and one request transcript (Go's
    /// LogMaxBytes); log_keep is how many rotated logs (and, multiplied by
    /// log_max_bytes, the budget of the request transcripts) the reader walks
    /// (Go's LogKeep).
    uint64_t log_max_bytes = 0;
    uint64_t log_keep = 0;
    /// service_memory_max_bytes (0: Go's 16 GiB default): memory.max of the
    /// daemon leaf that setup_job_cgroups creates.
    uint64_t service_memory_max_bytes = 0;
    /// reap_interval_seconds and lock_timeout_seconds (config.go): how often
    /// the recovery pass runs after the start, and the up lock and state lock
    /// its steps wait. 0 is a key the file does not name, which validate
    /// refuses (a document the loader refuses does not run the pass).
    int reap_interval_seconds = 0;
    int lock_timeout_seconds = 0;
    int cleanup_timeout_seconds = 0;
    int checkpoint_depth = 0;
    int maintenance_every = 0;
    int maintenance_min_interval_seconds = 0;
    /// readonly_plugin_timeout_seconds (0: Go's 10-second default).
    int64_t readonly_plugin_timeout_seconds = 0;
    int maintenance_interval_seconds = 0;
    int sweep_timeout_seconds = 0;
    /// restore_timeout_seconds (Go's Config RestoreTimeoutSeconds, 0: 1800):
    /// seconds one project's restore (its seed) may run after a store loss
    /// before it is killed and retried later.
    int64_t restore_timeout_seconds = 0;
    std::vector<std::string> protect;
    int max_clients = 0;
    /// max_clients_per_uid and read_only_clients (Go's
    /// Config.MaxClientsPerUID/ReadOnlyClients): the daemon's admission caps.
    int max_clients_per_uid = 0;
    int read_only_clients = 0;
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

/// readOnly.Usage (main.go:648): a snapshot's usage under Go's
/// readonly_plugin_timeout_seconds; an error present after the bound's child
/// context has expired is relabeled to Go's "plugin unresponsive: Usage KEY
/// timed out after N s" (readOnly.bound, main.go:625-638). PARENT, when
/// given, bounds it like context.WithTimeout. The call itself is synchronous
/// and not interrupted: a store blocked in metadata.lock waits, as in Go.
std::expected<ws::SnapUsage, ws::SnapError> read_only_usage(ws::SnapshotStore &store, std::string_view key,
                                                           int64_t timeout_seconds,
                                                           const CancelContext *parent = nullptr);

/// State-format gate shared by all operator request children. The caller maps a
/// format refusal to exit 75 and a state read error to exit 1. When found is
/// non-null, it receives Go's reported on-disk version (zero for a read error).
std::optional<std::string> state_format_error(const EngineConfig &cfg, int *found = nullptr);

/// Parse a config file. PATH is recorded so status can print it.
std::expected<EngineConfig, std::string> load_config(std::string path);
/// Config.isolation() serialized exactly as the mount worker receives it for an operator run.
std::string run_isolation_json(const EngineConfig &cfg);
/// Convert the validated config decoder's document into request-command fields.
EngineConfig engine_config(const ControlConfig &source);

/// daemon.go writes daemon.json and fills the initial reserve after a usable
/// state-format migration and before it binds the control listener.
std::expected<void, std::string> prepare_daemon_record(const EngineConfig &cfg);

/// The retryable portion of a start attempt. It opens the snapshot store,
/// refills the reserve pool, and does not rewrite daemon.json.
std::expected<void, std::string> prepare_serving(const EngineConfig &cfg);

/// Operator command bodies run after dispatch_main parsed flags, loaded config,
/// established logging and applied its single state-format gate.
int run_pause_resume(bool pause, const EngineConfig &cfg, const std::vector<std::string> &positional,
                     const std::string &reason);
int run_check_state(const EngineConfig &cfg, const std::vector<std::string> &positional);
int run_project(const EngineConfig &cfg, const std::vector<std::string> &positional, const std::string &project_flag);
int run_generation(const EngineConfig &cfg, const std::vector<std::string> &positional, const std::string &project_flag);

/// gitBase.Generation (git_base.go:66-94): the snapshot of the nearest
/// first-parent ancestor of the published line that the store holds as
/// committed, in EPOCH; "" when nothing is published.
std::expected<std::string, std::string>
generation_of(const std::string &repo, const std::string &name, int64_t epoch,
              const std::vector<std::pair<std::string, SnapKind>> &records,
              const CancelContext *ctx = nullptr);

/// dispatch_main's one logging pipeline, used by operator bodies.
void command_failure(std::string_view message, int code);
void command_record(std::string_view message, const std::vector<Attr> &attrs);
void command_record(std::string_view level, std::string_view message, const std::vector<Attr> &attrs);

/// Creates or regrows state/.reserve/spare-0..3 and audit-dropped as Go's
/// fillReserve does. A full filesystem leaves the pool short.
void fill_reserve(const EngineConfig &cfg);

/// `folder-mount` and `folder-job`: the two service-manager unit commands.
/// They parse the direct invocation flags, load the folder record, and dispatch
/// its FUSE mount or pending operation without contacting the control socket.
int run_folder_unit(std::string_view command, const std::vector<std::string> &args,
                    std::string_view self_path);
/// `init`: the flag set of config.go initPipeline with every Config default,
/// the private directories it makes, and one JSON object written atomically.
/// Returns the process exit code.
int run_init(const std::vector<std::string> &args);
int run_journal_points(const std::vector<std::string> &args);

/// jobcgroup.go's daemon setup result. An empty error means the daemon joined
/// SERVICE/daemon and memory was enabled for children.
struct JobCgroups {
    std::string service;
    std::string error;
};

/// setupJobCgroups and limitDaemonLeaf. setup_job_cgroups reads precisely the
/// host paths that Go reads: /proc/self/cgroup and /sys/fs/cgroup.
JobCgroups setup_job_cgroups();
std::expected<void, std::string> limit_daemon_leaf(const std::string &service, uint64_t limit);

/// startSpaceLoop's inputs (spaceloop.go:1039-1079): engine paths, store
/// quota, folder records, and the daemon setup result supplied by daemon start.
ws::SpaceLoopInputs space_loop_inputs(const EngineConfig &cfg, const JobCgroups &cgroups);

/// startSpaceLoop (spaceloop.go:1039): publish once, then run the ticker until
/// its owner destroys the returned runner during daemon shutdown.
std::unique_ptr<SpaceLoopRunner> start_space_loop(const EngineConfig &cfg, const JobCgroups &cgroups);

// --- the recovery pass (journal.go recoveryPass) -----------------------------
//
// Go runs recoveryPass at the daemon's start and every reap interval
// (daemon.go startMaintenance). The ten steps are journal.go:51-62:
// finishPurges finishArchives finishUps finishReleases sweepMountPoints
// sweepAtomicTemps sweepGitLocks sweepIncoming sweepQuarantines
// recoverFolders.
//
// Registered here: finish_purges, finish_archives, finish_ups,
// finish_releases, sweep_mount_points, sweep_atomic_temps, sweep_git_locks,
// sweep_incoming, sweep_quarantines and recoverFolders. They run in Go's
// positions; recoverFolders re-execs the engine's `folder -op recover` child.

/// One pass over the config's layout. AUDIT is Go's auditLogger's sink (the
/// daemon's AuditSession); NEEDS_AUDIT is whether the start set this pass's
/// recovery config (set_project_recovery_config from the same document).
///
/// Without NEEDS_AUDIT, finish_ups does not roll a project forward: Go's
/// restoreProject is not registered in this port, so finish_existing_up
/// (project.cpp) would refuse and every pass would re-warn and leave the
/// journal. Go's step order keeps finish_ups before finishArchives; skipping
/// one step moves nothing else. Every other step runs exactly as Go's does.
void run_recovery_pass(const EngineConfig &cfg, AuditRecordSink *audit, bool needs_audit,
                       const std::atomic_bool *cancelled = nullptr);

/// checkRuntimes' first operation, dropStaleLeases (storeloss.go): remove an
/// unheld, older-than-one-minute lease whose snapshot key is absent. AUDIT is
/// Go's auditLogger; the daemon log is written to stderr alongside it.
void run_check_runtimes(const EngineConfig &cfg, AuditRecordSink *audit, ws::SnapshotStore *store = nullptr);

// --- the runtime gate (storeloss.go runtimeGate / gateReason / startRestore) --
//
// R7: a project's restore series lives in the daemon; a gated request to a
// project whose restore runs or failed is refused with 75 before anything of
// it runs. A missing generation starts a restore (`restore-runtime` under a
// request supervisor) when the project's restart policy restores it. These
// carry Go's state machine; restore-runtime's own body is a later slice.

/// Go's gatedRequest + flagValue: the project a gated request names (the
/// `-project` of a `generation` request or of `folder -op create`), or "".
std::string gated_project(const std::vector<std::string> &argv);

/// Go's runtimeGate: what refuses a gated request to NAME now ("") or "". The
/// restored series is started when the project's generation is missing. CTX
/// is Go's gateCtx: its deadline (request_timeout_seconds) and the client's
/// hang-up bound the project load, missingRuntime and the state writes.
std::string runtime_gate(const EngineConfig &cfg, std::string_view name, AuditRecordSink *audit,
                         const CancelContext *ctx = nullptr);

/// Go's takeOverRestore / releaseTakeOver: an operator's up for NAME cancels
/// and waits for a running restore of it; no restore of it starts until
/// release_take_over.
void take_over_restore(const EngineConfig &cfg, std::string_view name, AuditRecordSink *audit);
void release_take_over(const EngineConfig &cfg, std::string_view name);

/// Go's recheckAfterUp: after a successful up, a failed restore series whose
/// runtime is now complete is forgotten and shown "up" "brought back by up".
void recheck_after_up(const EngineConfig &cfg, AuditRecordSink *audit);

/// Go's restorer.self: the executable the daemon runs its restore under.
void set_restore_self(std::string_view self);
/// Cancel and wait for every restore worker at daemon shutdown (Go's ctx ends
/// the restores before the audit session closes).
void stop_restore_workers();

/// The pass the daemon runs: at the start attempt and every reap interval,
/// until PANIC returns (the server's stop pipe). It runs one pass at once,
/// before start() returns, as Go's startMaintenance calls recoveryPass before
/// it starts the ticker. Join it before the AuditSession it writes to closes.
class RecoveryRunner {
public:
    RecoveryRunner(EngineConfig cfg, AuditRecordSink *audit, bool needs_audit, ws::SnapshotStore *store = nullptr);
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
    ws::SnapshotStore *store_ = nullptr;
    std::function<bool()> panic_;
    std::chrono::seconds interval_{0};
    std::mutex mu_;
    std::condition_variable wake_;
    bool stop_ = false;
    std::atomic_bool cancelled_{false};
    std::thread thread_;
};

/// Go flag.FlagSet.Parse semantics for request-child command flag sets.
struct RequestFlagSet {
    std::map<std::string, std::string> values;
    std::map<std::string, bool> bools;
    std::vector<std::string> positional;
    std::string error;
    bool help = false;
};

RequestFlagSet parse_flags(const std::vector<std::string> &argv, const std::vector<std::string> &defined,
                           const std::vector<std::string> &bools);

/// argv.go parseFlags: leading request flags, stopping at the first positional.
std::map<std::string, std::string> parse_request_flags(const std::vector<std::string> &args);

/// The one command dispatch for direct operators and daemon request children.
/// It selects the Go FlagSet before loading configuration, then performs the
/// one shared state-format gate before entering a command body.
int dispatch_main(int argc, char **argv);

/// The config loader's refusal as this program states it: one slog text record
/// at level=ERROR with the WHOLE sentence (Go's loader error reaches
/// main.go:134's logger.Error unclipped), the program as "component" and
/// exit=1, since Go's loader logs through the package logger before dispatch
/// runs; a sentence this program wrote itself (prefix "commands:") keeps its
/// plain line. Called by the request child and by the server's own start.
std::string config_refusal_text(const std::string &error, int code = 1);

/// load_serving_config reads the daemon's document at PATH. The server refuses
/// its start for any returned error or a config whose `error` is non-empty,
/// before it binds its control socket. After a successful start, each request
/// still reloads PATH and reports a later loader refusal with exit 1.
std::expected<EngineConfig, std::string> load_serving_config(const std::string &path);

} // namespace ws::commands
