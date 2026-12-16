// SPDX-License-Identifier: GPL-2.0-or-later

#include "server.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <string>
#include <vector>

#include "core/snapstore.hpp"

#ifndef WS_CONTROL
#error "WS_CONTROL"
#endif
#ifndef WS_GO_WORKSPACED
#define WS_GO_WORKSPACED "/home/marcusmae/scratch/overlayfs-pipeline/swarm/run3/workspaced"
#endif

namespace {
struct Result { int code; std::string out, err; };
Result invoke(const char *bin, const std::vector<std::string>& words, const std::string& dir, bool cpp) {
    const std::string out = dir + "/out", err = dir + "/err";
    int ofd = ::open(out.c_str(), O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC, 0600);
    int efd = ::open(err.c_str(), O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC, 0600);
    const pid_t p = ::fork();
    if (p == 0) {
        ::dup2(ofd, STDOUT_FILENO); ::dup2(efd, STDERR_FILENO);
        std::vector<char*> a{const_cast<char*>(bin)};
        if (cpp) a.push_back(const_cast<char*>("--request"));
        for (const auto& w: words) a.push_back(const_cast<char*>(w.c_str()));
        a.push_back(nullptr); ::execv(bin, a.data()); ::_exit(127);
    }
    ::close(ofd); ::close(efd); int status{}; ::waitpid(p,&status,0);
    return {WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status), ws::test::read_file(out), ws::test::read_file(err)};
}
std::string config(const ws::test::TempDir& d) {
    std::filesystem::create_directories(d("s"));
    std::filesystem::create_directories(d("view"));
    const std::string c=d("c.json"); std::ofstream f(c);
    f << "{\"root\":\""<<d("root")<<"\",\"socket\":\""<<d("s/p.sock")<<"\",\"state\":\""<<d("state")<<"\",\"view\":\""<<d("view")<<"\",\"projects\":\""<<d("projects")<<"\",\"log_file\":\""<<d("audit")<<"\",\"control\":\""<<d("s/c.sock")<<"\",\"project_paths\":[\""<<d("src")<<"\"],\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,\"log_max_bytes\":4096,\"log_keep\":1}";
    return c;
}

struct Process {
    pid_t pid = -1;
    int start_errno = 0;
    std::string out;
    std::string err;

    ~Process() { stop(); }
    Process(const Process &) = delete;
    Process() = default;

    bool start(const char *bin, const std::vector<std::string> &words, const std::string &dir,
               const std::vector<std::pair<std::string, std::string>> &env = {}) {
        out = dir + "/out";
        err = dir + "/err";
        const int ofd = ::open(out.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
        if (ofd < 0) {
            start_errno = errno;
            return false;
        }
        const int efd = ::open(err.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
        if (efd < 0) {
            start_errno = errno;
            ::close(ofd);
            return false;
        }
        const pid_t parent = ::getpid();
        pid = ::fork();
        if (pid == 0) {
            if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) ::_exit(127);
            ::dup2(ofd, STDOUT_FILENO);
            ::dup2(efd, STDERR_FILENO);
            ::close(ofd); ::close(efd);
            for (const auto &[key, value] : env) ::setenv(key.c_str(), value.c_str(), 1);
            std::vector<char *> argv{const_cast<char *>(bin)};
            for (const auto &word : words) argv.push_back(const_cast<char *>(word.c_str()));
            argv.push_back(nullptr);
            ::execv(bin, argv.data());
            ::_exit(127);
        }
        ::close(ofd); ::close(efd);
        if (pid < 0) {
            start_errno = errno;
            return false;
        }
        return true;
    }

    int wait() {
        int status = 0;
        if (pid <= 0 || ::waitpid(pid, &status, 0) != pid) return 127;
        pid = -1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }

    void stop() {
        if (pid <= 0) return;
        ::kill(pid, SIGTERM);
        (void)wait();
    }
};

std::string normalize(std::string text) {
    text = std::regex_replace(text, std::regex("\\\"(time|request|invocation)\\\":\\\"[^\\\"]*\\\""), "\\\"$1\\\":\\\"<value>\\\"");
    text = std::regex_replace(text, std::regex("\\\"pid\\\":[0-9]+"), "\\\"pid\\\":<value>");
    text = std::regex_replace(text, std::regex("build-[0-9a-f]{32}"), "build-<id>");
    for (const char *key : {"time=", "request=", "invocation=", "pid="}) {
        for (std::size_t p = text.find(key); p != std::string::npos; p = text.find(key, p + 1)) {
            const std::size_t end = text.find(' ', p);
            text.replace(p, (end == std::string::npos ? text.size() : end) - p, std::string(key) + "<value>");
        }
    }
    return text;
}

std::vector<std::string> snapshots(const std::string &root) {
    auto store = ws::SnapshotStore::open_shared(root);
    if (!store) return {"<open: " + store.error().text + ">"};
    std::vector<std::string> got;
    auto walked = store->walk([&](const ws::SnapInfo &info) -> std::expected<void, ws::SnapError> {
        got.push_back(info.name + ":" + std::string(ws::snap_kind_label(info.kind)) + ":" + info.parent);
        return {};
    });
    if (!walked) return {"<walk: " + walked.error().text + ">"};
    std::sort(got.begin(), got.end());
    return got;
}

std::string committed_file(const std::string &root, const std::string &key, const std::string &name) {
    auto store = ws::SnapshotStore::open_shared(root);
    if (!store) return "<open: " + store.error().text + ">";
    auto mounts = store->mounts(key);
    if (!mounts || mounts->size() != 1) return "<mounts>";
    return ws::test::read_file((*mounts)[0].source + "/" + name);
}

enum class WorkerProbe { Available, NamespaceRefused, LaunchFailed };

WorkerProbe mount_worker_available(const ws::test::TempDir &dir, std::string *error) {
    const std::string probe_dir = dir.walk("probe");
    if (probe_dir.empty()) {
        *error = "mount-worker probe: create fixture directory failed";
        return WorkerProbe::LaunchFailed;
    }
    const std::string cfg = config(dir);
    ws::PluginServer plugin;
    if (!plugin.start(dir("s/p.sock"))) {
        *error = "mount-worker probe: start plugin";
        return WorkerProbe::LaunchFailed;
    }
    // cmd_run reaches run_mount_worker, whose parent creates the user and mount
    // namespaces before it re-execs WS_CONTROL as mount-worker. The direct
    // mount-worker CLI deliberately omits that parent setup.
    Process probe;
    if (!probe.start(WS_CONTROL,
                     {"--request", "run", "-config", cfg, "-commit", "probe", "--", "/bin/true"}, probe_dir)) {
        *error = "mount-worker probe: start run: " + std::string(std::strerror(probe.start_errno));
        return WorkerProbe::LaunchFailed;
    }
    const int code = probe.wait();
    *error = ws::test::read_file(probe.err);
    if (code == 0) return WorkerProbe::Available;
    if (error->find("mount worker: make mounts private: ") != std::string::npos) return WorkerProbe::NamespaceRefused;
    *error = "mount-worker probe exit " + std::to_string(code) + ": " + *error;
    return WorkerProbe::LaunchFailed;
}

struct Fixture {
    ws::test::TempDir dir;
    std::string go_config;
    std::string cpp_config;
    ws::PluginServer go_plugin;
    ws::PluginServer cpp_plugin;

    bool start() {
        if (dir.path().empty()) return false;
        std::filesystem::create_directories(dir("go"));
        std::filesystem::create_directories(dir("cpp"));
        go_config = make_config("go");
        cpp_config = make_config("cpp");
        return true;
    }

    bool start_serves(Process *go, Process *cpp) {
        if (!go->start(WS_GO_WORKSPACED, {"serve", "-config", go_config}, dir("go")) ||
            !cpp->start(WS_CONTROL, {"serve", "-config", cpp_config}, dir("cpp"))) return false;
        for (int i = 0; i < 1000; ++i) {
            if (::access(dir("go/plugin.sock").c_str(), F_OK) == 0 &&
                ::access(dir("cpp/plugin.sock").c_str(), F_OK) == 0) return true;
            if (::waitpid(go->pid, nullptr, WNOHANG) == go->pid || ::waitpid(cpp->pid, nullptr, WNOHANG) == cpp->pid) return false;
            ::usleep(2000);
        }
        return false;
    }

    std::string make_config(const std::string &side) {
        const std::string base = dir(side);
        std::filesystem::create_directories(base + "/s");
        std::filesystem::create_directories(base + "/view");
        const std::string path = base + "/c.json";
        std::ofstream f(path);
        f << "{\"root\":\"" << base << "/root\",\"socket\":\"" << base << "/plugin.sock\",\"state\":\"" << base
          << "/state\",\"view\":\"" << base << "/view\",\"projects\":\"" << base << "/projects\",\"log_file\":\"" << base
          << "/audit\",\"control\":\"" << base << "/s/c.sock\",\"project_paths\":[\"" << base
          << "/src\"],\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,\"log_max_bytes\":4096,\"log_keep\":1}";
        return path;
    }

    Result run(const char *bin, const std::string &cfg, const std::vector<std::string> &tail,
               const std::string &side, bool cpp, const std::vector<std::pair<std::string, std::string>> &env = {}) {
        std::vector<std::string> args;
        if (cpp) args.push_back("--request");
        args.insert(args.end(), {"run", "-config", cfg});
        args.insert(args.end(), tail.begin(), tail.end());
        Process child;
        if (!child.start(bin, args, dir(side), env)) return {127, {}, "start failed"};
        const int code = child.wait();
        return {code, ws::test::read_file(child.out), ws::test::read_file(child.err)};
    }
};

void equal_refusal(std::vector<std::string> tail, bool plugin_present = true) {
    ws::test::TempDir d; ASSERT_FALSE(d.path().empty()); const std::string c=config(d);
    std::filesystem::create_directories(d("go")); std::filesystem::create_directories(d("cpp"));
    ws::PluginServer plugin;
    if (plugin_present) {
        ASSERT_TRUE(plugin.start(d("s/p.sock")));
    }
    std::vector<std::string> args{"run", "-config", c}; args.insert(args.end(), tail.begin(), tail.end());
    auto go=invoke(WS_GO_WORKSPACED,args,d("go"),false); auto cpp=invoke(WS_CONTROL,args,d("cpp"),true);
    EXPECT_EQ(cpp.code,go.code); EXPECT_EQ(cpp.out,go.out); EXPECT_EQ(normalize(cpp.err),normalize(go.err));
}
TEST(RunGoParity, RefusesNoCommand) { equal_refusal({"-commit", "name"}); }
TEST(RunGoParity, RefusesBadCommitName) { equal_refusal({"-commit", "build-0123456789abcdef0123456789abcdef", "--", "true"}); }
TEST(RunGoParity, RefusesMissingPlugin) { equal_refusal({"-commit", "name", "--", "true"}, false); }
TEST(RunGoParity, RefusesReservedProtectName) { equal_refusal({"-commit", "name", "-protect", "arch-0123456789abcdef0123456789abcdef", "--", "true"}); }
TEST(RunGoParity, RefusesPausedBuild) {
    ws::test::TempDir d; ASSERT_FALSE(d.path().empty()); const std::string c=config(d);
    std::filesystem::create_directories(d("go")); std::filesystem::create_directories(d("cpp"));
    std::filesystem::create_directories(d("state")); std::ofstream(d("state/paused")) << "maintenance";
    ws::PluginServer plugin; ASSERT_TRUE(plugin.start(d("s/p.sock")));
    const std::vector<std::string> a{"run", "-config", c, "-commit", "name", "--", "true"};
    auto go=invoke(WS_GO_WORKSPACED,a,d("go"),false); auto cpp=invoke(WS_CONTROL,a,d("cpp"),true);
    EXPECT_EQ(cpp.code,go.code); EXPECT_EQ(cpp.out,go.out);
    EXPECT_NE(cpp.err.find("admission paused by operator"), std::string::npos);
    EXPECT_NE(go.err.find("admission paused by operator"), std::string::npos);
}
void assert_equal_run(Fixture &fixture, const std::vector<std::string> &args, int expected_exit,
                      const std::string &expected_file = {}) {
    Process go_serve, cpp_serve;
    ASSERT_TRUE(fixture.start_serves(&go_serve, &cpp_serve));
    const Result go = fixture.run(WS_GO_WORKSPACED, fixture.go_config, args, "go", false);
    const Result cpp = fixture.run(WS_CONTROL, fixture.cpp_config, args, "cpp", true);
    go_serve.stop();
    cpp_serve.stop();
    ASSERT_EQ(go.code, expected_exit) << go.err;
    EXPECT_EQ(cpp.code, go.code);
    EXPECT_EQ(cpp.out, go.out);
    EXPECT_EQ(normalize(cpp.err), normalize(go.err));
    EXPECT_EQ(normalize(ws::test::read_file(fixture.dir("cpp/audit"))),
              normalize(ws::test::read_file(fixture.dir("go/audit"))));
    EXPECT_EQ(snapshots(fixture.dir("cpp/root")), snapshots(fixture.dir("go/root")));
    if (!expected_file.empty()) {
        EXPECT_EQ(committed_file(fixture.dir("cpp/root"), "written", "result"), expected_file);
        EXPECT_EQ(committed_file(fixture.dir("go/root"), "written", "result"), expected_file);
    }
}

TEST(RunGoParity, SuccessCommitsWrittenFile) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    assert_equal_run(fixture, {"-commit", "written", "--", "/bin/sh", "-c", "printf committed > result"}, 0, "committed");
}

TEST(RunGoParity, FailingCommandAbortsActiveSnapshot) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    assert_equal_run(fixture, {"-commit", "failed", "--", "/bin/sh", "-c", "exit 23"}, 23);
}

#ifdef WS_TESTHOOKS
TEST(RunGoParity, KillPointRecoversActiveSnapshot) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    const std::vector<std::string> args{"-commit", "killed", "--", "/bin/sh", "-c", "printf partial > result"};
    const Result go = fixture.run(WS_GO_WORKSPACED, fixture.go_config, args, "go", false,
                                  {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "vfolder-ran"}});
    const Result cpp = fixture.run(WS_CONTROL, fixture.cpp_config, args, "cpp", true,
                                   {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "vfolder-ran"}});
    EXPECT_EQ(cpp.code, go.code);
    Process go_serve, cpp_serve;
    ASSERT_TRUE(fixture.start_serves(&go_serve, &cpp_serve));
    go_serve.stop();
    cpp_serve.stop();
    EXPECT_EQ(normalize(ws::test::read_file(fixture.dir("cpp/audit"))),
              normalize(ws::test::read_file(fixture.dir("go/audit"))));
    EXPECT_EQ(snapshots(fixture.dir("cpp/root")), snapshots(fixture.dir("go/root")));
}
#endif
} // namespace
