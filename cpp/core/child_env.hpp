// SPDX-License-Identifier: GPL-2.0-or-later
//
// The environment a child process inherits from this service (port of
// internal/engine/hooks_release.go scrubEnv and hooks_test_build.go scrubEnv;
// CPPD-CRASH sections 0.1 and 1.1 point 5, gate G0.4).

#pragma once

#include <string>
#include <vector>

namespace ws {

/// scrub_env removes from ENV (as "NAME=VALUE" entries) every variable whose
/// NAME contains "_TEST_".
///
/// In a release this is a load-bearing property, not hygiene: a release has no
/// kill hook, so nothing a build it runs could set under such a name (a script
/// exporting BUILD_SNAPSHOTTER_TEST_KILL_AT, a Makefile exporting its own
/// _TEST_ variable) may reach a child that does have one. In the testhooks
/// build the environment passes unchanged: the harness sets the hooks for the
/// processes it starts.
std::vector<std::string> scrub_env(const std::vector<std::string> &env);

/// The same rule on one variable name: whether scrub_env would drop it.
bool scrubbed_name(std::string_view name);

} // namespace ws
