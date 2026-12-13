// SPDX-License-Identifier: GPL-2.0-or-later
//
// The test binary's main: the helper modes a test can exec the binary into, and
// otherwise gtest's runner.
//
// Why a helper mode at all: a test of the kill hook must let a process DIE in
// a controlled environment, and must not die itself. A fork inherits the parent's
// memory and environment, and (measured in this binary) whether the parent's
// setenv() reached the C library depends on which definition of the name the
// dynamic linker chose for which object -- with the system gtest 1.18.0 loaded,
// a test body's setenv() and a forked child's getenv() disagreed. exec starts
// the helper with exactly the envp it is given, resolved by the kernel, which is
// also how the daemon runs its requests (R8: one child process per request).
//
//   <binary> --die POINT            hit POINT; exit 3 when it returns
//   <binary> --write PATH BYTES     atomic_write(PATH, BYTES); exit 0 or 1
//   <binary> --write-kill PATH BYTES POINT
//                                   same, with BUILD_SNAPSHOTTER_TEST_KILL_AT=POINT
//                                   in this process's own environment
//   <binary> --lock PATH            lock_verified PATH exclusively, hold it until
//                                   stdin closes (the lock test's holder)
//   <binary> --getenv NAME          print NAME's value as this process sees it
//   <binary> --gtest_filter=...     gtest, as today

#include <unistd.h>

#include <chrono>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <gtest/gtest.h>

#include "core/atomic_write.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"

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
    if ((mode == "--write" || mode == "--write-kill") && argc >= 4) {
        if (mode == "--write-kill" && argc == 5) {
            setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", argv[4], 1);
        }
        const auto r = ws::atomic_write(argv[2], argv[3]);
        return r ? 0 : 1;
    }
    if (mode == "--lock" && argc == 3) {
        auto held = ws::lock_verified(argv[2], ws::LockMode::Exclusive,
                                      std::chrono::milliseconds(5000), "helper");
        if (!held) {
            std::fprintf(stderr, "helper: lock %s: errno %d\n", argv[2], held.error().errno_value);
            return 1;
        }
        std::printf("locked\n");
        std::fflush(stdout);
        char c;
        while (::read(0, &c, 1) > 0) {
        }
        return 0;
    }
    if (mode == "--getenv" && argc == 3) {
        const char *value = std::getenv(argv[2]);
        std::printf("%s\n", value != nullptr ? value : "");
        return 0;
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
