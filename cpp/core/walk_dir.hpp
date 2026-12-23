// SPDX-License-Identifier: GPL-2.0-or-later
//
// filepath.WalkDir and os.ReadDir. A client's upper holds directories nobody
// may enter; std::filesystem::recursive_directory_iterator throws there from
// its range-for increment, which ended the daemon (its folder pass measures
// every upper).

#pragma once

#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "core/atomic_write.hpp"

namespace ws {

/// The names in DIR, sorted as os.ReadDir sorts them; the errno of a failure.
std::expected<std::vector<std::string>, int> read_names(const std::string &dir);

enum class Walk { Continue, SkipDir, SkipAll };
struct WalkEntry {
    const std::string &path;
    std::string name;
    bool is_dir;
    /// Set in the second call for a directory that could not be read, and in
    /// the only call for a root that is not there.
    const IoError *error;
};
using WalkFn = std::function<std::expected<Walk, IoError>(const WalkEntry &)>;

/// filepath.WalkDir: every entry of ROOT in name order, ROOT first; FN's error or
/// answer decides as Go's does.
std::expected<void, IoError> walk_dir(const std::string &root, const WalkFn &fn);

} // namespace ws
