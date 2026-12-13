// SPDX-License-Identifier: GPL-2.0-or-later
//
// The release half of journal_point_kill_env (Go hooks_release.go
// testHookEnv). This file is compiled only when WS_TESTHOOKS is off, so the
// variable name is not a string in the release library. tests/release_strings_test.cpp
// reads the sample binary and fails if it is.

#include "core/journal_points.hpp"

namespace ws {

std::string journal_point_kill_env() { return "none-in-release"; }

std::string journal_point_store_kill_env() { return "none-in-release"; }

} // namespace ws
