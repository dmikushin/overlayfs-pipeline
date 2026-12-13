// SPDX-License-Identifier: GPL-2.0-or-later
//
// The release's scrub_env: every variable whose NAME contains "_TEST_" is
// dropped (hooks_release.go scrubEnv, strings.Contains(name, "_TEST_")). This
// file is compiled into the release library only; nothing else in the release
// names the string "_TEST_".

#include <vector>

#include "core/child_env.hpp"

namespace ws {

std::vector<std::string> scrub_env(const std::vector<std::string> &env) {
    std::vector<std::string> out;
    out.reserve(env.size());
    for (const std::string &kv : env) {
        if (!scrubbed_name(kv.substr(0, kv.find('=')))) {
            out.push_back(kv);
        }
    }
    return out;
}

} // namespace ws
