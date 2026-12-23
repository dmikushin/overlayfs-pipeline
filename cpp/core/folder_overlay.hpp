// SPDX-License-Identifier: GPL-2.0-or-later
//
// Overlay mutation primitives (internal/engine/folder_overlay.go and the
// no-follow walkers in folder_safepath.go that they call). A service-side
// operation never follows a symlink the client placed (ruling F1): every
// component is opened from its parent's descriptor with O_NOFOLLOW.

#pragma once

#include <sys/stat.h>

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/journal_folder.hpp"

namespace ws {

struct RefusedPath {
    std::string path;
    std::string why;

    /// Go's refusedPathError.Error text.
    std::string message() const;
};

struct OverlayPutEntry {
    std::string rel;
    bool was_link = false;
};

/// splitRel. ".." is refused; empty and "." components are dropped.
std::expected<std::vector<std::string>, IoError> split_rel(std::string_view rel);

/// lowerShown: the lower the merged view would expose, or "" when the upper
/// hides the path or no lower has it. A symlink on the way in the upper is a
/// refusal.
std::expected<std::string, IoError> lower_shown(const std::string &upper,
                                                const std::vector<std::string> &lowers,
                                                std::string_view rel);

/// overlayPut. kind is "file", "symlink" or "absent".
std::expected<void, IoError> overlay_put(const std::string &upper, const std::vector<std::string> &lowers,
                                         std::string_view rel, std::string_view kind, std::string_view data,
                                         uint32_t mode, bool was_link);

std::expected<void, IoError> chmod_shown(const std::string &upper, const std::vector<std::string> &lowers,
                                         std::string_view rel, uint32_t mode);

std::expected<void, IoError> check_puts(const std::string &upper, const std::vector<OverlayPutEntry> &entries);

/// folderUndelete: restore the newest trashed regular file or symlink for each
/// requested path, unless the merged folder already shows it. Each operation
/// uses no-follow walks rooted at the folder's trusted upper and trash.
std::expected<std::string, IoError> folder_undelete(const FolderRecord &record);

/// sameAsLower. A missing upper or lower entry is false, not an error.
std::expected<bool, IoError> same_as_lower(const std::string &upper, std::string_view rel, const std::string &lower);

/// overlayGitfileMask. Empty when the upper has no nested .git. The mask
/// directory is scratch/gitmask.
std::expected<std::string, IoError> overlay_gitfile_mask(const std::string &upper, const std::string &git_dir,
                                                         const std::string &scratch,
                                                         const std::vector<std::string> &build_dirs);

/// noSymFollow(mountpoint): the argv Go builds.
std::vector<std::string> no_sym_follow(std::string_view mountpoint);

/// lowerLayerOf: the lower that shows REL when the upper hides nothing, "" when
/// none does.
std::expected<std::string, IoError> lower_layer_of(const std::vector<std::string> &lowers, std::string_view rel);

/// lstatNoFollow. No component of REL is followed.
std::expected<struct stat, IoError> lstat_no_follow(const std::string &root, std::string_view rel);

/// overlayOpaqueFD of the directory PATH: the marker file or an opaque xattr.
std::expected<bool, IoError> overlay_dir_opaque(const std::string &path);

bool under_build_dir(std::string_view rel, const std::vector<std::string> &builds);

/// "refused" for a RefusedPath, otherwise "".
std::string overlay_error_class(const IoError &error);

} // namespace ws
