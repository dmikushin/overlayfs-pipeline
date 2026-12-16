// SPDX-License-Identifier: GPL-2.0-or-later
//
// The sweep's execution: port of internal/engine/gc.go sweep, pruneLeases,
// pruneFlatLocks and cleanupBackend (each block names the Go lines it
// reproduces) and of the helpers they reach (ops.go lockMaintenance,
// probeLease, lockHolders; publication.go readHead; reserve.go writeReserved;
// snapstore.go Walk, Remove, Cleanup; main.go backend.Remove). The plan itself
// is gc_plan.cpp's (gc_plan_sweep); this file supplies its lease facts from
// the kernel, as gc.go does, and owns the files the plan's leases map holds.
//
// Kill points: the two journalpoints.go exports for this path, in its order
// (daemon-store family): sweep-removed after each removal that succeeded or
// was not found (gc.go:321), prune-lease-removed after each free lease file
// unlinked (gc.go:379). This file adds no other point: the removal loop's
// failures, skips and blocked ancestors, the stamp and the plan are not points
// in Go.

#include "core/gc_sweep.hpp"
#include "core/control_protocol.hpp"
#include "core/lock.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/cancel_context.hpp"
#include "core/gc_plan.hpp"
#include "core/json_go.hpp"
#include "core/journal.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"
#include "core/path_util.hpp"
#include "core/project.hpp"
#include "sys/stdfs.hpp"

namespace ws {

namespace {

using Clock = std::chrono::system_clock;

// lockDir (config.go:229) and leaseDir (config.go:197); maintLock (config.go:231).
std::string lock_dir(const GcSweepConfig &cfg) { return join_path(cfg.state, "locks"); }

// strings.Join(roots, ","), the gc.go:266 `roots` attribute.
std::string join_roots(const std::vector<std::string> &roots) {
    std::string out;
    for (const std::string &root : roots) {
        if (!out.empty()) {
            out.push_back(',');
        }
        out += root;
    }
    return out;
}

std::string lease_dir(const GcSweepConfig &cfg) { return join_path(cfg.state, "leases"); }

// time.Now().Before(stopAt).
bool before(Clock::time_point now, Clock::time_point stop_at) { return now < stop_at; }

// probeLease's answer with its error kept (ops.go:347): a free file is owned
// by the caller, a live holder leaves it unset.
struct LeaseProbe {
    bool held = false;
    std::optional<ovl::sys::UniqueFd> file;
    int err = 0;
};

// A line source for the probes: the kernel's (gc_probe_lease) in production;
// tests answer from facts. A free answer either holds the file (the kernel's)
// or names none (a facts table's), which matters only to pruneLeases.
using LeaseProbeFn = std::function<LeaseProbe(std::string_view path)>;

// The failure of a probe, thrown out of GcWorld::probe, which has no error
// channel (gc_plan.hpp); plan_batch's try turns it back into a refusal.
struct ProbeFailure {
    std::string text;
};

// Go's plan.leases for one key: a file this process holds open (free), no
// file (a live holder, or a probe that found nothing to open).
struct LeaseSlot {
    std::optional<ovl::sys::UniqueFd> file;
};

// One batch's plan: the pure plan plus what the removal loop and pruneLeases
// read from Go's sweepPlan (gc.go:27-40). close releases every lease file, as
// sweepPlan.close (gc.go:34-40).
struct BatchPlan {
    GcPlan plan;
    std::map<std::string, SnapInfo> records;
    std::map<std::string, LeaseSlot> leases;

    void close() { leases.clear(); }
};

struct PlanBatchError {
    std::string text;
    std::vector<GcSweepLog> logs;
};

// The text of a failed store call: SnapError.text, or the errno's.
std::string snap_text(const SnapError &err) {
    return err.text.empty() ? IoError(err.errno_value).to_string() : err.text;
}

// lockFile (ops.go:262-276): mkdir state/locks 0700, open the file (created
// 0600), wait for its exclusive lock with TIMEOUT through lock_verified (the
// inode re-check). An unopenable file is Go's "open <what> lock: <err>".
std::expected<ovl::sys::UniqueFd, IoError> lock_file(const GcSweepConfig &cfg, std::string_view name,
                                                     std::chrono::milliseconds timeout, std::string_view what) {
    if (auto made = mkdir_all_0700(lock_dir(cfg)); !made) {
        return std::unexpected(made.error());
    }
    const std::string path = join_path(lock_dir(cfg), name);
    {
        auto opened = ovl::sys::stdfs::open(path, O_CREAT | O_RDWR, 0600);
        if (!opened) {
            return std::unexpected(IoError{opened.error(), "open " + std::string(what) + " lock: " +
                                                                IoError(opened.error()).to_string()});
        }
    }
    return lock_verified(path, LockMode::Exclusive, timeout, what);
}

// readHead (publication.go:30-43): a missing file is no head; an unreadable
// or a blank one is Go's sentence.
std::expected<std::string, std::string> read_head(const GcSweepConfig &cfg) {
    const std::string path = join_path(cfg.state, "head");
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        if (data.error() == ENOENT) {
            return std::string();
        }
        return std::unexpected("read generation head: " + IoError(data.error()).to_string());
    }
    std::string head = trim_space(*data);
    if (head.empty()) {
        return std::unexpected("generation head file " + path +
                               " is empty; restore it with `restore -head` or remove it to reseed");
    }
    return head;
}

// rootNames (gc.go:45-56): the caller's roots, then config protect, then the
// head.
std::expected<std::vector<std::string>, std::string> root_names(const GcSweepConfig &cfg,
                                                                const std::vector<std::string> &extra) {
    std::vector<std::string> roots = extra;
    roots.insert(roots.end(), cfg.protect.begin(), cfg.protect.end());
    auto head = read_head(cfg);
    if (!head) {
        return std::unexpected(std::move(head.error()));
    }
    if (!head->empty()) {
        roots.push_back(std::move(*head));
    }
    return roots;
}

// strings.CutSuffix(TEXT, SUFFIX): TEXT without SUFFIX, when it ends in it.
std::optional<std::string_view> cut_suffix(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size() || text.substr(text.size() - suffix.size()) != suffix) {
        return std::nullopt;
    }
    return text.substr(0, text.size() - suffix.size());
}

// errors.Join of the collected failures: each message, a newline between.
std::string join_errors(const std::vector<std::string> &failures) {
    std::string out;
    for (const std::string &failure : failures) {
        if (!out.empty()) {
            out.push_back('\n');
        }
        out += failure;
    }
    return out;
}

// folderViews (gc.go:517-538): <state>/folders/*.json whose record parses and
// names a view, view -> id. A record that does not parse is skipped (as Go's
// Unmarshal failure is); one that cannot be READ is the sweep's refusal. The
// glob is "*.json" over the top level directory, which is what Go's
// filepath.Glob finds there.
std::expected<std::map<std::string, std::string>, std::string> folder_views(const GcSweepConfig &cfg) {
    std::map<std::string, std::string> views;
    const std::string dir = folder_state_dir(Layout{cfg.root, cfg.state, cfg.projects, ""});
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (!entries) {
        return views; // no folder state, no record: filepath.Glob answers the same
    }
    for (const auto &entry : *entries) {
        if (!entry.name.ends_with(".json")) {
            continue;
        }
        const std::string path = entry.path;
        auto data = ovl::sys::stdfs::read_to_string(path);
        if (!data) {
            return std::unexpected("sweep roots: read folder record " + path + ": " +
                                   IoError(data.error()).to_string());
        }
        // Unmarshal into {ID string; View string}: a non-string member is
        // Go's type error, i.e. the record is skipped; a missing one is "".
        auto parsed = json::parse(*data);
        if (!parsed || !parsed->is_object()) {
            continue;
        }
        const json::Value *id = parsed->field("id");
        const json::Value *view = parsed->field("view");
        if ((id != nullptr && id->kind() != json::Value::Kind::String) ||
            (view != nullptr && view->kind() != json::Value::Kind::String)) {
            continue;
        }
        const std::string folder_view = view != nullptr ? view->str() : std::string();
        if (folder_view.empty()) {
            continue;
        }
        views[folder_view] = id != nullptr ? id->str() : std::string();
    }
    return views;
}

// planSweep (gc.go:60-207), under the caller's maintenance lock: the walk,
// projectGenerations, folderViews, the lease probes of gc.go:125-162, then
// gc_plan_sweep.
std::expected<BatchPlan, PlanBatchError> plan_batch(SnapshotStore &store, const GcSweepConfig &cfg,
                                                 const std::vector<std::string> &roots, bool everything,
                                                 const LeaseProbeFn &probe) {
    BatchPlan batch;
    auto walked = store.walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        batch.records[info.name] = info;
        return {};
    });
    if (!walked) {
        return std::unexpected(PlanBatchError{"walk snapshots: " + snap_text(walked.error()), {}});
    }

    // gc.go:73: the projects' generations, from the records the walk took.
    OverlayConfig overlay;
    overlay.layout.root = cfg.root;
    overlay.layout.state = cfg.state;
    overlay.layout.projects = cfg.projects;
    auto generations = project_root_generations(overlay, batch.records);
    if (!generations) {
        return std::unexpected(PlanBatchError{std::move(generations.error()), {}});
    }

    // gc.go:132-142. Go records a key in plan.leases when the probe was HELD
    // or OPENED a file; a probe that found no file (pruned since the walk)
    // records nothing, so only this name sees it Free, and nothing is held.
    auto probe_key = [&](std::string_view key) -> GcLeaseFact {
        const std::string k(key);
        if (const auto seen = batch.leases.find(k); seen != batch.leases.end()) {
            return GcLeaseFact{seen->second.file ? GcLease::Free : GcLease::Held};
        }
        const std::string path = join_path(lease_dir(cfg), k + ".lease");
        LeaseProbe probed = probe(path);
        if (probed.err != 0) {
            throw ProbeFailure{"probe lease " + path + ": " + IoError(probed.err).to_string()};
        }
        if (!probed.held && probed.file) {
            batch.leases[k].file = std::move(probed.file);
            return GcLeaseFact{GcLease::Free};
        }
        if (probed.held) {
            batch.leases[k].file = std::nullopt; // nil file = held by a live process
            return GcLeaseFact{GcLease::Held};
        }
        return GcLeaseFact{GcLease::Free};
    };

    auto views = folder_views(cfg);
    if (!views) {
        return std::unexpected(PlanBatchError{std::move(views.error()), {}});
    }

    GcWorld world;
    world.records = batch.records;
    world.generations = std::move(*generations);
    world.views = std::move(*views);
    world.probe = probe_key;
    
    std::vector<GcSweepLog> plan_logs;
    std::expected<GcPlan, std::string> planned = std::unexpected(std::string());
    try {
        planned = gc_plan_sweep(world, roots, everything, &plan_logs);
    } catch (const ProbeFailure &refused) {
        return std::unexpected(PlanBatchError{refused.text, std::move(plan_logs)});
    }
    if (!planned) {
        return std::unexpected(PlanBatchError{std::move(planned.error()), std::move(plan_logs)});
    }
    batch.plan = std::move(*planned);
    return batch;
}

// pruneLeases (gc.go:351-383): each <leases>/<key>.lease whose key no
// remaining record has. A file the plan holds is this sweep's own, unlinked
// under the lock it already has; any other is probed first and skipped unless
// the probe finds it free. HOLD_IN_PROBE is true for the kernel's probe, which
// always opens a free file: a Free answer without one there means the file
// went, so the entry is skipped, never unlinked blind.
int prune_leases(const GcSweepConfig &cfg, const BatchPlan &batch, const LeaseProbeFn &probe, bool hold_in_probe,
                 bool count) {
    auto entries = ovl::sys::stdfs::read_dir(lease_dir(cfg));
    if (!entries) {
        return 0;
    }
    std::set<std::string> live;
    for (const auto &[name, _] : batch.records) {
        live.insert(gc_lease_key(name));
    }
    int removed = 0;
    std::vector<ovl::sys::UniqueFd> probed_files; // Go's deferred probed.Close(), at the end of the prune
    for (const auto &entry : *entries) {
        const auto key = cut_suffix(entry.name, ".lease");
        if (!key || live.count(std::string(*key)) != 0) {
            continue;
        }
        const std::string path = join_path(lease_dir(cfg), entry.name);
        const auto own = batch.leases.find(std::string(*key));
        const bool ours = own != batch.leases.end() && own->second.file.has_value();
        if (!ours) {
            LeaseProbe probed = probe(path);
            if (probed.err != 0 || probed.held) {
                continue;
            }
            if (probed.file) {
                probed_files.push_back(std::move(*probed.file));
            } else if (hold_in_probe) {
                continue; // the kernel's probe always opens a free file; none means none
            }
        }
        if (::unlink(path.c_str()) == 0) {
            ++removed;
            if (count) {
                WS_KILL_POINT("prune-lease-removed");
            }
        }
    }
    // Go's `defer probed.Close()` in a loop: every probe's file stays locked
    // until the prune returns, and is released here.
    return removed;
}

// pruneFlatLocks (gc.go:388-409): state/locks/flat-*.lock files no checkpoint
// holds.
int prune_flat_locks(const GcSweepConfig &cfg, const LeaseProbeFn &probe) {
    auto entries = ovl::sys::stdfs::read_dir(lock_dir(cfg));
    if (!entries) {
        return 0;
    }
    int removed = 0;
    for (const auto &entry : *entries) {
        if (!entry.name.starts_with("flat-") || !entry.name.ends_with(".lock")) {
            continue;
        }
        const std::string path = join_path(lock_dir(cfg), entry.name);
        LeaseProbe probed = probe(path);
        if (probed.err != 0 || probed.held || !probed.file) {
            continue;
        }
        if (::unlink(path.c_str()) == 0) {
            ++removed;
        }
    }
    return removed;
}

// cleanupBackend (gc.go:412-421): the backend's Cleanup, which Go maps a
// not-found to nil (main.go:695-700); this store answers a missing document
// with an empty one, so nothing is mapped.
std::expected<void, std::string> cleanup_backend(SnapshotStore &store) {
    auto cleaned = store.cleanup();
    if (!cleaned) {
        return std::unexpected("backend cleanup: " + snap_text(cleaned.error()));
    }
    return {};
}

// backend.Remove (main.go:675-686): the mounts of KEY are resolved first so
// the workdirs of an ACTIVE snapshot are restored for their owner (Go's
// restoreWorkdirs), and only then the store's Remove; a mounts failure alone
// does not stop the Remove. This store keeps no per-snapshot workdir the
// engine owns, so resolving them is all that is ported.
std::expected<void, SnapError> backend_remove(SnapshotStore &store, std::string_view key) {
    (void)store.mounts(key);
    return store.remove(key);
}

} // namespace

// ---------------------------------------------------------------------------

std::string gc_sweep_lease_path(const GcSweepConfig &cfg, std::string_view name) {
    return join_path(lease_dir(cfg), gc_lease_key(name) + ".lease");
}

std::expected<ovl::sys::UniqueFd, IoError> gc_lock_maintenance(const GcSweepConfig &cfg,
                                                               std::chrono::milliseconds lock_timeout) {
    // lockMaintenance (ops.go:252-259): the gate in the same mode, then the
    // maintenance lock; the gate is released once the lock is held, so no new
    // shared holder passes while this one waits.
    auto gate = lock_file(cfg, "maintenance.gate", lock_timeout, "maintenance gate");
    if (!gate) {
        return std::unexpected(gate.error());
    }
    return lock_file(cfg, "maintenance.lock", lock_timeout, "maintenance");
}

GcLeaseProbe gc_probe_lease(std::string_view path, bool keep) {
    GcLeaseProbe out;
    auto opened = ovl::sys::stdfs::open(path, O_RDWR | O_CLOEXEC, 0);
    if (!opened) {
        if (opened.error() != ENOENT) {
            out.err = opened.error();
        }
        return out; // errors.Is(err, os.ErrNotExist): false, nil, nil
    }
    if (::flock(opened->as_raw_fd(), LOCK_EX | LOCK_NB) != 0) {
        const int lock_errno = errno;
        if (lock_errno == EWOULDBLOCK) {
            out.held = true;
            return out;
        }
        out.err = lock_errno;
        return out;
    }
    if (keep) {
        out.fd = std::move(*opened);
    }
    return out;
}

std::expected<void, IoError> gc_write_reserved(const GcSweepConfig &cfg, std::string_view path,
                                               std::string_view data) {
    // reserve.go:61-103 writes through a spare when one fits and falls back to
    // writeAtomic. This tree has no spare pool (fillReserve, reserveDir are
    // not ported), so every call takes the fallback; the bytes the stamp
    // holds are the same either way.
    (void)cfg;
    return atomic_write(path, data);
}

std::string gc_stamp_bytes(int pid) { return std::to_string(pid) + "\n"; }

int gc_stamp_pid() { return static_cast<int>(::getpid()); }

std::vector<std::string> gc_sweep_kill_points() {
    return {"sweep-removed", "prune-lease-removed", "remove-snapshot-removed"};
}

namespace {

// The probe the production sweep runs: probeLease (ops.go:347-363), keeping
// the file of a free lease.
LeaseProbe kernel_probe(std::string_view path) {
    GcLeaseProbe kernel = gc_probe_lease(path, true);
    LeaseProbe out;
    out.held = kernel.held;
    out.err = kernel.err;
    if (kernel.fd.is_valid()) {
        out.file = std::move(kernel.fd);
    }
    return out;
}

std::expected<GcSweepResult, IoError>
sweep_impl(const GcSweepConfig &cfg, std::vector<std::string> extra_roots, bool apply, bool everything,
           Clock::time_point stop_at, int sweep_timeout_seconds, std::chrono::milliseconds lock_timeout,
           const LeaseProbeFn &probe, bool hold_in_prune_probe, const CancelContext *ctx) {
    GcSweepResult result;
    // A refusal carries the records the sweep made before it (Go's sweep logs
    // from inside, then returns its errors): the caller writes them ahead of
    // the error record, so a sweep refused at its bound still logs
    // "sweep planned" and "sweep stopped at its bound".
    auto refuse = [&result](IoError error) -> std::expected<GcSweepResult, IoError> {
        error.logs = result.logs;
        return std::unexpected(std::move(error));
    };
    std::vector<std::string> failures;
    std::set<std::string> skip; // failed or now in use: not tried again by this sweep
    auto store = SnapshotStore::open_meta(cfg.root);
    if (!store) {
        return std::unexpected(IoError{0, "open the snapshot store " + cfg.root + ": " + snap_text(store.error())});
    }
    const std::string stamp_path = join_path(cfg.state, "maintenance.stamp");

    for (int batch_no = 0;; ++batch_no) {
        if (batch_no > 0) {
            std::this_thread::sleep_for(kSweepYield);
        }
        // gc.go:250-263: the maintenance lock, rootNames and the plan under it.
        auto lock = gc_lock_maintenance(cfg, lock_timeout);
        if (!lock) {
            return refuse(lock.error());
        }
        auto roots = root_names(cfg, extra_roots);
        if (!roots) {
            return refuse(IoError{0, std::move(roots.error())});
        }
        auto planned = plan_batch(*store, cfg, *roots, everything, probe);
        if (!planned) {
            result.logs.insert(result.logs.end(), planned.error().logs.begin(), planned.error().logs.end());
            return refuse(IoError{0, std::move(planned.error().text)});
        }
        BatchPlan plan = std::move(*planned);
        result.logs.insert(result.logs.end(), plan.plan.logs.begin(), plan.plan.logs.end());

        // gc.go:264-272: the first batch counts the plan and shows its names
        // (sweep's show callback, main.go:540-544); without apply the sweep
        // ends here.
        if (batch_no == 0) {
            result.first_order = plan.plan.order;
            result.kept = static_cast<int>(plan.plan.keep.size());
            result.eligible = static_cast<int>(plan.plan.order.size());
            // gc.go:266: the plan is counted and logged once, with the roots it
            // was made from (shown after, by the caller, as sweep's show does).
            result.roots = *roots;
            result.logs.push_back(GcSweepLog{
                "INFO",
                "sweep planned",
                {GcSweepAttr::str("roots", join_roots(*roots)),
                 GcSweepAttr::integer("kept", result.kept),
                 GcSweepAttr::integer("eligible", result.eligible),
                 GcSweepAttr::boolean("apply", apply)}});
        }
        if (!apply) {
            plan.close();
            break;
        }

        // gc.go:278-324.
        const Clock::time_point batch_end = Clock::now() + kSweepBatch;
        std::set<std::string> blocked;
        int removed_now = 0;
        int left = 0;
        for (const std::string &name : plan.plan.order) {
            const SnapInfo info = plan.records.at(name);
            if (blocked.count(name) != 0 || skip.count(name) != 0) {
                blocked.insert(info.parent);
                continue;
            }
            if (removed_now > 0 && Clock::now() > batch_end) {
                ++left;
                continue; // the next batch, after builds waiting for the lock
            }
            SnapError err;
            bool failed = false;
            if ((ctx == nullptr || !ctx->done()) && before(Clock::now(), stop_at)) {
                auto removed = backend_remove(*store, name);
                if (!removed) {
                    err = removed.error();
                    failed = true;
                }
            }
            // gc.go:295-306: past the bound, or with the context ended (a
            // removal cut by either), the sweep stops, writes the stamp
            // anyway (it did work) and refuses. The backend's Remove is local
            // here and never yields context.DeadlineExceeded or Canceled.
            if ((ctx != nullptr && ctx->done()) || !before(Clock::now(), stop_at)) {
                result.left = static_cast<int>(plan.plan.order.size()) - removed_now - static_cast<int>(skip.size());
                plan.close();
                // gc.go:300: the record before the refusal, with the stamp.
                result.logs.push_back(GcSweepLog{
                    "WARN",
                    "sweep stopped at its bound",
                    {GcSweepAttr::integer("sweep_timeout_seconds", sweep_timeout_seconds),
                     GcSweepAttr::integer("removed", result.removed), GcSweepAttr::integer("left", result.left)}});
                (void)gc_write_reserved(cfg, stamp_path, gc_stamp_bytes(gc_stamp_pid()));
                return refuse(IoError{0, "sweep stopped after sweep_timeout_seconds=" +
                                             std::to_string(sweep_timeout_seconds) + ": removed " +
                                             std::to_string(result.removed) + ", left " +
                                             std::to_string(result.left) + " eligible snapshots for the next sweep"});
            }
            if (failed && err.is_failed_precondition()) {
                // gc.go:307-311: a record that gained a child since the plan.
                result.logs.push_back(
                    GcSweepLog{"INFO", "sweep keeps a snapshot that gained a child since the plan",
                               {GcSweepAttr::str("snapshot", name), GcSweepAttr::str("error", snap_text(err))}});
                skip.insert(name);
                blocked.insert(info.parent);
                continue;
            }
            if (failed && !err.is_not_found()) {
                // gc.go:312-318: the ancestors are skipped, the rest proceeds.
                result.logs.push_back(GcSweepLog{"ERROR", "sweep removal failed; ancestors skipped",
                                                 {GcSweepAttr::str("snapshot", name),
                                                  GcSweepAttr::str("kind", std::string(snap_kind_label(info.kind))),
                                                  GcSweepAttr::str("error", snap_text(err))}});
                failures.push_back("remove " + name + ": " + snap_text(err));
                skip.insert(name);
                blocked.insert(info.parent);
                ++result.failed;
                continue;
            }
            ++result.removed;
            ++removed_now;
            WS_KILL_POINT("sweep-removed");
            plan.records.erase(name);
            // gc.go:323, after the kill point: one record per removal.
            result.logs.push_back(GcSweepLog{"INFO",
                                             "snapshot removed",
                                             {GcSweepAttr::str("snapshot", name),
                                              GcSweepAttr::str("kind", std::string(snap_kind_label(info.kind))),
                                              GcSweepAttr::str("parent", info.parent)}});
        }
        if (left > 0) {
            plan.close();
            continue;
        }
        // gc.go:330-342: the batch finished its order.
        result.leases_removed = prune_leases(cfg, plan, probe, hold_in_prune_probe, true);
        plan.close();
        if (const int flat = prune_flat_locks(cfg, probe); flat > 0) {
            // gc.go:332-334: logged only when something was removed.
            result.logs.push_back(
                GcSweepLog{"INFO", "free checkpoint locks removed", {GcSweepAttr::integer("count", flat)}});
        }
        if (auto cleaned = cleanup_backend(*store); !cleaned) {
            failures.push_back(std::move(cleaned.error()));
        }
        if (auto stamped = gc_write_reserved(cfg, stamp_path, gc_stamp_bytes(gc_stamp_pid())); !stamped) {
            failures.push_back("record maintenance stamp: " + stamped.error().to_string());
        }
        break;
    }
    // gc.go:347, after reclaimOverlayArchives (gc.go:344-346, its caller's and
    // not run here): the last record of every sweep, refused or not.
    result.logs.push_back(GcSweepLog{
        "INFO",
        "sweep finished",
        {GcSweepAttr::integer("kept", result.kept), GcSweepAttr::integer("eligible", result.eligible),
         GcSweepAttr::integer("removed", result.removed), GcSweepAttr::integer("failed", result.failed),
         GcSweepAttr::integer("leases_removed", result.leases_removed), GcSweepAttr::boolean("apply", apply)}});
    if (!failures.empty()) {
        return refuse(IoError{0, join_errors(failures)});
    }
    return result;
}

} // namespace

std::expected<GcSweepResult, IoError> gc_sweep(const GcSweepConfig &cfg, std::vector<std::string> extra_roots,
                                               bool apply, bool everything, Clock::time_point stop_at,
                                               int sweep_timeout_seconds,
                                               std::chrono::milliseconds lock_timeout, const CancelContext *ctx) {
    return sweep_impl(cfg, std::move(extra_roots), apply, everything, stop_at, sweep_timeout_seconds, lock_timeout,
                      kernel_probe, true, ctx);
}

std::expected<GcRemoveResult, IoError> gc_safe_remove(const GcSweepConfig &cfg, std::string_view name, bool apply,
                                                      std::chrono::milliseconds lock_timeout) {
    auto lock = gc_lock_maintenance(cfg, lock_timeout);
    if (!lock) {
        return std::unexpected(lock.error());
    }
    auto store = SnapshotStore::open_meta(cfg.root);
    if (!store) {
        return std::unexpected(IoError{0, "open the snapshot store " + cfg.root + ": " + snap_text(store.error())});
    }
    std::map<std::string, SnapInfo> records;
    auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        records[info.name] = info;
        return {};
    });
    if (!walked) {
        return std::unexpected(IoError{0, "walk snapshots: " + snap_text(walked.error())});
    }
    const auto found = records.find(std::string(name));
    if (found == records.end()) {
        return std::unexpected(IoError{0, "remove: snapshot " + go_quote(name) + " does not exist"});
    }
    const SnapInfo info = found->second;
    if (info.kind != SnapKind::Committed) {
        return std::unexpected(IoError{0, "remove refuses non-committed snapshot " + go_quote(name) + " (" +
                                         std::string(snap_kind_label(info.kind)) +
                                         "); abandoned transients are reclaimed by sweep"});
    }
    auto roots = root_names(cfg, {});
    if (!roots) {
        return std::unexpected(IoError{0, std::move(roots.error())});
    }
    OverlayConfig overlay;
    overlay.layout.root = cfg.root;
    overlay.layout.state = cfg.state;
    overlay.layout.projects = cfg.projects;
    auto generations = project_root_generations(overlay, records);
    if (!generations) {
        return std::unexpected(IoError{0, std::move(generations.error())});
    }
    roots->insert(roots->end(), generations->begin(), generations->end());
    for (const std::string &root : *roots) {
        if (name == root || name == gc_resolve_root(records, root)) {
            return std::unexpected(IoError{0, "remove refuses " + go_quote(name) + ": it is protected root " +
                                             go_quote(root) +
                                             " (head, config protect, named root or project generation)"});
        }
    }
    for (const auto &[other_name, other] : records) {
        if (other.parent == name) {
            return std::unexpected(IoError{0, "remove refuses " + go_quote(name) + ": it is the parent of " +
                                             go_quote(other_name) + "; remove leaves first or use sweep"});
        }
    }
    const std::string path = gc_sweep_lease_path(cfg, name);
    GcLeaseProbe lease = gc_probe_lease(path, true);
    if (lease.err != 0) {
        return std::unexpected(IoError{lease.err});
    }
    if (lease.held) {
        auto opened = ovl::sys::stdfs::open(path, O_RDONLY | O_CLOEXEC, 0);
        const Holders holders = opened ? lock_holders(opened->as_raw_fd()) : Holders{"", "unknown"};
        const std::string listed = !holders.why.empty() ? holders.why : (holders.pids.empty() ? "unknown" : holders.pids);
        return std::unexpected(IoError{0, "remove refuses " + go_quote(name) + ": lease " + path +
                                         " is held by pids " + listed});
    }
    if (!apply) {
        return GcRemoveResult{std::string(name), info.parent, false};
    }
    auto removed = backend_remove(*store, name);
    if (!removed) {
        return std::unexpected(IoError{0, "remove snapshot " + go_quote(name) + ": " + snap_text(removed.error())});
    }
    WS_KILL_POINT("remove-snapshot-removed");
    if (lease.fd.is_valid()) {
        (void)::unlink(path.c_str());
    }
    return GcRemoveResult{std::string(name), info.parent, true};
}

std::expected<void, IoError> gc_cleanup_backend(const GcSweepConfig &cfg) {
    auto store = SnapshotStore::open_meta(cfg.root);
    if (!store) {
        return std::unexpected(IoError{0, "open the snapshot store " + cfg.root + ": " + snap_text(store.error())});
    }
    if (auto cleaned = cleanup_backend(*store); !cleaned) {
        return std::unexpected(IoError{0, std::move(cleaned.error())});
    }
    return {};
}

std::expected<GcSweepResult, IoError>
gc_sweep_with_facts(const GcSweepConfig &cfg, std::vector<std::string> extra_roots, bool apply, bool everything,
                    Clock::time_point stop_at, int sweep_timeout_seconds, std::chrono::milliseconds lock_timeout,
                    const std::map<std::string, GcLeaseFact> &facts, const CancelContext *ctx) {
    return sweep_impl(
        cfg, std::move(extra_roots), apply, everything, stop_at, sweep_timeout_seconds, lock_timeout,
        [&facts](std::string_view path) {
            // A path the table does not name is a lease that does not exist.
            LeaseProbe out;
            const auto fact = facts.find(std::string(path));
            if (fact != facts.end() && fact->second.state == GcLease::Held) {
                out.held = true;
            }
            return out;
        },
        false, ctx);
}

std::optional<int> gc_sweep_timeout_seconds(std::string_view refusal) {
    constexpr std::string_view prefix = "sweep stopped after sweep_timeout_seconds=";
    constexpr std::string_view suffix = ": removed ";
    if (!refusal.starts_with(prefix)) {
        return std::nullopt;
    }
    const std::string_view rest = refusal.substr(prefix.size());
    const std::size_t colon = rest.find(suffix);
    if (colon == 0 || colon == std::string_view::npos) {
        return std::nullopt;
    }
    int seconds = 0;
    for (char c : rest.substr(0, colon)) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        seconds = seconds * 10 + (c - '0');
    }
    return seconds;
}

} // namespace ws
