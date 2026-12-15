// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/build_exec_gate.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace ws {

int build_exec_gate_main(int argc, char **argv) {
    if (argc < 3 || std::strcmp(argv[1], "--") != 0) {
        std::fprintf(stderr, "build-exec-gate -- COMMAND [ARG...]\n");
        return 2;
    }
    char byte = 0;
    ssize_t read = 0;
    do {
        read = ::read(3, &byte, 1);
    } while (read < 0 && errno == EINTR);
    if (read != 1) {
        std::fprintf(stderr, "build-exec-gate: the mount worker ended before the build could start\n");
        return 1;
    }
    ::close(3);
    ::execvp(argv[2], argv + 2);
    std::fprintf(stderr, "build-exec-gate: %s\n", std::strerror(errno));
    return 1;
}

} // namespace ws
