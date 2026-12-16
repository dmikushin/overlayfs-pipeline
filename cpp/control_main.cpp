// SPDX-License-Identifier: GPL-2.0-or-later
//
// wscore_control: the control-socket server for this slice, and the stub it
// execs for an allowed request. It never binds the live socket; serve() refuses
// that path before socket().

#include "core/agent_client.hpp"
#include "core/audit.hpp"
#include "core/build_exec_gate.hpp"
#include "core/commands.hpp"
#include "core/control_server.hpp"
#include "core/identity.hpp"
#include "core/mount_worker.hpp"
#include "core/quota.hpp"
#include "core/path_util.hpp"
#include "core/request_updown.hpp"
#include "core/snapserve.hpp"
#include "core/store_maintenance.hpp"
#include "core/supervisor.hpp"

#include <chrono>
#include <csignal>
#include <cerrno>
#include <cstdio>
#include <sys/stat.h>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace {

volatile sig_atomic_t serve_stopped = 0;

void stop_serve(int) { serve_stopped = 1; }

std::string need(int &i, int argc, char **argv, const char *flag) {
    if (i + 1 >= argc) {
        std::fprintf(stderr, "control: %s needs a value\n", flag);
        std::exit(2);
    }
    return argv[++i];
}

} // namespace

int main(int argc, char **argv) {
    // daemon.go installs its SIGTERM/SIGINT context before parsing and
    // loading. The control server owns the eventual self-pipe handler, but
    // blocking both signals here closes the exec-to-serve race: serve() can
    // install its handler and consume a pending stop rather than dying first.
    sigset_t start_signals {};
    sigemptyset(&start_signals);
    sigaddset(&start_signals, SIGTERM);
    sigaddset(&start_signals, SIGINT);
    // --control is a flag, not necessarily argv[1]: daemon.go creates the
    // cancellation context before parsing every daemon invocation shape.
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--control") {
            ::sigprocmask(SIG_BLOCK, &start_signals, nullptr);
            break;
        }
    }
    if (argc >= 2) {
        const std::string mode = argv[1];
        if (mode == "serve") {
            std::string config_path;
            for (int i = 2; i < argc; ++i) {
                if (std::string(argv[i]) == "-config" && i + 1 < argc) {
                    config_path = argv[++i];
                    continue;
                }
                std::fprintf(stderr, "serve: unexpected argument %s\n", argv[i]);
                return 2;
            }
            auto cfg = ws::commands::load_serving_config(config_path);
            if (!cfg || !cfg->error.empty()) {
                std::fputs(ws::commands::config_refusal_text(cfg ? cfg->error : cfg.error()).c_str(), stderr);
                return 1;
            }
            // dispatch: service commands apply UMask=0027 before listener bind.
            ::umask(0027);
            ws::Layout layout;
            layout.state = cfg->state;
            ws::LogConfig logging{cfg->log_file, cfg->state};
            auto audit = ws::AuditSession::open(logging, "serve");
            if (!audit) {
                std::fprintf(stderr, "serve: setup logging: %s\n", audit.error().to_string().c_str());
                return 1;
            }
            auto report = [&](ws::Level level, const std::string &message, int code) {
                const auto &id = (*audit)->identity();
                std::fputs(ws::slog_text_line(message,
                                               {{"component", id.component}, {"op", id.op}, {"request", id.request},
                                                {"invocation", id.invocation}, {"pid", std::to_string(id.pid)},
                                                {"exit", std::to_string(code)}},
                                               level == ws::Level::Error ? "ERROR" : "WARN")
                               .c_str(),
                           stderr);
                (*audit)->record(level, message, {ws::Attr::integer("exit", code)});
                (*audit)->flush();
            };
            auto format = ws::read_state_format(layout);
            if (!format || *format > ws::kStateFormatVersion) {
                const std::string error = format ? "state format " + std::to_string(*format) +
                                                       " is not supported by this release (" + ws::release_id(WS_RELEASE_COMMIT) +
                                                       " reads format " + std::to_string(ws::kStateFormatVersion) +
                                                       " and migrates older ones at the daemon's start): activate a release that supports format " +
                                                       std::to_string(*format) :
                                                    format.error();
                const int code = format ? 75 : 1;
                report(ws::Level::Error, error, code);
                return code;
            }
            // AuditSession::open fills state/.reserve before serveOn accepts.
            serve_stopped = 0;
            ::signal(SIGPIPE, SIG_IGN);
            ::signal(SIGTERM, stop_serve);
            ::signal(SIGINT, stop_serve);
            const auto log = [&](ws::Level level, std::string_view message,
                                 const std::vector<std::pair<std::string, std::string>> &attrs) {
                const auto &id = (*audit)->identity();
                std::vector<std::pair<std::string, std::string>> text{{"component", id.component}, {"op", id.op},
                                                                        {"request", id.request}, {"invocation", id.invocation},
                                                                        {"pid", std::to_string(id.pid)}};
                text.insert(text.end(), attrs.begin(), attrs.end());
                std::fputs(ws::slog_text_line(message, text,
                                               level == ws::Level::Warn ? "WARN" : "INFO").c_str(), stderr);
                std::vector<ws::Attr> record;
                record.reserve(attrs.size());
                for (const auto &attr : attrs) {
                    if (attr.first == "pid" || attr.first == "seconds") {
                        record.push_back(ws::Attr::integer(attr.first, std::stoll(attr.second)));
                    } else {
                        record.push_back(ws::Attr::str(attr.first, attr.second));
                    }
                }
                (*audit)->record(level, message, std::move(record));
                (*audit)->flush();
            };
            auto served = ws::serve_plugin(
                cfg->root, cfg->socket, cfg->path, [] { return serve_stopped != 0; },
                [&](ws::SnapshotStore &) {
                    ws::commands::fill_reserve(*cfg);
                    auto maintenance = std::make_shared<ws::StoreMaintenance>(*cfg, log);
                    maintenance->start([] { return serve_stopped != 0; });
                    return [maintenance] { maintenance->stop(); };
                }, log);
            if (!served) {
                report(ws::Level::Error, served.error(), 1);
                return 1;
            }
            return 0;
        }
        if (mode == "--request-stub" || mode == "--request-stub-hold") {
            return ws::control::stub_main(argc, argv);
        }
        if (mode == "--request") {
            return ws::commands::request_main(argc, argv);
        }
        if (mode == "mount-worker") {
            return ws::mount_worker_main(argc - 2, argv + 2);
        }
        if (mode == "request-supervisor") {
            return ws::supervisor::supervise_request(argc - 1, argv + 1);
        }
        if (mode == "build-exec-gate") {
            return ws::build_exec_gate_main(argc - 1, argv + 1);
        }
        const bool daemon_request = std::getenv("BUILD_SNAPSHOTTER_REQUEST") != nullptr;
        if (ws::commands::domain_command(mode) || mode == "folder" ||
            (mode == "project" && daemon_request) || ws::request::handles(mode)) {
            // daemon.go starts `<self> COMMAND -config FILE ARGV...`. Keep the
            // command and every following word intact while adapting only the
            // request_main entry marker; in particular, -config is part of the
            // request child's Go command shape, not a server-only option.
            std::vector<char *> request;
            request.reserve(static_cast<std::size_t>(argc) + 1);
            request.push_back(argv[0]);
            request.push_back(const_cast<char *>("--request"));
            request.insert(request.end(), argv + 1, argv + argc);
            request.push_back(nullptr);
            return ws::commands::request_main(argc + 1, request.data());
        }
        // main.go's dispatch of the operator commands. Each word after the
        // command belongs to that command's flag set; journal-points and init
        // are dispatched before any flag set (main.go:264, :286).
        std::vector<std::string> args;
        for (int i = 2; i < argc; ++i) {
            args.emplace_back(argv[i]);
        }
        if (mode == "agent") {
            return ws::agent::main(argc - 1, argv + 1);
        }
        if (mode == "check-quota-mount") {
            return ws::check_quota_mount_main(args);
        }
        if (mode == "pause") {
            return ws::commands::run_pause(args);
        }
        if (mode == "resume") {
            return ws::commands::run_resume(args);
        }
        if (mode == "generation") {
            return ws::commands::run_generation(args);
        }
        if (mode == "project") {
            return ws::commands::run_project(args);
        }
        if (mode == "check-state") {
            return ws::commands::run_check_state(args);
        }
        if (mode == "journal-points") {
            return ws::commands::run_journal_points(args);
        }
        if (mode == "init") {
            return ws::commands::run_init(args);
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
    if (options.config_path.empty()) {
        std::fprintf(stderr, "control: --config FILE is required\n");
        return 2;
    }
    return ws::control::serve(options);
}
