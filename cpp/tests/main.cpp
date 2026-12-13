// SPDX-License-Identifier: GPL-2.0-or-later
//
// The test binary's main: helper modes a test can exec the binary into, and
// otherwise gtest's runner. exec starts the helper with the envp the test
// passes, which is also how the daemon runs a request (one child per request).
//
//   <binary> --die POINT                 hit POINT; exit 3 when it returns
//   <binary> --write-kill PATH BYTES POINT
//                                        atomic_write(PATH, BYTES) with
//                                        BUILD_SNAPSHOTTER_TEST_KILL_AT=POINT
//                                        set in this process; exit 0 or 1
//   <binary> --gtest_filter=...          gtest

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <gtest/gtest.h>

#include "core/atomic_write.hpp"
#include "core/journal.hpp"
#include "core/killpoint.hpp"

namespace {

int helper_main(int argc, char **argv) {
    if (argc < 2) {
        return -1;
    }
    const std::string mode = argv[1];
    if (mode == "--die" && argc == 3) {
        ws::testhook::die(argv[2]);
        return 3;
    }
    if (mode == "--write-kill" && argc == 5) {
        setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", argv[4], 1);
        const auto r = ws::atomic_write(argv[2], argv[3]);
        return r ? 0 : 1;
    }
    // Journal write through write_purge_journal, so the kill is inside the
    // journal writer's atomic_write, not a bare write. argv: STATE NEWPATH POINT.
    if (mode == "--purge-kill" && argc == 5) {
        setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", argv[4], 1);
        ws::Layout layout;
        layout.state = argv[2];
        const auto r = ws::write_purge_journal(layout, "demo", {argv[3]});
        return r ? 0 : 1;
    }
    if (mode.rfind("--gtest", 0) == 0 || mode.rfind("-", 0) != 0) {
        return -1; // not a helper mode: gtest's own arguments
    }
    std::fprintf(stderr, "helper: unknown mode %s\n", mode.c_str());
    return 2;
}

} // namespace

int main(int argc, char **argv) {
    const int helper = helper_main(argc, argv);
    if (helper >= 0) {
        return helper;
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
