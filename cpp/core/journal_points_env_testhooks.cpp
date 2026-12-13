// SPDX-License-Identifier: GPL-2.0-or-later
//
// The testhooks half of journal_point_kill_env (Go hooks_test_build.go
// testHookEnv). Compiled only when WS_TESTHOOKS is on.

#include "core/journal_points.hpp"

namespace ws {

std::string journal_point_kill_env() { return "BUILD_SNAPSHOTTER_TEST_KILL_AT"; }

std::string journal_point_store_kill_env() { return "BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT"; }

} // namespace ws
