// SPDX-License-Identifier: GPL-2.0-or-later
//
// Go-recorded warmSize rows: spaceloop.go's warmSize/warmSizeOf through
// space_loop_inputs' warm hook. The golden
// cpp/tests/goldens/space_admission_go.json's "warm" section is written by
// Go's own warmSize through tests/record_space_admission.py; this test builds
// the same fixture (a store metadata document, git and overlay projects, and
// a plugin readiness socket) and compares warm_size's answers through
// ws::commands::space_loop_inputs(cfg, cgroups).warm.

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/commands.hpp"
#include "core/git_source.hpp"
#include "core/json_go.hpp"
#include "support.hpp"

#ifndef WS_CPP_GOLDENS
#error "WS_CPP_GOLDENS: cpp/tests/goldens, the Go probe output"
#endif

namespace {

namespace fs = std::filesystem;

bool write_text(const std::string &path, const std::string &text) {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    return static_cast<bool>(out);
}

bool git_ok(const std::string &repo, const std::vector<std::string> &args) {
    auto out = ws::git_in_dir(repo, args);
    if (!out) {
        ADD_FAILURE() << "git " << repo << ": " << out.error().to_string();
        return false;
    }
    return true;
}

std::string git_text(const std::string &repo, const std::vector<std::string> &args) {
    auto out = ws::git_in_dir(repo, args);
    if (!out) {
        ADD_FAILURE() << "git " << repo << ": " << out.error().to_string();
        return {};
    }
    return *out;
}

std::string make_repo(const std::string &projects, const std::string &name) {
    const std::string repo = projects + "/" + name + ".git";
    std::error_code ec;
    fs::create_directories(repo, ec);
    EXPECT_FALSE(ec) << ec.message();
    git_ok(repo, {"init", "-q"});
    return repo;
}

std::string commit(const std::string &repo, const std::string &content) {
    if (!write_text(repo + "/f", content)) {
        ADD_FAILURE() << "write " << repo << "/f";
        return {};
    }
    for (const std::vector<std::string> &args : {
             std::vector<std::string>{"-c", "user.name=warm", "-c", "user.email=warm@example",
                                      "-c", "commit.gpgsign=false", "-c", "core.hooksPath=/dev/null", "add", "f"},
             std::vector<std::string>{"-c", "user.name=warm", "-c", "user.email=warm@example",
                                      "-c", "commit.gpgsign=false", "-c", "core.hooksPath=/dev/null", "commit",
                                      "-q", "-m", "m"},
         }) {
        git_ok(repo, args);
    }
    return git_text(repo, {"rev-parse", "HEAD"});
}

void publish(const std::string &repo, const std::string &oid) {
    git_ok(repo, {"update-ref", "refs/heads/published", oid});
}

void write_project(const std::string &projects, const std::string &name, int64_t epoch, const std::string &kind) {
    const std::string file = "version: 1\nproject: " + name + "\n";
    const std::string record = ws::json::Value::object({
                                  {"file", ws::json::Value::string(file)},
                                  {"epoch", ws::json::Value::integer(epoch)},
                                  {"down", ws::json::Value::boolean(false)},
                                  {"kind", ws::json::Value::string(kind)},
                              })
                                  .dump() +
                              "\n";
    if (!write_text(projects + "/" + name + ".json", record)) {
        ADD_FAILURE() << "write project " << name;
    }
}

void write_versions(const std::string &projects, const std::string &name, int64_t epoch,
                    const std::vector<int64_t> &numbers) {
    std::vector<ws::json::Value> versions;
    for (const int64_t n : numbers) {
        const std::string key = name + "." + std::to_string(epoch) + ".dir-" + std::to_string(n);
        versions.push_back(ws::json::Value::object({
            {"n", ws::json::Value::integer(n)},
            {"key", ws::json::Value::string(key)},
            {"sha256", ws::json::Value::string("00")},
            {"bytes", ws::json::Value::integer(1024)},
        }));
    }
    const std::string doc = ws::json::Value::object({
                                {"versions", ws::json::Value::array(std::move(versions))},
                            })
                                .dump() +
                            "\n";
    std::error_code ec;
    fs::create_directories(projects + "/" + name + ".overlay", ec);
    if (!write_text(projects + "/" + name + ".overlay/versions.json", doc)) {
        ADD_FAILURE() << "write versions " << name;
    }
}

ws::json::Value snap_record(const std::string &id, const std::string &name, const std::string &kind, int64_t size) {
    return ws::json::Value::object({
        {"id", ws::json::Value::string(id)},
        {"name", ws::json::Value::string(name)},
        {"parent", ws::json::Value::string("")},
        {"kind", ws::json::Value::string(kind)},
        {"size", ws::json::Value::integer(size)},
        {"inodes", ws::json::Value::integer(1)},
        {"created", ws::json::Value::integer(0)},
        {"updated", ws::json::Value::integer(0)},
    });
}

// The plugin readiness endpoint warm_size dials: every connection gets Go's
// probeSnapshotter answer "notfound\n".
class FakePlugin {
  public:
    ~FakePlugin() { stop(); }
    FakePlugin() = default;
    FakePlugin(const FakePlugin &) = delete;
    FakePlugin &operator=(const FakePlugin &) = delete;

    bool start(const std::string &path) {
        ::unlink(path.c_str());
        fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd_ < 0) {
            return false;
        }
        sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        if (path.size() >= sizeof addr.sun_path) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        std::memcpy(addr.sun_path, path.data(), path.size());
        if (::bind(fd_, reinterpret_cast<const sockaddr *>(&addr), sizeof addr) != 0 ||
            ::listen(fd_, 16) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        thread_ = std::thread([this] { loop(); });
        return true;
    }

    void stop() {
        stopping_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

  private:
    void loop() {
        while (!stopping_.load()) {
            pollfd pfd {fd_, POLLIN, 0};
            const int ready = ::poll(&pfd, 1, 20);
            if (ready <= 0 || (pfd.revents & POLLIN) == 0) {
                continue;
            }
            const int conn = ::accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
            if (conn < 0) {
                continue;
            }
            char buf[32];
            (void)!::read(conn, buf, sizeof buf);
            constexpr std::string_view reply = "notfound\n";
            (void)!::write(conn, reply.data(), reply.size());
            ::close(conn);
        }
    }

    int fd_ = -1;
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};

uint64_t json_u64(const ws::json::Value &value) {
    if (value.kind() == ws::json::Value::Kind::Null) {
        return 0;
    }
    return std::stoull(value.number_text());
}

std::string json_str(const ws::json::Value &object, std::string_view key) {
    const ws::json::Value *field = object.field(key);
    return field != nullptr && field->kind() == ws::json::Value::Kind::String ? field->str() : std::string();
}

bool json_bool(const ws::json::Value &object, std::string_view key) {
    const ws::json::Value *field = object.field(key);
    return field != nullptr && field->kind() == ws::json::Value::Kind::Bool && field->boolean();
}

} // namespace

TEST(SpaceWarm, GoRecordedWarmSizeRows) {
    const auto golden = ws::json::parse(
        ws::test::read_file(std::string(WS_CPP_GOLDENS) + "/space_admission_go.json"));
    ASSERT_TRUE(golden.has_value()) << (golden ? "" : golden.error());
    ASSERT_TRUE(golden->is_object());
    const ws::json::Value *rows = golden->field("warm");
    ASSERT_NE(rows, nullptr);
    ASSERT_TRUE(rows->is_array());

    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string root = dir.path() + "/warmfx";
    const std::string projects = root + "/projects";
    const std::string store = root + "/store";
    const std::string socket = root + "/p.sock";
    for (const std::string &sub : {projects, store, root + "/state"}) {
        std::error_code ec;
        fs::create_directories(sub, ec);
        ASSERT_FALSE(ec) << sub << ": " << ec.message();
    }

    write_project(projects, "alpha", 1, "");
    const std::string alpha = make_repo(projects, "alpha");
    const std::string alpha_first = commit(alpha, "a1\n");
    publish(alpha, commit(alpha, "a2\n"));

    write_project(projects, "bravo", 1, "git");
    const std::string bravo = make_repo(projects, "bravo");
    const std::string bravo_tip = commit(bravo, "b1\n");
    publish(bravo, bravo_tip);

    write_project(projects, "charlie", 1, "git");
    const std::string charlie = make_repo(projects, "charlie");
    const std::string charlie_tip = commit(charlie, "c1\n");
    publish(charlie, charlie_tip);

    write_project(projects, "foxtrot", 1, "");
    const std::string foxtrot = make_repo(projects, "foxtrot");
    const std::string foxtrot_tip = commit(foxtrot, "f1\n");
    publish(foxtrot, foxtrot_tip);

    write_project(projects, "delta", 2, "overlay");
    write_versions(projects, "delta", 2, {1, 2});
    write_project(projects, "echo", 1, "overlay");
    write_versions(projects, "echo", 1, {1});
    write_project(projects, "golf", 1, "overlay");
    write_project(projects, "zeta", 1, "bogus");

    const std::string metadata = ws::json::Value::object({
                                    {"version", ws::json::Value::integer(1)},
                                    {"next", ws::json::Value::integer(8)},
                                    {"snaps", ws::json::Value::array({
                                                  snap_record("1", "alpha.1.git-" + alpha_first, "committed", 1111111),
                                                  snap_record("2", "bravo.1.git-" + bravo_tip, "committed", 2222222),
                                                  snap_record("3", "charlie.1.git-" + charlie_tip, "committed", 3333333),
                                                  snap_record("4", "flat-charlie.1.git-" + charlie_tip, "committed", 4444444),
                                                  snap_record("5", "delta.2.dir-1", "committed", 555),
                                                  snap_record("6", "delta.2.dir-2", "committed", 6666666),
                                                  snap_record("7", "foxtrot.1.git-" + foxtrot_tip, "active", 7777777),
                                              })},
                                })
                                    .dump() +
                                "\n";
    ASSERT_TRUE(write_text(store + "/metadata.db", metadata));

    FakePlugin plugin;
    ASSERT_TRUE(plugin.start(socket));

    ws::commands::EngineConfig cfg;
    cfg.path = root + "/config.json";
    cfg.root = store;
    cfg.socket = socket;
    cfg.state = root + "/state";
    cfg.projects = projects;
    cfg.control = root + "/control.sock";
    cfg.project_paths = {root};
    cfg.readonly_plugin_timeout_seconds = 2;
    cfg.lock_timeout_seconds = 5;
    ws::commands::EngineConfig missing_socket_cfg = cfg;
    missing_socket_cfg.socket = root + "/missing.sock";

    ws::SpaceLoopInputs inputs = ws::commands::space_loop_inputs(cfg, ws::commands::JobCgroups{"", ""});
    ws::SpaceLoopInputs missing_inputs =
        ws::commands::space_loop_inputs(missing_socket_cfg, ws::commands::JobCgroups{"", ""});
    ASSERT_TRUE(static_cast<bool>(inputs.warm));
    ASSERT_TRUE(static_cast<bool>(missing_inputs.warm));

    int rows_equal = 0;
    int rows_total = 0;
    for (const ws::json::Value &row : rows->array()) {
        const std::string project = json_str(row, "project");
        const bool socket_ok = json_bool(row, "socket_ok");
        const uint64_t want = json_u64(*row.field("warm"));
        const uint64_t got = socket_ok ? inputs.warm("folder", project) : missing_inputs.warm("folder", project);
        ++rows_total;
        if (got == want) {
            ++rows_equal;
        } else {
            ADD_FAILURE() << json_str(row, "name") << ": warm=" << got << ", want " << want;
        }
    }
    plugin.stop();
    std::cout << "space-warm rows=" << rows_equal << "/" << rows_total << std::endl;
    EXPECT_EQ(rows_equal, rows_total);
}
