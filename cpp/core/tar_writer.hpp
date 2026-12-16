// SPDX-License-Identifier: GPL-2.0-or-later
// archive/tar writer for the workspace client wire streams.
#pragma once

#include <cstdint>
#include <expected>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"

namespace ws {

struct TarWriteEntry {
    std::string name;
    std::string body;
    std::int64_t mode = 0644;
    std::int64_t uid = 0;
    std::int64_t gid = 0;
    std::int64_t mtime = 0;
    char typeflag = '0';
    std::map<std::string, std::string> pax;
};

/// Go archive/tar Writer output for regular entries with an integral ModTime.
/// The terminating two zero blocks are included.
std::expected<std::string, IoError> tar_write(const std::vector<TarWriteEntry> &entries);

} // namespace ws
