// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/overlay_snapshot.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>

#include "core/folder_fuse.hpp"
#include "core/folder_overlay.hpp"
#include "core/folder_rechain.hpp"
#include "core/folder_shadow.hpp"
#include "core/killpoint.hpp"
#include "core/path_util.hpp"
#include "core/sha256.hpp"
#include "core/sysx.hpp"
#include "core/walk_dir.hpp"
#include "sys/xattr.hpp"

namespace ws {
namespace {

constexpr std::string_view kWhiteoutPrefix = ".wh.";
constexpr std::string_view kOpaqueSentinel = ".wh..wh..opq";

std::string upper_of(const FolderRecord &record) { return join_path(record.store, "upper"); }
std::string scratch_of(const FolderRecord &record) { return join_path(record.store, "scratch"); }
std::string control_socket(const FolderRecord &record) { return join_path(record.store, "control.sock"); }

std::unexpected<IoError> fail(int err, std::string text) { return std::unexpected(IoError(err, std::move(text))); }

/// fmt.Errorf(PREFIX + "%w", ERROR): the text and what the caller classifies by.
std::unexpected<IoError> wrap(const std::string &prefix, const IoError &error) {
    IoError out = error;
    out.text = prefix + go_error_text(error);
    return std::unexpected(std::move(out));
}

std::unexpected<IoError> path_error(const char *op, const std::string &path, int err) {
    return fail(err, go_path_error(op, path, err));
}

/// os.Stat(PATH) == nil.
bool exists(const std::string &path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

std::string dir_of(const std::string &path) { return std::filesystem::path(path).parent_path().string(); }
std::string base_of(const std::string &path) { return std::filesystem::path(path).filename().string(); }

/// time.Now().UTC().Format(time.RFC3339), or RFC3339Nano with its trailing
/// zeros cut.
std::string utc_now(bool nano) {
    const sysx::Realtime now = sysx::realtime_clock();
    const std::time_t sec = static_cast<std::time_t>(now.sec);
    struct tm tm {};
    ::gmtime_r(&sec, &tm);
    char buf[64];
    std::string out(buf, std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S", &tm));
    if (nano && now.nsec != 0) {
        const int n = std::snprintf(buf, sizeof buf, ".%09" PRId64, static_cast<int64_t>(now.nsec));
        out.append(buf, static_cast<std::size_t>(n));
        out.erase(out.find_last_not_of('0') + 1);
    }
    return out + "Z";
}

int64_t nanos(const struct timespec &t) { return static_cast<int64_t>(t.tv_sec) * 1000000000LL + t.tv_nsec; }

std::string octal(uint32_t value) {
    char buf[16];
    return std::string(buf, static_cast<std::size_t>(std::snprintf(buf, sizeof buf, "%o", value)));
}

/// os.RemoveAll. The entry an error names is the one that could not go.
std::expected<void, IoError> remove_all(const std::string &path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return {};
        }
        return path_error("unlinkat", path, errno);
    }
    if (!S_ISDIR(st.st_mode)) {
        if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
            return path_error("unlinkat", path, errno);
        }
        return {};
    }
    auto names = read_names(path);
    if (!names) {
        return path_error("openfdat", path, names.error());
    }
    for (const std::string &name : *names) {
        if (auto removed = remove_all(join_path(path, name)); !removed) {
            return removed;
        }
    }
    if (::rmdir(path.c_str()) != 0 && errno != ENOENT) {
        return path_error("unlinkat", path, errno);
    }
    return {};
}

std::expected<void, IoError> mkdir_ok(const std::string &path) {
    if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) {
        return path_error("mkdir", path, errno);
    }
    return {};
}

uint64_t uint_field(const json::Value &obj, std::string_view key) {
    const json::Value *v = obj.field(key);
    return v != nullptr && v->kind() == json::Value::Kind::Int ? std::strtoull(v->number_text().c_str(), nullptr, 10) : 0;
}

bool bool_field(const json::Value &obj, std::string_view key) {
    const json::Value *v = obj.field(key);
    return v != nullptr && v->kind() == json::Value::Kind::Bool && v->boolean();
}

/// strconv.Atoi of a snapshot's name.
std::expected<int64_t, IoError> snapshot_number(const std::string &name) {
    std::string_view digits(name);
    const bool negative = digits.starts_with('-');
    if (negative || digits.starts_with('+')) {
        digits.remove_prefix(1);
    }
    if (digits.empty() || digits.find_first_not_of("0123456789") != std::string_view::npos) {
        return fail(EINVAL, "strconv.Atoi: parsing " + go_quote(name) + ": invalid syntax");
    }
    errno = 0;
    const int64_t value = std::strtoll(name.c_str(), nullptr, 10);
    if (errno == ERANGE) {
        return fail(ERANGE, "strconv.Atoi: parsing " + go_quote(name) + ": value out of range");
    }
    return value;
}

/// lowerLayerOf: the lower that shows REL when the upper hides nothing.
/// dirWithoutWork: see Go.
std::expected<bool, IoError> dir_without_work(const FolderRecord &record, const std::string &rel,
                                              const struct stat &st) {
    auto low = lower_layer_of(record.lowers, rel);
    if (!low) {
        return std::unexpected(low.error());
    }
    if (low->empty()) {
        return std::ranges::any_of(record.build_dirs,
                                   [&](const std::string &b) { return b.starts_with(rel + "/"); });
    }
    auto lower = lstat_no_follow(*low, rel);
    if (!lower) {
        return std::unexpected(lower.error());
    }
    if (lower->st_mode != st.st_mode) {
        return false;
    }
    const std::string path = join_path(upper_of(record), rel);
    std::vector<uint8_t> names(64 << 10); // XATTR_LIST_MAX
    auto got = ovl::sys::llistxattr(path, names);
    if (!got) {
        return fail(got.error().err, go_errno_text(got.error().err));
    }
    for (std::size_t at = 0; at < *got;) {
        const std::string_view name(reinterpret_cast<const char *>(names.data()) + at);
        at += name.size() + 1;
        if (!name.empty() && !name.starts_with("user.fuseoverlayfs.") && !name.starts_with("user.overlay.") &&
            !name.starts_with("trusted.overlay.")) {
            return false;
        }
    }
    auto opaque = overlay_dir_opaque(path);
    if (!opaque) {
        return std::unexpected(opaque.error());
    }
    return !*opaque;
}

std::expected<void, IoError> mount_folder(LifecycleWorld &world, const FolderRecord &record) {
    std::string self = world.self_path;
    if (self.empty()) {
        std::error_code ec;
        self = std::filesystem::canonical("/proc/self/exe", ec).string();
        if (ec) {
            return fail(ec.value(), go_path_error("readlink", "/proc/self/exe", ec.value()));
        }
    }
    return start_folder_mount_units(world.layout, record, world.config_path, self);
}

std::expected<void, IoError> new_overlay_snapshot(LifecycleWorld &world, FolderRecord &record) {
    auto before = overlay_upper_state(upper_of(record));
    if (!before) {
        return wrap("folder " + record.id + ": read its upper: ", before.error());
    }
    if (record.snapshot && record.snapshot->state == before->full) {
        if (record.pending && record.pending->op == "snapshot") {
            // Of a killed job; what it left on the disk goes with the next one.
            record.pending.reset();
            return save_folder(world.layout, record);
        }
        return {};
    }
    const std::optional<FolderSnapshot> old = record.snapshot;
    int64_t n = 0;
    if (old) {
        auto number = snapshot_number(base_of(old->dir));
        if (!number) {
            return wrap("folder " + record.id + ": its record names the snapshot " + old->dir +
                            ", which is not one of the engine's: ",
                        number.error());
        }
        n = *number;
    }
    const std::string dir = join_path(overlay_snapshots_dir(world, record), std::to_string(n + 1));
    const std::string taken = utc_now(true);
    FolderPending pending;
    pending.op = "snapshot";
    pending.dir = dir;
    auto report = folder_job_report(world, record, pending);
    record.pending.reset();
    if (!report) {
        return std::unexpected(report.error());
    }
    FolderSnapshot taken_now;
    taken_now.dir = dir;
    taken_now.taken = taken;
    // The upper as the snapshot holds it: the state read before, with the
    // ctimes the copy itself changed. When anything else moved, the state
    // before stays recorded, and the next pass takes another snapshot.
    taken_now.state = before->full;
    if (auto after = overlay_upper_state(upper_of(record)); after && after->loose == before->loose) {
        taken_now.state = after->full;
    }
    if (report->is_object()) {
        taken_now.entries = uint_field(*report, "entries");
        taken_now.copied_bytes = uint_field(*report, "copied_bytes");
        taken_now.reflinked_bytes = uint_field(*report, "reflinked_bytes");
        taken_now.paused_us = static_cast<int64_t>(uint_field(*report, "paused_us"));
        taken_now.mapped_flushed = bool_field(*report, "mapped_flushed");
        if (const json::Value *sockets = report->field("sockets"); sockets != nullptr && sockets->is_array()) {
            for (const json::Value &s : sockets->array()) {
                taken_now.sockets.push_back(s.kind() == json::Value::Kind::String ? s.str() : std::string());
            }
        }
    }
    record.snapshot = taken_now;
    if (auto saved = save_folder(world.layout, record); !saved) {
        return saved;
    }
    if (old && old->dir != dir) {
        if (auto removed = remove_client_tree(old->dir); !removed) {
            folder_record_attrs(world, Level::Warn,
                                "folder snapshot: the previous one was not removed; the next snapshot job retries",
                                {Attr::str("folder", record.id), Attr::str("dir", old->dir),
                                 Attr::str("error", go_error_text(removed.error()))});
        }
    }
    if (!taken_now.mapped_flushed) {
        folder_record_attrs(world, Level::Warn,
                            "folder snapshot may lack stores into shared mappings: the kernel did not write them back in time",
                            {Attr::str("folder", record.id), Attr::str("project", record.project), Attr::str("dir", dir)});
    }
    folder_record_attrs(
        world, Level::Info, "folder snapshot taken",
        {Attr::str("folder", record.id), Attr::str("project", record.project), Attr::str("dir", dir),
         Attr::uinteger("entries", taken_now.entries), Attr::uinteger("copied_bytes", taken_now.copied_bytes),
         Attr::uinteger("reflinked_bytes", taken_now.reflinked_bytes), Attr::integer("paused_us", taken_now.paused_us),
         Attr::integer("total_us", static_cast<int64_t>(uint_field(*report, "total_us"))),
         Attr::integer("sockets", static_cast<int64_t>(taken_now.sockets.size()))});
    return {};
}

/// usableSnapshot: the recorded snapshot's directory, or why there is none.
std::expected<std::string, std::string> usable_snapshot(const FolderRecord &record) {
    if (!record.snapshot) {
        return std::unexpected("no snapshot of its upper was taken before the loss");
    }
    struct stat st {};
    if (::stat(record.snapshot->dir.c_str(), &st) != 0) {
        return std::unexpected("the snapshot of its upper cannot be read: " +
                               go_path_error("stat", record.snapshot->dir, errno));
    }
    return record.snapshot->dir;
}

} // namespace

std::string go_error_text(const IoError &error) {
    return error.text.empty() ? go_errno_text(error.errno_value) : error.text;
}

std::expected<OverlayUpperState, IoError> overlay_upper_state(const std::string &upper) {
    Sha256 loose, full;
    const auto put = [](Sha256 &h, const std::string &line) {
        sha256_update(h, reinterpret_cast<const uint8_t *>(line.data()), line.size());
    };
    const auto both = [&](const std::string &line) {
        put(loose, line);
        put(full, line);
    };
    auto walked = walk_dir(upper, [&](const WalkEntry &e) -> std::expected<Walk, IoError> {
        if (e.error != nullptr) {
            if (e.path == upper) {
                return std::unexpected(*e.error);
            }
            // A directory of mode 000, or an entry gone since it was listed.
            both(go_quote(e.path) + " unread\n");
            return Walk::Continue;
        }
        struct stat st {};
        if (::lstat(e.path.c_str(), &st) != 0) {
            both(go_quote(e.path) + " gone\n");
            return Walk::Continue;
        }
        both(go_quote(e.path) + " " + std::to_string(st.st_ino) + " " + octal(st.st_mode) + " " +
             std::to_string(st.st_nlink) + " " + std::to_string(st.st_rdev) + " " + std::to_string(st.st_size) + " " +
             std::to_string(nanos(st.st_mtim)) + "\n");
        const mode_t need = S_ISREG(st.st_mode) ? 0400 : S_ISDIR(st.st_mode) ? 0500 : 0;
        const std::string ctime = std::to_string(nanos(st.st_ctim)) + "\n";
        if ((st.st_mode & need) == need) {
            put(loose, ctime);
        }
        put(full, ctime);
        return Walk::Continue;
    });
    if (!walked) {
        return std::unexpected(walked.error());
    }
    return OverlayUpperState{sha256_hex(loose), sha256_hex(full)};
}

std::expected<void, IoError> remove_client_tree(const std::string &path) {
    auto removed = remove_all(path);
    if (removed || (removed.error().errno_value != EACCES && removed.error().errno_value != EPERM)) {
        return removed;
    }
    (void)walk_dir(path, [](const WalkEntry &e) -> std::expected<Walk, IoError> {
        // Called for a directory before it is read.
        if (e.error == nullptr && e.is_dir) {
            (void)::chmod(e.path.c_str(), 0700);
        }
        return Walk::Continue;
    });
    return remove_all(path);
}

std::string overlay_snapshots_dir(const LifecycleWorld &world, const FolderRecord &record) {
    if (record.snapshot) {
        return dir_of(record.snapshot->dir);
    }
    return join_path(join_path(folder_private_dir(world, record.project), "snapshots"), record.id);
}

std::expected<void, IoError> take_overlay_snapshot(LifecycleWorld &world, FolderRecord &record) {
    auto took = new_overlay_snapshot(world, record);
    if (took) {
        if (!record.snapshot_error) {
            return {};
        }
        record.snapshot_error.reset();
        return save_folder(world.layout, record);
    }
    if (took.error().errno_value != ETIMEDOUT) {
        record.snapshot_error = FolderSnapshotError{utc_now(false), go_error_text(took.error())};
    }
    if (auto saved = save_folder(world.layout, record); !saved) {
        IoError joined = took.error();
        joined.text = go_error_text(took.error()) + "\n" + go_error_text(saved.error());
        return std::unexpected(std::move(joined));
    }
    return took;
}

std::expected<std::string, IoError> overlay_snapshot_job(const FolderRecord &record, const std::string &fuse_bin,
                                                         std::uint64_t min_free_bytes) {
    const std::string dir = record.pending ? record.pending->dir : std::string();
    const std::string base = dir_of(dir);
    if (auto made = mkdir_all_0700(base); !made) {
        return std::unexpected(made.error());
    }
    auto names = read_names(base);
    if (!names) {
        return path_error("open", base, names.error());
    }
    for (const std::string &name : *names) {
        const std::string path = join_path(base, name);
        if (record.snapshot && path == record.snapshot->dir) {
            continue;
        }
        if (auto removed = remove_client_tree(path); !removed) {
            return wrap("folder " + record.id + ": remove the unrecorded snapshot " + path + ": ", removed.error());
        }
    }
    struct statfs fs {};
    if (::statfs(base.c_str(), &fs) != 0) {
        return fail(errno, "folder " + record.id + ": free space of " + base + ": " + go_errno_text(errno));
    }
    const uint64_t free = static_cast<uint64_t>(fs.f_bavail) * static_cast<uint64_t>(fs.f_bsize);
    const uint64_t size = dir_bytes(upper_of(record));
    const uint64_t need = size > std::numeric_limits<uint64_t>::max() - min_free_bytes
                              ? std::numeric_limits<uint64_t>::max()
                              : size + min_free_bytes;
    if (free < need) {
        return fail(ENOSPC, "folder " + record.id + ": no snapshot: the upper holds " + std::to_string(size) +
                                " bytes and " + base + " has " + std::to_string(free) + " free (min_free_bytes " +
                                std::to_string(min_free_bytes) + ")");
    }
    return ask_snapshot(record, fuse_bin, dir);
}

std::expected<std::string, IoError> ask_snapshot(const FolderRecord &record, const std::string &fuse_bin,
                                                 const std::string &dir) {
    auto ran = spawn_scrubbed({fuse_bin, "--snapshot", control_socket(record), dir});
    if (!ran) {
        return std::unexpected(ran.error());
    }
    const std::string said = trim_space(ran->err);
    const std::string status = ran->exit_code == 0 ? "<nil>" : go_exit_text(ran->exit_code);
    auto answer = json::parse(ran->out);
    if (!answer || !answer->is_object()) {
        return fail(EIO, "folder " + record.id + ": its daemon gave no answer to the snapshot request on " +
                             control_socket(record) + " (" + status + "): " + said);
    }
    if (!bool_field(*answer, "ok")) {
        const json::Value *why = answer->field("error");
        return fail(EIO, "folder " + record.id + ": its daemon could not snapshot the upper: " +
                             (why != nullptr && why->kind() == json::Value::Kind::String ? why->str() : std::string()));
    }
    if (ran->exit_code != 0) {
        return fail(EIO, "folder " + record.id + ": the snapshot client reported success and failed: " + status + ": " +
                             said);
    }
    return ran->out;
}

std::expected<std::vector<std::string>, IoError> overlay_work(const FolderRecord &record) {
    constexpr std::size_t kShown = 5;
    const std::string upper = upper_of(record);
    std::vector<std::string> work;
    auto walked = walk_dir(upper, [&](const WalkEntry &e) -> std::expected<Walk, IoError> {
        if (e.error != nullptr) {
            return std::unexpected(*e.error);
        }
        if (e.path == upper || e.name == kOpaqueSentinel) { // the marker was read with its directory
            return Walk::Continue;
        }
        std::string rel = e.path.substr(upper.size() + 1);
        struct stat st {};
        if (::lstat(e.path.c_str(), &st) != 0) {
            return fail(errno, go_errno_text(errno));
        }
        std::string found = e.is_dir ? rel + "/" : rel;
        const Walk below = e.is_dir ? Walk::SkipDir : Walk::Continue;
        bool white = std::string_view(e.name).starts_with(kWhiteoutPrefix);
        if (white) {
            const std::string parent = dir_of(rel);
            const std::string gone = e.name.substr(kWhiteoutPrefix.size());
            rel = parent.empty() ? gone : join_path(parent, gone);
        }
        white = white || (S_ISCHR(st.st_mode) && st.st_rdev == 0);
        if (under_build_dir(rel, record.build_dirs)) {
            if (record.ignored_work.empty()) {
                return below;
            }
            if (white || !std::ranges::any_of(record.ignored_work,
                                              [&](const std::string &g) { return glob_case(g, rel); })) {
                return Walk::Continue;
            }
        } else if (white) {
            auto low = lower_layer_of(record.lowers, rel);
            if (!low) {
                return std::unexpected(low.error());
            }
            if (low->empty()) {
                return Walk::Continue;
            }
            found = rel + " (deleted)";
        } else if (e.is_dir) {
            auto none = dir_without_work(record, rel, st);
            if (!none) {
                return std::unexpected(none.error());
            }
            if (*none) {
                return Walk::Continue;
            }
        }
        if (work.size() == kShown) {
            work.emplace_back("and more");
            return Walk::SkipAll;
        }
        work.push_back(std::move(found));
        return below;
    });
    if (!walked) {
        return wrap("folder " + record.id + ": read its upper: ", walked.error());
    }
    return work;
}

OverlayChanges overlay_changes_of(const FolderRecord &record) {
    if (record.lost) {
        return {false, {}, "the folder is lost: " + record.lost->reason};
    }
    if (std::string why = folder_lost_reason(record); !why.empty()) {
        return {false, {}, std::move(why)};
    }
    auto work = overlay_work(record);
    if (!work) {
        return {false, {}, go_error_text(work.error())};
    }
    return {work->empty(), std::move(*work), {}};
}

std::expected<void, IoError> overlay_finish_restore(LifecycleWorld &world, FolderRecord &record,
                                                    const FolderRestored &restored) {
    if (auto removed = remove_all(join_path(record.store, "rechain-plan")); !removed) {
        return removed;
    }
    if (auto mounted = mount_folder(world, record); !mounted) {
        return mounted;
    }
    // Reported restored once it is mounted again.
    record.restored = restored;
    if (auto saved = save_folder(world.layout, record); !saved) {
        return saved;
    }
    return remove_folder_restore_journal(world.layout, record.id);
}

std::expected<OverlayRestored, IoError> overlay_restore_lost(LifecycleWorld &world, FolderRecord &record,
                                                             const std::string &why) {
    if (auto stopped = stop_folder_mount_units(world.layout, record); !stopped) {
        return std::unexpected(stopped.error());
    }
    if (auto wrote = write_folder_restore_journal(world.layout, record.id, {why, std::nullopt}); !wrote) {
        return std::unexpected(wrote.error());
    }
    WS_KILL_POINT("folder-restore-journaled");
    std::string from;
    if (record.pending && record.pending->op == "restore") {
        // A killed attempt: its job may have put the upper in place already.
        from = record.pending->dir;
    }
    if (!exists(upper_of(record))) {
        auto usable = usable_snapshot(record);
        if (!usable) {
            record.lost = FolderLost{utc_now(false), usable.error(), why};
            // A killed attempt's restore ends here: while it is pending, every
            // pass would answer "busy" instead of the loss.
            record.pending.reset();
            if (auto saved = save_folder(world.layout, record); !saved) {
                return std::unexpected(saved.error());
            }
            folder_record_attrs(world, Level::Error, "folder lost with the store: no usable snapshot, not recreated",
                                {Attr::str("folder", record.id), Attr::str("project", record.project),
                                 Attr::integer("owner_uid", record.owner_uid), Attr::str("store", why),
                                 Attr::str("reason", usable.error())});
            if (auto gone = remove_folder_restore_journal(world.layout, record.id); !gone) {
                return std::unexpected(gone.error());
            }
            return OverlayRestored{"lost", usable.error(), why, std::nullopt};
        }
        from = *usable;
    }
    auto store = RecoveryStore::open(world);
    if (!store) {
        return std::unexpected(store.error());
    }
    const std::string view = "folder-" + record.id + "-" + std::to_string(record.views + 1);
    if (auto removed = world.snaps->remove(view); !removed && !removed.error().is_not_found()) {
        return fail(EIO, "folder " + record.id + ": remove a stale view " + view + ": " + removed.error().text);
    }
    auto lowers = folder_chain_lowers(world, record.generation, view);
    if (!lowers) {
        return wrap("folder " + record.id + ": the version " + record.generation +
                        " it stands on (retried next pass; the base's re-seed brings it back): ",
                    lowers.error());
    }
    WS_KILL_POINT("folder-restore-view");
    if (auto removed = world.snaps->remove(record.view); !removed && !removed.error().is_not_found()) {
        folder_record_attrs(world, Level::Warn, "folder restore: old view not removed",
                            {Attr::str("folder", record.id), Attr::str("view", record.view),
                             Attr::str("error", removed.error().text)});
    }
    ++record.views;
    record.view = view;
    record.lowers = *lowers;
    record.lowers_null = false;
    if (auto made = mkdir_all_0700(record.store); !made) {
        return std::unexpected(made.error());
    }
    FolderPending pending;
    pending.op = "restore";
    pending.dir = from;
    if (auto ran = folder_job_run(world, record, pending); !ran) {
        return std::unexpected(ran.error());
    }
    FolderRestored restored;
    restored.at = utc_now(false);
    restored.old_base = record.generation;
    restored.base = record.generation;
    restored.kept = {"the whole upper: the loss took only the base's layers"};
    if (!from.empty() && record.snapshot) {
        const FolderSnapshot &s = *record.snapshot;
        restored.shadow = s.dir;
        restored.shadow_taken = s.taken;
        restored.written = static_cast<int64_t>(s.entries);
        restored.kept = {"every change as of the snapshot of " + s.taken};
        restored.lost = {"changes made after the snapshot of " + s.taken, "the trash"};
    }
    record.pending.reset();
    if (auto saved = save_folder(world.layout, record); !saved) {
        return std::unexpected(saved.error());
    }
    if (auto wrote = write_folder_restore_journal(world.layout, record.id, {why, restored}); !wrote) {
        return std::unexpected(wrote.error());
    }
    WS_KILL_POINT("folder-restore-recorded");
    if (auto finished = overlay_finish_restore(world, record, restored); !finished) {
        return std::unexpected(finished.error());
    }
    std::string lost;
    for (const std::string &l : restored.lost) {
        lost += (lost.empty() ? "" : "; ") + l;
    }
    folder_record_attrs(world, Level::Warn, "folder restored after a store loss",
                        {Attr::str("folder", record.id), Attr::str("project", record.project),
                         Attr::integer("owner_uid", record.owner_uid), Attr::str("store", why),
                         Attr::str("snapshot", restored.shadow), Attr::str("snapshot_as_of", restored.shadow_taken),
                         Attr::str("generation", record.generation), Attr::integer("entries", restored.written),
                         Attr::str("lost", lost)});
    return OverlayRestored{"restored", {}, {}, restored};
}

std::expected<void, IoError> overlay_restore_job(const FolderRecord &record, const std::string &fuse_bin) {
    const std::string scratch = scratch_of(record);
    const std::string mnt = join_path(scratch, "mnt");
    const std::string upper = upper_of(record) + ".restore";
    const std::string work = join_path(record.store, "work");
    (void)unmount_quiet(mnt);
    for (const std::string &dir : {upper, upper + ".partial"}) {
        if (auto removed = remove_client_tree(dir); !removed) {
            return removed;
        }
    }
    for (const std::string &dir : {work, join_path(record.store, "trash"), scratch, mnt}) {
        if (auto made = mkdir_ok(dir); !made) {
            return made;
        }
    }
    if (auto dirs = folder_dirs(record); !dirs) {
        return dirs;
    }
    if (!exists(upper_of(record))) {
        const std::string from = record.pending ? record.pending->dir : std::string();
        if (from.empty()) {
            return fail(EINVAL, "folder " + record.id + ": its upper is gone and the restore names no snapshot");
        }
        if (::mkdir(upper.c_str(), 0700) != 0) {
            return path_error("mkdir", upper, errno);
        }
        auto names = read_names(work);
        if (!names) {
            return path_error("open", work, names.error());
        }
        for (const std::string &name : *names) {
            if (auto removed = remove_all(join_path(work, name)); !removed) {
                return removed;
            }
        }
        std::string opts = "lowerdir=";
        for (std::size_t i = 0; i < record.lowers.size(); ++i) {
            opts += (i == 0 ? "" : ":") + record.lowers[i];
        }
        opts += ",upperdir=" + upper + ",workdir=" + work + ",restore=" + from;
        const std::string what = "folder " + record.id + ": restore its upper from " + from + ": ";
        auto mounted = spawn_scrubbed({fuse_bin, "-o", opts, mnt});
        if (!mounted) {
            return wrap(what, mounted.error());
        }
        if (mounted->exit_code != 0) {
            return fail(EIO, what + go_exit_text(mounted->exit_code) + ": " + trim_space(mounted->out + mounted->err));
        }
        auto unmounted = spawn_scrubbed({"/usr/bin/fusermount3", "-u", mnt});
        if (!unmounted) {
            return wrap("folder " + record.id + ": unmount " + mnt + ": ", unmounted.error());
        }
        if (unmounted->exit_code != 0) {
            return fail(EIO, "folder " + record.id + ": unmount " + mnt + ": " + go_exit_text(unmounted->exit_code) + ": " +
                                 trim_space(unmounted->out + unmounted->err));
        }
        if (::rename(upper.c_str(), upper_of(record).c_str()) != 0) {
            return fail(errno, "rename " + upper + " " + upper_of(record) + ": " + go_errno_text(errno));
        }
    }
    return remove_all(scratch);
}

} // namespace ws
