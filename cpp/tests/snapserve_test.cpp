// SPDX-License-Identifier: GPL-2.0-or-later
//
// Values below are Go pluginListen behavior from internal/engine/main.go.

#include <atomic>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <string>
#include <thread>

#include "core/killpoint.hpp"
#include "core/snapserve.hpp"
#include "support.hpp"

namespace {

std::string socket_path(const ws::test::TempDir &dir) { return dir.path() + "/plugin.sock"; }

void bind_stale_socket(const std::string &path) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(fd, 0);
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    ASSERT_LT(path.size(), sizeof addr.sun_path);
    std::memcpy(addr.sun_path, path.data(), path.size());
    ASSERT_EQ(::bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof addr), 0);
    ASSERT_EQ(::close(fd), 0);
}

int connect_socket(const std::string &path) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    EXPECT_GE(fd, 0);
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    EXPECT_LT(path.size(), sizeof addr.sun_path);
    std::memcpy(addr.sun_path, path.data(), path.size());
    EXPECT_EQ(::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof addr), 0);
    return fd;
}

std::string probe_exchange(const std::string &path, std::string_view request) {
    const int fd = connect_socket(path);
    if (fd < 0) {
        return {};
    }
    EXPECT_EQ(::write(fd, request.data(), request.size()), static_cast<ssize_t>(request.size()));
    char reply[32] {};
    const ssize_t n = ::read(fd, reply, sizeof reply);
    EXPECT_GE(n, 0);
    ::close(fd);
    return n > 0 ? std::string(reply, static_cast<std::size_t>(n)) : std::string();
}

} // namespace

TEST(Snapserve, RefusesNonPrivateSocketDirectory) {
    ws::test::TempDir dir;
    ASSERT_EQ(::chmod(dir.path().c_str(), 0750), 0);
    auto listener = ws::plugin_listen(socket_path(dir));
    ASSERT_FALSE(listener);
    EXPECT_EQ(listener.error(), "serve: socket directory " + dir.path() +
                                    " must be private (0700) and owned by uid " + std::to_string(::geteuid()));
}

TEST(Snapserve, ReplacesStaleSocketAfterTakingLock) {
    ws::test::TempDir dir;
    const std::string path = socket_path(dir);
    bind_stale_socket(path);
    ASSERT_EQ(::access(path.c_str(), F_OK), 0);
    auto listener = ws::plugin_listen(path);
    ASSERT_TRUE(listener) << listener.error();
    ASSERT_EQ(::access(path.c_str(), F_OK), 0);
    auto second = ws::plugin_listen(path);
    ASSERT_FALSE(second);
    EXPECT_NE(second.error().find("serve: another server holds " + path + ".lock (pids "), std::string::npos)
        << second.error();
}

TEST(Snapserve, ReadinessRepliesOnlyToExactProbe) {
    ws::test::TempDir dir;
    const std::string path = socket_path(dir);
    auto listener = ws::plugin_listen(path);
    ASSERT_TRUE(listener) << listener.error();
    auto store = ws::SnapshotStore::open_plugin(dir.path() + "/store");
    ASSERT_TRUE(store) << store.error().text;
    std::atomic<bool> stop = false;
    std::thread server([&] {
        auto served = ws::serve_readiness(listener->socket.as_raw_fd(), *store, [&] { return stop.load(); });
        EXPECT_TRUE(served) << served.error();
    });

    EXPECT_EQ(probe_exchange(path, "stat\n"), "notfound\n");
    EXPECT_EQ(probe_exchange(path, "stat\ntrailing"), "notfound\n");
    EXPECT_EQ(probe_exchange(path, "stat\nX"), "notfound\n");
    EXPECT_EQ(probe_exchange(path, "STAT readiness\n"), "");
    stop = true;
    server.join();
}

TEST(Snapserve, CompositionAnswersOnlyAfterItOwnsSocketAndStore) {
    ws::test::TempDir dir;
    const std::string path = socket_path(dir);
    std::atomic<bool> stop = false;
    std::atomic<bool> done = false;
    std::string server_error;
    std::thread server([&] {
        auto served = ws::serve_plugin(dir.path() + "/store", path, dir.path() + "/config.json",
                                       [&] { return stop.load(); });
        if (!served) {
            server_error = served.error();
        }
        done = true;
    });
    bool bound = false;
    for (int tries = 0; tries != 10000; ++tries) {
        if (::access(path.c_str(), F_OK) == 0) {
            bound = true;
            break;
        }
        if (done.load()) {
            break;
        }
        std::this_thread::yield();
    }
    EXPECT_TRUE(bound) << server_error;
    if (bound) {
        EXPECT_EQ(probe_exchange(path, "stat\n"), "notfound\n");
    }
    stop = true;
    server.join();
    EXPECT_TRUE(server_error.empty()) << server_error;
}

TEST(Snapserve, ReleaseBuildHasNoServeHooks) {
#if defined(WS_TESTHOOKS)
    GTEST_SKIP() << "testhooks build carries Go serve hooks";
#else
    EXPECT_FALSE(ws::testhook::snapserve_silent());
    EXPECT_TRUE(ws::testhook::snapserve_open_delay("/no-config", [] { return false; }));
#endif
}

TEST(Snapserve, LeavesNoSocketWhenDirectoryInspectionFails) {
    ws::test::TempDir dir;
    const std::string absent = dir.path() + "/absent/plugin.sock";
    auto listener = ws::plugin_listen(absent);
    ASSERT_FALSE(listener);
    EXPECT_EQ(listener.error(), "serve: inspect socket directory: stat " + dir.path() +
                                    "/absent: no such file or directory");
    EXPECT_NE(::access(absent.c_str(), F_OK), 0);
}
