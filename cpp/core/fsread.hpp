// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace ws::fsread {

inline constexpr char kHelperEnv[] = "BUILD_SNAPSHOTTER_FS_READ_HELPER";

/// `fs-read`: one JSON request on stdin, one JSON reply on stdout.
int main();

} // namespace ws::fsread
