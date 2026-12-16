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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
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
    /// cfg.defaultReservation(): 0 means Go's 1 GiB floor.
    uint64_t default_reserve = 0;
    /// l.folderCap: a folder's booking, its project's upper cap (folderCaps).
    std::function<uint64_t(const std::string &project)> folder_cap;
    /// l.warm: a project's warm tree size, 0 when unknown.
    std::function<uint64_t(std::string_view kind, const std::string &project)> warm;
    /// l.consumers: largest consumers of a filesystem, for refusals.
    std::function<std::string(const FsView &view, bool by_inodes)> consumers;
    /// l.steps (startSpaceLoop spaceloop.go:1057): space_steps(cfg), the
    /// reclaim steps the loop runs in order when a sample is short.
    std::vector<ReclaimStep> steps;
    /// l.logger's record sink for the reclaim records (nil: silence).
    SpaceLogSink log;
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
/// the reclaim episode's counters and result.
struct SpaceLoopState {
    SpaceLedgerState ledger;
    std::string delegation = "ok";
    bool running = false;  // Go's l.running
    uint64_t episodes = 0; // Go's l.episodes
    uint64_t episode_starts = 0; // Go's l.episodeStarts
    uint64_t exhausted_seq = 0;  // Go's l.exhaustedSeq
};

/// startSpaceLoop's ledger before its first sample: the delegation sentence,
/// and a folder job per record in inputs.folder_state_dir that loads
/// (loadFolder), booked at max(its MaxUpperBytes, 1) on the store's device
/// (bookFolder). A record that does not load is skipped, as Go's is.
///
/// startSpaceLoop also sets l.warm (space_loop_inputs' warm hook) and l.ceiling
/// (SpaceLoopRunner's) before booking the folders; neither changes the view
/// this port publishes (see space_loop_start).
SpaceLoopState space_loop_start(const SpaceLoopInputs &inputs, const Sampler &sampler);

} // namespace ws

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
/// former (the daemon shutting down), and there is no kick. A short sample
/// starts the reclaim episode in its own thread as Go's `go l.episode(ctx)`
/// does, so the samples and the view publication go on during an episode;
/// SpaceLedger::episode's running flag keeps two episodes from overlapping.
/// A failed publish is logged, as Go's publish logs its write failure, and
/// the loop goes on. STATE and INPUTS are the caller's and outlive the loop;
/// only the loop's threads touch STATE once start() returns, so the caller
/// must not use it until stop() has joined them.
class SpaceLoopRunner {
  public:
    SpaceLoopRunner(SpaceLoopState state, SpaceLoopInputs inputs, Sampler sampler, std::string state_path);
    ~SpaceLoopRunner();
    SpaceLoopRunner(const SpaceLoopRunner &) = delete;
    SpaceLoopRunner &operator=(const SpaceLoopRunner &) = delete;

    /// Starts the thread; the first iteration runs one interval later.
    void start();
    /// Asks the threads to return and joins them: the sampler after its
    /// iteration, the reclaim episode after its step sees context canceled.
    void stop();
    /// syncFolders (spaceloop.go): reconcile every created folder booking with
    /// the records after a daemon folder pass, including an empty record set.
    void sync_folders();
    std::size_t live_jobs() const;

    /// The request path's ledger operations (daemon.go runRequest):
    /// admissionKind's admit (spaceloop.go:436), the create's lifetime end
    /// folderCreated (spaceloop.go:500) and the admission kick (spaceloop.go:
    /// 413) that wakes the loop at once.
    std::expected<SpaceJob, std::string> admit(const CancelContext *ctx, const std::string &kind,
                                               const std::string &project, const std::string &key);
    void folder_created(const SpaceJob &job, bool ok);
    void drop_folder(const std::string &id);
    void kick();
    SpaceLedgerSnapshot snapshot() const;

  private:
    void run();
    void sync_counters_locked();

    SpaceLoopState state_;
    SpaceLoopInputs inputs_;
    Sampler sampler_;
    std::string state_path_;
    mutable std::mutex mu_;
    std::condition_variable wake_;
    bool stopping_ = false;
    bool started_ = false;
    std::atomic<bool> stop_requested_{false};
    std::unique_ptr<SpaceLedger> runtime_;
    std::thread thread_;
    /// The reclaim episode's thread (Go's `go l.episode(ctx)`). episode_active_
    /// mirrors l.running at the spawn site so a short tick during an episode
    /// does not stack threads, as Go's second goroutine would return at once.
    std::atomic<bool> episode_active_{false};
    std::thread episode_thread_;
};

} // namespace ws
