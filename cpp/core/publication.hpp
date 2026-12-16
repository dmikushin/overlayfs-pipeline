// SPDX-License-Identifier: GPL-2.0-or-later
//
// The two publication records of internal/engine/publication.go: countAdmission
// (127-153), the admission counter, and publishHead (502-523), the
// compare-and-swap of the generation head. The bytes are the Go writer's
// (tests/formats/admission-counter-after-1..10.golden, publication-head.golden).
//
// Not this slice: admit (the pause flag, measure, the background maintenance
// request), runBuild, checkpoint and checkName. read_head is here because
// publishHead calls it; the rest belongs to the build slice.

#pragma once

#include <chrono>
#include <expected>
#include <string>
#include <string_view>

#include "core/archive_admission.hpp"
#include "core/atomic_write.hpp"

namespace ws {

std::string locks_dir(std::string_view state);
std::string admissions_path(std::string_view state);
std::string head_path(std::string_view state);
std::string publish_lock_path(std::string_view state);

/// errStaleHead (publication.go:17). publishHead's stale refusal states it as
/// the first word, so a caller matching on it (Go's errors.Is) can.
inline constexpr std::string_view kStaleHead = "stale generation";

/// checkName (publication.go:20-27). A user-supplied snapshot name must be a
/// safe lease-file name and must not collide with an engine-managed transient.
std::expected<void, IoError> check_snapshot_name(std::string_view kind, std::string_view name);

/// resolveBuild's result before prepare (publication.go:305-348). PHYSICAL is
/// the layer SnapshotStore::prepare takes; PARENT is the logical requested
/// generation; COMPACT says checkpoint must run before a build may prepare.
struct BuildResolution {
    std::string physical;
    std::string parent;
    bool compact = false;
};

class SnapshotStore;
struct Layout;
/// resolveBuild without the checkpoint side effect. The caller must hold the
/// shared maintenance lock before it acts on this result.
std::expected<BuildResolution, IoError> resolve_build(SnapshotStore &store, std::string_view name,
                                                       std::string_view parent, int checkpoint_depth);

/// checkpoint materializes PARENT's merged view into flat-PARENT when it has
/// reached checkpoint_depth. The caller retries resolve_build after this call,
/// just as runBuild does. Mount execution is host-namespace dependent.
struct CheckpointResult {
    std::string name;
    int layers = 0;
    uint64_t bytes_bound = 0;
    bool compacted = false;
};
std::expected<CheckpointResult, IoError> checkpoint_snapshot(const Layout &layout, SnapshotStore &store,
                                                         const ArchiveAdmissionConfig &admission,
                                                         const ArchiveHeadroom &headroom, std::string_view view,
                                                         std::string_view parent, std::chrono::milliseconds lock_timeout);

/// readHead: the head file's content trimmed, "" when the file is missing. An
/// existing head that is empty or blank is an error, not "". Its IoError::text
/// is Go's sentence.
std::expected<std::string, IoError> read_head(std::string_view state);

/// countAdmission: under <state>/locks/admission.lock (created with its
/// directory, both 0700), read <state>/admissions (a missing file is 0) and
/// write (count+1) mod EVERY back, with count+1 wrapping at INT64_MAX as Go's
/// int64 arithmetic does. The result says whether this admission is a
/// maintenance one (count mod EVERY == 0), so with EVERY = 10 the first
/// admission is due (count 0) and the eleventh (count 10); the tenth follows
/// count 9, is not due, and resets the file to 0.
///
/// A counter that does not parse as a non-negative decimal is taken as 0 with
/// a warning (Go atoiFile's valid=false); a missing file is 0 without one.
/// LOCK_TIMEOUT bounds the wait for the lock, Go's "admission counter" timeout
/// sentence. EVERY below 1 would divide by zero: the config validation refuses
/// it and so does this one (the rule's sentence as the text).
///
/// The flock is what keeps forked children on one state from losing a count:
/// every read-modify-write is serialized.
std::expected<bool, IoError> count_admission(std::string_view state, int maintenance_every,
                                             std::chrono::milliseconds lock_timeout);

/// admit's durable request to startStoreMaintenance: touch
/// state/maintenance.request (maintenance.go:45-48). REASON is intentionally
/// not persisted: Go accepts it only for logging. A serving daemon consumes the
/// inode and owns the sweep; an admission never sweeps directly.
std::expected<void, IoError> request_maintenance(std::string_view state);

/// publishHead is a compare-and-swap of <state>/head under <state>/publish.lock:
/// the head must be EXPECTED, then it becomes NEXT and a newline. A different
/// head is the stale refusal, Go's sentence on IoError::text:
///   stale generation: built on "<expected>", head is "<current>"; "<next>" was not published
/// The values are quoted the way Go's %q quotes them, which for a generation
/// name (Go's checkName admits only [A-Za-z0-9._-]) is a JSON-quoted string. Go has no
/// errno for this refusal and a nonzero number would claim a syscall failure
/// that did not happen, so errno_value is 0 and the sentence is the contract.
///
/// The flock has no timeout, as in Go: the call waits as long as a holder of
/// <state>/publish.lock holds it.
std::expected<void, IoError> publish_head(std::string_view state, std::string_view expected,
                                          std::string_view next);

} // namespace ws
