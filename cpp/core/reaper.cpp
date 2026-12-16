// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/reaper.hpp"

#include "core/folder_repo.hpp"
#include "core/lock.hpp"
#include "core/path_util.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>

#include <chrono>
#include <filesystem>

#include "sys/stdfs.hpp"

namespace ws {
namespace {

IoError fail(int err, std::string text) { return IoError(err, std::move(text)); }

void note_stamp(const std::string &path, std::int64_t &newest) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        return;
    }
    const std::int64_t mtime = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
    const std::int64_t ctime = static_cast<std::int64_t>(st.st_ctim.tv_sec) * 1000000000LL + st.st_ctim.tv_nsec;
    if (mtime > newest) {
        newest = mtime;
    }
    if (ctime > newest) {
        newest = ctime;
    }
}

void walk_stamp(const std::string &root, std::int64_t &newest) {
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) {
        return;
    }
    note_stamp(root, newest);
    if (!std::filesystem::is_directory(root, ec)) {
        return;
    }
    for (const auto &entry : std::filesystem::recursive_directory_iterator(root, ec)) {
        note_stamp(entry.path().string(), newest);
    }
}

std::vector<std::string> first_n(const std::vector<std::string> &items, std::size_t n) {
    if (items.size() <= n) {
        return items;
    }
    return std::vector<std::string>(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(n));
}

std::string join_semi(const std::vector<std::string> &items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            out += "; ";
        }
        out += items[i];
    }
    return out;
}

std::string join_comma(const std::vector<std::string> &items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            out += ", ";
        }
        out += items[i];
    }
    return out;
}

bool managed_name(std::string_view name) {
    auto prefix_ok = [&](std::string_view prefix) {
        if (!name.starts_with(prefix) || name.size() < prefix.size() + 32) {
            return false;
        }
        for (std::size_t i = 0; i < 32; ++i) {
            const char c = name[prefix.size() + i];
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            if (!hex) {
                return false;
            }
        }
        return true;
    };
    return prefix_ok("build-") || prefix_ok("ckpt-") || prefix_ok("arch-") || prefix_ok("rest-");
}

std::string lease_key(std::string_view name) {
    if (!managed_name(name)) {
        return std::string(name);
    }
    std::size_t hex = 0;
    for (std::string_view prefix : {"build-", "ckpt-", "arch-", "rest-"}) {
        if (name.starts_with(prefix)) {
            hex = prefix.size() + 32;
            break;
        }
    }
    return std::string(name.substr(0, hex));
}

struct LeaseProbe {
    bool held = false;
    ovl::sys::UniqueFd fd;
};

std::expected<LeaseProbe, int> probe_lease(const std::string &path) {
    auto opened = ovl::sys::stdfs::open(path, O_RDWR, 0);
    if (!opened) {
        if (opened.error() == ENOENT) {
            return LeaseProbe{};
        }
        return std::unexpected(opened.error());
    }
    auto locked = lock_within(opened->as_raw_fd(), LockMode::Exclusive, std::chrono::milliseconds{0}, "lease", path);
    if (!locked) {
        if (locked.error().errno_value == ETIMEDOUT) {
            return LeaseProbe{true, {}};
        }
        return std::unexpected(locked.error().errno_value);
    }
    // Keep the descriptor until Remove completes: Go's deferred lease.Close
    // keeps its exclusive flock across that operation.
    return LeaseProbe{false, std::move(*opened)};
}

FolderMountRequest mount_of(const FolderRecord &record) {
    FolderMountRequest request;
    request.id = record.id;
    request.store = record.store;
    request.lowers = record.lowers;
    request.mountpoint = record.mount;
    request.owner_uid = static_cast<int>(record.owner_uid);
    request.owner_gid = static_cast<int>(record.owner_gid);
    request.trash_max_bytes = static_cast<std::uint64_t>(record.trash_max_bytes);
    request.max_upper_bytes = static_cast<std::uint64_t>(record.max_upper_bytes);
    request.build_dirs = record.build_dirs;
    if (record.git) {
        request.git_repo = record.git->repo;
    }
    return request;
}

// folder_shadow.go's two lines. An attribute is present only where Go's
// logger.Info names it; a null sink is a test with no logger.
std::optional<std::string> recorded_shadow(const FolderRecord &record) {
    if (!record.git || !record.git->shadow) {
        return std::nullopt;
    }
    return record.git->shadow->commit;
}

std::string build_dirs_joined(const FolderRecord &record) {
    std::string out;
    for (std::size_t i = 0; i < record.build_dirs.size(); ++i) {
        if (i != 0) {
            out.push_back(':');
        }
        out += record.build_dirs[i];
    }
    return out;
}

// Go's logger.Info writes stderr and the audit log: the command's record_log
// is that single writer, a test's audit sink the only listener it has.
void record_info(LifecycleWorld *world, AuditRecordSink *sink, std::string_view message, std::vector<Attr> attrs) {
    if (world != nullptr && world->record_log) {
        world->record_log(Level::Info, message, attrs);
        return;
    }
    if (sink != nullptr) {
        sink->record(Level::Info, message, std::move(attrs));
    }
}

// Go writes shadow only on the not-clean line (folder_shadow.go:640); the lease
// line (:563) and the waitKeep lines (:604) never carry it.
void write_kept(LifecycleWorld *world, AuditRecordSink *sink, const FolderRecord &record, double idle, double hours,
                const std::string &reason, bool with_project, bool with_shadow = false) {
    if ((sink == nullptr) && (world == nullptr || !world->record_log)) {
        return;
    }
    std::vector<Attr> attrs;
    attrs.push_back(Attr::str("folder", record.id));
    if (with_project) {
        attrs.push_back(Attr::str("project", record.project));
        attrs.push_back(Attr::integer("owner_uid", record.owner_uid));
    }
    attrs.push_back(Attr::floating("idle_hours", idle));
    attrs.push_back(Attr::floating("idle_reap_hours", hours));
    attrs.push_back(Attr::str("reason", reason));
    if (with_shadow) {
        if (const std::optional<std::string> shadow = recorded_shadow(record)) {
            attrs.push_back(Attr::str("shadow", *shadow));
        }
    }
    record_info(world, sink, "folder reaper: idle folder kept", std::move(attrs));
}

void write_reaped(LifecycleWorld *world, AuditRecordSink *sink, const FolderRecord &record, double idle,
                  double hours) {
    if ((sink == nullptr) && (world == nullptr || !world->record_log)) {
        return;
    }
    std::vector<Attr> attrs;
    attrs.push_back(Attr::str("folder", record.id));
    attrs.push_back(Attr::str("project", record.project));
    attrs.push_back(Attr::integer("owner_uid", record.owner_uid));
    attrs.push_back(Attr::floating("idle_hours", idle));
    attrs.push_back(Attr::floating("idle_reap_hours", hours));
    if (const std::optional<std::string> shadow = recorded_shadow(record)) {
        attrs.push_back(Attr::str("shadow", *shadow));
    }
    attrs.push_back(Attr::str("shadow_repo", shadow_repo(record)));
    attrs.push_back(Attr::str("proof", "clean; no ignored work outside " + build_dirs_joined(record)));
    record_info(world, sink, "folder reaped", std::move(attrs));
}

} // namespace

void audit_reap_kept(LifecycleWorld &world, const FolderRecord &record, double idle, double hours,
                     const std::string &reason, bool with_project) {
    write_kept(&world, world.audit, record, idle, hours, reason, with_project);
}

double idle_reap_hours(std::optional<double> configured) {
    if (!configured) {
        return kDefaultIdleReapHours;
    }
    return *configured;
}

std::int64_t folder_stamp(const FolderRecord &record) {
    std::int64_t newest = 0;
    walk_stamp(join_path(record.store, "upper"), newest);
    if (!record.git || record.git->repo.empty()) {
        return newest;
    }
    for (const char *name : {"HEAD", "index", "packed-refs"}) {
        note_stamp(join_path(record.git->repo, name), newest);
    }
    // keepClientPack touches this file so a waiting shadow job is retried
    // (folder_shadow.go folderStamp, ruling F8).
    const std::string shadow = shadow_repo(record);
    if (!shadow.empty()) {
        note_stamp(join_path(shadow, "overlayfs-pipeline-delivered"), newest);
    }
    walk_stamp(join_path(record.git->repo, "refs"), newest);
    return newest;
}

double idle_hours(std::int64_t stamp_ns, std::int64_t now_ns) {
    const double delta = static_cast<double>(now_ns - stamp_ns);
    return delta / (3600.0 * 1000000000.0);
}

CleanProof git_clean(const FolderRecord &record) {
    if (!record.git || !record.git->shadow) {
        return {false, "no shadow is recorded, so nothing shows the folder's state"};
    }
    const FolderShadow &shadow = *record.git->shadow;
    if (!shadow.clean) {
        return {false, "uncommitted changes (index or working tree differ from HEAD, untracked files included)"};
    }
    if (!shadow.git_work.empty()) {
        return {false, "git state that is work: " + join_semi(first_n(shadow.git_work, 5))};
    }
    if (!shadow.ignored_work.empty()) {
        return {false, "ignored files outside the build directories count as work: " +
                           join_comma(first_n(shadow.ignored_work, 5))};
    }
    return {true, {}};
}

CleanProof overlay_clean() {
    return {false, "an overlay folder has no shadow to rebuild its runtime from yet (O4)"};
}

namespace {

std::expected<ReapResult, IoError> folder_reap_impl(LifecycleWorld &world, FolderRecord record, double idle,
                                                   double hours, AuditRecordSink *sink) {
    auto kept = [&](std::string reason, bool with_shadow = false) -> ReapResult {
        write_kept(&world, sink, record, idle, hours, reason, true, with_shadow);
        return ReapResult{"kept: " + reason};
    };
    if (record.git && record.git->waiting && folder_stamp(record) <= record.git->waiting->stamp) {
        return kept("it waits for its next request (ruling F8): " + record.git->waiting->reason);
    }
    if (auto stopped = stop_folder_daemon(record); !stopped) {
        return std::unexpected(stopped.error());
    }
    const bool has_repo = record.git && !record.git->repo.empty();
    if (has_repo) {
        if (!world.take_shadow) {
            auto remounted = start_folder_mount(world.fuse_bin, mount_of(record));
            std::string text = "folder reaper: shadow could not be taken";
            if (!remounted) {
                text += "; and the folder could not be mounted again: " + remounted.error().to_string();
            }
            return std::unexpected(fail(EAGAIN, text));
        }
        auto took = world.take_shadow(record);
        if (!took) {
            auto remounted = start_folder_mount(world.fuse_bin, mount_of(record));
            std::string text = took.error().to_string();
            if (!remounted) {
                text += "; and the folder could not be mounted again: " + remounted.error().to_string();
            }
            return std::unexpected(fail(took.error().errno_value, text));
        }
        if (record.git->waiting) {
            if (auto remounted = start_folder_mount(world.fuse_bin, mount_of(record)); !remounted) {
                return std::unexpected(remounted.error());
            }
            return kept("it waits for its next request (ruling F8): " + record.git->waiting->reason);
        }
    }
    const CleanProof proof = has_repo ? git_clean(record) : overlay_clean();
    if (!proof.clean) {
        if (auto remounted = start_folder_mount(world.fuse_bin, mount_of(record)); !remounted) {
            return std::unexpected(remounted.error());
        }
        return kept(proof.reason, true);
    }
    if (auto removed = finish_remove(world, record); !removed) {
        return std::unexpected(removed.error());
    }
    write_reaped(&world, sink, record, idle, hours);
    return ReapResult{"removed"};
}

} // namespace

std::expected<ReapResult, IoError> folder_reap(LifecycleWorld &world, FolderRecord record, double idle, double hours,
                                               AuditRecordSink *sink) {
    return folder_reap_impl(world, record, idle, hours, sink);
}

std::expected<SnapReapResult, SnapError> reap_abandoned_snapshots(SnapshotStore &store, const Layout &layout,
                                                                  SnapReapReport report, const std::atomic<bool> *cancelled) {
    SnapReapResult result;
    // store.Walk checks ctx.Err once before it reads the metadata. Its callback
    // receives the context but reaper.go does not inspect it there.
    if (cancelled != nullptr && cancelled->load()) {
        return result;
    }
    std::vector<std::string> names;
    auto walked = store.walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        ++result.walked;
        if (managed_name(info.name)) {
            names.push_back(info.name);
        }
        return {};
    });
    if (!walked) {
        return std::unexpected(walked.error());
    }
    const std::string leases = join_path(layout.state, "leases");
    for (const std::string &name : names) {
        const std::string path = join_path(leases, lease_key(name) + ".lease");
        auto probe = probe_lease(path);
        // Go skips both a busy lock and any non-timeout probe error.
        if (!probe || probe->held) {
            continue;
        }
        // store.Remove checks ctx.Err immediately before it takes metadata.lock.
        if (cancelled != nullptr && cancelled->load()) {
            return result;
        }
        auto removed = store.remove(name);
        if (!removed) {
            if (report) {
                report(Level::Warn, "reaper: remove abandoned transient snapshot failed; the next sweep reclaims it",
                       {Attr::str("snapshot", name), Attr::str("error", removed.error().text)});
            }
            continue;
        }
        if (report) {
            report(Level::Info, "reaper: removed abandoned transient snapshot", {Attr::str("snapshot", name)});
        }
        ++result.removed;
        ::unlink(path.c_str());
    }
    return result;
}

SnapshotReaper::SnapshotReaper(Layout layout, std::chrono::seconds interval, Report report)
    : layout_(std::move(layout)), interval_(interval), report_(std::move(report)) {}

SnapshotReaper::~SnapshotReaper() { stop(); }

void SnapshotReaper::start() {
    trigger();
    thread_ = std::thread([this] {
        std::unique_lock lock(mu_);
        auto next_tick = std::chrono::steady_clock::now() + interval_;
        while (!stopping_) {
            // Go's time.Ticker is independent of channel kicks: a request kick
            // must not restart the interval. wait_until keeps that schedule and
            // its false return is the ticker receive that invokes reap().
            wake_.wait_until(lock, next_tick, [this] { return stopping_ || kicked_; });
            if (stopping_) {
                return;
            }
            const bool kicked = kicked_;
            kicked_ = false;
            const auto now = std::chrono::steady_clock::now();
            const bool ticked = now >= next_tick;
            if (ticked) {
                do {
                    next_tick += interval_;
                } while (next_tick <= now);
            }
            lock.unlock();
            run();
            lock.lock();
            // Go's select receives only one ready case. If both ticker and kick
            // were ready, the other remains ready and invokes a second pass.
            if (kicked && ticked) {
                kicked_ = true;
            }
        }
    });
}

void SnapshotReaper::trigger() {
    std::lock_guard lock(mu_);
    kicked_ = true;
    wake_.notify_one();
}

void SnapshotReaper::cancel() { cancelled_.store(true); }

void SnapshotReaper::abandon() {
    cancel();
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
    }
    wake_.notify_one();
    if (thread_.joinable()) {
        thread_.detach();
    }
}

void SnapshotReaper::stop() {
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
        wake_.notify_one();
    }
    // Go's local store observes ctx before Walk and each Remove, never while
    // inside its metadata lock. The token provides those same cancellation
    // points; a syscall already inside the local store still completes.
    cancel();
    if (thread_.joinable()) {
        thread_.join();
    }
}

void SnapshotReaper::run() {
    const auto started = std::chrono::steady_clock::now();
    int walked = 0;
    int removed = 0;
    // The reaper dial waits for the plugin `serve` port: only that port can
    // provide its socket dial, Stat readiness probe, shared boot lock, and
    // cleanup-timeout context. open_meta therefore deliberately does not take
    // open_shared's boot lock.
    auto store = SnapshotStore::open_meta(layout_.root);
    if (!store) {
        report_(Level::Error, "reaper: dial plugin", {Attr::str("error", store.error().text)});
    } else {
        auto reaped = reap_abandoned_snapshots(*store, layout_, report_, &cancelled_);
        if (!reaped) {
            report_(Level::Error, "reaper: list snapshots", {Attr::str("error", reaped.error().text)});
        } else {
            walked = reaped->walked;
            removed = reaped->removed;
        }
    }
    // serve() does not join Go's reaper goroutine. Daemon-context cancellation
    // ends its deferred logger with the process, so no completed-run record is
    // observable after shutdown interrupted this pass.
    if (cancelled_.load()) {
        return;
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    report_(Level::Info, "reaper: run finished",
            {Attr::integer("snapshots", walked), Attr::integer("removed", removed), Attr::floating("seconds", seconds)});
}

} // namespace ws
