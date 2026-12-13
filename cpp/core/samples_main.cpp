// SPDX-License-Identifier: GPL-2.0-or-later
//
// A sample program linked against wscore, built in both configurations. It is
// what tests/release_strings_test.cpp reads: the strings of the sample linked
// against the release library must not contain BUILD_SNAPSHOTTER_TEST_KILL_AT,
// and the sample linked against the testhooks library must.
//
// It also answers one question on its own for an operator:
//   wscore_samples             print "testhooks=off|on"
//   wscore_samples hooks       the same
//   wscore_samples write PATH  atomic_write PATH with "sample\n"
//   wscore_samples kill POINT  hit POINT in this process (testhooks only)
//   wscore_samples lock PATH MS  lock_verified PATH exclusively, holding it
//                              until stdin closes (the lock test's holder)

#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include "core/atomic_write.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"

int main(int argc, char **argv) {
    using namespace std::chrono_literals;
    const std::string_view command = argc > 1 ? argv[1] : "hooks";
    if (command == "hooks") {
        std::printf("testhooks=%s\n", ws::testhooks_built() ? "on" : "off");
        return 0;
    }
    if (command == "write" && argc == 3) {
        auto r = ws::atomic_write(argv[2], "sample\n");
        if (!r) {
            std::fprintf(stderr, "wscore_samples: atomic_write %s: %s\n", argv[2],
                         r.error().to_string().c_str());
            return 1;
        }
        return 0;
    }
    if (command == "kill" && argc == 3) {
        WS_KILL_POINT(std::string_view(argv[2]));
        return 0;
    }
    if (command == "lock" && argc == 4) {
        auto r = ws::lock_verified(argv[2], ws::LockMode::Exclusive, 1000ms, "sample");
        if (!r) {
            std::fprintf(stderr, "wscore_samples: lock %s: errno %d\n", argv[2],
                         r.error().errno_value);
            return 1;
        }
        // Hold the lock until stdin closes: the descriptor in R stays alive
        // until process exit.
        std::fprintf(stdout, "locked\n");
        std::fflush(stdout);
        char c;
        while (::read(0, &c, 1) > 0) {
        }
        return 0;
    }
    std::fprintf(stderr,
                 "usage: wscore_samples [hooks | write PATH | kill POINT | lock PATH TIMEOUT_MS]\n");
    return 2;
}
