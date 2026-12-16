// SPDX-License-Identifier: GPL-2.0-or-later
//
// The folder pass (internal/engine/folder_shadow.go folderTick / folderTickOne /
// folderTickAfter). One lock per folder, a busy lock left for the next pass.
// A lost overlay store is the overlay kind's deferred restore, not the git
// kind's. A folder with no repository is not shadowed and not reaped (7ea5363).
// A git folder is shadowed when its stamp moved, then reaped only when
// hours > 0 and idle >= hours and no live lease holds it (d49bcce, default 24h).
//
// hours is the project's folder.idle_reap_hours, already resolved (idle_reap_hours).
// When world.idle_hours is set (the command), folderTickAfter resolves the
// record's project and reports loadProject's failure instead of the argument.
// now_ns 0 is CLOCK_REALTIME, which is what Go's time.Now is; a test passes the
// clock so the same record decides the same branch Go's comparison would.
//
// idle_hours is printed as a float64 (format_idle, json_float_text), and the
// lease keep and folderReap's outcome go to world.audit (folderTickAfter's
// logger.Info lines); a null sink writes nothing.

#pragma once

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/folder_lifecycle.hpp"
#include "core/journal_folder.hpp"

namespace ws {

struct TickEntry {
    /// false is Go's nil entry: the aggregate does not print it.
    bool present = false;
    std::map<std::string, std::string> text;
    bool has_idle = false;
    double idle_hours = 0;
    /// Keys present even when the value is null (recover's restored/lost).
    bool has_restored = false;
    std::optional<FolderRestored> restored;
    bool has_lost = false;
    std::optional<FolderLost> lost;
    /// The failure behind text["error"], kept so folderTick's errors.Join
    /// preserves its class (an ETIMEDOUT shadow deferral exits 75).
    std::optional<IoError> error_cause;
};

struct TickReport {
    std::vector<TickEntry> folders;
    /// errors.Join of "folder <id>: <cause>", newline-separated. Empty is success.
    std::string error;
    /// errors.Join keeps the class of any error it joins: a usageError makes
    /// main.go exit 2 and a refusal exit 75, as Go's exitCode checks use first.
    bool error_usage = false;
    bool error_tempfail = false;
    /// as_json: one object {"folders":[...]} (null with no entries, Go's nil
    /// slice). Otherwise one JSON object per line.
    std::string printed;
};

/// recoverRestore, called by folderRecover with the folder lock held. It
/// finishes the journal or resumes the loss restore with the same job host as
/// the folder command.
std::expected<void, IoError> recover_folder_restore(LifecycleWorld &world, std::string_view id);

/// folderTickOne. hours is the project's idle reap threshold. now_ns 0 reads
/// the clock.
std::expected<TickEntry, IoError> folder_tick_one(LifecycleWorld &world, std::string_view id, double hours,
                                                  std::int64_t now_ns);

/// folderTick. only empty is every record. A per-folder error is an entry with
/// text["error"] and also report.error; the other folders are still visited.
TickReport folder_tick(LifecycleWorld &world, std::string_view only, bool as_json, double hours,
                       std::int64_t now_ns);

} // namespace ws
