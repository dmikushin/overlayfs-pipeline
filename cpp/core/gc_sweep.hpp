// SPDX-License-Identifier: GPL-2.0-or-later
//
// The sweep's EXECUTION (internal/engine/gc.go:209-421, functions sweep,
// pruneLeases, pruneFlatLocks, cleanupBackend, plus the helpers they call from
// ops.go, publication.go, reserve.go and snapstore.go). The plan itself is
// gc_plan.hpp (gc_plan_sweep); this file takes the maintenance lock, reads the
// store under it, probes the lease files, removes the plan's order leaf-first,
// prunes free lease files and writes state/maintenance.stamp.
//
// What is reproduced, in Go's order per batch (gc.go:246-343):
//   1. lockMaintenance (ops.go:252): maintenance.gate exclusive, then
//      maintenance.lock exclusive, both with LOCK_TIMEOUT and lock_verified
//      (the inode re-check); the gate is released once the lock is held.
//   2. rootNames (gc.go:45): the caller's roots, the config protect list, and
//      the head (state/head, trimmed; a blank head is a refusal).
//   3. planSweep: records walked under the lock, project_root_generations,
//      folderViews, and a probeLease per lease key (gc.go:125-162). A free
//      lease's file is held exclusively until the plan is closed; a held lease
//      is a null file. A flat-<base> checkpoint probes <base>'s lease too and
//      closes that file at once (gc.go:144-157).
//   4. apply=false: the plan is reported and the sweep ends after one batch.
//   5. apply=true: every name of the plan's order is removed unless it is
//      skipped or blocked (an ancestor of a failed or now-child-having
//      removal), until sweepBatch has passed with at least one removal done;
//      the rest waits for the next batch (sweepYield between batches).
//   6. Past sweep_timeout_seconds, or a removal cut by it, the sweep stops,
//      writes the stamp anyway and returns the refusal (exit 75).
//   7. A batch that finished its order prunes free lease files
//      (pruneLeases), then free flat-*.lock files (pruneFlatLocks), runs
//      backend cleanup, writes state/maintenance.stamp with "<pid>\n", and
//      ends the sweep.
//
// Not this file, by the slice's scope: reclaimOverlayArchives (gc.go:344-346,
// after the lock is released) and the writing of the logger lines (gc.go:266,
// 300, 308, 313, 323, 333, 347): the sweep RECORDS each one in the result's
// `logs` at the point Go logs it, and the caller writes them in that order
// (control_sweep.cpp), as gc_plan.hpp's caller logs the Warn of gc.go:170.
//
// Kill points, the ones journalpoints.go exports for this path, in the order
// journalPoints() lists them (daemon-store family):
//   sweep-removed       gc.go:321, after each removal that succeeded or was not found
//   prune-lease-removed gc.go:379, after each free lease file unlinked
// They are the same channel as Go's killPoint (WS_KILL_POINT), and this file
// adds no other point: a removal that fails, a skipped name, a blocked
// ancestor, the stamp (written by writeReserved, whose atomic-temp:<base>
// point belongs to atomic_write.cpp) and the plan are not points in Go.

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/gc_plan.hpp"
#include "core/gc_sweep_log.hpp"
#include "core/snapstore.hpp"
#include "sys/mod.hpp"

namespace ws {

struct CancelContext;

/// Go's sweepBatch (gc.go:218): how long one batch holds the maintenance lock
/// exclusively past its first removal.
inline constexpr std::chrono::milliseconds kSweepBatch{200};

/// Go's sweepYield (gc.go:222): the pause between batches, longer than one
/// poll of a waiting lock.
inline constexpr std::chrono::milliseconds kSweepYield{60};


/// gc.go:209-212 as fields. The counters are int like Go's.
struct GcSweepResult {
    /// The INFO and ERROR records the sweep wrote, in the order Go writes
    /// them: the first batch's "sweep planned" and then, per removal and per
    /// batch, the records above. Recorded whether the sweep failed or not.
    std::vector<GcSweepLog> logs;
    /// The roots rootNames collected for the first batch (gc.go:266's
    /// `roots` attribute, strings.Join(roots, ",")).
    std::vector<std::string> roots;
    std::vector<std::string> first_order; ///< the first batch's order, the names Go's sweep shows (main.go:537-544)
    int kept = 0;            ///< Kept: the first batch's plan
    int eligible = 0;        ///< Eligible: the first batch's order
    int removed = 0;         ///< Removed: every completed removal
    int failed = 0;          ///< Failed: removals that failed for a reason other than not-found
    int leases_removed = 0;  ///< LeasesRemoved: the last finished batch's pruneLeases
    int left = 0;            ///< Left: eligible but not reached before the bound
};

/// The world a sweep runs in: the store, the layout and the two lists the
/// Go Config holds. `root` is the snapshot store root; `projects` empty is
/// Go's unset Projects; `protect` is cfg.Protect.
struct GcSweepConfig {
    std::string root;
    std::string state;
    std::string projects;
    std::vector<std::string> protect;
};

/// gc_sweep is sweep (gc.go:233-349) without reclaimOverlayArchives. The log
/// lines Go writes from inside are recorded in GcSweepResult::logs and the
/// caller writes them; the last one, "sweep finished" (gc.go:347), the sweep
/// records too, so a caller writes the whole sequence in Go's order.
///
/// EXTRAROOTS is the caller's roots (Go's extraRoots). APPLY=false plans one
/// batch and removes nothing. EVERYTHING is planSweep's escape from the
/// no-root refusal. STOP_AT is the absolute deadline of the timeout
/// (time.Now().Add(sweep_timeout_seconds * time.Second) at Go's gc.go:241);
/// the caller computes it before the call so a test can name it. It is only
/// consulted when APPLY is true: a dry run never removes and so never stops.
/// CTX is the caller's context (Go's ctx, null for context.Background): as in
/// Go's sweep, a cancelled CTX stops the removal loop at the same checkpoints
/// as STOP_AT and yields the same "sweep stopped after" refusal.
///
/// A busy lock, a refusal of rootNames or of the plan is an error (IoError
/// ERRNO set, or TEXT set when the sentence is Go's). A removal failure is
/// not: it is counted, the failed record's ancestors are skipped, the sweep
/// proceeds and the error is returned at the end (Go's errors.Join of the
/// failures; several failures are joined with Go's multi-line text). The
/// timeout stop is a refusal: the error's text is Go's sentence, naming
/// SWEEP_TIMEOUT_SECONDS (cfg.SweepTimeoutSeconds; the caller's to pass so
/// that the sentence and STOP_AT come from one number), and gc_sweep_timeout_seconds
/// recognises it for exit 75.
std::expected<GcSweepResult, IoError> gc_sweep(const GcSweepConfig &cfg, std::vector<std::string> extra_roots,
                                               bool apply, bool everything,
                                               std::chrono::system_clock::time_point stop_at,
                                               int sweep_timeout_seconds,
                                               std::chrono::milliseconds lock_timeout,
                                               const CancelContext *ctx = nullptr);

/// leasePath (ops.go:291): <state>/leases/<leaseKey(name)>.lease, leaseKey
/// being gc_lease_key (ops.go:284, gc_plan.hpp).
std::string gc_sweep_lease_path(const GcSweepConfig &cfg, std::string_view name);

/// lockMaintenance (ops.go:252): the gate, then the maintenance lock, both
/// exclusive and timed; the gate is gone once this returns. The file holds
/// the lock until it is closed.
std::expected<ovl::sys::UniqueFd, IoError> gc_lock_maintenance(const GcSweepConfig &cfg,
                                                               std::chrono::milliseconds lock_timeout);

/// What probeLease (ops.go:347) answers: HELD (a live process flocks it),
/// FREE (this process now holds it exclusively through FD) or MISSING (no
/// file). ERRNO is the open or flock failure, else 0. A free probe's FD is
/// -1 when nobody wants the file held; the caller that does passes its own.
struct GcLeaseProbe {
    bool held = false;
    ovl::sys::UniqueFd fd;
    int err = 0;
};

/// probeLease: O_RDWR with no create; ENOENT is free and missing; flock
/// LOCK_EX|LOCK_NB; EWOULDBLOCK is held. When KEEP the free file's descriptor
/// is returned open (and locked); a held or missing one leaves it unset.
GcLeaseProbe gc_probe_lease(std::string_view path, bool keep);

/// writeReserved (reserve.go:61): PATH replaced by DATA through a spare of
/// state/.reserve, else atomic_write. This port has no spare pool (fillReserve
/// is not ported), so every call writes through atomic_write, the Go
/// fallback.
std::expected<void, IoError> gc_write_reserved(const GcSweepConfig &cfg, std::string_view path,
                                               std::string_view data);

/// The bytes maintenance.stamp holds: fmt.Sprintln(os.Getpid()) for PID.
std::string gc_stamp_bytes(int pid);

/// The pid gc_sweep writes into the stamp: the calling process.
int gc_stamp_pid();

/// What journalpoints.go's sweep rows say: the kill points of this path, in
/// journalPoints() order (sweep-removed, prune-lease-removed).
std::vector<std::string> gc_sweep_kill_points();

/// gc_sweep with lease facts given instead of read from the kernel: a lease
/// path the table names Held is held, a Free one is free, and a path the table
/// does not name does not exist. The file of a free kernel lease is not held
/// (nothing to hold), so pruneLeases prunes a free lease file the same way.
/// For a plan decided from records whose lease files the test does not write.
std::expected<GcSweepResult, IoError> gc_sweep_with_facts(
    const GcSweepConfig &cfg, std::vector<std::string> extra_roots, bool apply, bool everything,
    std::chrono::system_clock::time_point stop_at, int sweep_timeout_seconds,
    std::chrono::milliseconds lock_timeout, const std::map<std::string, GcLeaseFact> &facts,
    const CancelContext *ctx = nullptr);

/// The sweep_timeout_seconds a timeout refusal (gc_sweep's, gc.go:304) names,
/// or nullopt for any other error text. Lets a caller exit 75 as Go's
/// sweep command does (refusal -> 75), without polling.
std::optional<int> gc_sweep_timeout_seconds(std::string_view refusal);

/// safeRemove (gc.go:443-510): remove exactly one committed, unprotected leaf.
/// A dry run holds a free lease while reporting the planned removal; an apply
/// removes its free lease, records the snapshot data needed by the command's
/// audit line. The command logs the completed removal before it invokes
/// gc_cleanup_backend(), matching safeRemove's logger.Info before cleanupBackend.
/// Refusals retain Go's error sentence.
struct GcRemoveResult {
    std::string name;
    std::string parent;
    bool applied = false;
};
std::expected<GcRemoveResult, IoError> gc_safe_remove(const GcSweepConfig &cfg, std::string_view name, bool apply,
                                                      std::chrono::milliseconds lock_timeout);

/// cleanupBackend (gc.go:509): execute after safeRemove's success record.
std::expected<void, IoError> gc_cleanup_backend(const GcSweepConfig &cfg);

} // namespace ws
