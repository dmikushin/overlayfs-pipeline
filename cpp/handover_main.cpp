// SPDX-License-Identifier: GPL-2.0-or-later
//
// wscore_handover: the process a predecessor execs, and the one a test starts.
// `handover` with no prefix prints the usage line checkRelease searches for.
// A serving process is `--control PATH` or `daemon -config FILE` (the argv Go's
// startSuccessor keeps). It never binds the live socket; serve() refuses that
// path before socket().

#include "core/handover.hpp"
#include "core/json_go.hpp"

#include <cerrno>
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

struct ConfigPaths {
    std::string control;
    std::string state;
};

ConfigPaths paths_from_config(const std::string &path) {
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
    const ws::json::Value *control = parsed->field("control");
    const ws::json::Value *state = parsed->field("state");
    if (control == nullptr || control->kind() != ws::json::Value::Kind::String || control->str().empty() ||
        state == nullptr || state->kind() != ws::json::Value::Kind::String || state->str().empty()) {
        std::fprintf(stderr, "handover: config %s: no string field control or state\n", path.c_str());
        std::exit(1);
    }
    return {control->str(), state->str()};
}

} // namespace

int main(int argc, char **argv) {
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
    if (!config.empty()) {
        const ConfigPaths paths = paths_from_config(config);
        if (options.socket_path.empty()) {
            options.socket_path = paths.control;
        }
        options.state_path = paths.state;
    }
    if (options.socket_path.empty()) {
        std::fprintf(stderr, "handover: --control PATH is required\n");
        return 2;
    }
    return ws::handover::serve(options);
}
