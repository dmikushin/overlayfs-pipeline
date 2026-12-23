// SPDX-License-Identifier: GPL-2.0-or-later
//
// The durability of an overlay folder (internal/engine/overlay_snapshot.go,
// OVERLAY-DESIGN O4): copies of its upper made by the fork's daemon that serves
// the folder (control=<store>/control.sock, fuse-overlayfs --snapshot), never
// by reading a live upper from outside. The folder pass takes one when the
// upper changed, a store loss is restored from it (restore=), and it goes with
// the folder (ruling R24, remove_folder).
//
// The state a snapshot is recorded with is the text Go hashes, byte for byte:
// a service of either language that finds the other's record takes no needless
// snapshot.

#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/folder_lifecycle.hpp"
#include "core/journal_folder.hpp"

namespace ws {

/// overlayUpperState: sha256 of the names, inodes, modes, link counts, sizes and
/// times of UPPER's entries. FULL has every ctime; LOOSE leaves out those the
/// fork itself changes while it copies (entries their owner may not read).
struct OverlayUpperState {
    std::string loose;
    std::string full;
};
std::expected<OverlayUpperState, IoError> overlay_upper_state(const std::string &upper);

/// removeTree: a tree with a client's modes, a directory of mode 000 included.
/// A missing PATH is success.
std::expected<void, IoError> remove_client_tree(const std::string &path);

/// snapshotsDir: beside the recorded snapshot, else
/// <folderPrivate>/snapshots/<id>.
std::string overlay_snapshots_dir(const LifecycleWorld &world, const FolderRecord &record);

/// takeOverlaySnapshot. Nothing when the recorded snapshot holds the upper's
/// state. A failure keeps the previous one and is recorded (snapshot_error),
/// except a cancelled or deferred job (errno ETIMEDOUT, Go's refusal).
std::expected<void, IoError> take_overlay_snapshot(LifecycleWorld &world, FolderRecord &record);

/// overlaySnapshotJob: the folder-job step. Returns the fork's answer line.
std::expected<std::string, IoError> overlay_snapshot_job(const FolderRecord &record, const std::string &fuse_bin,
                                                         std::uint64_t min_free_bytes);

/// askSnapshot: the fork's client on RECORD's control socket.
std::expected<std::string, IoError> ask_snapshot(const FolderRecord &record, const std::string &fuse_bin,
                                                 const std::string &dir);

/// overlayWork: the first five paths of RECORD's upper that are work, as it is
/// now, and "and more" when there are others.
std::expected<std::vector<std::string>, IoError> overlay_work(const FolderRecord &record);

/// overlayChangesOf: what a folder view says of the work in an overlay folder.
/// ERROR: why it cannot be said; CLEAN is then false.
struct OverlayChanges {
    bool clean = false;
    std::vector<std::string> paths;
    std::string error;
};
OverlayChanges overlay_changes_of(const FolderRecord &record);

/// overlayRestoreLost's entry: action "lost" (reason, store) or "restored".
struct OverlayRestored {
    std::string action;
    std::string reason;
    std::string store;
    std::optional<FolderRestored> restored;
};

/// overlayRestoreLost: journal, new lowers of the pinned version and, when the
/// upper went, the upper of the last snapshot; without one the folder is lost.
/// Kill points: folder-restore-journaled, folder-restore-view,
/// folder-restore-recorded.
std::expected<OverlayRestored, IoError> overlay_restore_lost(LifecycleWorld &world, FolderRecord &record,
                                                             const std::string &why);

/// finishRestore for an overlay folder: mounted, then reported restored, the
/// journal last.
std::expected<void, IoError> overlay_finish_restore(LifecycleWorld &world, FolderRecord &record,
                                                    const FolderRestored &restored);

/// overlayRestoreJob: the folder-job step.
std::expected<void, IoError> overlay_restore_job(const FolderRecord &record, const std::string &fuse_bin);

/// Go's %v of an IoError: its text, or the errno's as Go prints it.
std::string go_error_text(const IoError &error);

} // namespace ws
