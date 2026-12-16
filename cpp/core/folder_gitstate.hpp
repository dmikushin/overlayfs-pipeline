// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder Git-state runner (internal/engine/folder_gitstate_go.go). The state
// reader uses only a folder git view and service-owned object directories;
// GitStateRepo gives every later Git-state helper Go's environment and error
// wording while service_git_run keeps each git child in its own session (R13).

#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "core/folder_repo.hpp"
#include "core/folder_shadow.hpp"

namespace ws {

struct GitStateRepo {
    const FolderRecord *folder = nullptr;
    std::string gitdir;
    std::string work;
    std::string objects;
    std::vector<std::string> alternates;

    std::vector<std::string> env(std::string_view index = {}) const;
    std::expected<std::string, IoError> git(std::string_view input, std::string_view index,
                                            const std::vector<std::string> &args) const;
    std::string optional(const std::vector<std::string> &args) const;
    std::string rev(std::string_view spec) const;
    std::vector<std::string> stash() const;
    std::vector<std::string> notes() const;
};

std::vector<std::string> git_state_unique_strings(const std::vector<std::string> &in);
std::string git_state_first_n(std::string_view text, std::size_t n);
std::string git_state_waiting(std::string_view what);

struct GitStateParent {
    std::string oid;
    std::string role;
    bool operator==(const GitStateParent &) const = default;
};

struct GitStateEdit {
    std::string path;
    std::string mode;
    std::string data;
};

/// gitStateHidden: index entries marked assume-unchanged or skip-worktree
/// whose no-follow view file no longer hashes to their index object.
std::expected<std::vector<GitStateEdit>, IoError> git_state_hidden(const GitStateRepo &repo, std::string_view view,
                                                                    std::string_view prefix);

/// gitStateMissing: direct missing tips first, then missing objects reachable
/// from TIPS but not from PUBLISHED. A Git failure means every tip is unknown,
/// except rev-list whose Go diagnostic is returned as its sole missing entry.
std::vector<std::string> git_state_missing(const GitStateRepo &repo, const std::vector<std::string> &tips,
                                           std::string_view published);

std::string git_state_own(const GitStateRepo &repo, const std::vector<std::string> &tips, std::string_view published);

/// gitStateSubmodules: classify each checked-out submodule's state and append
/// its referenced objects to PARENTS. Objects come only through the folder's
/// lowers, shadow repository and canonical alternates.
std::expected<void, IoError> git_state_submodules(const GitStateRepo &top, std::string_view view,
                                                  std::vector<GitStateParent> &parents,
                                                  std::vector<std::string> &work);

/// folderGitState: read and record the Git state alongside a folder shadow.
std::expected<GitStateResult, IoError> folder_git_state(const FolderRecord &folder, std::string_view fuse_bin);

} // namespace ws
