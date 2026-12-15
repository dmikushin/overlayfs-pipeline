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
    // This is Go's journalPoints() export, not an inventory of C++ hooks.
    // Operators consume these stable Go source locations, including sites that
    // have not reached this port yet.
    return {
        {"store-boot", "boot-reset", store, "storeloss.go:resetBoot"}, {"store-boot", "boot-id", store, "storeloss.go:resetBoot"},
        {"store-adoption", "adopt-marked", store, "storeloss.go:recoverStore"}, {"store-adoption", "adopted-id", store, "storeloss.go:recoverStore"},
        {"store-adoption", "adopt-recorded", store, "storeloss.go:checkAdoption"},
        {"store-recovery", "record", store, "storeloss.go:recoverStore"}, {"store-recovery", "reset", store, "storeloss.go:recoverStore"},
        {"store-recovery", "quota", store, "storeloss.go:recoverStore"}, {"store-recovery", "id", store, "storeloss.go:recoverStore"},
        {"restore", "restore-journaled", store, "storeloss.go:startRestore"}, {"restore", "restore-view", store, "storeloss.go:startRestore"},
        {"restore", "restore-recorded", store, "storeloss.go:startRestore"},
        {"daemon-archive", "archive-partial", env, "archive.go:archiveSnapshot"},
        {"daemon-purge", "storeid-pending", env, "storeloss.go:writeStoreID"}, {"daemon-purge", "storeid-store", env, "storeloss.go:writeStoreID"},
        {"daemon-purge", "purge-journaled", env, "git_source.go:down"}, {"daemon-purge", "purge-removing", env, "journal.go:runPurge"},
        {"daemon-purge", "atomic-temp", env, "ops.go:writeAtomic"},
        {"daemon-project", "up-journaled", env, "git_source.go:up"}, {"daemon-project", "up-canonical", env, "git_source.go:up"},
        {"daemon-project", "up-state-saved", env, "git_source.go:up"}, {"daemon-project", "canonical-staged", env, "git_source.go:createGitSourceRepository"},
        {"daemon-project", "down-state-saved", env, "git_source.go:down"}, {"daemon-project", "down-released-one", env, "git_source.go:releaseProjectSnapshots"},
        {"daemon-up-existing", "up-seeded", env, "git_source.go:up"}, {"daemon-store", "control-removed", env, "daemon.go:daemon"},
        {"daemon-store", "sweep-removed", env, "gc.go:sweep"}, {"daemon-store", "prune-lease-removed", env, "gc.go:pruneLeases"},
        {"daemon-store", "remove-snapshot-removed", env, "gc.go:safeRemove"}, {"daemon-store", "atomic-temp:<base>", env, "ops.go:writeAtomic,reserve.go:writeReserved"},
        {"daemon-store", "build-lease-left", env, "publication.go:runBuild"}, {"daemon-store", "transient-close", env, "publication.go:close"},
        {"daemon-pins", "modules-ref-created", env, "modules.go:receiveModules"}, {"daemon-rejection", "log-rotating", env, "ops.go:openRotatingPath"},
        {"folder-rechain", "folder-journaled", env, "folder.go:folderRechain"}, {"folder-rechain", "folder-view", env, "folder.go:folderRechain"},
        {"folder-rechain", "folder-stopped", env, "folder.go:folderRechain"}, {"folder-rechain", "folder-planned", env, "folder_rechain_go.go:runRechainGo,folder_restore_go.go:runRestoreGoWith"},
        {"folder-rechain", "folder-applying", env, "folder_rechain_go.go:apply,folder_restore_go.go:applyRestore"}, {"folder-rechain", "folder-written", env, "folder_rechain_go.go:apply,folder_restore_go.go:applyRestore"},
        {"folder-rechain", "folder-applied", env, "folder_rechain_go.go:apply,folder_restore_go.go:applyRestore"}, {"folder-rechain", "folder-recorded", env, "folder.go:finishRechain"},
        {"folder-rechain", "folder-old-view-removed", env, "folder.go:finishRechain"}, {"folder-create", "folder-create-journaled", env, "folder.go:folderCreate"},
        {"folder-create", "folder-create-view", env, "folder.go:folderCreate"}, {"folder-create", "folder-create-repo", env, "folder_repo.go:buildFolderRepo"},
        {"folder-create", "folder-create-prepared", env, "folder.go:folderCreate"}, {"folder-create", "folder-create-mounted", env, "folder.go:folderCreate"},
        {"folder-remove", "folder-remove-journaled", env, "folder_shadow.go:removeFolder"}, {"folder-remove", "folder-remove-store-removed", env, "folder_shadow.go:removeFolder"},
        {"folder-remove", "folder-remove-job-store", env, "folder.go:folderRemove"}, {"folder-remove", "folder-remove-record-removed", env, "folder_shadow.go:removeFolder"},
        {"folder-restore", "folder-restore-journaled", env, "folder_shadow.go:folderRestoreLost"}, {"folder-restore", "folder-restore-view", env, "folder_shadow.go:folderRestoreLost"},
        {"folder-restore", "folder-restore-recorded", env, "folder_shadow.go:folderRestoreLost"}, {"verify-folder", "vfolder-prepared", env, "publication.go:runBuild"},
        {"verify-folder", "vfolder-ran", env, "publication.go:runBuild"}, {"verify-folder", "vfolder-committed", env, "publication.go:runBuild"},
        {"verify-folder", "vfolder-mounted", env, "forkmount.go:mount"}, {"overlay-up", "overlay-record", env, "overlay_base.go:overlayUp"},
        {"overlay-up", "overlay-tar", env, "overlay_base.go:overlayUp"}, {"overlay-up", "overlay-seeded", env, "overlay_base.go:overlayUp"}, {"overlay-up", "overlay-version", env, "overlay_base.go:overlayUp"},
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
