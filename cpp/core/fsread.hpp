// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <expected>
#include <string>

namespace ws::fsread {

inline constexpr char kHelperEnv[] = "BUILD_SNAPSHOTTER_FS_READ_HELPER";

/// `fs-read`: one JSON request on stdin, one JSON reply on stdout.
int main();

/// Read PATH through an isolated helper and then parse its returned bytes. No
/// caller filesystem descriptor reaches the helper, and a stuck read expires
/// after Go's fixed configReadBound.
std::expected<std::string, std::string> read_config_bounded(const std::string &path);

/// Read the state format through the fs-read helper, bounded by
/// request_timeout_seconds as checkStateFormatBounded does in Go.
std::expected<int, std::string> read_format_bounded(const std::string &config_path, const std::string &state,
                                                    int64_t request_timeout_seconds);

} // namespace ws::fsread
