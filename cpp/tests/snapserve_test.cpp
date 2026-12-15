// SPDX-License-Identifier: GPL-2.0-or-later
//
// Values below are Go pluginListen behavior from internal/engine/main.go.

#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <string>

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

TEST(Snapserve, LeavesNoSocketWhenDirectoryInspectionFails) {
    ws::test::TempDir dir;
    const std::string absent = dir.path() + "/absent/plugin.sock";
    auto listener = ws::plugin_listen(absent);
    ASSERT_FALSE(listener);
    EXPECT_EQ(listener.error(), "serve: inspect socket directory: no such file or directory");
    EXPECT_NE(::access(absent.c_str(), F_OK), 0);
}
