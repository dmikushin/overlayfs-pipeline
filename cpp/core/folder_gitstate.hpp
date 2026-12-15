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

} // namespace ws
