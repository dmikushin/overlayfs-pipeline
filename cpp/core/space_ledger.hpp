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

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/json_go.hpp"

namespace ws {

/// fuseConfPath (spaceloop.go:815), named by the mount_max sentence.
inline constexpr std::string_view kFuseConfPath = "/etc/fuse.conf";

// ENGINE-GOALS.md "Constants" (spaceloop.go:45-54). The durations and the
// resume rate belong to the loop and are not here.
inline constexpr uint64_t kLowBytesCap = uint64_t{16} << 30;
inline constexpr uint64_t kLowInodesCap = 1'000'000;
inline constexpr double kPsiMemoryShort = 20.0; // PSI memory some avg10, percent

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

/// The ledger's state the decision functions read: the live and queued jobs
/// of spaceLedger (spaceloop.go:181). The goroutine plumbing (mu, cond,
/// trigger, running, throttle) and the hooks (measure, warm, devOf, steps,
/// consumers) are not part of this port.
struct SpaceLedgerState {
    SpaceSample sample;
    std::vector<SpaceJob> live;  // Go: map[uint64]*spaceJob, unordered
    std::vector<SpaceJob> queue; // Go: []*spaceJob, admission order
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

/// One step of Go's reclaim episode (spaceloop.go:175 reclaimStep).
struct SpaceReclaimStep {
    std::string name;
    std::function<void()> run;
};

/// The hooks Go's spaceLedger carries for admission (spaceloop.go:181-205):
/// the sampler, device/warm/ceiling/folder-cap lookups, reclaim steps, the
/// consumers sentence and publish. Empty hooks are Go's nil hooks.
struct SpaceAdmissionHooks {
    std::function<SpaceSample()> measure;
    std::function<uint64_t(std::string_view kind, std::string_view project)> dev_of;
    std::function<uint64_t(std::string_view kind, std::string_view project)> warm;
    std::function<std::optional<std::pair<uint64_t, std::string>>(std::string_view kind,
                                                                  std::string_view project)>
        ceiling;
    std::function<std::optional<uint64_t>(std::string_view project)> folder_cap;
    std::vector<SpaceReclaimStep> steps;
    std::function<std::string(const FsView &view, bool inodes)> consumers;
    std::function<void(const SpaceLedgerState &state, std::string_view at, bool running, uint64_t episodes)> publish;
    std::string state_path;
    std::string delegation = "ok";
};

/// Go's spaceLedger admission and booking (spaceloop.go:436-525, episode
/// 668-698, observe 654-661). The caller serializes access; admit runs a
/// reclaim episode inline when a job does not fit, so the outcome is Go's
/// asynchronous loop without the goroutines.
class SpaceAdmissionLedger {
  public:
    explicit SpaceAdmissionLedger(SpaceAdmissionHooks hooks);

    std::expected<SpaceJob, IoError> admit(std::string_view kind, std::string_view project,
                                           std::string_view key);
    void folder_created(uint64_t id, bool ok);
    void drop_folder(std::string_view id);
    void book_folder(std::string_view project, std::string_view id, uint64_t cap);
    void observe(SpaceSample sample);
    void episode();

    SpaceLedgerState &state() { return state_; }
    const SpaceLedgerState &state() const { return state_; }
    uint64_t episodes() const { return episodes_; }
    uint64_t episode_starts() const { return episode_starts_; }

  private:
    void dequeue(uint64_t id);
    void publish();

    SpaceAdmissionHooks hooks_;
    SpaceLedgerState state_;
    uint64_t next_id_ = 0;
    uint64_t episode_starts_ = 0;
    uint64_t episodes_ = 0;
    uint64_t exhausted_seq_ = 0;
    bool running_ = false;
};

/// Go's flagPairs for a checked request (spaceloop.go:241-260): "-flag
/// value" pairs up to "--", with the schema's bool flag -json taking no
/// value. Only the folder request schema is needed by admissionKind.
std::map<std::string, std::string> space_request_flag_pairs(const std::vector<std::string> &argv);

/// Go's admissionKind (spaceloop.go:230-239): a folder create books "folder".
std::string space_admission_kind(const std::vector<std::string> &argv);

/// The reason reservationCeiling reports (spaceloop.go:290).
inline constexpr std::string_view kReservationCeilingReason = "25% of MemTotal";

/// reservationCeiling (spaceloop.go:289): 25 % of MemTotal, with the reason.
std::pair<uint64_t, std::string> reservation_ceiling(uint64_t mem_total);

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

} // namespace ws
