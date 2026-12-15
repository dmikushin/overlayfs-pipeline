// SPDX-License-Identifier: GPL-2.0-or-later
//
// Option A (CPPD-CRASH 1.2): the rows are written here, and
// cpp/tests/journal_points_test.cpp fails unless every WS_KILL_POINT("...")
// literal and every die_store("...") literal under cpp/**/*.cpp is one of
// these points. A store-channel literal must be exported with the STORE env
// column. A linker section (option B) would not give a reviewer that grep.
// The site is the qualified name of the function that holds the hook, not a
// regex over the signature.

#include "core/journal_points.hpp"

namespace ws {

std::vector<JournalPoint> journal_points() {
    const std::string env = journal_point_kill_env();
    const std::string store = journal_point_store_kill_env();
    // Subsequence of journalPoints(), in that function's order
    // (journalpoints.go:41-42, :44, :54, :57, :67, :71). storeKillPoint rows
    // use STORE_KILL_AT; killPoint rows use KILL_AT. The dynamic per-base hook
    // is one exported name, as in Go; the call site builds "atomic-temp:" +
    // basename and is not a WS_KILL_POINT literal, which the scanner is not
    // required to see. store-recovery is record, reset, quota, id, Go's order.
    return {
        {"store-boot", "boot-reset", store, "store_loss.cpp:ws::reset_boot"},
        {"store-boot", "boot-id", store, "store_loss.cpp:ws::reset_boot"},
        {"store-adoption", "adopt-marked", store, "store_loss.cpp:ws::recover_store"},
        {"store-adoption", "adopted-id", store, "store_loss.cpp:ws::recover_store"},
        {"store-recovery", "record", store, "store_loss.cpp:ws::recover_store"},
        {"store-recovery", "reset", store, "store_loss.cpp:ws::recover_store"},
        {"store-recovery", "quota", store, "store_loss.cpp:ws::recover_store"},
        {"store-recovery", "id", store, "store_loss.cpp:ws::recover_store"},
        {"store-adoption", "adopt-recorded", store, "commands.cpp:ws::commands::check_adoption"},
        {"store-restore", "restore-started", store, "commands.cpp:ws::commands::run_check_runtimes"},
        {"daemon-purge", "storeid-pending", env, "store_loss.cpp:ws::write_store_id"},
        {"daemon-purge", "storeid-store", env, "store_loss.cpp:ws::write_store_id"},
        {"daemon-purge", "purge-journaled", env, "project.cpp:ws::project_down"},
        {"daemon-purge", "purge-removing", env, "project.cpp:ws::run_purge"},
        {"daemon-purge", "atomic-temp", env, "atomic_write.cpp:ws::atomic_write"},
        {"daemon-project", "up-journaled", env, "project.cpp:ws::project_up"},
        {"daemon-project", "up-canonical", env, "project.cpp:ws::project_up"},
        {"daemon-project", "up-state-saved", env, "project.cpp:ws::project_up"},
        {"daemon-project", "canonical-staged", env, "git_source.cpp:ws::create_git_source_repository"},
        {"daemon-project", "down-state-saved", env, "project.cpp:ws::project_down"},
        {"daemon-project", "down-released-one", env, "project.cpp:ws::release_project_snapshots"},
        {"daemon-up-existing", "up-seeded", env, "project.cpp:ws::project_up"},
        // journalpoints.go:64-66, daemon-store: sweep's removal, pruneLeases'
        // unlink, and safeRemove after backend.Remove. Subsequence of
        // journalPoints() (gc.go:321, gc.go:379, gc.go:503).
        {"daemon-store", "sweep-removed", env, "gc_sweep.cpp:ws::gc_sweep"},
        {"daemon-store", "prune-lease-removed", env, "gc_sweep.cpp:ws::prune_leases"},
        {"daemon-store", "remove-snapshot-removed", env, "gc_sweep.cpp:ws::gc_safe_remove"},
        {"daemon-store", "atomic-temp:<base>", env, "atomic_write.cpp:ws::atomic_write"},
        {"daemon-pins", "modules-ref-created", env, "modules.cpp:ws::receive_modules"},
        {"daemon-rejection", "log-rotating", env, "audit.cpp:ws::open_rotating_path"},
        // Subsequence of journalPoints() folder-rechain (journalpoints.go:75-80).
        // Go lists both sites of the shared points: the rechain and the
        // restore's plan and apply hold the same hooks.
        {"folder-rechain", "folder-journaled", env, "folder_rechain.cpp:ws::folder_rechain"},
        {"folder-rechain", "folder-view", env, "folder_rechain.cpp:ws::folder_rechain"},
        {"folder-rechain", "folder-stopped", env, "folder_rechain.cpp:ws::folder_rechain"},
        {"folder-rechain", "folder-planned", env,
         "folder_rechain.cpp:ws::run_rechain folder_restore.cpp:ws::run_restore"},
        {"folder-rechain", "folder-applying", env, "folder_rechain.cpp:rechain_apply folder_restore.cpp:apply_restore"},
        {"folder-rechain", "folder-written", env, "folder_rechain.cpp:rechain_apply folder_restore.cpp:apply_restore"},
        {"folder-rechain", "folder-applied", env, "folder_rechain.cpp:rechain_apply folder_restore.cpp:apply_restore"},
        {"folder-rechain", "folder-recorded", env, "folder_rechain.cpp:finish_rechain"},
        {"folder-rechain", "folder-old-view-removed", env, "folder_rechain.cpp:finish_rechain"},
        {"folder-create", "folder-create-journaled", env, "folder_lifecycle.cpp:ws::folder_create"},
        {"folder-create", "folder-create-view", env, "folder_lifecycle.cpp:ws::folder_create"},
        {"folder-create", "folder-create-repo", env, "folder_repo.cpp:ws::build_folder_repo"},
        {"folder-create", "folder-create-prepared", env, "folder_lifecycle.cpp:ws::folder_create"},
        {"folder-create", "folder-create-mounted", env, "folder_lifecycle.cpp:ws::folder_create"},
        // folder_shadow.go removeFolder / folderRestoreLost, in journalPoints()'s
        // order. folder-remove-job-store is folder.go folderRemove, fired by the
        // job host remove_folder calls, not a second remove_folder.
        {"folder-remove", "folder-remove-journaled", env, "folder_shadow.cpp:ws::remove_folder"},
        {"folder-remove", "folder-remove-store-removed", env, "folder_shadow.cpp:ws::remove_folder"},
        {"folder-remove", "folder-remove-job-store", env, "folder_lifecycle.cpp:ws::folder_remove_job"},
        {"folder-remove", "folder-remove-record-removed", env, "folder_shadow.cpp:ws::remove_folder"},
        {"folder-restore", "folder-restore-journaled", env, "folder_shadow.cpp:ws::restore_lost"},
        {"folder-restore", "folder-restore-view", env, "folder_shadow.cpp:ws::restore_lost"},
        {"folder-restore", "folder-restore-recorded", env, "folder_shadow.cpp:ws::restore_lost"},
        // overlay-up is after folder-restore in journalPoints(). This table has
        // no verify-folder row, so the four points stay a subsequence.
        {"overlay-up", "overlay-record", env, "overlay_base.cpp:ws::overlay_up"},
        {"overlay-up", "overlay-tar", env, "overlay_base.cpp:ws::overlay_up"},
        {"overlay-up", "overlay-seeded", env, "overlay_base.cpp:ws::overlay_up"},
        {"overlay-up", "overlay-version", env, "overlay_base.cpp:ws::overlay_up"},
    };
}

std::string format_journal_points() {
    std::string out;
    for (const JournalPoint &point : journal_points()) {
        out.append(point.family);
        out.push_back('\t');
        out.append(point.point);
        out.push_back('\t');
        out.append(point.env);
        out.push_back('\t');
        out.append(point.sites);
        out.push_back('\n');
    }
    return out;
}

} // namespace ws
