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
// (spaceSampleInterval) and on an admission's kick. The control server runs
// the same schedule: space_loop_run starts a thread whose first wait is one
// interval (Go's ticker fires first after S, not at once; startSpaceLoop's own
// sample and publish run separately before it, in main.go), and stops asks
// it to return. A kick has no producer here because no folder is admitted
// through this ledger.

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/space_ledger.hpp"
#include "core/space_sample.hpp"

namespace ws {

class SpaceLoopSession;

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
    /// cfg.ProjectPaths: which project files load (a file's path must lie
    /// under one), so which project paths engine_paths holds.
    std::vector<std::string> project_paths;
    /// cfg.ServiceMemoryMaxBytes: the daemon's own memory.max the sample reads
    /// (0: Go's default).
    uint64_t service_memory_max_bytes = 0;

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
///
/// startSpaceLoop also sets l.warm and l.ceiling before booking the folders,
/// and the reads run in that order; neither changes the view this port
/// publishes (see space_loop_start).
SpaceLoopState space_loop_start(const SpaceLoopInputs &inputs, const Sampler &sampler);

/// setupJobCgroups' refusal (jobcgroup.go:35-88, the check only): Go's
/// theCgroups.err as its %v prints it, "" when it is nil (the leaf is capped).
/// "ok" reaches here as an empty error; anything else is used as it stands.
std::string cgroup_delegation_check(const SpaceLoopInputs &inputs);

/// take_space_sample as the W9F probe runs it: the sampler it is given for
/// the filesystems and the clock, and INPUTS' engine paths, quota and root.
SpaceSample take_space_sample_with(const SpaceLoopInputs &inputs, const Sampler &sampler);

} // namespace ws

namespace ws::commands {

/// setupJobCgroups' refusal, from core/space_loop.cpp's implementation
/// (Go's function lives with the loop's ledger rather than with the
/// commands): theCgroups.err as its %v prints it, "" when it is nil.
std::string cgroup_delegation_check(const SpaceLoopInputs &inputs);

/// The same refusal, reading the paths GIVEN (the probe's fixture stand-in
/// for /proc and /sys/fs/cgroup) rather than this host's, and taking SERVICE
/// as setupJobCgroups' service instead of deriving it from the cgroup. Go's
/// theCgroups is package state its start sets once; this argument is the
/// probe's way to hand it the value the cached Go side measured.
std::string cgroup_delegation_check_fixture(const EnginePaths &paths, const std::string &service,
                                            const std::string &own_file);

/// The fixture's delegated service: the deepest directory under PATHS'
/// cgroup root whose cgroup.controllers names memory.
std::string probe_containing_service(const EnginePaths &paths);

} // namespace ws::commands

namespace ws {

/// One iteration: sample the engine paths and the host (SAMPLER), observe,
/// and publish to STATE_PATH (nothing when it is empty, as Go's statePath).
/// STATE's delegation, running and episodes are what the view carries. A
/// write failure is Go's publish error, which Go only logs; it comes back
/// here so the caller can say so.
std::expected<SpaceLoopOnce, IoError> space_loop_once(SpaceLoopState &state, const SpaceLoopInputs &inputs,
                                                      const Sampler &sampler, std::string_view state_path);

/// The ticker loop (spaceLedger.loop's ticker arm; spaceloop.go:705-719): wait
/// one kSpaceSampleInterval, run space_loop_once, repeat until STOP is set.
/// Go's select also takes ctx.Done() and l.trigger; the stop here is the
/// former (the daemon shutting down), and there is no kick. A failed publish
/// is logged, as Go's publish logs its write failure, and the loop goes on.
/// STATE and INPUTS are the caller's and outlive the loop; only the loop's
/// thread touches STATE once start() returns, so the caller must not use it
/// until stop() has joined.
class SpaceLoopRunner {
  public:
    SpaceLoopRunner(SpaceLoopState &state, const SpaceLoopInputs &inputs, Sampler sampler, std::string state_path);
    ~SpaceLoopRunner();
    SpaceLoopRunner(const SpaceLoopRunner &) = delete;
    SpaceLoopRunner &operator=(const SpaceLoopRunner &) = delete;

    /// Starts the thread; the first iteration runs one interval later.
    void start();
    /// Asks the thread to return and joins it. An iteration in flight finishes.
    void stop();

  private:
    void run();

    SpaceLoopState &state_;
    const SpaceLoopInputs &inputs_;
    Sampler sampler_;
    std::string state_path_;
    std::mutex mu_;
    std::condition_variable wake_;
    bool stopping_ = false;
    bool started_ = false;
    std::thread thread_;
};

} // namespace ws
