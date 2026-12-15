// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/build_exec_gate.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <unistd.h>

#include "core/path_util.hpp"

extern char **environ;

namespace ws {
namespace {

std::string go_quote(std::string_view value) {
    std::string out{"\""};
    for (const unsigned char c : value) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '\"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        default: out.push_back(static_cast<char>(c)); break;
        }
    }
    return out + "\"";
}

std::string look_path(const char *command) {
    if (std::strchr(command, '/') != nullptr) {
        return command;
    }
    const char *raw_path = std::getenv("PATH");
    if (raw_path == nullptr) {
        return {};
    }
    std::string path(raw_path);
    std::size_t at = 0;
    while (at <= path.size()) {
        const std::size_t next = path.find(':', at);
        const std::string_view directory(path.data() + at, (next == std::string::npos ? path.size() : next) - at);
        const std::string candidate = (directory.empty() ? "." : std::string(directory)) + "/" + command;
        if (::access(candidate.c_str(), X_OK) == 0) {
            return candidate;
        }
        if (next == std::string::npos) {
            break;
        }
        at = next + 1;
    }
    return {};
}

int fail(std::string_view message, int exit) {
    std::fputs(slog_text_line(message, {{"component", "workspaced"}, {"exit", std::to_string(exit)}}).c_str(), stderr);
    return exit;
}

} // namespace

int build_exec_gate_main(int argc, char **argv) {
    if (argc < 3 || std::strcmp(argv[1], "--") != 0) {
        return fail("build-exec-gate -- COMMAND [ARG...]", 2);
    }
    char byte = 0;
    ssize_t read = 0;
    do {
        read = ::read(3, &byte, 1);
    } while (read < 0 && errno == EINTR);
    if (read != 1) {
        return fail("build-exec-gate: the mount worker ended before the build could start", 1);
    }
    ::close(3);
    const std::string path = look_path(argv[2]);
    if (path.empty()) {
        return fail("exec: " + go_quote(argv[2]) + ": executable file not found in $PATH", 1);
    }
    ::execve(path.c_str(), argv + 2, environ);
    if (errno == ENOEXEC) {
        return fail("exec format error", 1);
    }
    std::string reason = std::strerror(errno);
    if (!reason.empty() && reason.front() >= 'A' && reason.front() <= 'Z') {
        reason.front() = static_cast<char>(reason.front() - 'A' + 'a');
    }
    return fail("exec: " + go_quote(argv[2]) + ": " + reason, 1);
}

} // namespace ws
