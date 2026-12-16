// SPDX-License-Identifier: GPL-2.0-or-later
//
// Git project lifecycle (internal/engine/project.go load/save/parse and
// git_source.go up/down/releaseProjectSnapshots, journal.go runPurge and
// finishExistingUp). Composes the landed writers: the up journal and its
// lock, the purge and release journals, the claim file, the canonical
// repository, and the snapshot store.
//
// A project file without a path does not seed a snapshot. A path needs the
// seed function the caller registers (ProjectConfig::seed): the snapshot
// checkout command is not this slice. finish_existing_up clears Down and,
// when the file names a path, calls ProjectConfig::restore when one is
// registered. An unregistered restore is an error, and finish_ups leaves the
// journal for the next round, which is Go's path when restoreProject fails.

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/audit.hpp"
#include "core/journal.hpp"

namespace ws {

/// parseSize (project.go:386): a positive decimal with optional K, M, G, T.
/// A failure is the usage sentence project validation reports.
std::expected<uint64_t, std::string> parse_size(std::string text);

inline constexpr std::string_view kGitKind = "git";
inline constexpr int kMaxProjectName = 64;

/// The project file (project.go projectFile). Pointer-valued folder fields are
/// nullopt when the key was absent, so a stored 0 is distinct from absent.
struct FolderSpec {
    std::string max_upper_bytes;
    std::string trash_max_bytes;
    std::vector<std::string> build_dirs;
    std::vector<std::string> ignored_work;
    std::optional<double> idle_reap_hours;
    std::optional<double> lease_idle_seconds;
};

struct ProjectFile {
    int version = 0;
    std::string project;
    std::string path;
    std::string restart{"unless-stopped"};
    bool has_folder = false;
    FolderSpec folder;
};

/// projectState (project.go:225). owner 0 and an empty kind are omitted on
/// write (omitempty). The bytes are tests/formats/project-state*.golden.
struct ProjectRecord {
    std::string name;
    std::string repo;
    std::string file_text;
    ProjectFile file;
    int64_t epoch = 0;
    bool down = false;
    int64_t owner = 0;
    std::string kind;
};

struct ProjectOutcome {
    /// The line Go writes to clientStdout, including the trailing newline.
    std::string line;
    int64_t epoch = 0;
    std::string published;
    bool seeded = false;
    int released = 0;
};

/// What up needs that is not on Layout. project_paths is config project_paths.
/// seed is prepareSourceSnapshotCommand's stand-in: called when the file names
/// a path and the published tip has no checkout yet. restore is restoreProject's
/// stand-in, used by finish_existing_up. Null means the step is not registered.
struct ProjectConfig {
    Layout layout;
    std::vector<std::string> project_paths;
    std::string view;
    std::string socket;
    std::string log_file;
    std::string config_path;
    /// config.shadow_root (Go's Config.ShadowRoot): empty keeps the default
    /// Go computes in shadowRepo (projects, or <dir(root)>/shadow).
    std::string shadow_root;
    std::chrono::milliseconds lock_wait{5000};
    std::chrono::milliseconds lock_timeout{5000};
    /// config.readonly_plugin_timeout_seconds (0: Go's 10-second default).
    int64_t readonly_plugin_timeout_seconds = 0;
    /// The request child's slog writer. project.cpp calls it at the same
    /// lifecycle boundaries as git_source.go's logger.Info records.
    std::function<void(std::string_view, std::vector<Attr>)> info;
    std::function<std::expected<void, IoError>(const ProjectRecord &, int64_t epoch, std::string_view tip)> seed;
    std::function<std::expected<void, IoError>(const ProjectConfig &, std::string_view name)> restore;
};

/// The config finish_ups uses when it rolls an existing project forward.
/// Unset: a config whose layout is the one finish_ups was given and whose
/// project_paths is empty, so a stored file that names a path fails to load
/// and the journal stays. The daemon sets this to the config it serves.
void set_project_recovery_config(std::optional<ProjectConfig> cfg);

/// encoding/json of projectState, plus the newline saveState appends.
std::string project_state_bytes(std::string_view file, int64_t epoch, bool down, int64_t owner,
                                std::string_view kind);

/// parseProjectFile. The error text starts with "project file: ".
std::expected<ProjectFile, IoError> parse_project_file(const ProjectConfig &cfg, std::string_view data);

/// parseSize (project.go:386): 64G, 512M, 1024K or a plain byte count.
std::expected<uint64_t, std::string> parse_size(std::string text);

/// projectName (project.go:58): the pattern a project's name satisfies.
bool project_name_ok(std::string_view name);

std::expected<ProjectRecord, IoError> load_project(const ProjectConfig &cfg, std::string_view name);

/// project.go skipBrokenProject/projectLoads: unchanged load errors are logged
/// once across every maintenance pass; an ENOENT concurrent purge is silent.
void skip_broken_project(std::string_view pass, std::string_view name, const IoError &error);
void project_loads(std::string_view name);

std::expected<void, IoError> save_project_state(const ProjectConfig &cfg, const ProjectRecord &record);

/// missingRuntime (storeloss.go): the absent landing path and/or generation of
/// the published line. One call opens and walks the snapshot store, as Go dials
/// and walks its plugin; callers decide adoption, display, or restore policy.
struct MissingRuntime {
    std::string missing;
    bool generation_missing = false;
};
struct CancelContext;
/// The optional CTX is Go's context.Context: cancelled (or past its deadline)
/// it stops the store walk and the generation's git commands and returns
/// Go's context error wrapped as missingRuntime wraps them.
std::expected<MissingRuntime, IoError> missing_runtime(const ProjectConfig &cfg, const ProjectRecord &project,
                                                       const CancelContext *ctx = nullptr);

/// Go's project.go upLock with no wait (project.cpp's project_up_lock): the
/// project's up lock and marker, or the busy refusal. Exposed for the runtime
/// gate's restart branch.
std::expected<UpLockHold, IoError> take_project_up_lock(const Layout &layout, std::string_view name,
                                                        std::string_view what);

/// project.go upLock within a Layout (the restore-runtime command's hold).
std::expected<UpLockHold, IoError> acquire_project_up_lock(const Layout &layout, std::string_view name,
                                                           std::string_view what);
/// git_source.go preparePath: create and own-check a project's landing path.
std::expected<void, IoError> prepare_project_path(std::string_view path);

/// prepareSourceSnapshotCommand (project.go:626-666): the engine's
/// `run -config FILE -commit NAME [--generation PARENT] -- bash -euc
/// sourceCheckout seed PATH REPO TIP MIRRORS` in the project's sandbox. NOOP
/// is Go's `true` command: the generation snapshot already exists committed.
struct SourceSnapshotCommand {
    bool noop = false;
    std::string program;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
    std::string dir;
};
std::expected<SourceSnapshotCommand, IoError> prepare_source_snapshot_command(const ProjectConfig &cfg,
                                                                              const ProjectRecord &project,
                                                                              int64_t epoch, std::string_view tip);

/// git_source.go up. FILE is the project file. OBJECTS is the client's pack
/// (empty: no --source). MODULES is the submodule tar, or nullptr. TIP is the
/// full commit id --source names.
std::expected<ProjectOutcome, IoError> project_up(const ProjectConfig &cfg, std::string_view file,
                                                  std::string_view objects, const std::string *modules,
                                                  std::string_view tip);

/// git_source.go down. PURGE is -purge. A client (BUILD_SNAPSHOTTER_PEER_UID
/// set) may purge only a base whose owner is that uid (ruling R2).
std::expected<ProjectOutcome, IoError> project_down(const ProjectConfig &cfg, std::string_view name, bool purge);

/// purgeRefusal. CLIENT false is the operator and is never refused here.
std::expected<void, IoError> purge_refusal(std::string_view name, int64_t owner, int uid, bool client);

/// gitBase.PurgePaths, in Go's order.
std::vector<std::string> git_purge_paths(const ProjectConfig &cfg, std::string_view name);

/// runPurge. A missing journal is success. The kill point purge-removing fires
/// after the first path is removed.
std::expected<void, IoError> run_purge(const Layout &layout, std::string_view name);

/// lockMaintenance (ops.go:252-259): maintenance.gate exclusive, then
/// maintenance.lock exclusive, both with LOCK_TIMEOUT through lock_verified
/// (lockFile); the gate is released once the lock is held, so no new shared
/// holder passes while this one waits. The returned file holds the lock
/// until it is closed. Every Go taker goes through this pair, so down -purge
/// contends with a sweep on the same gate and lock.
std::expected<ovl::sys::UniqueFd, IoError> lock_maintenance(const Layout &layout,
                                                            std::chrono::milliseconds lock_timeout);

/// releaseProjectSnapshots. Opens the snapshot store at layout.root. The kill
/// point down-released-one fires after each snapshot this call removes.
/// LOCK_TIMEOUT is Go's lockTimeout, applied to the maintenance gate and the
/// maintenance lock (lock_maintenance above), not a zero wait: a holder of
/// either makes this wait up to LOCK_TIMEOUT and then refuse with the
/// holder's pids, having removed nothing and holding no lock.
std::expected<int, IoError> release_project_snapshots(const Layout &layout, std::string_view name,
                                                      std::chrono::milliseconds lock_timeout);

/// finishExistingUp. A record that does not load is an error (the journal
/// stays). A record with Down set is saved with Down cleared, under the state
/// lock. A file that names a path is then handed to the registered restore.
std::expected<void, IoError> finish_existing_up(const Layout &layout, std::string_view name,
                                                AuditRecordSink *audit);

void finish_purges(const Layout &layout);
void finish_releases(const Layout &layout);

} // namespace ws
