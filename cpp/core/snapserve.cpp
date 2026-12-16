// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of pluginListen in internal/engine/main.go.

#include "core/snapserve.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "core/killpoint.hpp"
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

std::expected<SnapListener, std::string> plugin_listen(const std::string &socket, const ServeLog &log) {
    const std::string dir = parent_dir(socket);
    auto metadata = ovl::sys::stdfs::metadata(dir);
    if (!metadata) {
        return std::unexpected("serve: inspect socket directory: stat " + dir + ": " +
                               go_errno_text(metadata.error()));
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
        if (log) {
            log(Level::Warn, "replacing stale socket left by a dead server", {{"socket", socket}});
        }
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
    // The dispatcher applies the service umask before pluginListen. Keep this
    // direct entry point equivalent for unit callers that bypass the dispatcher.
    if (::chmod(socket.c_str(), 0750) != 0) {
        return std::unexpected("serve: listen on plugin socket: " + go_errno_text(errno));
    }
    if (::listen(socket_fd, SOMAXCONN) != 0) {
        return std::unexpected("serve: listen on plugin socket: " + go_errno_text(errno));
    }
    return out;
}

std::expected<void, std::string> serve_plugin_on(const std::string &root, const std::string &socket,
                                                 std::string_view config_path, SnapListener listener,
                                                 const std::function<bool()> &stop,
                                                 const std::function<std::function<void()>(SnapshotStore &)> &start_maintenance,
                                                 const ServeLog &log, bool unlink_socket) {
    // serveOn checks for orphaned snapshot directories before taking boot.lock.
    if (auto metadata = check_metadata(root); !metadata) {
        listener.socket.reset();
        if (unlink_socket) {
            (void)::unlink(socket.c_str());
        }
        return std::unexpected(metadata.error().text);
    }
    // The Go serve path waits for the store open or cancellation. If cancellation
    // wins, the opener owns its eventual store and closes it after cleanup.
    struct StoreOpen {
        std::mutex mutex;
        std::condition_variable ready;
        bool done = false;
        std::optional<std::expected<SnapshotStore, SnapError>> result;
    };
    if (log) {
        const std::string path(config_path);
        const std::size_t slash = path.rfind('/');
        const std::string hook = (slash == std::string::npos ? "." : path.substr(0, slash)) +
                                 "/test-hooks/STORE_OPEN_DELAY_SECONDS";
        std::ifstream input(hook);
        std::string delay((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        const std::size_t first = delay.find_first_not_of(" \t\r\n");
        if (first != std::string::npos) {
            const std::size_t last = delay.find_last_not_of(" \t\r\n");
            log(Level::Info, "test hook: store open delayed", {{"seconds", delay.substr(first, last - first + 1)}});
        }
    }
    auto opening = std::make_shared<StoreOpen>();
    std::thread([opening, root, config_path = std::string(config_path)] {
        auto opened = SnapshotStore::open_plugin(root, [&] {
            return testhook::snapserve_open_delay(config_path, [] { return false; });
        }, [] { return false; });
        std::lock_guard lock(opening->mutex);
        opening->result.emplace(std::move(opened));
        opening->done = true;
        opening->ready.notify_one();
    }).detach();
    std::unique_lock open_lock(opening->mutex);
    while (!opening->done && !stop()) {
        opening->ready.wait_for(open_lock, std::chrono::milliseconds(20));
    }
    if (!opening->done || stop()) {
        open_lock.unlock();
        if (log) {
            log(Level::Info, "plugin server stopped before it opened the metadata store", {{"pid", std::to_string(::getpid())}});
        }
        listener.socket.reset();
        if (unlink_socket) {
            (void)::unlink(socket.c_str());
        }
        return {};
    }
    auto store = std::move(*opening->result);
    open_lock.unlock();
    if (!store) {
        listener.socket.reset();
        if (unlink_socket) {
            (void)::unlink(socket.c_str());
        }
        return std::unexpected(store.error().text);
    }
    if (stop()) {
        listener.socket.reset();
        if (unlink_socket) {
            (void)::unlink(socket.c_str());
        }
        return {};
    }
    auto shared_store = std::make_shared<SnapshotStore>(std::move(*store));
    std::function<void()> stop_maintenance;
    if (start_maintenance) {
        stop_maintenance = start_maintenance(*shared_store);
    }
    if (testhook::snapserve_silent()) {
        std::vector<ovl::sys::UniqueFd> held;
        while (!stop()) {
            pollfd ready {listener.socket.as_raw_fd(), POLLIN, 0};
            if (::poll(&ready, 1, 20) > 0) {
                const int client = ::accept4(listener.socket.as_raw_fd(), nullptr, nullptr, SOCK_CLOEXEC);
                if (client >= 0) {
                    held.emplace_back(client);
                }
            }
        }
    }
    if (testhook::snapserve_silent()) {
        // acceptSilently returns only when the server stops; Go does not log
        // "serving" for this test hook.
    } else if (log) {
        log(Level::Info, "serving", {{"root", root}, {"socket", socket}, {"pid", std::to_string(::getpid())}});
    }
    auto served = testhook::snapserve_silent() ? std::expected<void, std::string>{} :
                                                serve_readiness(listener.socket.as_raw_fd(), std::move(shared_store), stop);
    if (stop_maintenance) {
        stop_maintenance();
    }
    listener.socket.reset();
    if (unlink_socket && ::unlink(socket.c_str()) != 0 && errno != ENOENT && served) {
        return std::unexpected("serve: close plugin socket: " + go_errno_text(errno));
    }
    return served;
}

std::expected<void, std::string> serve_plugin(const std::string &root, const std::string &socket,
                                              std::string_view config_path,
                                              const std::function<bool()> &stop,
                                              const std::function<std::function<void()>(SnapshotStore &)> &start_maintenance,
                                              const ServeLog &log) {
    auto listener = plugin_listen(socket, log);
    if (!listener) {
        return std::unexpected(listener.error());
    }
    return serve_plugin_on(root, socket, config_path, std::move(*listener), stop, start_maintenance, log);
}

std::expected<void, std::string> serve_readiness(int listener, SnapshotStore &store,
                                                 const std::function<bool()> &stop) {
    return serve_readiness(listener, std::shared_ptr<SnapshotStore>(&store, [](SnapshotStore *) {}), stop);
}

std::expected<void, std::string> serve_readiness(int listener, std::shared_ptr<SnapshotStore> store,
                                                 const std::function<bool()> &stop) {
    for (;;) {
        pollfd ready {listener, POLLIN, 0};
        const int polled = ::poll(&ready, 1, 20);
        if (polled < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected("serve: accept readiness connection: " + go_errno_text(errno));
        }
        if (stop()) {
            return {};
        }
        if (polled == 0) {
            continue;
        }
        const int client = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected("serve: accept readiness connection: " + go_errno_text(errno));
        }
        std::thread([client, store] {
            std::string request;
            char byte = 0;
            // bufio.Reader.ReadString('\\n') consumes exactly through the
            // first newline. It neither requires one write nor rejects bytes
            // that follow a valid readiness line.
            for (;;) {
                const ssize_t n = ::read(client, &byte, 1);
                if (n == 1) {
                    request.push_back(byte);
                    if (byte == '\n') {
                        break;
                    }
                    continue;
                }
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                ::close(client);
                return;
            }
            // bufio.Reader fills a block, so trailing bytes already supplied by
            // the peer are consumed into its buffer before answerReadiness
            // writes. Drain the kernel's currently queued tail too: otherwise
            // close with unread bytes makes Linux reset the reply.
            char discarded[256];
            for (;;) {
                const ssize_t n = ::recv(client, discarded, sizeof discarded, MSG_DONTWAIT);
                if (n > 0 || (n < 0 && errno == EINTR)) {
                    continue;
                }
                break;
            }
            if (request == "stat\n") {
                auto stat = store->stat("readiness");
                const char *reply = stat || stat.error().is_not_found() ? "notfound\n" : "err\n";
                const ssize_t wrote = ::write(client, reply, std::strlen(reply));
                (void)wrote;
            }
            ::close(client);
        }).detach();
    }
}

} // namespace ws
