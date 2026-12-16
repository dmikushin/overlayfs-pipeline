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
#include "core/fsread.hpp"
#include "core/identity.hpp"
#include "core/killpoint.hpp"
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
        if (mode == "-version" || mode == "--version" || mode == "version") {
            std::printf("workspaced commit=%s built=%s state_format=%d testhooks=%s\n",
                        ws::release_id(WS_RELEASE_COMMIT, WS_RELEASE_DIRTY != 0).c_str(), WS_RELEASE_DATE,
                        ws::kStateFormatVersion, ws::testhooks_built() ? "on" : "off");
            return 0;
        }
        if (mode == "handover") {
            // checkRelease executes this probe against the release that a
            // daemon will exec. The operator-side pid scan is dispatched by
            // workspace; this is the daemon binary's compatibility marker.
            std::fprintf(stderr, "usage: workspaced handover PREFIX (absolute; the daemons run PREFIX/current/workspaced)\n");
            return 2;
        }
        if (mode == "serve") {
            // Main's FlagSet parses serve before loading config, logging and
            // the shared state-format gate. No serve-specific hand parser.
            std::string config_path;
            bool help = false;
            std::string flag_error;
            std::vector<std::string> positional;
            for (int i = 2; i < argc; ++i) {
                const std::string arg = argv[i];
                if (arg == "-h" || arg == "-help" || arg == "--help") {
                    help = true;
                    break;
                }
                if (arg == "-config" || arg == "--config") {
                    if (i + 1 >= argc) {
                        flag_error = "flag needs an argument: -config";
                        break;
                    }
                    config_path = argv[++i];
                    continue;
                }
                if (arg.starts_with("-config=") || arg.starts_with("--config=")) {
                    config_path = arg.substr(arg.find('=') + 1);
                    continue;
                }
                if (arg.size() > 1 && arg[0] == '-') {
                    flag_error = "flag provided but not defined: " + arg;
                    break;
                }
                positional.push_back(arg);
            }
            const std::string usage = "Usage of serve:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n";
            if (help) {
                std::fputs(usage.c_str(), stderr);
                return 0;
            }
            if (!flag_error.empty()) {
                std::fputs((flag_error + "\n" + usage).c_str(), stderr);
                std::fputs(ws::slog_text_line(flag_error, {{"component", "workspaced"}, {"exit", "2"}}).c_str(), stderr);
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
            ws::LogConfig logging;
            logging.config_path = cfg->path;
            logging.config_json = cfg->config_json;
            logging.log_file = cfg->log_file;
            logging.state_dir = cfg->state;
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
                                                       " is not supported by this release (" + ws::release_id(WS_RELEASE_COMMIT, WS_RELEASE_DIRTY != 0) +
                                                       " reads format " + std::to_string(ws::kStateFormatVersion) +
                                                       " and migrates older ones at the daemon's start): activate a release that supports format " +
                                                       std::to_string(*format) :
                                                    format.error();
                const int code = format ? 75 : 1;
                report(ws::Level::Error, error, code);
                return code;
            }
            if (!positional.empty()) {
                report(ws::Level::Error, "serve takes no positional arguments", 2);
                return 2;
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
        if (mode == "audit-append") {
            return ws::audit_append_main();
        }
        if (mode == "fs-read") {
            return ws::fsread::main();
        }
        if (mode == "mount-worker") {
            return ws::mount_worker_main(argc - 2, argv + 2);
        }
        if (mode == "mount-worker-wait") {
            return ws::mount_worker_wait(argc - 1, argv + 1);
        }
        if (mode == "fork-mount-helper") {
            return ws::fork_mount_helper(argc - 1, argv + 1);
        }
        if (mode == "request-supervisor") {
            return ws::supervisor::supervise_request(argc - 1, argv + 1);
        }
        if (mode == "folder-mount" || mode == "folder-job") {
            std::vector<std::string> args;
            for (int i = 2; i < argc; ++i) {
                args.emplace_back(argv[i]);
            }
            return ws::commands::run_folder_unit(mode, args, argv[0]);
        }
        if (mode == "build-exec-gate") {
            return ws::build_exec_gate_main(argc - 1, argv + 1);
        }
        const bool daemon_request = std::getenv("BUILD_SNAPSHOTTER_REQUEST") != nullptr;
        if (ws::commands::domain_command(mode) || mode == "folder" ||
            (mode == "project" && daemon_request) || ws::request::handles(mode)) {
            return ws::commands::dispatch_main(argc, argv);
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
        if (mode == "pause" || mode == "resume" || mode == "generation" || mode == "project" ||
            mode == "check-state" || mode == "journal-points" || mode == "init" ||
            (mode != "daemon" && !mode.starts_with('-'))) {
            // Go main's FlagSet default prints Main's usage for an unknown
            // command before it can be mistaken for a control-server option.
            // daemon is not one of them: main.go:441 runs it through daemon(),
            // which the control server below serves (main.go:304 admits it in
            // the FlagSet switch), and a Go handover execs the successor with
            // the predecessor's own argv, `daemon -config FILE`.
            return ws::commands::dispatch_main(argc, argv);
        }
    }
    ws::control::ServerOptions options;
    options.stub_path = argc > 0 ? argv[0] : "";
    for (int i = 0; i < argc; ++i) {
        options.argv.emplace_back(argv[i] == nullptr ? "" : argv[i]);
    }
    const bool daemon = argc >= 2 && std::string(argv[1]) == "daemon";
    int option_start = daemon ? 2 : 1;
    std::string daemon_config;
    if (daemon) {
        // main.go's serviceUmask for daemon (main.go:249-255), before anything
        // the daemon creates.
        (void)::umask(0027);
        for (int i = option_start; i < argc; ++i) {
            const std::string arg = argv[i];
            if ((arg == "-config" || arg == "--config") && i + 1 < argc) {
                daemon_config = argv[++i];
            } else if (arg.starts_with("-config=") || arg.starts_with("--config=")) {
                daemon_config = arg.substr(arg.find('=') + 1);
            }
        }
        auto cfg = ws::commands::load_serving_config(daemon_config);
        if (!cfg || !cfg->error.empty()) {
            std::fputs(ws::commands::config_refusal_text(cfg ? cfg->error : cfg.error()).c_str(), stderr);
            return 1;
        }
        options.socket_path = cfg->control;
        options.config_path = daemon_config;
        // Go's daemon serves from the loaded config: its audit log, state
        // directory and timeouts are the document's (daemon.go setupLogging,
        // runRequest).
        options.log_file = cfg->log_file;
        options.state_dir = cfg->state;
        options.request_timeout_seconds = static_cast<int>(cfg->request_timeout_seconds);
        options.cleanup_timeout_seconds = cfg->cleanup_timeout_seconds;
        // Go's config.go:183-194: max_clients_per_uid defaults to
        // min(64, max_clients) and is capped at max_clients; read_only_clients
        // defaults to 16. All three are read from the document, not the
        // CLI/test defaults of ServerOptions.
        const int max_clients = cfg->max_clients > 0 ? static_cast<int>(cfg->max_clients) : 1;
        options.max_clients = max_clients;
        const int per_uid = cfg->max_clients_per_uid > 0 ? static_cast<int>(cfg->max_clients_per_uid) : 64;
        options.max_clients_per_uid = per_uid < max_clients ? per_uid : max_clients;
        options.read_only_clients =
            cfg->read_only_clients > 0 ? static_cast<int>(cfg->read_only_clients) : 16;
        return ws::control::serve(options);
    }
    for (int i = option_start; i < argc; ++i) {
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
