// SPDX-License-Identifier: GPL-2.0-or-later
//
// The testhooks build's scrub_env: the environment passes unchanged (its
// harness sets the hooks for the processes it starts; hooks_test_build.go
// scrubEnv). Compiled into the testhooks library only.

#include <vector>

#include "core/child_env.hpp"

namespace ws {

std::vector<std::string> scrub_env(const std::vector<std::string> &env) { return env; }

} // namespace ws
