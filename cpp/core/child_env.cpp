// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/hooks_release.go scrubEnv (24-33) and
// hooks_test_build.go scrubEnv (34): the rule is the release's, and the
// testhooks build is the one place that must NOT apply it.
//
// The rule (scrubbed_name) is here; the build's scrub_env body is in
// child_env_release.cpp or child_env_testhooks.cpp, selected by CMake, the same
// split as the kill hook. A branch or an `if constexpr` on the build inside one
// unit was tried first and is NOT used: in a release build of this tree
// `if constexpr (false) { A } else { B }` assembled as A whenever the else
// referenced a helper (only the else's body reached by `return` at top level
// behaved), which is a constant-folding behaviour this code must not depend on.

#include "core/child_env.hpp"

#include <string_view>

namespace ws {

// "..._TEST_..." at least: the Go rule is strings.Contains(name, "_TEST_"),
// and a variable's name is never shorter.
bool scrubbed_name(std::string_view name) {
    const std::string_view needle = "_TEST_";
    return name.size() >= needle.size() &&
           name.find(needle) != std::string_view::npos;
}

} // namespace ws
