// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of pluginListen in internal/engine/main.go.

#include "core/snapserve.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>

#include "core/lock.hpp"
#include "core/path_util.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

std::string parent_dir(const std::string &path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return path.substr(0, slash);
}

} // namespace

std::expected<SnapListener, std::string> plugin_listen(const std::string &socket) {
    const std::string dir = parent_dir(socket);
    auto metadata = ovl::sys::stdfs::metadata(dir);
    if (!metadata) {
        return std::unexpected("serve: inspect socket directory: " + go_errno_text(metadata.error()));
    }
    if (!S_ISDIR(metadata->st_mode) || (metadata->st_mode & 0077) != 0 || metadata->st_uid != ::geteuid()) {
        return std::unexpected("serve: socket directory " + dir + " must be private (0700) and owned by uid " +
                               std::to_string(::geteuid()));
    }

    const std::string lock_path = socket + ".lock";
    const int lock_fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock_fd < 0) {
        return std::unexpected("serve: open server lock: " + go_errno_text(errno));
    }
    SnapListener out;
    out.lock.reset(lock_fd);
    if (::flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        const int lock_error = errno;
        const Holders holders = lock_holders(lock_fd);
        const std::string pids = !holders.why.empty() ? holders.why :
                                                      (holders.pids.empty() ? "none-visible" : holders.pids);
        return std::unexpected("serve: another server holds " + lock_path + " (pids " + pids + "): " +
                               go_errno_text(lock_error));
    }

    struct stat stale {};
    if (::lstat(socket.c_str(), &stale) == 0) {
        if (::unlink(socket.c_str()) != 0) {
            return std::unexpected("serve: remove stale socket: " + go_errno_text(errno));
        }
    }

    if (socket.size() >= sizeof(sockaddr_un::sun_path)) {
        return std::unexpected("serve: listen on plugin socket: invalid argument");
    }
    const int socket_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (socket_fd < 0) {
        return std::unexpected("serve: listen on plugin socket: " + go_errno_text(errno));
    }
    out.socket.reset(socket_fd);
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, socket.data(), socket.size());
    if (::bind(socket_fd, reinterpret_cast<const sockaddr *>(&addr), sizeof addr) != 0) {
        return std::unexpected("serve: listen on plugin socket: " + go_errno_text(errno));
    }
    if (::listen(socket_fd, SOMAXCONN) != 0) {
        return std::unexpected("serve: listen on plugin socket: " + go_errno_text(errno));
    }
    return out;
}

} // namespace ws
