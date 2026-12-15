// SPDX-License-Identifier: GPL-2.0-or-later
//
// wscore_client: the workspace program's request path. It dials
// $BUILD_SNAPSHOTTER_CONTROL (dial_control), sends one request, and exits with
// the daemon's reply exit — 75 and 128+signal included. A usage refusal from
// dial_control is exit 2 and does not connect.

#include "core/control_client.hpp"
#include "core/workspace_cache.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

std::string need(int &i, int argc, char **argv, const char *flag) {
    if (i + 1 >= argc) {
        std::fprintf(stderr, "workspace: %s needs a value\n", flag);
        std::exit(2);
    }
    return argv[++i];
}

int open_file(const std::string &path) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        std::fprintf(stderr, "workspace: open %s: %s\n", path.c_str(), std::strerror(errno));
        std::exit(1);
    }
    return fd;
}

bool request_id(const std::string &arg) {
    if (arg.size() != 12) {
        return false;
    }
    for (const char c : arg) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

void report_cache_error(const ws::IoError &error) {
    if (!error.text.empty()) {
        std::fprintf(stderr, "%s\n", error.text.c_str());
    } else {
        std::fprintf(stderr, "%s\n", error.to_string().c_str());
    }
}

int workspace_cache_command(const std::vector<std::string> &argv) {
    if (argv.size() < 2) {
        std::fprintf(stderr, "workspace: missing argument 2 (see the usage)\n");
        return 2;
    }
    if (argv[1] == "create") {
        if (argv.size() < 3) {
            std::fprintf(stderr, "workspace: missing argument 3 (see the usage)\n");
            return 2;
        }
        if (argv.size() < 4) {
            std::fprintf(stderr, "workspace: missing argument 4 (see the usage)\n");
            return 2;
        }
        if (argv.size() > 4) {
            std::fprintf(stderr, "workspace: unexpected argument %s\n", argv[4].c_str());
            return 2;
        }
        auto result = ws::workspace_cache_create(argv[2], argv[3]);
        if (!result) {
            report_cache_error(result.error());
            return 1;
        }
        std::fputs(result->c_str(), stdout);
        return 0;
    }
    if (argv[1] == "rm") {
        if (argv.size() < 3) {
            std::fprintf(stderr, "workspace: missing argument 3 (see the usage)\n");
            return 2;
        }
        if (argv.size() > 3) {
            std::fprintf(stderr, "workspace: unexpected argument %s\n", argv[3].c_str());
            return 2;
        }
        auto result = ws::workspace_cache_rm(argv[2]);
        if (!result) {
            report_cache_error(result.error());
            return 1;
        }
        std::fputs(result->c_str(), stdout);
        return 0;
    }
    std::fprintf(stderr, "workspace: unknown cache command %s\n", argv[1].c_str());
    return 2;
}

void rewrite_client_argv(std::vector<std::string> &argv) {
    if (argv.empty() || (argv[0] != "down" && argv[0] != "config" && argv[0] != "logs")) {
        return;
    }
    std::vector<std::string> rewritten{argv[0]};
    for (std::size_t i = 1; i < argv.size(); ++i) {
        const std::string &arg = argv[i];
        if (argv[0] == "logs" && request_id(arg)) {
            rewritten.push_back(arg);
        } else if (!arg.starts_with('-')) {
            rewritten.push_back("-project");
            rewritten.push_back(arg);
        } else {
            rewritten.push_back(arg);
        }
    }
    argv = std::move(rewritten);
}

} // namespace

int main(int argc, char **argv) {
    ws::control::Call request;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--") {
            for (int j = i + 1; j < argc; ++j) {
                request.argv.emplace_back(argv[j]);
            }
            break;
        }
        if (arg == "--quiet") {
            request.quiet = true;
        } else if (arg == "--deadline-ms") {
            request.deadline = std::chrono::milliseconds(std::atoi(need(i, argc, argv, "--deadline-ms").c_str()));
        } else if (arg == "--program") {
            const std::string name = need(i, argc, argv, "--program");
            if (name == "workspace") {
                request.program = ws::control::Program::Workspace;
            } else if (name == "workspaced") {
                request.program = ws::control::Program::Workspaced;
            } else {
                std::fprintf(stderr, "workspace: --program is workspace or workspaced, not %s\n", name.c_str());
                return 2;
            }
        } else if (arg == "--framing") {
            const std::string name = need(i, argc, argv, "--framing");
            if (name == "request") {
                request.framing = ws::control::Framing::Request;
            } else if (name == "closed") {
                request.framing = ws::control::Framing::Closed;
            } else if (name == "malformed") {
                request.framing = ws::control::Framing::Malformed;
            } else if (name == "truncated") {
                request.framing = ws::control::Framing::Truncated;
            } else if (name == "busy") {
                request.framing = ws::control::Framing::Busy;
            } else {
                std::fprintf(stderr, "workspace: unknown framing %s\n", name.c_str());
                return 2;
            }
        } else if (arg == "--stdin-file") {
            request.stdin_fd = open_file(need(i, argc, argv, "--stdin-file"));
        } else if (arg == "--stdout-file") {
            request.stdout_fd = open_file(need(i, argc, argv, "--stdout-file"));
        } else if (arg == "--stderr-file") {
            request.stderr_fd = open_file(need(i, argc, argv, "--stderr-file"));
        } else if (arg == "--extra-file") {
            request.extra_fds.push_back(open_file(need(i, argc, argv, "--extra-file")));
        } else {
            std::fprintf(stderr, "workspace: unknown argument %s (request argv follows --)\n", arg.c_str());
            return 2;
        }
    }
    if (!request.argv.empty() && request.argv[0] == "cache") {
        return workspace_cache_command(request.argv);
    }
    rewrite_client_argv(request.argv);
    const ws::control::Outcome out = ws::control::call(request);
    if (out.usage) {
        std::fprintf(stderr, "%s\n", out.error.c_str());
        return 2;
    }
    if (!out.replied) {
        std::fprintf(stderr, "%s\n", out.error.c_str());
        return 1;
    }
    return out.exit_code;
}
