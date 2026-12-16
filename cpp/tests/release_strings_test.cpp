// SPDX-License-Identifier: GPL-2.0-or-later
//
// The two-configuration split, read off the binary (CPPD-CRASH gate G1.2, the
// Go TestReleaseBinaryHasNoTestHooks): the sample program is linked against the
// wscore of the configuration under test, and
//   - in the release its printable strings carry no BUILD_SNAPSHOTTER_TEST_* name
//     and it prints testhooks=off;
//   - in the testhooks build the names are there and it prints testhooks=on.
// Reading the same binary the test runs from is what makes the reading a fact
// about the configuration, not about a file someone built elsewhere.

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "core/killpoint.hpp"
#include "support.hpp"

#ifndef WS_SAMPLES
#error "WS_SAMPLES: the path of the wscore_samples binary of this configuration"
#endif

namespace {

const char *const kHookNames[] = {"BUILD_SNAPSHOTTER_TEST_KILL_AT",
                                  "BUILD_SNAPSHOTTER_TEST_KILL_ONCE",
                                  "BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT",
                                  "BUILD_SNAPSHOTTER_TEST_PUBLISH_DELAY_MS",
                                  "BUILD_SNAPSHOTTER_TEST_PLUGIN_SILENT"};

// Go TestReleaseBinaryHasNoTestHooks also forbids this prefix. It is not a
// name this library compiles in either configuration.
const char *const kForbiddenPrefixes[] = {"OVERLAYFS_PIPELINE_TEST_"};

std::string samples_output() {
    int pipe_fds[2];
    if (::pipe(pipe_fds) != 0) {
        return "";
    }
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::close(pipe_fds[0]);
        ::dup2(pipe_fds[1], 1);
        ::execl(WS_SAMPLES, WS_SAMPLES, "hooks", static_cast<char *>(nullptr));
        ::_exit(127);
    }
    ::close(pipe_fds[1]);
    std::string out;
    char buf[128];
    ssize_t n;
    while ((n = ::read(pipe_fds[0], buf, sizeof buf)) > 0) {
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipe_fds[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    return out;
}

TEST(ReleaseStrings, ConfigurationIsVisibleInTheSampleBinary) {
    const std::vector<std::string> strings = ws::test::strings_of(WS_SAMPLES);
    ASSERT_FALSE(strings.empty()) << "no printable strings in " << WS_SAMPLES;
    for (const char *name : kHookNames) {
        const bool present =
            std::any_of(strings.begin(), strings.end(), [name](const std::string &s) {
                return s.find(name) != std::string::npos;
            });
#if defined(WS_TESTHOOKS)
        EXPECT_TRUE(present) << name << " must be in the testhooks binary " << WS_SAMPLES;
#else
        EXPECT_FALSE(present) << name << " is in the release binary " << WS_SAMPLES;
#endif
    }
    for (const char *prefix : kForbiddenPrefixes) {
        const bool present =
            std::any_of(strings.begin(), strings.end(), [prefix](const std::string &s) {
                return s.find(prefix) != std::string::npos;
            });
        EXPECT_FALSE(present) << prefix << " is in " << WS_SAMPLES;
    }
    EXPECT_EQ(samples_output(), (ws::testhooks_built() ? "testhooks=on\n" : "testhooks=off\n"));
}

} // namespace
