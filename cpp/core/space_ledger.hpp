// SPDX-License-Identifier: GPL-2.0-or-later
//
// The space ledger's data model and its published view (port of the ledger
// structs, the pure decision functions and spaceLedger.view/publish of
// internal/engine/spaceloop.go). The published document is <state>/space.json,
// whose bytes are tests/formats/space-view.golden.
//
// Go's fsView/spaceSample/spaceJob/spaceLedger carry fields only the sampler
// (sampleSpace), the loops (loop, episode, admit) and the reclaim steps use;
// those stay in Go for now and are not modelled here. This port keeps the
// fields view() reads and the fields the decision functions read.
//
// In this slice:
//   bytes/inodes/memory thresholds (thresholdsFor, lowBytesCap, lowInodesCap),
//   memoryShort, satAdd/satSub, spaceJob::booked, reservation (with
//   reservationCeiling), sums, fits, healthy, short, memoryShort,
//   the view and publish (publish(bytes), plus publish_to_file which is the
//   caller of writeAtomic).
//
// Not in this slice: the sampler, the reclaim loop and its steps, rateOK, the
// admission loop, syncFolders/bookFolder and the consumers' walk.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/cancel_context.hpp"
#include "core/json_go.hpp"

namespace ws {

/// fuseConfPath (spaceloop.go:815), named by the mount_max sentence.
inline constexpr std::string_view kFuseConfPath = "/etc/fuse.conf";

// ENGINE-GOALS.md "Constants" (spaceloop.go:45-54).
inline constexpr uint64_t kLowBytesCap = uint64_t{16} << 30;
inline constexpr uint64_t kLowInodesCap = 1'000'000;
inline constexpr double kPsiMemoryShort = 20.0; // PSI memory some avg10, percent
inline constexpr std::chrono::seconds kReclaimPeriod{30};             // P
inline constexpr std::chrono::seconds kRecoveryDeadline{2 * 30};      // T = 2*P
inline constexpr int kResumePerPeriod = 4;                            // k

inline constexpr uint64_t kMib = uint64_t{1} << 20;

/// thresholds of one resource of one filesystem; critical is E.
struct Thresholds {
    uint64_t low = 0;
    uint64_t high = 0;
    uint64_t critical = 0;
    bool operator==(const Thresholds &) const = default;
};

/// thresholdsFor(size, ceiling): LOW = min(size/10, ceiling), HIGH = 2 LOW,
/// E = LOW/2.
Thresholds thresholds_for(uint64_t size, uint64_t ceiling);

/// fsView (spaceloop.go:65). Err is a configured check that could not be read
/// (a non-empty value fails admission closed).
struct FsView {
    uint64_t dev = 0;
    std::vector<std::string> paths;
    uint64_t size = 0; // bytes
    uint64_t free = 0; // f_bavail, or the quota left when smaller
    uint64_t inodes = 0;
    uint64_t free_inodes = 0;
    bool quota = false;
    uint64_t quota_limit = 0;
    uint64_t quota_used = 0;
    std::string error;

    /// The filesystem's size, or the user quota when it is smaller and set.
    Thresholds bytes() const;
    Thresholds inodes_thresholds() const;
};

/// spaceSample (spaceloop.go:87). Field order and names are Go's through the
/// view's map keys.
struct SpaceSample {
    /// The sample's clock, already formatted for the view (`at` of the
    /// document). Go's view formats it with time.RFC3339 (spaceloop.go ~608):
    /// seconds, no fraction; a sampler port must do the same (store_loss's
    /// utc_rfc3339, NOT audit.cpp's now_rfc3339, which adds nanoseconds).
    std::string at;
    std::vector<FsView> filesystems;
    uint64_t mem_headroom = 0;
    std::string mem_source;
    uint64_t mem_size = 0; // MemTotal
    uint64_t daemon_mem_max = 0;
    uint64_t daemon_mem_current = 0;
    double psi_mem = 0;
    double psi_cpu = 0;
    uint64_t swap_used = 0;
    // Go's int on a 64-bit platform: strconv.Atoi carries 3000000000 through
    // both fuseMounts' mount_max and Procs (measured 2026-12-16).
    int64_t fds = 0;
    int64_t procs = 0;
    int64_t fuse_mounts = 0;
    int64_t fuse_mount_max = 0;

    const FsView *fs(uint64_t dev) const;
    /// thresholds of memory, from MemTotal (spaceloop.go:121).
    Thresholds memory() const;
    /// headroom below memory's LOW, or PSI memory some avg10 above 20 %.
    bool memory_short() const;
};

/// spaceJob (spaceloop.go:132).
struct SpaceJob {
    uint64_t id = 0;
    std::string kind; // "folder"
    std::string project;
    std::string key; // folder: its id
    uint64_t reserve = 0;
    std::string basis; // "measured", "warm tree" or "default"
    uint64_t dev = 0;
    bool created = false; // a succeeded folder create: booked until released
    uint64_t upper = 0;   // what the folder's upper holds now
    bool shadow = false;  // the shadow repository's cap (ruling F5)

    /// What J holds back from free space: the reservation itself.
    uint64_t booked() const { return reserve; }
};

/// satAdd saturates at the largest uint64 instead of wrapping (review SP-2).
uint64_t sat_add(uint64_t a, uint64_t b);

/// satSub is a - b as int64, saturated when either side is past int64's range
/// (spaceloop.go:168, for messages).
int64_t sat_sub(uint64_t a, uint64_t b);

/// A filesystem's refusal sentence with `why` leading and `short` naming the
/// filesystem whose consumers belong to the message (spaceloop.go:319).
struct FitDecision {
    bool ok = false;
    std::string why;
    const FsView *short_fs = nullptr; // points into the sample
};

/// admissionKind (spaceloop.go:230): maps a checked client request ARGV to the
/// job kind B3 admits, "folder" for `folder -op create` and "" for every
/// other request.
std::string admission_kind(const std::vector<std::string> &argv);

/// flagPairs (spaceloop.go:245): the leading flags of a checked request ARGV
/// up to "--" as name -> value pairs. A flag whose name is a schema bool
/// (requestSchemas[ARGV[0]].bools) takes no value and reads "true".
std::map<std::string, std::string> flag_pairs(const std::vector<std::string> &argv);

/// The ledger's state the decision functions read: the live and queued jobs
/// of spaceLedger (spaceloop.go:181). The mutex, condition and trigger live in
/// SpaceLedger below.
struct SpaceLedgerState {
    SpaceSample sample;
    std::vector<SpaceJob> live;  // Go: map[uint64]*spaceJob, unordered
    std::vector<SpaceJob> queue; // Go: []*spaceJob, admission order
    /// Go's l.nextID: the last id given, by whoever books (start, admit, the
    /// folder pass). folder_created finds a job by its id.
    uint64_t next_id = 0;
    uint64_t default_reserve = 0;

    /// The reservation of a job of KIND (spaceloop.go:269): a folder's cap
    /// when FOLDER_CAP is given (Go's folderCap hook; nullptr is nil), else
    /// max(default, WARM) (Go's warm hook) capped at CEILING (Go's ceiling
    /// hook; 0 is nil).
    std::pair<uint64_t, std::string> reservation(std::string_view kind, const uint64_t *folder_cap,
                                                 uint64_t warm, uint64_t ceiling) const;

    /// Q x the reservations booked on DEV (every device when 0): every live
    /// job and every queued job up to and including UP_TO (UP_TO's id, 0 for
    /// the whole queue, as Go's nil), and their count (spaceloop.go:296).
    std::pair<uint64_t, int> sums(uint64_t dev, uint64_t up_to_id) const;

    /// B3 for J against S (spaceloop.go:319). fuse_conf_path names the file
    /// of the mount_max sentence (Go's fuseConfPath()).
    FitDecision fits(const SpaceSample &s, const SpaceJob &j,
                     std::string_view fuse_conf_path = kFuseConfPath) const;

    /// HIGH holds everywhere, memory too, for S (spaceloop.go:379).
    bool healthy(const SpaceSample &s) const;

    /// LOW broken on bytes or inodes, memory short, or a job waits
    /// (spaceloop.go:404).
    bool short_now(const SpaceSample &s) const;
};

/// The reason reservationCeiling reports (spaceloop.go:290).
inline constexpr std::string_view kReservationCeilingReason = "25% of MemTotal";

/// reservationCeiling (spaceloop.go:289): 25 % of MemTotal, with the reason.
std::pair<uint64_t, std::string> reservation_ceiling(uint64_t mem_total);

/// largestConsumers (spaceloop.go:959): the five largest entries below the
/// filesystem's mount root, by bytes or inodes, joined as Go prints them and
/// cached per device and mode for P (30 s).
std::string largest_consumers(const FsView &view, bool by_inodes);

/// The view publish writes (spaceLedger.view, spaceloop.go:585) as the JSON
/// value. DELEGATION is l.delegation, RUNNING l.running, EPISODES
/// l.episodes; AT is l.sample.At's formatting. The object's keys are inserted
/// in Go's map order: encoding/json sorts a map's keys.
ws::json::Value space_view(const SpaceLedgerState &state, std::string_view at, std::string_view delegation,
                           bool reclaim_running, uint64_t reclaim_episodes);

/// publish (spaceloop.go:617): the view's json.Marshal text and a newline.
std::string space_view_bytes(const SpaceLedgerState &state, std::string_view at,
                             std::string_view delegation, bool reclaim_running,
                             uint64_t reclaim_episodes);

/// json.Unmarshal(data, &map[string]any) over a published view, for status,
/// which prints the whole object as "space" and copies daemon_memory_max
/// and daemon_memory_current out of it. An error (or a result that is not an
/// object) is what status then answers with no "space", as Go's read does.
///
/// json::parse holds this tree's journal numbers, integers only, and the
/// view carries float64 PSI keys; this reader is encoding/json's grammar
/// over the SAME token rules, except that a number with a fraction or an
/// exponent becomes json::Value::number of its digits as written -- the text
/// encoding/json prints for that float64, so the key prints back unchanged.
std::expected<json::Value, std::string> parse_space_view(std::string_view data);

/// publish's write to STATE_PATH: nothing when the path is empty, else
/// writeAtomic of the bytes. A write failure is the caller's to log
/// (Go's logger.Warn): Go returns no write error to the caller either.
std::expected<void, IoError> publish_space_view(std::string_view state_path,
                                                const SpaceLedgerState &state, std::string_view at,
                                                std::string_view delegation, bool reclaim_running,
                                                uint64_t reclaim_episodes);

/// One step of Go's reclaim episode (spaceloop.go:175): a name and a run
/// function returning the Go error text, "" when nil.
struct ReclaimStep {
    std::string name;
    std::function<std::string(const CancelContext *)> run;
};

/// One logger record of the reclaim episode: level ("INFO"), message and the
/// attributes in Go's order, values rendered as Go's slog Value.String (ints
/// decimal, bool "true"/"false", float strconv.FormatFloat('g', -1, 64)).
using SpaceLogSink = std::function<void(std::string_view level, std::string_view message,
                                        const std::vector<std::pair<std::string, std::string>> &attrs)>;

/// The Config fields Go's spaceSteps' garbage step reads (spaceloop.go:1006):
/// dial(cfg) and sweep(ctx, cfg, sn, nil, true, false, nil).
struct SpaceReclaimConfig {
    std::string socket;   // cfg.Socket
    std::string root;     // cfg.Root
    std::string state;    // cfg.State
    std::string projects; // cfg.Projects
    std::vector<std::string> protect; // cfg.Protect
    int64_t readonly_plugin_timeout_seconds = 0; // 0: Go's 10 s default
    int sweep_timeout_seconds = 0;
    int lock_timeout_seconds = 0;
};

/// spaceSteps (spaceloop.go:1006): the reclaim steps in order. One step,
/// "garbage": dial the snapshotter (socket probe then shared store), run
/// sweep(apply=true, everything=false, no extra roots, no show callback),
/// close the store. A dial error is appended as is, a sweep error prefixed
/// "sweep: "; several errors join with "; ".
std::vector<ReclaimStep> space_steps(const SpaceReclaimConfig &cfg);

/// The result of run_reclaim_steps (episode's body before its state update):
/// the final sample, whether HIGH held and how many steps ran.
struct ReclaimRun {
    bool reached = false;
    int steps_run = 0;
    SpaceSample sample;
};

/// run_reclaim_steps: the ordered step loop of Go's episode
/// (spaceloop.go:650-673): for each step measure, check HEALTHY, stop on HIGH
/// or CTX done, run the step, measure again and log "reclaim step"; finally
/// measure and OR HEALTHY into REACHED. HEALTHY's callback is where the
/// caller records the sample, as Go sets l.sample at the same points.
ReclaimRun run_reclaim_steps(const std::vector<ReclaimStep> &steps,
                             const std::function<SpaceSample()> &measure,
                             const std::function<bool(const SpaceSample &)> &healthy,
                             const SpaceLogSink &log, const CancelContext *ctx);

/// log_reclaim_finished emits Go's "reclaim finished" record
/// (spaceloop.go:682) for RUN when LOG is set.
void log_reclaim_finished(const SpaceLogSink &log, const ReclaimRun &run);

/// Hooks startSpaceLoop installs on Go's spaceLedger (spaceloop.go:181-218).
/// An unset std::function is Go's nil hook.
struct SpaceLedgerHooks {
    std::function<SpaceSample()> measure; // l.measure: sampleSpace
    std::function<uint64_t(std::string_view kind, const std::string &project)> dev_of; // l.devOf
    std::function<uint64_t(std::string_view kind, const std::string &project)> warm;   // l.warm
    /// l.folderCap: a folder's booking, its project's upper cap.
    std::function<uint64_t(const std::string &project)> folder_cap;
    /// l.ceiling: cap of a reservation and what sets it; first == 0: none.
    std::function<std::pair<uint64_t, std::string>(std::string_view kind, const std::string &project)> ceiling;
    /// l.consumers: largest consumers of a filesystem, for refusals.
    std::function<std::string(const FsView &view, bool by_inodes)> consumers;
    /// l.logger: the package logger's records from episode() (nil: no log).
    SpaceLogSink log;
    std::vector<ReclaimStep> steps; // l.steps
    uint64_t default_reserve = 0;   // l.defaultReserve
    std::string state_path;         // l.statePath (space.json)
    std::string delegation = "ok";  // l.delegation
};

/// A copy of the runtime ledger's state, for tests and later loop integration.
struct SpaceLedgerSnapshot {
    SpaceLedgerState state;
    uint64_t next_id = 0;
    uint64_t episode_starts = 0;
    uint64_t episodes = 0;
    uint64_t exhausted_seq = 0;
    bool throttled = false;
    bool running = false;
    std::size_t admitted_at = 0;
};

/// Go's spaceLedger runtime (spaceloop.go:181-226): the mutex-protected live
/// and queued jobs, the admission wait loop, the reclaim episode kernel and
/// the trigger signal admit kicks. Hooks carry the sampler and the policy of
/// startSpaceLoop, so tests drive it without a host filesystem.
class SpaceLedger {
  public:
    explicit SpaceLedger(SpaceLedgerHooks hooks);
    /// The ledger of a SpaceLoopRunner: STATE and MUTEX belong to the runner,
    /// so its own state access and the ledger's methods share one lock. Both
    /// must outlive the ledger.
    SpaceLedger(SpaceLedgerHooks hooks, SpaceLedgerState *external_state, std::mutex *external_mutex);

    SpaceLedger(const SpaceLedger &) = delete;
    SpaceLedger &operator=(const SpaceLedger &) = delete;

    /// admit (spaceloop.go:436): queues a job and returns once it is admitted,
    /// or the Go refusal text naming the measured numbers and consumers. CTX
    /// may be null (Go's background context).
    std::expected<SpaceJob, std::string> admit(const CancelContext *ctx, const std::string &kind,
                                               const std::string &project, const std::string &key);

    /// folderCreated (spaceloop.go:500): a created folder stays booked for
    /// its lifetime; a failed create releases its booking.
    void folder_created(const SpaceJob &job, bool ok);

    /// dropFolder (spaceloop.go:512): releases a folder's booking (`folder
    /// release`): removes every created folder live job with key ID,
    /// broadcasts and publishes.
    void drop_folder(const std::string &id);

    /// observe (spaceloop.go:631): record SAMPLE, wake waiters, return short(s).
    bool observe(const SpaceSample &sample);

    /// kick (spaceloop.go:413): non-blocking trigger for the loop.
    void kick();

    /// wait_kick waits for one kick, returning false when STOP is set (STOP
    /// may be null).
    bool wait_kick(const std::atomic<bool> *stop);

    enum class WaitEvent { Kick, Timeout, Stop };
    /// wait_event_until is the loop's select on the 5 s ticker and the
    /// cap-1 trigger (spaceloop.go:706-712): waits until DEADLINE, a kick, or
    /// STOP; returns Kick when a pending kick was consumed, Timeout at the
    /// deadline without advancing time, Stop when STOP is set.
    WaitEvent wait_event_until(std::chrono::steady_clock::time_point deadline, const std::atomic<bool> *stop);

    /// episode (spaceloop.go:640): runs the reclaim steps in order until HIGH
    /// holds. No-op while another episode runs.
    void episode(const CancelContext *ctx);

    /// idle_retry_suppressed is the loop's idle condition (spaceloop.go:723):
    /// after an exhausted episode the sampler alone retries once per P, only
    /// while not kicked, exhaustedAt is set and recent, and the queue is empty.
    bool idle_retry_suppressed(bool kicked) const;

    /// publish (spaceloop.go:617): write the view to hooks.state_path.
    void publish();

    /// notify_waiters_locked is Go's l.cond.Broadcast() from syncFolders: the
    /// caller holds the shared mutex (SpaceLoopRunner's).
    void notify_waiters_locked() { cond_.notify_all(); }

    SpaceLedgerSnapshot snapshot() const;
    /// snapshot_locked requires the caller to hold the shared mutex (the
    /// external one of SpaceLoopRunner).
    SpaceLedgerSnapshot snapshot_locked() const;

  private:
    SpaceLedgerState &state() { return state_ != nullptr ? *state_ : owned_state_; }
    const SpaceLedgerState &state() const { return state_ != nullptr ? *state_ : owned_state_; }
    std::mutex &lock_mutex() const { return mu_ != nullptr ? *mu_ : owned_mu_; }

    void dequeue_locked(uint64_t id);
    bool rate_ok_locked(std::chrono::steady_clock::time_point now) const;
    bool short_locked(const SpaceSample &sample) const;

    SpaceLedgerHooks hooks_;
    mutable std::mutex owned_mu_;
    std::mutex *mu_ = nullptr;
    SpaceLedgerState owned_state_;
    SpaceLedgerState *state_ = nullptr;
    std::condition_variable cond_;
    std::condition_variable kick_cv_;
    bool kicked_ = false;
    uint64_t episode_starts_ = 0;
    uint64_t episodes_ = 0;
    uint64_t exhausted_seq_ = 0;
    std::chrono::steady_clock::time_point exhausted_at_{};
    bool throttled_ = false;
    std::vector<std::chrono::steady_clock::time_point> admitted_at_;
    bool running_ = false;
};

} // namespace ws
