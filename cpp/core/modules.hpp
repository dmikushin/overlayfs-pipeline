// SPDX-License-Identifier: GPL-2.0-or-later
//
// Submodule mirrors (CPPD-GIT S3). Port of internal/engine/modules.go
// gitlinks, receiveModules, checkModules, importModulesIn, spool, and of
// journal.go sweepIncoming.
//
// The service keeps one bare mirror per submodule path under
// projects/<name>.modules/<path>.git and pins every received commit at
// refs/pipeline/<oid> before the caller may move the published line.

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/git_source.hpp"

namespace ws {

/// A kill of spool between CreateTemp and its unlink leaves a file this old
/// (journal.go atomicTempAge). A live spool unlinks the name at once, so a
/// younger file is a spool still being written and is kept.
inline constexpr std::chrono::minutes kAtomicTempAge{1};

inline constexpr std::int64_t kMaxSpoolBytes = 16LL << 30;
inline constexpr int kMaxModuleEntries = 4096;

struct Gitlink {
    std::string path;
    std::string name;
    std::string commit;
};

/// projects/<name>.modules/<mod-path>.git (modules.go mirrorPath).
std::string mirror_path(const GitSourceProject &project, std::string_view mod_path);

/// gitlinks. The .gitmodules blob is optional: a commit without one still
/// lists 160000 entries, and the submodule name falls back to the path.
std::expected<std::vector<Gitlink>, IoError> gitlinks(const std::string &dir, std::string_view commit);

/// modulePacks. Collects the recursive submodule packs as Go archive/tar bytes.
/// OLD is empty for up --source, or the prior main-line commit for a landing.
std::expected<std::string, IoError> module_packs(const std::string &repo_dir, std::string_view commit,
                                                 std::string_view old);

/// receiveModules. STREAM is the tar the client wrote (archive/tar, one
/// <path>.pack per submodule, PAX record OVERLAY.commit). The kill point
/// modules-ref-created fires after that commit's pin ref is created, once per
/// entry.
std::expected<void, IoError> receive_modules(const GitSourceProject &project, std::string_view stream);

/// checkModules. The first missing submodule commit is the error, naming the
/// path and the commit.
std::expected<void, IoError> check_modules(const GitSourceProject &project, const std::string &dir,
                                           std::string_view commit, std::string_view prefix);

/// importModulesIn. MODULES nullptr skips the receive and still checks.
/// The modules lock is held across both and released before the caller takes
/// the state lock.
std::expected<void, IoError> import_modules_in(const GitSourceProject &project, const std::string *modules,
                                               std::string_view commit, const std::string &repo);

/// spool. Reads FD until EOF into an unlinked file under projects/.incoming.
/// The name is removed before the copy, so a completed spool leaves no name.
/// More than kMaxSpoolBytes is a usage error; no byte for IDLE is a refusal.
std::expected<std::string, IoError> spool(const std::string &projects, int fd, std::string_view what,
                                          std::chrono::milliseconds idle);

/// sweepIncoming. PROJECTS empty is a no-op. Removes regular files in
/// projects/.incoming older than kAtomicTempAge. A second call is a no-op.
void sweep_incoming(std::string_view projects);

} // namespace ws
