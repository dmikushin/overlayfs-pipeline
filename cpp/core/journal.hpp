// SPDX-License-Identifier: GPL-2.0-or-later
//
// Journal files and the recovery pass (port of internal/engine/journal.go,
// the archive journal in archive.go, CPPD-CRASH sections 0.4 and 1.3, ruling
// R10). This slice owns the bytes and the order. The domain steps of
// recoveryPass other than finishUps are registered hooks with no body: the
// slices that own those actions fill them. finishUps is the up journal's
// recovery (journal.go:195-236). The two sweeps that do not need a project
// or a store (atomic-temp, incoming) are implemented here.

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/audit.hpp"

namespace ws {


/// The directories a journal path is built from. Empty projects or control
/// means unset, the same as a Go Config field left empty (sweepAtomicTemps
/// skips those branches).
struct Layout {
    std::string root;
    std::string state;
    std::string projects;
    std::string control;
};

/// Go's atomicTempAge (journal.go:19): time.Minute. A live writeAtomic
/// renames its temporary within that time, so a younger file is not a
/// leftover of a kill.
inline constexpr std::chrono::seconds kAtomicTempAge{60};

/// Go's atomicTempName (journal.go:463-474): ".<base>-<digits>", the dash
/// not in the first two bytes, the suffix one or more decimal digits and
/// nothing else. The leading '.' is the caller's check, as in Go.
bool atomic_temp_name(std::string_view name);

std::string purge_dir(const Layout &layout);
std::string up_dir(const Layout &layout);
std::string release_dir(const Layout &layout);
std::string archive_dir(const Layout &layout);
std::string folder_state_dir(const Layout &layout);

std::string purge_journal_path(const Layout &layout, std::string_view name);
std::string up_journal_path(const Layout &layout, std::string_view name);
std::string release_journal_path(const Layout &layout, std::string_view name);
std::string archive_journal_path(const Layout &layout, std::string_view id);

/// The paths beginUpJournal records, in Go's order (journal.go:159-162):
/// the canonical repository, its .new, the modules dir, the live modules
/// dir, the claim.
std::vector<std::string> up_rollback_paths(const Layout &layout, std::string_view name);

// --- bytes -----------------------------------------------------------------
//
// write_exact creates the parent directory (Go's MkdirAll of the journal
// dir, mode 0700 before umask) and replaces the file through atomic_write.
// read_exact / remove_exact are the matching read and unlink. A missing
// file is ENOENT.

std::expected<void, IoError> write_exact(std::string_view path, std::string_view bytes);
std::expected<std::string, IoError> read_exact(std::string_view path);
std::expected<void, IoError> remove_exact(std::string_view path);

// --- purge: state/purges/<name>.json --------------------------------------
//
// Go's purgeJournal (journal.go:75-78). encoding/json emits struct fields
// in declaration order: project, then paths. A trailing newline, as
// writeAtomic of append(Marshal, '\n') writes.

struct PurgeJournal {
    std::string project;
    std::vector<std::string> paths;
    bool operator==(const PurgeJournal &) const = default;
};

std::expected<void, IoError> write_purge_journal(const Layout &layout, std::string_view name,
                                                 const std::vector<std::string> &paths);
std::expected<PurgeJournal, IoError> read_purge_journal(const Layout &layout, std::string_view name);
std::expected<void, IoError> remove_purge_journal(const Layout &layout, std::string_view name);

// --- up: state/ups/<name>.json --------------------------------------------
//
// Go's beginUpJournal (journal.go:166-185) marshals map[string]any, so
// encoding/json sorts the keys: paths, pid, project. It writes those bytes
// in place (Truncate, WriteAt, Sync) on the inode it flocks for the life of
// the up. A rename would replace that inode, and finishUps could not tell a
// live holder from a dead one (dd6c3b7 used atomic_write for every journal;
// that reason does not apply to this file). PID is an argument so a test
// can pin it; the daemon passes getpid().
//
// Destruction of the hold closes the fd and drops the flock. It does not
// unlink: a process that dies without end() leaves the journal, which is
// what finishUps probes. end() is endUpJournal (journal.go:187-193).

struct UpJournal {
    std::string project;
    int64_t pid = 0;
    std::vector<std::string> paths;
    bool operator==(const UpJournal &) const = default;
};

class UpJournalHold {
public:
    UpJournalHold() noexcept = default;
    ~UpJournalHold();
    UpJournalHold(UpJournalHold &&other) noexcept;
    UpJournalHold &operator=(UpJournalHold &&other) noexcept;
    UpJournalHold(const UpJournalHold &) = delete;
    UpJournalHold &operator=(const UpJournalHold &) = delete;

    /// Unlink the journal, then close. A second call does nothing.
    void end();

    bool held() const noexcept { return fd_ >= 0; }
    const std::string &path() const noexcept { return path_; }

private:
    friend std::expected<UpJournalHold, IoError> write_up_journal(const Layout &layout,
                                                                  std::string_view name, int64_t pid);
    void close_fd() noexcept;

    int fd_ = -1;
    std::string path_;
};

/// Called after each step of write_up_journal, with one of "dir", "opened",
/// "locked", "truncated", "written", "synced". Null in production. A test
/// installs it so it can stop the writer between steps; the release and the
/// testhooks builds both call it, and a null hook is not a kill point.
using UpJournalStepFn = void (*)(std::string_view step);
void set_up_journal_step_hook(UpJournalStepFn hook);

std::expected<UpJournalHold, IoError> write_up_journal(const Layout &layout, std::string_view name,
                                                       int64_t pid);
std::expected<UpJournal, IoError> read_up_journal(const Layout &layout, std::string_view name);
std::expected<void, IoError> remove_up_journal(const Layout &layout, std::string_view name);

/// finishUps (journal.go:195-236). A journal whose flock is held is left.
/// A free flock with no project record is rolled back (the five paths
/// up_rollback_paths names, then the journal). A free flock with a project
/// record is handed to finish_existing_up (project.cpp). A load or restore
/// error leaves the journal for the next round (journal.go:208-211).
///
/// AUDIT receives Go's auditLogger line "killed up of a new project rolled
/// back" with its one attribute, project (journal.go:230). Null is allowed
/// and then only the stderr warning is written; the daemon passes its
/// AuditSession, a test that does not check the audit passes null.
///
/// A successful roll-forward writes the audit line "killed up rolled forward:
/// project up" with project and epoch (journal.go:266), from finish_existing_up.
void finish_ups(const Layout &layout, AuditRecordSink *audit);

// --- up lock and up marker: state/runtime/<name>.up.json -------------------
//
// Go's upLock / upLockWithin (project.go:1024-1049): the exclusive
// state/locks/project-<name>.up.lock, then one atomic_write of the marker.
// The marker is encoding/json of map[string]any, so the keys sort: pid, since,
// what. The bytes are tests/formats/up-marker.golden; "what" is the caller's
// (up passes "bringing up"), pid and since are the writer's. wait is the
// lock wait; zero is upLock.
//
// The hold owns the lock fd and remembers the marker path; release() closes
// the fd and unlinks the marker, so a decided up leaves neither. A process
// that dies first leaves the marker, which upActivity reports as stale only
// once the lock is free.

/// The up lock and its marker, held for the life of the up (Go's heldUpLock).
class UpLockHold {
public:
    UpLockHold() noexcept = default;
    ~UpLockHold();
    UpLockHold(UpLockHold &&other) noexcept;
    UpLockHold &operator=(UpLockHold &&other) noexcept;
    UpLockHold(const UpLockHold &) = delete;
    UpLockHold &operator=(const UpLockHold &) = delete;

    /// Close the lock, then unlink the marker. A second call does nothing.
    void release();

    bool held() const noexcept { return fd_ >= 0; }
    const std::string &marker_path() const noexcept { return marker_; }

private:
    friend std::expected<UpLockHold, IoError> write_up_marker(const Layout &layout, std::string_view name,
                                                              std::string_view what,
                                                              std::chrono::milliseconds wait,
                                                              bool *lock_phase_failed);
    int fd_ = -1;
    std::string marker_;
};

/// LOCK_PHASE_FAILED, when non-null, is set when the failure is lockFile's
/// (state/locks mkdir, the lock file's open or flock), which Go's upLock
/// reports as a refusal; a marker write failure after the lock is plain.
std::expected<UpLockHold, IoError> write_up_marker(const Layout &layout, std::string_view name,
                                                   std::string_view what,
                                                   std::chrono::milliseconds wait = std::chrono::milliseconds{0},
                                                   bool *lock_phase_failed = nullptr);

// --- release: state/releases/<name> ---------------------------------------
//
// Not JSON. beginRelease writes the text "down\n" (journal.go:355).

std::expected<void, IoError> write_release_journal(const Layout &layout, std::string_view name);
std::expected<std::string, IoError> read_release_journal(const Layout &layout, std::string_view name);
std::expected<void, IoError> remove_release_journal(const Layout &layout, std::string_view name);

// --- archive: state/archives/<id>.json ------------------------------------
//
// Go's archiveJournal (archive.go:201-214): one field, partial.

struct ArchiveJournal {
    std::string partial;
    bool operator==(const ArchiveJournal &) const = default;
};

std::expected<void, IoError> write_archive_journal(const Layout &layout, std::string_view id,
                                                   std::string_view partial);
std::expected<ArchiveJournal, IoError> read_archive_journal(const Layout &layout, std::string_view id);
std::expected<void, IoError> remove_archive_journal(const Layout &layout, std::string_view id);

// --- sweeps ----------------------------------------------------------------

/// Removes writeAtomic temporaries older than kAtomicTempAge whose names
/// match the Go shape, in the directories sweepAtomicTemps lists
/// (journal.go:424-460). A missing directory is skipped, as Go ignores the
/// ReadDir error. NOW is the clock the age is measured from; the daemon
/// passes system_clock::now().
void sweep_atomic_temps(const Layout &layout, std::chrono::system_clock::time_point now);

/// Removes regular files in <projects>/.incoming older than kAtomicTempAge
/// (journal.go:482-500). Any name: a live spool unlinks its file at once, so
/// age is the only filter. No projects directory means nothing to sweep.
void sweep_incoming(const Layout &layout, std::chrono::system_clock::time_point now);

/// Removes an empty state/mnt/<id> whose state/leases/<id>.lease flock is
/// available or absent (journal.go:sweepMountPoints).
void sweep_mount_points(const Layout &layout);

/// Removes regular *.lock files at repository roots and recursively below
/// refs/, logs/, and worktrees/ when their mtime is at least one hour old
/// (journal.go:sweepGitLocks).
void sweep_git_locks(const Layout &layout, std::chrono::system_clock::time_point now, AuditRecordSink *audit = nullptr);

// --- recoveryPass ----------------------------------------------------------
//
// The order is journal.go:51-62 and is not configurable. Each step is a
// hook. This slice registers finishUps and the two sweeps; every other step
// is a no-op until the slice that owns the action replaces it with set_hook.
// A hook is never reordered: set_hook replaces the callable at the step's index.

inline constexpr std::string_view kRecoveryOrder[] = {
    "finishPurges",     "finishArchives",    "finishUps",      "finishReleases",
    "sweepMountPoints", "sweepAtomicTemps",  "sweepGitLocks",  "sweepIncoming",
    "sweepQuarantines", "recoverFolders",
};

inline constexpr std::size_t kRecoverySteps = sizeof kRecoveryOrder / sizeof kRecoveryOrder[0];

class RecoveryPass {
public:
    /// AUDIT is the sink the finishUps step writes its audit lines to; null
    /// means no audit record (the stderr warning is still written).
    explicit RecoveryPass(Layout layout, AuditRecordSink *audit = nullptr);

    /// Replace the callable of STEP. Returns false when STEP is not one of
    /// kRecoveryOrder: a typo must not silently add a step.
    bool set_hook(std::string_view step, std::function<void(const Layout &)> hook);

    void run() const;

    /// The registered order. A test compares this to the list copied from
    /// journal.go, not to this array, so the two cannot drift together.
    static std::vector<std::string> order();

private:
    Layout layout_;
    AuditRecordSink *audit_ = nullptr;
    std::function<void(const Layout &)> hooks_[kRecoverySteps];
};

} // namespace ws
