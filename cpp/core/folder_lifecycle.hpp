// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder create, release, remove, and recovery of a killed create or remove
// (internal/engine/folder.go folderCreate / undoCreate / recoverCreate /
// folderRelease / folderRemove, and folder_shadow.go removeFolder /
// recoverRemove).
//
// Measured reasons kept, not re-decided:
// - 7ea5363 / 3108877: a folder with no git part (overlay) is not dereferenced
//   as a repository. Release skips the shadow, remove skips the repo paths.
// - d5ebf4a: an overlay create pins the base's current version through the
//   snapshot store. It does not ask git for refs/heads/published.
// - folder.go folderJobLockPath: the job lock is state/locks/job-<id>, never
//   folder-job-<id>, because that name is the folder lock of id "job-<id>".
// - 54fa3af: a failed step leaves the journal. Recovery, not a second
//   destructive pass in the same process, finishes a killed create or remove.
//
// Not this slice: systemd units, the shadow job (the caller supplies
// take_shadow; without one a git release refuses and the upper stays), the
// objects-fd receive, and the project YAML loader. The caller passes the
// resolved project fields folderCreate reads after loadProject.

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/audit.hpp"
#include "core/folder_fuse.hpp"
#include "core/journal_folder.hpp"
#include "core/json_go.hpp"
#include "core/snapstore.hpp"

namespace ws {

struct ProjectRecord;
struct LifecycleWorld;
class FolderCancelContext;

inline constexpr std::string_view kFolderIdPattern = "^[a-z0-9][a-z0-9-]{0,47}$";

/// folder.go folderID. Empty is false.
bool folder_id_ok(std::string_view id);

/// checkLinger (folder.go:954): the service user's systemd user manager must
/// linger, or the folder units stop with its last session. The refusal is
/// Go's text, including os.Stat's error for the linger file.
std::expected<void, IoError> check_linger();

std::string folder_record_file(const Layout &layout, std::string_view id);
std::string folder_lock_path(const Layout &layout, std::string_view id);
std::string folder_job_lock_path(const Layout &layout, std::string_view id);

/// Go's "project-<name>.up.lock" (upLockWithin, project.go:1091): the lock an
/// up, a down -purge and an overlay folder's version pin contend on.
std::string folder_up_lock_path(const Layout &layout, std::string_view project);

/// state/folders/<id>.json, MarshalIndent("", " "), trailing newline.
/// A null git part is JSON null, not an omitted key (journal_folder).
std::expected<void, IoError> save_folder(const Layout &layout, const FolderRecord &record);

/// loadFolder. A git or empty kind with no git object is refused, naming the
/// file (ruling R6, 93f37aa). An overlay record with git null is accepted.
std::expected<FolderRecord, IoError> load_folder(const Layout &layout, std::string_view id);

/// The mount request of RECORD's tree, for every caller that mounts it.
FolderMountRequest folder_mount_request(const FolderRecord &record);

/// folderPrivate (folder_repo.go): <shadow root>/<project>, the service's
/// private directory of a base.
std::string folder_private_dir(const LifecycleWorld &world, std::string_view project);

/// folderDirs (folder.go): recreate unit-owned mount directories before either
/// tree or repository mount.
std::expected<void, IoError> folder_dirs(const FolderRecord &record);

/// newID's read (ops.go). A short or failed read is an error naming
/// crypto/rand, never a token of zero bytes.
std::expected<std::string, IoError> random_hex(std::size_t bytes, std::string_view source = "/dev/urandom");

struct FolderLock {
    ovl::sys::UniqueFd fd;
};

/// lockFolderWithin. Timeout 0 is one try. The refusal names the holders.
std::expected<FolderLock, IoError> lock_folder(const Layout &layout, std::string_view id,
                                               std::chrono::milliseconds timeout);

/// lockFolderJobWithin. The path is job-<id>, not folder-<id>.
std::expected<FolderLock, IoError> lock_folder_job(const Layout &layout, std::string_view id,
                                                   std::chrono::milliseconds timeout);

/// What folderCreate reads after it has loaded the project. For a git folder,
/// base and gen_commit are the resolved commits; an empty base with a
/// canonical repository is `git rev-parse refs/heads/published`.
/// generation is not read for an overlay folder: folder_create resolves the
/// base's CURRENT version itself, in one read under the base's up lock
/// (pin_overlay_folder, folder.go:831-862), so a caller's view of the version,
/// taken before a concurrent up advanced it, cannot be pinned stale. It is
/// still what a git folder's create reads.
struct FolderCreateSpec {
    std::string project;
    std::string id;
    std::string kind; ///< "overlay" or "git"
    std::string path_in_container;
    int owner_uid = 0;
    int owner_gid = -1; ///< -1: same as owner_uid (Go's lookup failure path)
    std::int64_t max_upper_bytes = 0;
    std::int64_t trash_max_bytes = 0;
    std::vector<std::string> build_dirs;
    std::vector<std::string> ignored_work;
    std::string created; ///< empty: UTC now, RFC3339
    /// Read by a git folder's create only; an overlay folder pins the base's
    /// current version under its up lock (see above).
    std::string generation;
    std::string base;
    std::string gen_commit;
    std::string canonical;
    std::string repo;
    std::string empty_hooks;
    bool as_json = false;
};

/// Mutates the record the way takeFolderShadow does (sets git.shadow or
/// git.waiting) and saves it if the job saved it. A failure refuses release
/// and reap; the upper stays.
using ShadowTake = std::function<std::expected<void, IoError>(FolderRecord &)>;

struct LifecycleWorld {
    Layout layout;
    /// config.folders (Go foldersDir): empty uses /run/<serviceName>-folders.
    std::string folders_dir;
    /// config.shadow_root: empty uses Go's default (projects, or
    /// <dir(root)>/shadow when root is not a tmpfs), as shadowRepo computes.
    std::string shadow_root;
    /// config.default_worktree_reservation_bytes: folder caps use twice this;
    /// 0 is Go's 256 MiB default.
    std::uint64_t default_worktree_reservation_bytes = 0;
    std::string fuse_bin;
    SnapshotStore *snaps = nullptr;
    std::chrono::milliseconds lock_timeout{0};
    /// Go's cfg.path and engineBin(): the config the folder-job unit loads and
    /// the binary systemd-run starts with `folder-job`. Empty self_path reads
    /// /proc/self/exe, Go's os.Executable.
    std::string config_path;
    std::string self_path;
    /// Go's cfg.folderJobWait: a request waits lockTimeout for a running job's
    /// lock; a round (recover, tick) passes 0 and defers.
    std::chrono::milliseconds folder_job_wait{0};
    /// config project_paths: where a project file's path may be for
    /// load_project (project.go pathProblems). Empty accepts any path.
    std::vector<std::string> project_paths;
    /// The up lock's wait (Go's cfg.lockTimeout() in upLockWithin): the
    /// pin_overlay_folder lock. Unset (zero), it is lock_timeout, which is
    /// lockTimeout itself; a daemon that sets its two constants passes both.
    std::optional<std::chrono::milliseconds> lock_wait;
    /// lease_idle_seconds. Default 300 (folder_lease.go). 0: never expires by time.
    double lease_idle_seconds = 300;
    bool check_linger = true;
    ShadowTake take_shadow;
    /// The folder pass's audit sink (folderTickAfter, folderReap). Null writes
    /// nothing: the daemon passes its session, a test a recorder.
    AuditRecordSink *audit = nullptr;
    /// The plugin endpoint recovery dials per journal, as Go's recoverCreate,
    /// recoverRemove and folderRestoreLost call dial(cfg) themselves.
    std::string plugin_socket;
    int64_t plugin_timeout_seconds = 0;
    /// Recovery's INFO records (a busy folder's deferral): the command writes
    /// them to stderr and the audit session with its slog identity (Go's
    /// logger); when unset, the audit sink receives them alone.
    std::function<void(std::string_view message,
                       const std::vector<std::pair<std::string, std::string>> &attrs)>
        info_log;
    /// A folder command's WARN record, like info_log with level WARN (Go's
    /// logger.Warn): its stderr line and its audit record; when unset, the
    /// audit sink receives it alone.
    std::function<void(std::string_view message,
                       const std::vector<std::pair<std::string, std::string>> &attrs)>
        warn_log;
    /// A folder command's ERROR record, like info_log with level ERROR (Go's
    /// logger.Error): its stderr line and its audit record; when unset, the
    /// audit sink receives it alone.
    std::function<void(std::string_view message,
                       const std::vector<std::pair<std::string, std::string>> &attrs)>
        error_log;
    /// Go's logger record with typed attributes (folderTickAfter's lease keep,
    /// folderReap's lines, folderRestoreLost's ERROR): the command writes the
    /// stderr line and the audit record from these, so numeric attributes stay
    /// numbers in the audit log. When unset, the audit sink receives them.
    std::function<void(Level level, std::string_view message, const std::vector<Attr> &attrs)> record_log;
    /// folderTickAfter's loadProject and folderIdleReapHours. Unset keeps the
    /// hours argument the caller passed (unit tests inject a clock); set, the
    /// record's project provides the hours and its load error is the folder's.
    std::function<std::expected<double, IoError>(std::string_view project)> idle_hours;
    /// folderRecover's rechain arm needs the folder-job world (dialed snapshot
    /// store, unit runner and job host), which the command supplies.
    std::function<std::expected<void, IoError>(std::string_view, const FolderRechainJournal &)> recover_rechain;
    /// The folder command's Go context (Main's signal.NotifyContext): SIGTERM
    /// or SIGINT while a folder job waits cancels it. Null: never cancelled.
    FolderCancelContext *cancel = nullptr;
};

/// Go's Main signal.NotifyContext for a folder command: SIGTERM and SIGINT
/// cancel the command's context with signalError's cause ("terminated signal
/// received") instead of the default termination. The process's signal
/// dispositions are restored when the guard goes.
class FolderCancelContext {
  public:
    FolderCancelContext();
    ~FolderCancelContext();
    FolderCancelContext(const FolderCancelContext &) = delete;
    FolderCancelContext &operator=(const FolderCancelContext &) = delete;

    /// The signal that cancelled the context; 0 while not cancelled.
    int signal() const;
    /// context.Cause(ctx): signalError's text; empty while not cancelled.
    std::string cause() const;
    /// Readable once cancelled: a poll that waits on it wakes at a signal.
    int fd() const;
    void drain() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Go's logger.Info record of a folder command: stderr through info_log and
/// the audit sink when the world has them.
void folder_info_record(LifecycleWorld &world, std::string_view message,
                        const std::vector<std::pair<std::string, std::string>> &attrs);

/// Go's logger.Warn record of a folder command: stderr through warn_log and
/// the audit sink when the world has them.
void folder_warn_record(LifecycleWorld &world, std::string_view message,
                        const std::vector<std::pair<std::string, std::string>> &attrs);

/// Go's logger.Error record of a folder command: stderr through error_log and
/// the audit sink when the world has them.
void folder_error_record(LifecycleWorld &world, std::string_view message,
                         const std::vector<std::pair<std::string, std::string>> &attrs);

/// Go's logger record with typed attributes: record_log when the command set
/// it, the audit sink alone otherwise (a test's recorder).
void folder_record_attrs(LifecycleWorld &world, Level level, std::string_view message, std::vector<Attr> attrs);

/// folderRestoreLost's ERROR record when no usable shadow exists: the folder
/// is marked lost and is not recreated.
void folder_lost_record(LifecycleWorld &world, const FolderRecord &record, std::string_view why);

/// takeFolderShadow (folder_shadow.go): runs the folder's shadow job (pending
/// shadow, base the published commit), records git.shadow, git.waiting or
/// git.shadow_refused and saves the record. Reports the job's JSON text on
/// success; an error is Go's text (the shadow refusal is one).
std::expected<std::string, IoError> take_folder_shadow(LifecycleWorld &world, FolderRecord &record);

/// A snapshot store recovery dialed for one journal (Go's dial(cfg)). The
/// world's snaps points at the dialed store until the guard goes; an empty
/// plugin_socket is dialed and refused as Go refuses it ("plugin socket  is
/// missing or not a socket").
class RecoveryStore {
public:
    static std::expected<std::unique_ptr<RecoveryStore>, IoError> open(LifecycleWorld &world);
    ~RecoveryStore();
    RecoveryStore(const RecoveryStore &) = delete;
    RecoveryStore &operator=(const RecoveryStore &) = delete;

private:
    explicit RecoveryStore(LifecycleWorld &world) : world_(&world), previous_(world.snaps) {}

    LifecycleWorld *world_;
    SnapshotStore *previous_;
    std::unique_ptr<SnapshotStore> owned_;
};

struct FolderCreateResult {
    FolderRecord record;
    /// "released" is not set. json is the one-line view when as_json, else "".
    std::string printed;
};

/// A folder create's assembled record fields after the folder lock and the
/// existing-record refusal (Go folder.go:662-691): owner gid, caps, the
/// project base kind's folder kind, the work rules from the project file, and
/// the record's path fields. Refusals are Go's (folderKindForBase,
/// folderWorkRules).
struct FolderCreatePlan {
    std::string id;
    std::string project;
    std::string kind; ///< "git" or "overlay"
    std::string path_in_container;
    int owner_uid = 0;
    int owner_gid = 0;
    std::uint64_t max_upper_bytes = 0;
    std::uint64_t trash_max_bytes = 0;
    std::vector<std::string> build_dirs;
    std::vector<std::string> ignored_work;
    std::string folders_dir;
    std::string parent;
    std::string mount;
    std::string store;
    std::string view;
    std::int64_t views = 1;
    std::string canonical;
    std::string repo;
    std::string empty_hooks;
};

/// folderCreate's record assembly from the loaded project: owner gid via
/// getpwuid, folderCaps and folderWorkRules, folderKindForBase(p.state.Kind)
/// and the record's paths (Go folder.go:662-691).
std::expected<FolderCreatePlan, IoError> folder_create_plan(const LifecycleWorld &world,
                                                            const ProjectRecord &project, int uid,
                                                            std::string_view id);

/// The record a started create has journaled and the snapshot store dialed
/// for it (folder.go:692-725). The store guard keeps world.snaps set until it
/// goes.
struct FolderCreateStarted {
    FolderRecord record;
    std::unique_ptr<RecoveryStore> store;
};

/// folderCreate's create journal, store directory and snapshot dial. On a
/// store mkdir failure the journal is removed; on a dial failure the store
/// and the journal are removed, as Go does (folder.go:704-716). A kill leaves
/// the create journal for recover_create.
std::expected<FolderCreateStarted, IoError> folder_create_start(LifecycleWorld &world,
                                                                const FolderCreatePlan &plan);

/// folderCreate's overlay base branch after the dial (folder.go:726-764): the
/// --base refusal, pinOverlayFolder under the base's up lock, the prepare job,
/// the record with pending cleared, the mount start and the create journal
/// removal. An error after the dial runs undo_create; a failed undo wraps the
/// error with Go's "; undoing the create: ... (the next recovery pass retries)".
std::expected<void, IoError> folder_create_overlay(LifecycleWorld &world, FolderRecord &record,
                                                    std::string_view base);

/// folderCreate's git base branch after the dial (folder.go:765-802): the
/// published line or --base, an objects-fd pack into sent.git, the base
/// commit check, nearestGeneration, chainLowers, the prepare job (and its
/// materialization off the line), the mount start and the journal removal.
/// Returns the resolved base commit. An error after the dial runs undo_create.
std::expected<std::string, IoError> folder_create_git(LifecycleWorld &world, FolderRecord &record,
                                                       const ProjectRecord &project, std::string_view base,
                                                       int objects_fd);

/// folderCreate. On a returned error the create is undone. A kill leaves the
/// create journal; recover_create finishes the undo.
std::expected<FolderCreateResult, IoError> folder_create(LifecycleWorld &world, const FolderCreateSpec &spec);

/// undoCreate. Idempotent. Does not write a remove journal.
std::expected<void, IoError> undo_create(LifecycleWorld &world, const FolderRecord &record);

/// recoverCreate. A missing journal is success.
std::expected<void, IoError> recover_create(LifecycleWorld &world, std::string_view id);

/// folderRelease. Prints nothing; the returned line is "released <id>\n".
/// A live lease is refused. A git folder whose shadow cannot be taken is
/// refused and remounted. An overlay folder (git null) is removed without a
/// shadow (7ea5363).
std::expected<std::string, IoError> folder_release(LifecycleWorld &world, int uid, std::string_view id);

/// folderUndeleteCommand: stop the tree unit, run the undelete job with
/// PATHS, clear pending, save, start the mount units, and return the job's
/// JSON report line. Order and error texts are folder_agent.go:545-580.
std::expected<std::string, IoError> folder_undelete_command(LifecycleWorld &world, int uid, const std::string &id,
                                                             const std::vector<std::string> &paths);

/// folderPrepare's job step. Git folders build their repository and materialize
/// from OBJECT_STORE when their generation differs from pending.base.
std::expected<std::string, IoError> folder_prepare_job(const FolderRecord &record, const std::string &fuse_bin,
                                                        const std::string &object_store);

/// folder.go folderRemove. The kill point folder-remove-job-store fires after
/// the store is gone. folder_shadow's remove_folder calls this as its job host.
std::expected<void, IoError> folder_remove_job(const FolderRecord &record);

/// removeFolder: folder_shadow.cpp's remove_folder, with this slice's job host
/// and snapshot view. There is no second remove_folder. forgetFolder's locks
/// are dropped after that call returns.
std::expected<void, IoError> finish_remove(LifecycleWorld &world, const FolderRecord &record);

/// recoverRemove. A missing journal is an error (Go reads the file and returns
/// the read error). The caller lists journals and skips a missing one.
std::expected<void, IoError> recover_remove(LifecycleWorld &world, std::string_view id);

/// folderRecover's create and remove loops. id empty: every journal. A busy
/// lock defers that id (returns success for it). Rechain journals are not
/// this function. *.restore is not either: restore recovery belongs to
/// folder_shadow, and this pass must not finish or delete that journal.
std::expected<void, IoError> recover_folder_journals(LifecycleWorld &world, std::string_view id);

/// forgetFolder: the agent request list, the job lock and, last, the folder
/// lock, which the caller holds. In removeFolder and undoCreate, before the
/// journal goes.
std::expected<void, IoError> forget_folder(const Layout &layout, std::string_view id);

/// stopFolderMount (folder.go:1106): stop the folder's tree and repository
/// mount units through hostCtl. "not loaded" counts as stopped.
std::expected<void, IoError> stop_folder_mount_units(const Layout &layout, const FolderRecord &record);

/// startFolderMount (folder.go:1071): start the folder's repository unit (when
/// it has a repository) and its tree unit through hostCtl, skipping each one
/// `folderUnitStateOf` reports active.
std::expected<void, IoError> start_folder_mount_units(const Layout &layout, const FolderRecord &record,
                                                      const std::string &config_path,
                                                      const std::string &self_path);

/// folderJob (folder.go:989) returning the job unit's stdout (the JSON report).
std::expected<std::string, IoError> folder_job_run(LifecycleWorld &world, const FolderRecord &source,
                                                   const FolderPending &pending);

/// Go's json.Unmarshal of a folder job's stdout into the report map[string]any
/// (folder.go:1061-1064): the report as encoding/json holds it, with object
/// keys sorted, a repeated key's last value and every number in Go's float64
/// text (5.0 is 5). The error is Go's Unmarshal text: the scanner's sentence,
/// or the type error for a value that is neither an object nor null.
std::expected<json::Value, std::string> folder_report_unmarshal(std::string_view stdout_text);

/// folderJob for the rechain operation with Go's report unmarshal
/// (folder.go:1061-1064): the report, or Go's error
/// "folder <id>: the <op> job printed no report: <err>: %q".
std::expected<json::Value, IoError> folder_job_report(LifecycleWorld &world, const FolderRecord &source,
                                                      const FolderPending &pending);

/// chainLowers (folder.go:562): shared maintenance locks, snapshotDepth of
/// NAME, the SnapshotStore view KEY over that source and its lowerdirs (top
/// first). A view whose lowers cannot be read is removed again.
std::expected<std::vector<std::string>, IoError> folder_chain_lowers(LifecycleWorld &world, std::string_view name,
                                                                     std::string_view key);

/// folderLostReason. Empty when the upper and every lower exist.
std::string folder_lost_reason(const FolderRecord &record);

/// The mount folder_fuse started for this record, found by who holds
/// store/lock.alive. No holder: fusermount3 -u -z only, no signal.
std::expected<void, IoError> stop_folder_daemon(const FolderRecord &record);

/// liveLease.holder when the record's lease is live, else "". Expiry uses the
/// wall clock and world.lease_idle_seconds, as folder_lease.go does.
std::string live_lease_holder(const LifecycleWorld &world, const FolderRecord &record);

/// capture_git: /usr/bin/git ARGS, stdout trimmed, stderr inherited. The child
/// leads its own session (R13). published_commit calls this.
std::expected<std::string, IoError> lifecycle_capture_git(const std::vector<std::string> &args);

} // namespace ws
