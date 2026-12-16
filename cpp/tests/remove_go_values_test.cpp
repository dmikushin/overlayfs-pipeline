// SPDX-License-Identifier: GPL-2.0-or-later
//
// The expected bytes are recorder output from Go's cmd/workspaced.  Each case
// starts with an independent committed snapshot and runs the C++ request child
// with the request environment a daemon supplies.  State assertions cover the
// snapshot document, lease removal, and the audit line in addition to its
// client exit/stdout/stderr.

#include <fcntl.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/json_go.hpp"
#include "core/snapstore.hpp"
#include "server.hpp"
#include "support.hpp"

#ifndef WS_CONTROL
#error "WS_CONTROL is required"
#endif
#ifndef WS_REPO
#error "WS_REPO is required"
#endif

namespace {

constexpr const char *kRequest = "0123456789ab";

struct Result {
    int code = -1;
    std::string out;
    std::string err;
};

std::string read(const std::string &path) { return ws::test::read_file(path); }

std::string fold(std::string text, const std::string &dir) {
    for (std::size_t pos = text.find(dir); pos != std::string::npos; pos = text.find(dir, pos + 9)) {
        text.replace(pos, dir.size(), "<fixture>");
    }
    for (std::size_t pos = text.find("held by pids "); pos != std::string::npos;) {
        const std::size_t end = text.find_first_not_of("0123456789", pos + 13);
        text.replace(pos + 13, (end == std::string::npos ? text.size() : end) - pos - 13, "<holder-pid>");
        pos = text.find("held by pids ", pos + 13);
    }
    for (const auto &[key, to] : std::vector<std::pair<std::string, std::string>>{{"\"time\":\"", "\"time\":\"<time>\""}, {"\"invocation\":\"", "\"invocation\":\"<invocation>\""}}) {
        for (std::size_t pos = text.find(key); pos != std::string::npos;) {
            const std::size_t begin = pos + key.size();
            const std::size_t end = text.find('"', begin);
            text.replace(pos, end - pos + 1, to);
            pos = text.find(key, pos + to.size());
        }
    }
    // Preserve pid's JSON number token while masking only its process value.
    for (std::size_t pos = text.find("\"pid\":"); pos != std::string::npos;) {
        const std::size_t begin = pos + std::string("\"pid\":").size();
        const std::size_t end = text.find_first_not_of("0123456789", begin);
        text.replace(begin, (end == std::string::npos ? text.size() : end) - begin, "0");
        pos = text.find("\"pid\":", begin + 1);
    }
    for (const auto &[key, to] : std::vector<std::pair<std::string, std::string>>{{"time=", "time=<time>"},
                                                                                    {"invocation=", "invocation=<invocation>"},
                                                                                    {"pid=", "pid=<pid>"}}) {
        for (std::size_t pos = text.find(key); pos != std::string::npos; pos = text.find(key, pos + to.size())) {
            const std::size_t end = text.find(' ', pos);
            text.replace(pos, (end == std::string::npos ? text.size() : end) - pos, to);
        }
    }
    return text;
}

Result request(const std::vector<std::string> &args, const std::string &config, const ws::test::TempDir &dir) {
    const std::string out_path = dir("stdout");
    const std::string err_path = dir("stderr");
    const int out = ::open(out_path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    const int err = ::open(err_path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    if (out < 0 || err < 0) {
        ADD_FAILURE() << "open request captures: " << std::strerror(errno);
        return {};
    }
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid < 0) {
        ADD_FAILURE() << "fork request child: " << std::strerror(errno);
        return {};
    }
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() != parent) {
            ::_exit(127);
        }
        ::dup2(out, STDOUT_FILENO);
        ::dup2(err, STDERR_FILENO);
        ::clearenv();
        ::setenv("PATH", "/usr/bin:/bin", 1);
        ::setenv("BUILD_SNAPSHOTTER_REQUEST", kRequest, 1);
        ::setenv("BUILD_SNAPSHOTTER_CONFIG", config.c_str(), 1);
        std::vector<char *> argv{const_cast<char *>(WS_CONTROL), const_cast<char *>("--request"), const_cast<char *>("remove")};
        for (const std::string &arg : args) {
            argv.push_back(const_cast<char *>(arg.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(WS_CONTROL, argv.data());
        ::_exit(127);
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) != pid) {
        ADD_FAILURE() << "wait request child: " << std::strerror(errno);
        return {};
    }
    ::close(out);
    ::close(err);
    return {WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), read(out_path), read(err_path)};
}

std::string config_file(const ws::test::TempDir &dir) {
    const std::string root = dir("root");
    const std::string state = dir("state");
    std::filesystem::create_directories(root);
    std::filesystem::create_directories(state);
    const std::string config = dir("config.json");
    std::ofstream out(config);
    out << "{\"root\":\"" << root << "\",\"socket\":\"" << dir("run/plugin.sock")
        << "\",\"state\":\"" << state << "\",\"view\":\"" << dir("view")
        << "\",\"log_file\":\"" << dir("audit.jsonl") << "\",\"projects\":\"" << dir("projects")
        << "\",\"project_paths\":[\"" << dir("src") << "\"],\"control\":\"" << dir("run/control.sock")
        << "\",\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":60,\"log_max_bytes\":4096,\"log_keep\":1,"
           "\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,"
           "\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":2}\n";
    return config;
}

void snapshot(const std::string &root) {
    auto store = ws::SnapshotStore::open_meta(root);
    ASSERT_TRUE(store) << store.error().text;
    ASSERT_TRUE(store->prepare("active", ""));
    ASSERT_TRUE(store->commit("free", "active"));
}

ws::json::Value golden(const char *name) {
    auto parsed = ws::json::parse(read(std::string(WS_REPO) + "/tests/goldens/remove/" + name + ".json"));
    EXPECT_TRUE(parsed) << (parsed ? "" : parsed.error());
    return *parsed;
}

std::string string_field(const ws::json::Value &object, const char *name) {
    const ws::json::Value *value = object.field(name);
    EXPECT_NE(value, nullptr) << name;
    return value != nullptr && value->kind() == ws::json::Value::Kind::String ? value->str() : std::string();
}

void run_case(const char *name, const std::vector<std::string> &args, bool held) {
    ws::test::TempDir dir;
    const std::string config = config_file(dir);
    std::filesystem::create_directories(dir("run"));
    ws::PluginServer plugin;
    ASSERT_TRUE(plugin.start(dir("run/plugin.sock")));
    snapshot(dir("root"));
    const std::string lease = dir("state/leases/free.lease");
    int holder = -1;
    if (held) {
        std::filesystem::create_directories(dir("state/leases"));
        ASSERT_GE((holder = ::open(lease.c_str(), O_CREAT | O_RDWR, 0600)), 0);
        ASSERT_EQ(::flock(holder, LOCK_SH | LOCK_NB), 0);
    }
    std::vector<std::string> request_args = args;
    for (std::string &arg : request_args) {
        if (arg == "__MISSING_CONFIG__") {
            arg = dir("missing-config.json");
        }
    }
    Result got = request(request_args, config, dir);
    if (holder >= 0) {
        ::close(holder);
    }
    const ws::json::Value want = golden(name);
    EXPECT_EQ(got.code, static_cast<int>(want.field("exit")->integer())) << name << ": " << got.err;
    EXPECT_EQ(fold(got.out, dir.path()), string_field(want, "stdout")) << name;
    EXPECT_EQ(fold(got.err, dir.path()), string_field(want, "stderr")) << name;
    auto store = ws::SnapshotStore::open_meta(dir("root"));
    ASSERT_TRUE(store);
    std::vector<std::string> names;
    ASSERT_TRUE(store->walk([&](const ws::SnapInfo &info) -> std::expected<void, ws::SnapError> { names.push_back(info.name); return {}; }));
    std::sort(names.begin(), names.end());
    const ws::json::Value *state = want.field("state");
    ASSERT_NE(state, nullptr);
    std::vector<std::string> wanted;
    for (const ws::json::Value &item : state->field("snapshots")->array()) {
        wanted.push_back(item.str());
    }
    EXPECT_EQ(names, wanted) << name;
    EXPECT_EQ(std::filesystem::exists(lease), state->field("lease_exists")->boolean()) << name;
    EXPECT_EQ(fold(read(dir("audit.jsonl")), dir.path()), string_field(*state, "audit")) << name;
}

TEST(RemoveGoValues, RequestChildMatchesGoGoldens) {
    run_case("dry-run", {"free"}, false);
    run_case("apply", {"-apply", "free"}, false);
    run_case("leased", {"-apply", "free"}, true);
    run_case("unknown", {"missing"}, false);
    run_case("bad-flags", {"-bad", "free"}, false);
    run_case("positional-after-flag", {"free", "-apply"}, false);
    run_case("help", {"-h"}, false);
    run_case("apply-false", {"-apply=false", "free"}, false);
    run_case("double-apply", {"--apply", "free"}, false);
    run_case("config-override", {"-config", "__MISSING_CONFIG__", "free"}, false);
    run_case("apply-invalid", {"-apply=maybe", "free"}, false);
    run_case("double-unknown", {"--bad", "free"}, false);
    run_case("double-help", {"--h"}, false);
    run_case("apply-true", {"-apply=TRUE", "free"}, false);
    run_case("apply-zero", {"-apply=0", "free"}, false);
    run_case("stop-after-positional", {"free", "--bad"}, false);
}

} // namespace
