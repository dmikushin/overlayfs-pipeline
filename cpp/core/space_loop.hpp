// SPDX-License-Identifier: GPL-2.0-or-later
//
// One iteration of the daemon's space loop: Go's spaceLedger.loop's body
// (internal/engine/spaceloop.go:705-719, without the reclaim episode) --
// measure (sampleSpace), observe (record the sample in the ledger) and
// publish (write the view status reads to <state>/space.json) -- with the
// ledger startSpaceLoop builds before the loop (spaceloop.go:1039-1079): its
// delegation sentence and the folder records on disk booked at their cap.
//
// The sample is core/space_sample.hpp's (Go's sampleSpace); the view is
// core/space_ledger.hpp's (Go's view and publish). Go's loop then starts a
// reclaim episode when the sample is short; that decision is
// SpaceLedgerState::short_now, which the iteration reports, and the episode
// (its steps, the queue, the throttle) is not this slice.
//
// Go's startSpaceLoop starts the loop goroutine on a 5 s ticker
// (spaceSampleInterval) and on an admission's kick. wscore_control calls
// space_loop_once at its start and every kSpaceSampleInterval, which is the
// ticker's schedule; a kick has no producer here because no folder is
// admitted through this ledger.

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/space_ledger.hpp"
#include "core/space_sample.hpp"

namespace ws {

/// spaceSampleInterval (spaceloop.go:46): S.
inline constexpr std::chrono::seconds kSpaceSampleInterval{5};

/// delegationMissing (spaceloop.go:1032): the frame of the view's
/// cgroup_delegation sentence when the daemon's leaf is not capped.
inline constexpr std::string_view kDelegationMissing = "cgroup delegation missing: the unit needs Delegate=yes";

/// One iteration's inputs: the values startSpaceLoop and sampleSpace read from
/// Go's Config and package variables.
struct SpaceLoopInputs {
    /// enginePaths (spaceloop.go:734): the store's directories, in order.
    std::vector<std::string> engine_paths;
    /// cfg.Root: the one path whose filesystem is measured for a user quota.
    std::string root;
    QuotaSettings quota; // cfg.user_quota, cfg.quota_bytes
    /// service_cgroup: Go's package variable, the daemon's delegated cgroup
    /// ("" is selfCgroup, as in Go).
    std::string service_cgroup;
    /// delegation_error: theCgroups.err (jobcgroup.go setupJobCgroups), empty
    /// when the daemon's own leaf is capped.
    std::string delegation_error;
    /// <state>/folders: startSpaceLoop books every record there that loads.
    std::string folder_state_dir;
};

/// What one iteration did with the ledger.
struct SpaceLoopOnce {
    SpaceSample sample;
    /// Go's loop's `short := l.observe(s)`: it would start an episode.
    bool short_now = false;
    /// The bytes publish wrote: Go's json.Marshal of view() plus "\n".
    std::string view;
};

/// The ledger's memory between iterations (Go's spaceLedger): the live jobs
/// (every folder record booked at start), the queue (always empty here), and
/// the two flags of the view that no sample sets (an episode never runs).
struct SpaceLoopState {
    SpaceLedgerState ledger;
    std::string delegation = "ok";
    bool running = false;  // Go's l.running
    uint64_t episodes = 0; // Go's l.episodes
};

/// startSpaceLoop's ledger before its first sample: the delegation sentence,
/// and a folder job per record in inputs.folder_state_dir that loads
/// (loadFolder), booked at max(its MaxUpperBytes, 1) on the store's device
/// (bookFolder). A record that does not load is skipped, as Go's is.
SpaceLoopState space_loop_start(const SpaceLoopInputs &inputs, const Sampler &sampler);

/// One iteration: sample the engine paths and the host (SAMPLER), observe,
/// and publish to STATE_PATH (nothing when it is empty, as Go's statePath).
/// STATE's delegation, running and episodes are what the view carries. A
/// write failure is Go's publish error, which Go only logs; it comes back
/// here so the caller can say so.
std::expected<SpaceLoopOnce, IoError> space_loop_once(SpaceLoopState &state, const SpaceLoopInputs &inputs,
                                                      const Sampler &sampler, std::string_view state_path);

} // namespace ws
