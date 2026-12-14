// SPDX-License-Identifier: GPL-2.0-or-later
//
// wscore_handover: the process a predecessor execs, and the one a test starts.
// `handover` with no prefix prints the usage line checkRelease searches for.
// `--reset-started RECORD` empties the test-started record; `--launch
// --reset-started RECORD ARGV...` does that and then execs ARGV, which is how
// ctest empties the record before every test of the test binary.
// A serving process is `--control PATH` or `daemon -config FILE` (the argv Go's
// startSuccessor keeps). It never binds the live socket; serve() refuses that
// path before socket().

#include "core/handover.hpp"
#include "core/json_go.hpp"

#include <cerrno>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

std::string need(int &i, int argc, char **argv, const char *flag) {
    if (i + 1 >= argc) {
        std::fprintf(stderr, "handover: %s needs a value\n", flag);
        std::exit(2);
    }
    return argv[++i];
}

std::string control_from_config(const std::string &path) {
    std::ifstream in(path);
    if (!in) {
        std::fprintf(stderr, "handover: open %s: %s\n", path.c_str(), std::strerror(errno));
        std::exit(1);
    }
    std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto parsed = ws::json::parse(body);
    if (!parsed || !parsed->is_object()) {
        std::fprintf(stderr, "handover: config %s: not a JSON object\n", path.c_str());
        std::exit(1);
    }
    const ws::json::Value *field = parsed->field("control");
    if (field == nullptr || field->kind() != ws::json::Value::Kind::String || field->str().empty()) {
        std::fprintf(stderr, "handover: config %s: no string field control\n", path.c_str());
        std::exit(1);
    }
    return field->str();
}

} // namespace

int main(int argc, char **argv) {
    if (argc > 1 && std::string(argv[1]) == "--launch") {
        // ctest's wrapper for every test of the binary (TEST_LAUNCHER, see
        // cpp/CMakeLists.txt): the started record is emptied once per run --
        // once per process, which is once per ctest -jN worker, and emptying
        // it again is emptying an empty file -- and then ARGV is executed.
        // --reset-started ARG is the plain form below.
        for (int i = 2; i < argc; ++i) {
            if (std::string(argv[i]) == "--reset-started" && i + 1 < argc) {
                if (::unlink(argv[i + 1]) != 0 && errno != ENOENT) {
                    std::fprintf(stderr, "handover: --reset-started: unlink %s: %s\n", argv[i + 1],
                                 std::strerror(errno));
                    return 1;
                }
                ++i;
            } else {
                ::execvp(argv[i], argv + i);
                std::fprintf(stderr, "handover: --launch: exec %s: %s\n", argv[i], std::strerror(errno));
                return 1;
            }
        }
        std::fprintf(stderr, "handover: --launch --reset-started RECORD needs a program\n");
        return 2;
    }
    if (argc == 3 && std::string(argv[1]) == "--reset-started") {
        // ctest's step before the test binary's tests (cpp/CMakeLists.txt):
        // the record of PIDs a handover test started is emptied, so a binary
        // killed before its last test read it (a ctest SIGKILL) cannot make
        // the next run fail on a leak of this one. This program binds nothing.
        if (::unlink(argv[2]) != 0 && errno != ENOENT) {
            std::fprintf(stderr, "handover: --reset-started: unlink %s: %s\n", argv[2], std::strerror(errno));
            return 1;
        }
        std::fprintf(stderr, "handover: started record emptied: %s\n", argv[2]);
        return 0;
    }
    if (argc >= 2 && std::string(argv[1]) == "handover") {
        // checkRelease runs `<exe> handover` and looks for this substring.
        // A prefix is the operator command (handover.go handoverCommand); this
        // slice's binary is the successor, not the /proc scanner.
        std::fprintf(stderr, "%s\n", ws::handover::usage_line().c_str());
        return 2;
    }
    ws::handover::ServeOptions options;
    for (int i = 0; i < argc; ++i) {
        options.argv.emplace_back(argv[i] == nullptr ? "" : argv[i]);
    }
    std::string config;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--control") {
            options.socket_path = need(i, argc, argv, "--control");
        } else if (arg == "--ready") {
            options.ready_path = need(i, argc, argv, "--ready");
        } else if (arg == "-config" || arg == "--config") {
            config = need(i, argc, argv, arg.c_str());
        } else if (arg.starts_with("-config=")) {
            config = arg.substr(std::string("-config=").size());
        } else if (arg.starts_with("--config=")) {
            config = arg.substr(std::string("--config=").size());
        } else if (arg == "daemon") {
            continue;
        } else {
            std::fprintf(stderr, "handover: unknown argument %s\n", arg.c_str());
            return 2;
        }
    }
    if (options.socket_path.empty() && !config.empty()) {
        options.socket_path = control_from_config(config);
    }
    if (options.socket_path.empty()) {
        std::fprintf(stderr, "handover: --control PATH is required\n");
        return 2;
    }
    return ws::handover::serve(options);
}
