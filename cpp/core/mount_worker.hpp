// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string>
#include <vector>

#include "core/snapstore.hpp"

namespace ws {

// Go main.go execute/mounted: run ARGV in a new user, mount and PID namespace
// after mounting SNAPSHOT at TARGET. The parent returns the command's status.
int run_mount_worker(const std::string &target, const std::vector<SnapMount> &snapshot,
                     const std::vector<std::string> &argv);

} // namespace ws
