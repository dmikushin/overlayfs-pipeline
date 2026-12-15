// SPDX-License-Identifier: GPL-2.0-or-later
//
// wscore_control: the control-socket server for this slice, and the stub it
// execs for an allowed request. It never binds the live socket; serve() refuses
// that path before socket().

#include "core/commands.hpp"
#include "core/control_server.hpp"
#include "core/supervisor.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

std::string need(int &i, int argc, char **argv, const char *flag) {
    if (i + 1 >= argc) {
        std::fprintf(stderr, "control: %s needs a value\n", flag);
        std::exit(2);
    }
    return argv[++i];
}

} // namespace

int main(int argc, char **argv) {
    if (argc >= 2) {
        const std::string mode = argv[1];
        if (mode == "--request-stub" || mode == "--request-stub-hold") {
            return ws::control::stub_main(argc, argv);
        }
        if (mode == "--request") {
            return ws::commands::request_main(argc, argv);
        }
        if (mode == "request-supervisor") {
            return ws::supervisor::supervise_request(argc - 1, argv + 1);
        }
        if (ws::commands::domain_command(mode)) {
            // supervisor.go execs `<self> COMMAND -config FILE ...`; request_main
            // owns the C++ command dispatch and gets the config through the
            // environment that spawn_request supplied.
            std::vector<char *> request;
            request.reserve(static_cast<size_t>(argc) + 1);
            request.push_back(argv[0]);
            request.push_back(const_cast<char *>("--request"));
            request.push_back(argv[1]);
            for (int i = 2; i < argc; ++i) {
                if (std::string_view(argv[i]) == "-config" && i + 1 < argc) {
                    ++i;
                    continue;
                }
                request.push_back(argv[i]);
            }
            request.push_back(nullptr);
            return ws::commands::request_main(static_cast<int>(request.size()) - 1, request.data());
        }
    }
    ws::control::ServerOptions options;
    options.stub_path = argc > 0 ? argv[0] : "";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--control") {
            options.socket_path = need(i, argc, argv, "--control");
        } else if (arg == "--ready") {
            options.ready_path = need(i, argc, argv, "--ready");
        } else if (arg == "--request-timeout-seconds") {
            options.request_timeout_seconds = std::atoi(need(i, argc, argv, "--request-timeout-seconds").c_str());
        } else if (arg == "--max-clients") {
            options.max_clients = std::atoi(need(i, argc, argv, "--max-clients").c_str());
        } else if (arg == "--max-clients-per-uid") {
            options.max_clients_per_uid = std::atoi(need(i, argc, argv, "--max-clients-per-uid").c_str());
        } else if (arg == "--read-only-clients") {
            options.read_only_clients = std::atoi(need(i, argc, argv, "--read-only-clients").c_str());
        } else if (arg == "--cleanup-timeout-seconds") {
            options.cleanup_timeout_seconds = std::atoi(need(i, argc, argv, "--cleanup-timeout-seconds").c_str());
        } else if (arg == "--stub") {
            options.stub_path = need(i, argc, argv, "--stub");
        } else if (arg == "--log-file") {
            options.log_file = need(i, argc, argv, "--log-file");
        } else if (arg == "--state-dir") {
            options.state_dir = need(i, argc, argv, "--state-dir");
        } else if (arg == "--request-audit-record") {
            options.request_audit_record = need(i, argc, argv, "--request-audit-record");
        } else if (arg == "--request-id") {
            options.request_id = need(i, argc, argv, "--request-id");
        } else if (arg == "--stub-hold") {
            options.stub_hold = true;
        } else if (arg == "--config") {
            options.config_path = need(i, argc, argv, "--config");
        } else {
            std::fprintf(stderr, "control: unknown argument %s\n", arg.c_str());
            return 2;
        }
    }
    if (options.socket_path.empty()) {
        std::fprintf(stderr, "control: --control PATH is required\n");
        return 2;
    }
    return ws::control::serve(options);
}
