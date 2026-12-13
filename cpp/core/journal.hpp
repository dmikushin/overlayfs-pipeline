// SPDX-License-Identifier: GPL-2.0-or-later
//
// Journal files and the recovery pass (port of internal/engine/journal.go,
// the archive journal in archive.go, CPPD-CRASH sections 0.4 and 1.3, ruling
// R10). This slice owns the bytes and the order. The domain steps of
// recoveryPass (purge, up, release, archive, folder, mount points, git locks,
// quarantines) are registered hooks with no body: the slices that own those
// actions fill them. The two sweeps that do not need a project or a store
// (atomic-temp, incoming) are implemented here.

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"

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
// Go's beginUpJournal marshals map[string]any, so encoding/json sorts the
// keys: paths, pid, project. The flock beginUpJournal holds for the life of
// the up is the up slice's step (finishUps); this writer publishes the
// bytes through atomic_write, which is the contract R10 and this slice
// share. PID is an argument so a test can pin it; the daemon passes
// getpid().

struct UpJournal {
    std::string project;
    int64_t pid = 0;
    std::vector<std::string> paths;
    bool operator==(const UpJournal &) const = default;
};

std::expected<void, IoError> write_up_journal(const Layout &layout, std::string_view name, int64_t pid);
std::expected<UpJournal, IoError> read_up_journal(const Layout &layout, std::string_view name);
std::expected<void, IoError> remove_up_journal(const Layout &layout, std::string_view name);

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

// --- recoveryPass ----------------------------------------------------------
//
// The order is journal.go:51-62 and is not configurable. Each step is a
// hook. This slice registers the two sweeps; every other step is a no-op
// until the slice that owns the action replaces it with set_hook. A hook
// is never reordered: set_hook replaces the callable at the step's index.

inline constexpr std::string_view kRecoveryOrder[] = {
    "finishPurges",     "finishArchives",    "finishUps",      "finishReleases",
    "sweepMountPoints", "sweepAtomicTemps",  "sweepGitLocks",  "sweepIncoming",
    "sweepQuarantines", "recoverFolders",
};

inline constexpr std::size_t kRecoverySteps = sizeof kRecoveryOrder / sizeof kRecoveryOrder[0];

class RecoveryPass {
public:
    explicit RecoveryPass(Layout layout);

    /// Replace the callable of STEP. Returns false when STEP is not one of
    /// kRecoveryOrder: a typo must not silently add a step.
    bool set_hook(std::string_view step, std::function<void(const Layout &)> hook);

    void run() const;

    /// The registered order. A test compares this to the list copied from
    /// journal.go, not to this array, so the two cannot drift together.
    static std::vector<std::string> order();

private:
    Layout layout_;
    std::function<void(const Layout &)> hooks_[kRecoverySteps];
};

} // namespace ws
