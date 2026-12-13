// SPDX-License-Identifier: GPL-2.0-or-later
//
// The child environment scrub (CPPD-CRASH gate G0.4, hooks_release.go
// scrubEnv): a release passes no variable whose NAME contains "_TEST_" to a
// child. The testhooks build passes the environment unchanged, because its
// harness sets the hooks for the processes it starts.

#include <string>
#include <vector>

#include "core/child_env.hpp"
#include "core/killpoint.hpp"
#include "support.hpp"

namespace {

using ws::scrub_env;

TEST(ChildEnv, NamesContainingTestAreDropped) {
    const std::vector<std::string> env = {
        "PATH=/usr/bin",
        "BUILD_SNAPSHOTTER_TEST_KILL_AT=atomic-temp",
        "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=/run/once",
        "BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT=record",
        "MY_TEST=1",
        "TESTING=1",
        "SOME_TESTED_THING=1",
        "VALUE_IS_TEST_OK=1",
        "HOME=/home/x",
    };
    const std::vector<std::string> scrubbed = scrub_env(env);
#if defined(WS_TESTHOOKS)
    EXPECT_EQ(scrubbed, env) << "the testhooks build passes the environment unchanged";
#else
    // A name without the substring "_TEST_" keeps its variable, however
    // test-like it looks: MY_TEST (no trailing underscore), TESTING and
    // SOME_TESTED_THING have none. The expected list is Go scrubEnv's output on
    // this input (hooks_release.go:24-33, run on the same nine variables).
    std::string joined;
    for (const std::string &kv : scrubbed) { joined += kv; joined += '|'; }
    EXPECT_EQ(joined, "PATH=/usr/bin|MY_TEST=1|TESTING=1|SOME_TESTED_THING=1|HOME=/home/x|");
#endif
}

TEST(ChildEnv, RuleIsOnTheNameNotTheValue) {
    // A value that mentions _TEST_ is data, not a variable the child reads as
    // its own environment, and Go's strings.Cut(name, "=") keeps it.
    const std::vector<std::string> env = {"NOTE=a_TEST_b"};
    EXPECT_EQ(ws::scrubbed_name("NOTE"), false);
    EXPECT_EQ(ws::scrubbed_name("A_TEST_B"), true);
    EXPECT_EQ(ws::scrubbed_name("_TEST_"), true);
    EXPECT_EQ(ws::scrubbed_name("TEST_"), false);
    EXPECT_EQ(ws::scrubbed_name(""), false);
#if !defined(WS_TESTHOOKS)
    EXPECT_EQ(scrub_env(env), env);
#endif
}

} // namespace
