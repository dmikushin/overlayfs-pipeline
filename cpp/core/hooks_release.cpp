// SPDX-License-Identifier: GPL-2.0-or-later
//
// The kill hook of the release library (WS_TESTHOOKS=OFF; the Go counterpart is
// hooks_release.go). Selected by CMake in place of hooks_testhooks.cpp.
//
// A release carries no test hook: die() is empty, no environment variable is
// read, and no BUILD_SNAPSHOTTER_TEST_* name is compiled in. The test
// tests/release_strings_test.cpp reads the sample binary linked against this
// library and fails if byte strings exist at all, which is what keeps a future
// edit from turning this into a runtime check.

#include "core/killpoint.hpp"

namespace ws::testhook {

std::string_view configured_kill_at() { return {}; }

std::string_view configured_store_kill_at() { return {}; }

std::string configured_boot_id() { return {}; }

bool claim_once(std::string_view) { return false; }

void die(std::string_view) noexcept {}

void publish_delay() {}

bool snapserve_silent() { return false; }

bool snapserve_open_delay(std::string_view, const std::function<bool()> &) { return true; }

void job_gate(std::string_view, std::string_view) {}

JobTrace::JobTrace(std::string_view, std::string_view, std::string_view) {}
JobTrace::~JobTrace() = default;

void die_store(std::string_view) noexcept {}

std::string test_hook(std::string_view) { return {}; }

std::string test_hook_prefix() { return {}; }

} // namespace ws::testhook
