// SPDX-License-Identifier: GPL-2.0-or-later
//
// The idle folder reaper (folder_shadow.go folderReap / gitClean, project.go
// defaultIdleReapHours) and the daemon's transient-snapshot reaper
// (reaper.go). d49bcce: idle reap defaults to 24 hours and runs in the
// daemon, not in a client. 0 disables it. An overlay folder is not reaped:
// folderTickOne returns before the reaper when Git is nil (7ea5363), and
// overlayFolder.Clean reads the upper.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/audit.hpp"
#include "core/folder_lifecycle.hpp"
#include "core/snapstore.hpp"

namespace ws {

inline constexpr double kDefaultIdleReapHours = 24.0;

/// Absent (nullopt) is 24. A stored 0 is 0 (never).
double idle_reap_hours(std::optional<double> configured);

/// Newest mtime or ctime, nanoseconds since the epoch, of the upper and, when
/// the folder has a repository, of HEAD, index, packed-refs, refs/ and the
/// delivered-pack marker overlayfs-pipeline-delivered in the shadow repository
/// (folderStamp, folder_shadow.go). Overlay: the upper only (the nil-git guard).
std::int64_t folder_stamp(const FolderRecord &record);

/// time.Since(time.Unix(0, stamp)).Hours().
double idle_hours(std::int64_t stamp_ns, std::int64_t now_ns);

struct CleanProof {
    bool clean = false;
    std::string reason;
};

/// gitClean. The first failing clause is the reason, at most five items.
CleanProof git_clean(const FolderRecord &record);

/// overlayFolder.Clean: the upper holds no work (overlay_work).
std::expected<CleanProof, IoError> overlay_clean(const FolderRecord &record);

struct ReapResult {
    std::string text; ///< "removed" or "kept: ..."
};

/// The lines folderReap and folderTickAfter write (folder_shadow.go). A null
/// sink writes nothing, as a test's logger is absent.
///
/// kept_line: "folder reaper: idle folder kept" with folder, then project and
/// owner_uid when with_project (folderReap's lines; folderTickAfter's lease
/// line has neither), then idle_hours, idle_reap_hours, reason, and shadow,
/// the tip Git recorded when the folder has a shadow. The command's record_log
/// writes stderr and the audit session; without one the audit sink records it.
void audit_reap_kept(LifecycleWorld &world, const FolderRecord &record, double idle, double hours,
                     const std::string &reason, bool with_project);

/// reaped_line: "folder reaped" with folder, project, owner_uid, idle_hours,
/// idle_reap_hours, shadow (the tip the clean proof read) and shadow_repo, then
/// proof "clean; no ignored work outside " + the build directories joined by
/// ':'. Go has no line and panics on a nil shadow here, because the clean proof
/// that reaches it read one.
void audit_reaped(AuditRecordSink *sink, const FolderRecord &record, double idle, double hours);

/// folderReap. Stops the mount, asks take_shadow when the folder has a
/// repository, then removes only a clean git folder. Anything else is
/// remounted and kept. folder_tick (folderTickAfter) is what compares idle with
/// the project's hours and calls this only after that choice. idle and hours
/// are the two audit attributes; neither decides anything.
std::expected<ReapResult, IoError> folder_reap(LifecycleWorld &world, FolderRecord record, double idle,
                                               double hours, AuditRecordSink *sink = nullptr);

struct SnapReapResult {
    int walked = 0;
    int removed = 0;
};

/// reaper.reap: remove managed transient snapshots (build-, ckpt-, arch-,
/// rest- plus 32 hex) whose lease file is free. A held or unreadable lease
/// is left. The lease file is state/leases/<key>.lease.
using SnapReapReport = std::function<void(Level, std::string_view, std::vector<Attr>)>;

/// CANCELLED is the daemon shutdown token, checked at exactly Go's observable
/// context checkpoints: before Walk and once before every Remove. A true value
/// stops the pass without a further removal; Walk callbacks are not cancellation
/// points in Go.
std::expected<SnapReapResult, SnapError> reap_abandoned_snapshots(SnapshotStore &store, const Layout &layout,
                                                                  SnapReapReport report = {},
                                                                  const std::atomic<bool> *cancelled = nullptr);

/// startReaper: run once at daemon start, after each request, and every interval.
/// trigger() is non-blocking and coalesces any number of kicks while a run is
/// pending or active, like reaper.go's one-slot channel. REPORT receives the
/// Go logger records for each run. At daemon shutdown abandon() cancels the pass
/// and detaches the thread without waiting, as Go's daemon exits without joining
/// the reaper goroutine; the thread touches only its own copies.
class SnapshotReaper {
public:
    using Report = std::function<void(Level, std::string_view, std::vector<Attr>)>;

    SnapshotReaper(Layout layout, std::chrono::seconds interval, Report report);
    ~SnapshotReaper();
    SnapshotReaper(const SnapshotReaper &) = delete;
    SnapshotReaper &operator=(const SnapshotReaper &) = delete;

    void start();
    void trigger();
    /// The daemon shutdown path cancels a running pass at Go's context checks.
    void cancel();
    /// Detach after cancellation; serve() then returns and process exit ends the
    /// pass, as Go returns without joining its reaper goroutine.
    void abandon();
    void stop();

private:
    void run();

    Layout layout_;
    std::chrono::seconds interval_;
    Report report_;
    std::mutex mu_;
    std::condition_variable wake_;
    std::thread thread_;
    bool kicked_ = false;
    bool stopping_ = false;
    std::atomic<bool> cancelled_{false};
};

} // namespace ws
