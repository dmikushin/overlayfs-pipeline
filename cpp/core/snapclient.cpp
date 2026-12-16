// SPDX-License-Identifier: GPL-2.0-or-later
//
// Client side of probeSnapshotter and dial in internal/engine/snapstore.go and
// main.go. The plugin is a readiness gate; snapshot reads still open the local
// store after this probe succeeds, just as Go does.

#include "core/snapclient.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <string>

#include "core/path_util.hpp"
#include "core/control_protocol.hpp"

namespace ws {
namespace {

std::string stat_error(const std::string &path, int error) {
    return "stat " + path + ": " + go_errno_text(error);
}

std::string connect_error(const std::string &path, int error) {
    return "connect to plugin " + path + ": dial unix " + path + ": connect: " + go_errno_text(error);
}

std::string socket_status(std::string_view operation, const std::string &path, int error) {
    return "connect to plugin " + path + ": " + std::string(operation) + " unix @->" + path + ": " +
           std::string(operation) + ": " + go_errno_text(error);
}

bool wait_fd(int fd, short events, std::chrono::steady_clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) {
        return false;
    }
    pollfd ready {fd, events, 0};
    for (;;) {
        const int result = ::poll(&ready, 1, static_cast<int>(left.count()));
        if (result >= 0) {
            return result > 0 && (ready.revents & events) != 0;
        }
        if (errno != EINTR) {
            return false;
        }
    }
}

} // namespace

std::expected<void, std::string> dial_snapshot_plugin(const std::string &socket, int64_t timeout_seconds) {
    struct stat info {};
    if (::stat(socket.c_str(), &info) != 0) {
        return std::unexpected("plugin socket " + socket + " is missing or not a socket (is `serve` running?): " +
                               stat_error(socket, errno));
    }
    if (!S_ISSOCK(info.st_mode)) {
        return std::unexpected("plugin socket " + socket + " is missing or not a socket (is `serve` running?): <nil>");
    }
    const int seconds = timeout_seconds == 0 ? 10 : static_cast<int>(timeout_seconds);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return std::unexpected(connect_error(socket, errno));
    }
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (socket.size() >= sizeof addr.sun_path) {
        ::close(fd);
        return std::unexpected(connect_error(socket, EINVAL));
    }
    std::memcpy(addr.sun_path, socket.data(), socket.size());
    if (::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof addr) != 0 && errno != EINPROGRESS) {
        const int error = errno;
        ::close(fd);
        return std::unexpected(connect_error(socket, error));
    }
    if (!wait_fd(fd, POLLOUT, deadline)) {
        ::close(fd);
        return std::unexpected("plugin unresponsive: Stat timed out after " + std::to_string(seconds) + " s");
    }
    int connect_status = 0;
    socklen_t connect_status_size = sizeof connect_status;
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &connect_status, &connect_status_size) != 0 || connect_status != 0) {
        const int error = connect_status != 0 ? connect_status : errno;
        ::close(fd);
        return std::unexpected(connect_error(socket, error));
    }
    constexpr std::string_view probe = "stat\n";
    if (::send(fd, probe.data(), probe.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(probe.size())) {
        const int error = errno;
        ::close(fd);
        return std::unexpected(socket_status("write", socket, error));
    }
    std::string reply;
    char byte = 0;
    for (;;) {
        if (!wait_fd(fd, POLLIN, deadline)) {
            ::close(fd);
            return std::unexpected("plugin unresponsive: Stat timed out after " + std::to_string(seconds) + " s");
        }
        const ssize_t read = ::read(fd, &byte, 1);
        if (read == 1) {
            reply.push_back(byte);
            if (byte == '\n') {
                break;
            }
            continue;
        }
        if (read < 0 && errno == EINTR) {
            continue;
        }
        if (read == 0) {
            ::close(fd);
            return std::unexpected("connect to plugin " + socket + ": EOF");
        }
        const int error = errno;
        ::close(fd);
        return std::unexpected(socket_status("read", socket, error));
    }
    ::close(fd);
    if (reply != "notfound\n" && reply != "ok\n") {
        if (!reply.empty() && reply.back() == '\n') {
            reply.pop_back();
        }
        return std::unexpected("connect to plugin " + socket + ": snapshot store: readiness reply " +
                               control::go_quote(reply));
    }
    return {};
}

} // namespace ws
