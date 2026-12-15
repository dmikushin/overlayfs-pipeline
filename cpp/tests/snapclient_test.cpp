// SPDX-License-Identifier: GPL-2.0-or-later
//
// Go-recorded socket gate for status, ps and list: missing and stale endpoints
// fail before a store opens; a peer that accepts but never answers expires the
// configured readonly-plugin deadline.

#include "core/snapclient.hpp"
#include "support.hpp"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>

namespace {

class SilentPlugin {
public:
    explicit SilentPlugin(const std::string &path) {
        pid_ = ::fork();
        if (pid_ != 0) return;
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un address {};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, path.data(), path.size());
        if (fd < 0 || ::bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address) != 0 ||
            ::listen(fd, 1) != 0) {
            ::_exit(127);
        }
        for (;;) {
            const int client = ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (client >= 0) {
                // Keep every accepted descriptor open: Go's PLUGIN_SILENT path
                // deliberately accepts but supplies no readiness reply.
            }
        }
    }

    ~SilentPlugin() {
        if (pid_ > 0) {
            ::kill(pid_, SIGTERM);
            ::waitpid(pid_, nullptr, 0);
        }
    }
    SilentPlugin(const SilentPlugin &) = delete;
    SilentPlugin &operator=(const SilentPlugin &) = delete;

private:
    pid_t pid_ = -1;
};

std::string missing_error(const std::string &socket) {
    return "plugin socket " + socket +
           " is missing or not a socket (is `serve` running?): stat " + socket + ": no such file or directory";
}

TEST(PluginDial, GoGoldenMissingAndStaleSocket) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string socket = dir.path() + "/plugin.sock";

    auto missing = ws::dial_snapshot_plugin(socket, 1);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error(), missing_error(socket));

    ASSERT_EQ(::close(::open(socket.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600)), 0);
    auto stale = ws::dial_snapshot_plugin(socket, 1);
    ASSERT_FALSE(stale.has_value());
    EXPECT_EQ(stale.error(), "plugin socket " + socket + " is missing or not a socket (is `serve` running?): <nil>");
}

TEST(PluginDial, GoGoldenSilentPluginTimesOut) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string socket = dir.path() + "/plugin.sock";
    SilentPlugin silent(socket);
    for (int i = 0; i < 100 && ::access(socket.c_str(), F_OK) != 0; ++i) ::usleep(1000);
    ASSERT_EQ(::access(socket.c_str(), F_OK), 0);

    auto result = ws::dial_snapshot_plugin(socket, 1);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), "plugin unresponsive: Stat timed out after 1 s");
}

} // namespace
