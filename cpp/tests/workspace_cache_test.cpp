// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/workspace_cache.hpp"
#include "support.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <type_traits>
#include <utility>

namespace {

class EnvGuard {
public:
    EnvGuard(const char *name, const std::string &value) : name_(name) {
        if (const char *old = ::getenv(name)) {
            had_ = true;
            old_ = old;
        }
        ::setenv(name, value.c_str(), 1);
    }
    ~EnvGuard() {
        if (had_) {
            ::setenv(name_.c_str(), old_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }
private:
    std::string name_;
    std::string old_;
    bool had_ = false;
};

class UnixSocket {
public:
    explicit UnixSocket(const std::string &path) : path_(path), fd_(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        EXPECT_EQ(::bind(fd_, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)), 0) << std::strerror(errno);
    }
    UnixSocket(const UnixSocket &) = delete;
    UnixSocket &operator=(const UnixSocket &) = delete;
    UnixSocket(UnixSocket &&other) noexcept : path_(std::move(other.path_)), fd_(other.fd_) {
        other.path_.clear();
        other.fd_ = -1;
    }
    UnixSocket &operator=(UnixSocket &&other) noexcept {
        if (this != &other) {
            release();
            path_ = std::move(other.path_);
            fd_ = other.fd_;
            other.path_.clear();
            other.fd_ = -1;
        }
        return *this;
    }
    ~UnixSocket() { release(); }
    void release() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        if (!path_.empty()) {
            ::unlink(path_.c_str());
            path_.clear();
        }
    }
private:
    std::string path_;
    int fd_;
};
static_assert(!std::is_copy_constructible_v<UnixSocket>);
static_assert(std::is_move_constructible_v<UnixSocket>);

TEST(WorkspaceCache, CreateDuplicateRefusalsAndRemoveMatchGoRecorder) {
    ws::test::TempDir dir;
    const std::string state = dir("state");
    EnvGuard state_env("XDG_STATE_HOME", state);
    const std::string socket = dir("cache.sock");
    UnixSocket listener(socket);

    auto created = ws::workspace_cache_create("redis", socket);
    ASSERT_TRUE(created) << created.error().to_string();
    EXPECT_EQ(*created, "cache redis -> " + socket + "\n");
    const std::string record = ws::test::read_file(state + "/overlayfs-pipeline/caches/redis.json");
    EXPECT_TRUE(record.starts_with("{\"name\":\"redis\",\"socket\":\"" + socket + "\",\"inode\":["));
    EXPECT_TRUE(record.ends_with("]}\n"));
    struct stat st {};
    ASSERT_EQ(::stat((state + "/overlayfs-pipeline/caches/redis.json").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600);

    auto duplicate = ws::workspace_cache_create("redis", socket);
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().text, "workspace: cache redis already exists (" + state + "/overlayfs-pipeline/caches/redis.json)");
    auto bad_name = ws::workspace_cache_create("Redis", socket);
    ASSERT_FALSE(bad_name);
    EXPECT_EQ(bad_name.error().text, "workspace: cache name \"Redis\" must match ^[a-z0-9][a-z0-9-]{0,47}$");
    auto bad_socket = ws::workspace_cache_create("bad", dir("missing.sock"));
    ASSERT_FALSE(bad_socket);
    EXPECT_EQ(bad_socket.error().text, "workspace: cache create: socket " + dir("missing.sock") + " is unavailable: no such file or directory");

    auto removed = ws::workspace_cache_rm("redis");
    ASSERT_TRUE(removed) << removed.error().to_string();
    EXPECT_EQ(*removed, "cache redis removed\n");
    auto missing = ws::workspace_cache_rm("redis");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().text, "workspace: cache redis does not exist");
}

} // namespace
