// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_tick.hpp"

#include "core/folder_fuse.hpp"
#include "core/folder_shadow.hpp"
#include "core/json_go.hpp"
#include "core/overlay_folder.hpp"
#include "core/overlay_snapshot.hpp"
#include "core/path_util.hpp"
#include "core/reaper.hpp"
#include "core/sysx.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <filesystem>

namespace ws {
namespace {

bool file_exists(const std::string &path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

std::int64_t clock_ns(std::int64_t now_ns) {
    if (now_ns != 0) {
        return now_ns;
    }
    const sysx::Realtime now = sysx::realtime_clock();
    return now.sec * 1000000000LL + now.nsec;
}

bool has_repository(const FolderRecord &record) { return record.git && !record.git->repo.empty(); }

json::Value restored_json(const std::optional<FolderRestored> &restored) {
    if (!restored) {
        return json::Value::null();
    }
    const FolderRestored &r = *restored;
    std::vector<std::pair<std::string, json::Value>> fields{
        {"at", json::Value::string(r.at)},
        {"shadow", json::Value::string(r.shadow)},
        {"shadow_taken", json::Value::string(r.shadow_taken)},
        {"old_base", json::Value::string(r.old_base)},
        {"base", json::Value::string(r.base)},
        {"head", json::Value::string(r.head)},
        {"written", json::Value::integer(r.written)},
    };
    if (!r.conflicts.empty()) { // omitempty
        fields.emplace_back("conflicts", json::Value::strings(r.conflicts));
    }
    fields.emplace_back("kept", json::Value::strings(r.kept));
    fields.emplace_back("lost", json::Value::strings(r.lost));
    return json::Value::object(std::move(fields));
}

json::Value lost_json(const std::optional<FolderLost> &lost) {
    if (!lost) {
        return json::Value::null();
    }
    return json::Value::object({
        {"at", json::Value::string(lost->at)},
        {"reason", json::Value::string(lost->reason)},
        {"store", json::Value::string(lost->store)},
    });
}

std::string format_idle(double hours) {
    // Go puts idle_hours into the printed map as a float64 and encoding/json
    // writes it; json_float_text is that text (audit.hpp). std::to_string was
    // "25.000000" where Go writes "25".
    return json_float_text(hours);
}

json::Value entry_json(const TickEntry &entry) {
    std::vector<std::pair<std::string, json::Value>> fields;
    for (const auto &kv : entry.text) {
        fields.emplace_back(kv.first, json::Value::string(kv.second));
    }
    if (entry.has_idle) {
        fields.emplace_back("idle_hours", json::Value::number(format_idle(entry.idle_hours)));
    }
    if (entry.has_restored) {
        fields.emplace_back("restored", restored_json(entry.restored));
    }
    if (entry.has_lost) {
        fields.emplace_back("lost", lost_json(entry.lost));
    }
    std::sort(fields.begin(), fields.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    return json::Value::object(std::move(fields));
}

std::expected<void, IoError> recover_restore_impl(LifecycleWorld &world, std::string_view id) {
    auto journal = read_folder_restore_journal(world.layout, id);
    if (!journal) {
        return std::unexpected(journal.error());
    }
    auto record = load_folder(world.layout, id);
    if (!record) {
        return std::unexpected(record.error());
    }
    if (journal->restored && !record->pending) {
        folder_info_record(world, "folder restore recovered: finished from its journal",
                           {{"folder", std::string(id)}});
        if (overlay_kind(*record)) {
            return overlay_finish_restore(world, *record, *journal->restored);
        }
        std::error_code ec;
        std::filesystem::remove_all(join_path(record->store, "rechain-plan"), ec);
        if (ec) {
            return std::unexpected(IoError(ec.value(), "folder " + std::string(id) + ": remove rechain-plan: " + ec.message()));
        }
        if (!record->mount.empty()) {
            if (auto mounted = start_folder_mount(world.fuse_bin, folder_mount_request(*record)); !mounted) {
                return std::unexpected(mounted.error());
            }
        }
        record->restored = journal->restored;
        if (auto saved = save_folder(world.layout, *record); !saved) {
            return std::unexpected(saved.error());
        }
        return remove_folder_restore_journal(world.layout, id);
    }
    const std::string why = journal->why;
    folder_info_record(world, "folder restore recovered: run again",
                       {{"folder", std::string(id)}, {"store", why}});
    if (overlay_kind(*record)) {
        if (auto restored = overlay_restore_lost(world, *record, why); !restored) {
            return std::unexpected(restored.error());
        }
        return {};
    }
    auto store = RecoveryStore::open(world);
    if (!store) {
        return std::unexpected(store.error());
    }
    RestoreHost host;
    host.start_mount = [&](const FolderRecord &folder) -> std::expected<void, IoError> {
        if (folder.mount.empty()) {
            return {};
        }
        auto mounted = start_folder_mount(world.fuse_bin, folder_mount_request(folder));
        if (!mounted) {
            return std::unexpected(mounted.error());
        }
        return {};
    };
    auto restored = restore_lost(world.layout, *record, why, host);
    if (!restored) {
        return std::unexpected(restored.error());
    }
    if (auto saved = save_folder(world.layout, *record); !saved) {
        return std::unexpected(saved.error());
    }
    if (*restored == "lost") {
        folder_lost_record(world, *record, why);
    }
    return {};
}

TickEntry from_git_tick(const FolderRecord &record, LifecycleWorld &world) {
    TickEntry entry;
    entry.present = true;
    entry.text["id"] = record.id;
    if (!has_repository(record)) {
        return entry;
    }
    const std::int64_t stamp = folder_stamp(record);
    const bool waiting = record.git->waiting && stamp <= record.git->waiting->stamp;
    const bool stale = !record.git->shadow || stamp > record.git->shadow->stamp;
    if (stale && !waiting) {
        if (!world.take_shadow) {
            entry.text["error"] = "folder " + record.id + " has no shadow taker";
            return entry;
        }
        FolderRecord mutable_record = record;
        auto took = world.take_shadow(mutable_record);
        if (!took) {
            entry.text["error"] = took.error().to_string();
            entry.error_cause = took.error();
            return entry;
        }
        if (mutable_record.git && mutable_record.git->waiting) {
            entry.text["waiting"] = mutable_record.git->waiting->reason;
        } else if (mutable_record.git && mutable_record.git->shadow) {
            entry.text["shadow"] = mutable_record.git->shadow->commit;
        }
    }
    return entry;
}

// overlayTick: a snapshot when the upper changed since the last one. A failed
// one is reported and does not end the pass: the reaper needs no snapshot.
std::expected<TickEntry, IoError> overlay_tick(LifecycleWorld &world, FolderRecord &record) {
    TickEntry entry;
    entry.present = true;
    entry.text["id"] = record.id;
    entry.text["kind"] = std::string(kOverlayKind);
    if (auto took = take_overlay_snapshot(world, record); !took) {
        if (took.error().errno_value == ETIMEDOUT) {
            return std::unexpected(took.error());
        }
        const std::string why = go_error_text(took.error());
        folder_record_attrs(world, Level::Error, "folder snapshot failed; the previous one stays",
                            {Attr::str("folder", record.id), Attr::str("project", record.project), Attr::str("error", why)});
        entry.text["snapshot_error"] = why;
    }
    if (record.snapshot) {
        entry.text["snapshot"] = record.snapshot->dir;
    }
    return entry;
}

std::expected<TickEntry, IoError> tick_after(LifecycleWorld &world, FolderRecord record, double hours,
                                            std::int64_t now_ns) {
    TickEntry entry;
    if (overlay_kind(record)) {
        auto ticked = overlay_tick(world, record);
        if (!ticked) {
            return std::unexpected(ticked.error());
        }
        entry = std::move(*ticked);
    } else {
        entry = from_git_tick(record, world);
    }
    if (entry.text.contains("error")) {
        if (entry.error_cause) {
            return std::unexpected(*entry.error_cause);
        }
        return std::unexpected(IoError(EIO, entry.text["error"]));
    }
    // take_shadow may have saved a newer record. The idle stamp is read again,
    // as folderTickAfter reads k.Stamp after Tick.
    auto loaded = load_folder(world.layout, record.id);
    if (loaded) {
        record = *loaded;
    }
    double hours_for_record = hours;
    if (world.idle_hours) {
        auto resolved = world.idle_hours(record.project);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        hours_for_record = *resolved;
    }
    const std::int64_t stamp = folder_stamp(record);
    const double idle = idle_hours(stamp, now_ns);
    entry.has_idle = true;
    entry.idle_hours = idle;
    const std::string holder = live_lease_holder(world, record);
    if (!holder.empty()) {
        entry.text["lease"] = holder;
        if (hours_for_record > 0 && idle >= hours_for_record) {
            entry.text["reap"] = "kept: leased by " + holder;
            // folderTickAfter's lease line: no project and no owner_uid, which
            // folderReap's lines carry.
            audit_reap_kept(world, record, idle, hours_for_record, "leased by " + holder, false);
        }
    } else if (hours_for_record > 0 && idle >= hours_for_record) {
        auto reaped = folder_reap(world, record, idle, hours_for_record, world.audit);
        if (!reaped) {
            return std::unexpected(reaped.error());
        }
        entry.text["reap"] = reaped->text;
    }
    return entry;
}

} // namespace

std::expected<void, IoError> recover_folder_restore(LifecycleWorld &world, std::string_view id) {
    return recover_restore_impl(world, id);
}

std::expected<TickEntry, IoError> folder_tick_one(LifecycleWorld &world, std::string_view id, double hours,
                                                  std::int64_t now_ns) {
    const std::int64_t now = clock_ns(now_ns);
    // folderTickOne passes timeout 0: one try, a busy lock is the entry's
    // "busy" answer and the next pass retries.
    auto held = lock_folder(world.layout, id, std::chrono::milliseconds{0});
    if (!held) {
        TickEntry busy;
        busy.present = true;
        busy.text["id"] = std::string(id);
        busy.text["busy"] = held.error().to_string();
        return busy;
    }
    auto record = load_folder(world.layout, id);
    if (!record) {
        return std::unexpected(record.error());
    }
    if (file_exists(folder_restore_path(world.layout, id))) {
        if (auto recovered = recover_folder_restore(world, id); !recovered) {
            return std::unexpected(recovered.error());
        }
        auto again = load_folder(world.layout, id);
        if (!again) {
            return std::unexpected(again.error());
        }
        TickEntry entry;
        entry.present = true;
        entry.text["id"] = std::string(id);
        entry.text["action"] = "restored";
        entry.has_restored = true;
        entry.restored = again->restored;
        entry.has_lost = true;
        entry.lost = again->lost;
        return entry;
    }
    if (record->pending && record->pending->op != "shadow" && record->pending->op != "snapshot") {
        TickEntry busy;
        busy.present = true;
        busy.text["id"] = record->id;
        busy.text["busy"] = "a " + record->pending->op + " is unfinished (the recovery pass ends it)";
        return busy;
    }
    if (record->lost) {
        TickEntry entry;
        entry.present = true;
        entry.text["id"] = record->id;
        entry.text["lost"] = record->lost->reason;
        return entry;
    }
    if (file_exists(folder_rechain_path(world.layout, id)) || file_exists(folder_create_path(world.layout, id)) ||
        file_exists(folder_remove_path(world.layout, id))) {
        TickEntry busy;
        busy.present = true;
        busy.text["id"] = record->id;
        busy.text["busy"] = "a rechain, create or remove journal exists (the recovery pass ends it)";
        return busy;
    }
    const std::string why = folder_lost_reason(*record);
    if (!why.empty()) {
        if (overlay_kind(*record)) {
            auto restored = overlay_restore_lost(world, *record, why);
            if (!restored) {
                return std::unexpected(restored.error());
            }
            TickEntry entry;
            entry.present = true;
            entry.text["id"] = record->id;
            entry.text["action"] = restored->action;
            if (restored->restored) {
                entry.has_restored = true;
                entry.restored = restored->restored;
            } else {
                entry.text["reason"] = restored->reason;
                entry.text["store"] = restored->store;
            }
            return entry;
        }
        auto ran = restore_lost(world.layout, *record, why, {});
        if (!ran) {
            return std::unexpected(ran.error());
        }
        if (auto saved = save_folder(world.layout, *record); !saved) {
            return std::unexpected(saved.error());
        }
        if (*ran == "lost") {
            folder_lost_record(world, *record, why);
        }
        TickEntry entry;
        entry.present = true;
        entry.text["id"] = record->id;
        if (*ran == "lost") {
            entry.text["action"] = "lost";
            entry.text["reason"] = record->lost ? record->lost->reason : std::string();
            entry.text["store"] = why;
        } else {
            entry.text["action"] = "restored";
            entry.has_restored = true;
            entry.restored = record->restored;
        }
        return entry;
    }
    // 7ea5363: no repository, nothing to tick. Not an error and not an entry.
    if (!overlay_kind(*record) && !has_repository(*record)) {
        TickEntry none;
        none.present = false;
        return none;
    }
    return tick_after(world, *record, hours, now);
}

TickReport folder_tick(LifecycleWorld &world, std::string_view only, bool as_json, double hours, std::int64_t now_ns) {
    TickReport report;
    const std::string dir = folder_state_dir(world.layout);
    std::vector<std::string> files;
    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec)) {
        for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
            const std::string name = entry.path().filename().string();
            if (name.ends_with(".json")) {
                files.push_back(entry.path().string());
            }
        }
    }
    std::sort(files.begin(), files.end());
    std::vector<std::string> errors;
    std::vector<json::Value> printed;
    for (const std::string &file : files) {
        std::string id = std::filesystem::path(file).filename().string();
        constexpr std::string_view suffix = ".json";
        if (id.ends_with(suffix)) {
            id.resize(id.size() - suffix.size());
        }
        if (!only.empty() && id != only) {
            continue;
        }
        auto entry = folder_tick_one(world, id, hours, now_ns);
        TickEntry row;
        if (!entry) {
            if (entry.error().classification == IoError::Classification::Usage) {
                report.error_usage = true;
            } else if (entry.error().errno_value == ETIMEDOUT) {
                report.error_tempfail = true;
            }
            const std::string text = "folder " + id + ": " + entry.error().to_string();
            errors.push_back(text);
            row.present = true;
            row.text["id"] = id;
            row.text["error"] = entry.error().to_string();
        } else {
            row = *entry;
        }
        if (row.present) {
            report.folders.push_back(row);
            printed.push_back(entry_json(row));
        }
    }
    for (std::size_t i = 0; i < errors.size(); ++i) {
        if (i != 0) {
            report.error.push_back('\n');
        }
        report.error += errors[i];
    }
    if (as_json) {
        // Go's `var out []map[string]any` stays nil when no entry was appended:
        // encoding/json writes null, not [].
        json::Value list = printed.empty() ? json::Value::null() : json::Value::array(std::move(printed));
        report.printed = json::Value::object({{"folders", std::move(list)}}).dump() + "\n";
    } else {
        for (const json::Value &row : printed) {
            report.printed += row.dump();
            report.printed.push_back('\n');
        }
    }
    return report;
}

} // namespace ws
