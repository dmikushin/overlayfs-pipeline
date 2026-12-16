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
    /// Go's ModTime sub-second part (0..999999999); non-zero asks for a PAX
    /// mtime record and selects PAX over USTAR, as tar.Writer does for
    /// FormatPAX with a nanosecond ModTime.
    std::int64_t mtime_nsec = 0;
    /// Symlink target (tar Header.Linkname); empty for other entries.
    std::string linkname;
};

/// Go archive/tar Writer headers for one entry: the PAX extended header (when
/// needed) and the entry's 512-byte header. The body and its block padding are
/// written separately, so callers can stream a file's bytes.
std::expected<std::string, IoError> tar_entry_headers(const TarWriteEntry &entry, std::int64_t body_size);

/// Go archive/tar Writer output for regular entries with an integral ModTime.
/// The terminating two zero blocks are included.
std::expected<std::string, IoError> tar_write(const std::vector<TarWriteEntry> &entries);

/// The two terminating zero blocks (tar.Writer.Close's trailer).
void tar_write_trailer(std::string &out);

} // namespace ws
