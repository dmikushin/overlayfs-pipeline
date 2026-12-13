// SPDX-License-Identifier: GPL-2.0-or-later
//
// The overlay kind of a folder (OVERLAY-DESIGN O2, internal/engine/overlay_folder.go).
// No repository, no rechain, no shadow. Create pins the base version (folder_lifecycle,
// d5ebf4a). Tick keeps nothing current. RestoreLost rebuilds nothing and marks nothing
// lost: O4 has not decided what a lost overlay folder is. Clean refuses for the same
// reason, so the reaper keeps the folder when it is asked. folder_tick does not ask:
// folderTickOne returns before the reaper when the record has no repository (7ea5363).

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "core/atomic_write.hpp"
#include "core/journal_folder.hpp"

namespace ws {

inline constexpr std::string_view kOverlayKind = "overlay";

/// overlayFolder.Kind.
bool overlay_kind(const FolderRecord &record);

/// overlayFolder.AgentGit. Always false.
bool overlay_agent_git();

/// overlayFolder.ClassifierOptions, which is folderClassifierOptions.
/// The string folder_fuse's mount options append.
std::string overlay_classifier_options(const FolderRecord &record);

/// overlayFolder.Stamp: the upper only. folder_stamp's nil-git guard.
std::int64_t overlay_stamp(const FolderRecord &record);

struct OverlayPass {
    std::string id;
    std::string kind;
};

/// overlayFolder.Tick. Keeps nothing current. Does not touch the record.
OverlayPass overlay_tick(const FolderRecord &record);

struct OverlayRestore {
    std::string id;
    std::string kind;
    /// "deferred: an overlay folder has no shadow ..." plus why.
    std::string restore;
};

/// overlayFolder.RestoreLost. The record is left as it was. Not the git kind's
/// restore: no shadow, no lost mark.
OverlayRestore overlay_restore_lost(const FolderRecord &record, std::string_view why);

/// overlayFolder.Prepare. Makes upper, work and trash, and the mount points when
/// the record names them. The report is the job's stdout: mode prepare, written [].
std::expected<std::string, IoError> overlay_prepare(const FolderRecord &record);

/// The kind gate of agentTranslate (folder_agent.go). explain and sync of an
/// overlay folder are refused by kind. status, ls and undelete are not this
/// gate's refusal. A git folder is not refused here. The error text is
/// agentRefusal's, including this process's pid.
std::expected<void, IoError> overlay_agent_git_request(const FolderRecord &record, std::string_view op);

} // namespace ws
