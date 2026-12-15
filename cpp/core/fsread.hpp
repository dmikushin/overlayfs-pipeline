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

} // namespace ws::fsread
