// SPDX-License-Identifier: GPL-2.0-or-later

#include "server.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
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
Result invoke(const char *bin, const std::vector<std::string>& words, const std::string& dir) {
    const std::string out = dir + "/out", err = dir + "/err";
    int ofd = ::open(out.c_str(), O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC, 0600);
    int efd = ::open(err.c_str(), O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC, 0600);
    const pid_t p = ::fork();
    if (p == 0) {
        ::dup2(ofd, STDOUT_FILENO); ::dup2(efd, STDERR_FILENO);
        std::vector<char*> a{const_cast<char*>(bin)};
        for (const auto& w: words) a.push_back(const_cast<char*>(w.c_str()));
        a.push_back(nullptr); ::execv(bin, a.data()); ::_exit(127);
    }
    ::close(ofd); ::close(efd); int status{}; ::waitpid(p,&status,0);
    return {WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status), ws::test::read_file(out), ws::test::read_file(err)};
}
std::string config(const ws::test::TempDir& d) {
    std::filesystem::create_directories(d("service/socket"));
    std::filesystem::create_directories(d("view"));
    const std::string c=d("c.json"); std::ofstream f(c);
    f << "{\"root\":\""<<d("service/root")<<"\",\"socket\":\""<<d("service/socket/p.sock")<<"\",\"state\":\""<<d("service/state")<<"\",\"view\":\""<<d("view")<<"\",\"projects\":\""<<d("service/projects")<<"\",\"log_file\":\""<<d("service/audit/log")<<"\",\"control\":\""<<d("service/socket/c.sock")<<"\",\"project_paths\":[\""<<d("src")<<"\"],\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,\"log_max_bytes\":4096,\"log_keep\":1}";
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
            // Pipeline.__init__ deliberately prevents an ambient configuration
            // from selecting a different service fixture.
            ::unsetenv("BUILD_SNAPSHOTTER_CONFIG");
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

    bool wait_stderr(std::string_view needle) const {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline) {
            if (ws::test::read_file(err).find(needle) != std::string::npos) return true;
            ::usleep(1000);
        }
        return false;
    }
};

std::string normalize(std::string text) {
    text = std::regex_replace(text, std::regex("/wscore-test-[^/]+/(go|cpp)/"), "/wscore-test-<dir>/<side>/");
    text = std::regex_replace(text, std::regex("background sweep finished after [0-9.]+(ms|s)"),
                              "background sweep finished after <duration>");
    text = std::regex_replace(text, std::regex("has [0-9]+ bytes available"), "has <bytes> bytes available");
    text = std::regex_replace(text, std::regex("has [0-9]+ of [0-9]+ bytes left"),
                              "has <bytes> of <bytes> bytes left");
    text = std::regex_replace(text, std::regex("[0-9]+ bytes of the user quota"),
                              "<bytes> bytes of the user quota");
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

std::string request_records(const std::string &path, std::string_view stderr) {
    const std::regex request("(?:^| )request=([0-9a-f]{12})(?: |$)");
    std::smatch match;
    const std::string text(stderr);
    if (!std::regex_search(text, match, request)) {
        ADD_FAILURE() << "run stderr contains no request= identifier:\n" << text;
        return {};
    }
    const std::string field = "\"request\":\"" + match[1].str() + "\"";
    size_t expected = 0;
    for (size_t at = text.find("op=run "); at != std::string::npos; at = text.find("op=run ", at + 1)) ++expected;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (;;) {
        const std::string audit = ws::test::read_file(path);
        std::string selected;
        size_t count = 0;
        for (std::size_t begin = 0; begin < audit.size();) {
            const std::size_t end = audit.find('\n', begin);
            const std::string_view line = std::string_view(audit).substr(
                begin, end == std::string_view::npos ? audit.size() - begin : end - begin);
            if (line.find(field) != std::string_view::npos) { selected += std::string(line) + "\n"; ++count; }
            if (end == std::string::npos) break;
            begin = end + 1;
        }
        if (count >= expected || std::chrono::steady_clock::now() >= deadline) return selected;
        ::usleep(1000);
    }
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
    if (!plugin.start(dir("service/socket/p.sock"))) {
        *error = "mount-worker probe: start plugin";
        return WorkerProbe::LaunchFailed;
    }
    // cmd_run reaches run_mount_worker, whose parent creates the user and mount
    // namespaces before it re-execs WS_CONTROL as mount-worker. The direct
    // mount-worker CLI deliberately omits that parent setup.
    Process probe;
    if (!probe.start(WS_CONTROL,
                     {"run", "-config", cfg, "-commit", "probe", "--", "/bin/true"}, probe_dir)) {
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
    std::vector<std::pair<std::string, std::string>> environment;

    bool start() {
        if (dir.path().empty()) return false;
        std::filesystem::create_directories(dir("go"));
        std::filesystem::create_directories(dir("cpp"));
        std::filesystem::create_directories(dir("cache"));
        std::ofstream(dir("ccache.conf"));
        // Pipeline.__init__ gives both the server and every build this private
        // environment.  The compiler cache fields are inert for shell builds,
        // but retaining them makes the fixture the integration fixture.
        environment = {{"CCACHE_DIR", dir("cache")}, {"CCACHE_CONFIGPATH", dir("ccache.conf")}};
        go_config = initialize(WS_GO_WORKSPACED, "go");
        cpp_config = initialize(WS_CONTROL, "cpp");
        return !go_config.empty() && !cpp_config.empty();
    }

    bool wait_serving(Process *process, const std::string &label) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (;;) {
            if (ws::test::read_file(process->err).find("msg=serving") != std::string::npos) return true;
            int status = 0;
            const pid_t observed = ::waitpid(process->pid, &status, WNOHANG);
            if (observed == process->pid) {
                ADD_FAILURE() << label << " serve exited before msg=serving, code "
                              << (WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status))
                              << " stderr:\n" << ws::test::read_file(process->err);
                process->pid = -1;
                return false;
            }
            if (observed == -1) {
                ADD_FAILURE() << "waitpid " << process->pid << ": " << std::strerror(errno);
                return false;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                ADD_FAILURE() << label << " serve did not log msg=serving within 3 seconds; stderr:\n"
                              << ws::test::read_file(process->err);
                return false;
            }
            ::usleep(1000);
        }
    }

    bool start_serves(Process *go, Process *cpp) {
        // Pipeline.start waits for the serve log, rather than treating a bound
        // socket as readiness.  The Go log is the reference protocol here.
        if (!go->start(WS_GO_WORKSPACED, {"serve", "-config", go_config}, dir("go"), environment) ||
            !cpp->start(WS_CONTROL, {"serve", "-config", cpp_config}, dir("cpp"), environment)) return false;
        return wait_serving(go, "Go") && wait_serving(cpp, "C++");
    }

    std::string initialize(const char *bin, const std::string &side) {
        const std::string base = dir(side);
        const std::string path = base + "/pipeline.json";
        const std::vector<std::string> flags{
            "init", "-config", path, "-root", base + "/backend", "-socket", base + "/run/plugin.sock",
            "-state", dir("service/" + side + "-state"), "-view", base + "/view", "-log-file", dir("service/" + side + "-audit/audit.jsonl"),
            "-projects", dir("service/" + side + "-projects"), "-min-free-bytes", "1048576", "-lock-timeout", "5", "-control", dir("service/" + side + "-control/control.sock")};
        Process init;
        if (!init.start(bin, flags, base, environment)) return {};
        if (init.wait() != 0) {
            ADD_FAILURE() << side << " init failed: " << ws::test::read_file(init.err);
            return {};
        }
        return path;
    }

    void set_config_string(std::string_view key, std::string_view value) {
        for (const std::string *path : {&go_config, &cpp_config}) {
            std::ifstream input(*path);
            std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            const size_t end = text.find_last_not_of(" \t\r\n");
            ASSERT_NE(end, std::string::npos);
            ASSERT_EQ(text[end], '}');
            text.erase(end);
            text += ",\"" + std::string(key) + "\":\"" + std::string(value) + "\"}";
            std::ofstream output(*path, std::ios::trunc);
            ASSERT_TRUE(output.good());
            output << text;
        }
    }

    void set_checkpoint_depth(int depth) {
        for (const std::string *path : {&go_config, &cpp_config}) {
            std::ifstream input(*path);
            std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            const std::regex field("\\\"checkpoint_depth\\\":[0-9]+");
            if (std::regex_search(text, field)) {
                text = std::regex_replace(text, field, "\"checkpoint_depth\":" + std::to_string(depth));
            } else {
                const size_t end = text.find_last_not_of(" \t\r\n");
                ASSERT_NE(end, std::string::npos);
                ASSERT_EQ(text[end], '}');
                text.erase(end);
                text += ",\"checkpoint_depth\":" + std::to_string(depth) + "}";
            }
            std::ofstream output(*path, std::ios::trunc);
            ASSERT_TRUE(output.good());
            output << text;
        }
    }

    void set_min_free_bytes(uint64_t bytes) {
        for (const std::string *path : {&go_config, &cpp_config}) {
            std::ifstream input(*path);
            std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            const std::regex field("\\\"min_free_bytes\\\":[0-9]+");
            if (std::regex_search(text, field)) {
                text = std::regex_replace(text, field, "\"min_free_bytes\":" + std::to_string(bytes));
            } else {
                ASSERT_FALSE(text.empty());
                const size_t end = text.find_last_not_of(" \t\r\n");
                ASSERT_NE(end, std::string::npos);
                ASSERT_EQ(text[end], '}');
                text.erase(end);
                text += ",\"min_free_bytes\":" + std::to_string(bytes) + "}";
            }
            std::ofstream output(*path, std::ios::trunc);
            ASSERT_TRUE(output.good());
            output << text;
        }
    }

    Result run(const char *bin, const std::string &cfg, const std::vector<std::string> &tail,
               const std::string &side, const std::vector<std::pair<std::string, std::string>> &env = {}) {
        std::vector<std::string> args;
        args.insert(args.end(), {"run", "-config", cfg});
        args.insert(args.end(), tail.begin(), tail.end());
        Process child;
        auto child_env = environment;
        child_env.insert(child_env.end(), env.begin(), env.end());
        const std::string capture_dir = dir(side + "-run");
        std::filesystem::create_directories(capture_dir);
        if (!child.start(bin, args, capture_dir, child_env)) return {127, {}, "start failed"};
        const int code = child.wait();
        return {code, ws::test::read_file(child.out), ws::test::read_file(child.err)};
    }
};

void equal_refusal(std::vector<std::string> tail, bool plugin_present = true) {
    ws::test::TempDir d; ASSERT_FALSE(d.path().empty()); const std::string c=config(d);
    std::filesystem::create_directories(d("go")); std::filesystem::create_directories(d("cpp"));
    ws::PluginServer plugin;
    if (plugin_present) {
        ASSERT_TRUE(plugin.start(d("service/socket/p.sock")));
    }
    std::vector<std::string> args{"run", "-config", c}; args.insert(args.end(), tail.begin(), tail.end());
    auto go=invoke(WS_GO_WORKSPACED,args,d("go")); auto cpp=invoke(WS_CONTROL,args,d("cpp"));
    EXPECT_EQ(cpp.code,go.code); EXPECT_EQ(cpp.out,go.out); EXPECT_EQ(normalize(cpp.err),normalize(go.err));
}
TEST(RunGoParity, RefusesNoCommand) { equal_refusal({"-commit", "name"}); }
TEST(RunGoParity, RefusesBadCommitName) { equal_refusal({"-commit", "build-0123456789abcdef0123456789abcdef", "--", "true"}); }
TEST(RunGoParity, RefusesMissingPlugin) { equal_refusal({"-commit", "name", "--", "true"}, false); }
TEST(RunGoParity, RefusesReservedProtectName) { equal_refusal({"-commit", "name", "-protect", "arch-0123456789abcdef0123456789abcdef", "--", "true"}); }
TEST(RunGoParity, RefusesPausedBuild) {
    ws::test::TempDir d; ASSERT_FALSE(d.path().empty()); const std::string c=config(d);
    std::filesystem::create_directories(d("go")); std::filesystem::create_directories(d("cpp"));
    std::filesystem::create_directories(d("service/state")); std::ofstream(d("service/state/paused")) << "maintenance";
    ws::PluginServer plugin; ASSERT_TRUE(plugin.start(d("service/socket/p.sock")));
    const std::vector<std::string> a{"run", "-config", c, "-commit", "name", "--", "true"};
    auto go=invoke(WS_GO_WORKSPACED,a,d("go")); auto cpp=invoke(WS_CONTROL,a,d("cpp"));
    EXPECT_EQ(cpp.code,go.code); EXPECT_EQ(cpp.out,go.out);
    EXPECT_EQ(normalize(cpp.err), normalize(go.err));
}
void assert_equal_run(Fixture &fixture, const std::vector<std::string> &args, int expected_exit,
                      const std::string &expected_file = {}, bool compare_records = true,
                      const std::vector<std::pair<std::string, std::string>> &env = {}) {
    Process go_serve, cpp_serve;
    ASSERT_TRUE(fixture.start_serves(&go_serve, &cpp_serve));
    const Result go = fixture.run(WS_GO_WORKSPACED, fixture.go_config, args, "go", env);
    const Result cpp = fixture.run(WS_CONTROL, fixture.cpp_config, args, "cpp", env);
    go_serve.stop();
    cpp_serve.stop();
    ASSERT_EQ(go.code, expected_exit) << go.err;
    EXPECT_EQ(cpp.code, go.code);
    EXPECT_EQ(cpp.out, go.out);
    if (compare_records) {
        EXPECT_EQ(normalize(cpp.err), normalize(go.err));
        EXPECT_EQ(normalize(request_records(fixture.dir("service/cpp-audit/audit.jsonl"), cpp.err)),
                  normalize(request_records(fixture.dir("service/go-audit/audit.jsonl"), go.err)));
    }
    EXPECT_EQ(snapshots(fixture.dir("cpp/backend")), snapshots(fixture.dir("go/backend")));
    if (!expected_file.empty()) {
        EXPECT_EQ(committed_file(fixture.dir("cpp/backend"), "written", "result"), expected_file);
        EXPECT_EQ(committed_file(fixture.dir("go/backend"), "written", "result"), expected_file);
    }
}

// R23 positive parity: a project build (OVERLAY_LAND_PROJECT set) gets the
// minimal-root isolation in both Go and C++ and commits what it wrote.
TEST(RunGoParity, ProjectBuildIsolationMatchesGo) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    assert_equal_run(fixture, {"-commit", "written", "--", "sh", "-ec", "printf isolated > result"}, 0, "isolated",
                     true, {{"OVERLAY_LAND_PROJECT", "project"}});
}

// R23 project build view: with OVERLAY_LAND_PROJECT the build runs in the
// minimal root, not the operator covers. Go and C++ must see the same thing:
// the minimal tmpfs root, a /proc holding only the build's PID namespace, and
// no project state directory at all (an operator run's cover would list it
// empty; a silent downgrade must not pass this).
TEST(RunGoParity, ProjectIsolationViewMatchesGo) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    std::ofstream(fixture.dir("service/go-state/isolation-listing-marker")) << "go";
    std::ofstream(fixture.dir("service/cpp-state/isolation-listing-marker")) << "cpp";
    Process go_serve, cpp_serve;
    ASSERT_TRUE(fixture.start_serves(&go_serve, &cpp_serve));
    const std::string script =
        "printf 'root\\n'; LC_ALL=C ls -1a / | LC_ALL=C sort; "
        "printf 'proc-count\\n'; (set -- /proc/[0-9]*; echo $#); "
        "printf 'state\\n'; if [ -e \"$1\" ]; then LC_ALL=C ls -1a \"$1\" | LC_ALL=C sort; else printf 'missing\\n'; fi; printf 'state-end\\n'; "
        "printf 'cwd\\n'; pwd; "
        "printf 'root-type\\n'; stat -f -c %T /";
    const Result go = fixture.run(WS_GO_WORKSPACED, fixture.go_config,
                                  {"-commit", "project-isolation-go", "--", "sh", "-ec", script, "sh",
                                   fixture.dir("service/go-state")},
                                  "go", {{"OVERLAY_LAND_PROJECT", "project"}});
    const Result cpp = fixture.run(WS_CONTROL, fixture.cpp_config,
                                   {"-commit", "project-isolation-cpp", "--", "sh", "-ec", script, "sh",
                                    fixture.dir("service/cpp-state")},
                                   "cpp", {{"OVERLAY_LAND_PROJECT", "project"}});
    go_serve.stop();
    cpp_serve.stop();
    ASSERT_EQ(go.code, 0) << go.err;
    EXPECT_EQ(cpp.code, go.code) << cpp.err;
    const std::string go_out = normalize(go.out);
    const std::string cpp_out = normalize(cpp.out);
    EXPECT_EQ(cpp_out, go_out);
    const auto section = [](const std::string &text, const std::string &head, const std::string &tail) {
        const std::size_t begin = text.find(head);
        const std::size_t end = text.find(tail);
        if (begin == std::string::npos || end == std::string::npos || end < begin + head.size()) return std::string();
        return text.substr(begin + head.size(), end - begin - head.size());
    };
    for (const std::string *out : {&go_out, &cpp_out}) {
        EXPECT_EQ(section(*out, "state\n", "state-end\n"), "missing\n") << *out;
        const std::string root = section(*out, "root\n", "proc-count\n");
        EXPECT_NE(root.find("\n.overlayfs-pipeline\n"), std::string::npos) << *out;
        EXPECT_EQ(root.find("\nhome\n"), std::string::npos) << *out;
        EXPECT_EQ(root.find("\nvar\n"), std::string::npos) << *out;
        EXPECT_NE(out->find("root-type\ntmpfs\n"), std::string::npos) << *out;
        EXPECT_EQ(out->find("isolation-listing-marker"), std::string::npos) << *out;
    }
    EXPECT_EQ(section(go_out, "proc-count\n", "state\n"), section(cpp_out, "proc-count\n", "state\n"));
}

TEST(RunGoParity, SuccessCommitsWrittenFile) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    assert_equal_run(fixture, {"-commit", "written", "--", "sh", "-ec", "printf committed > result"}, 0, "committed");
}

TEST(RunGoParity, IsolationViewMatchesGo) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    std::ofstream(fixture.dir("service/go-state/isolation-listing-marker")) << "go";
    std::ofstream(fixture.dir("service/cpp-state/isolation-listing-marker")) << "cpp";
    Process go_serve, cpp_serve;
    ASSERT_TRUE(fixture.start_serves(&go_serve, &cpp_serve));
    const std::string script =
        "printf 'root\\n'; LC_ALL=C ls -1 / | LC_ALL=C sort; "
        "printf 'proc-count\\n'; (set -- /proc/[0-9]*; echo $#); "
        "printf 'state\\n'; state=$(LC_ALL=C ls -1a \"$1\" 2>state.err) || true; printf 'state-err=%s\\n' \"$(cat state.err)\"; printf '%s\\n' \"$state\" | LC_ALL=C sort; printf 'state-end\\n'; "
        "printf 'cwd\\n'; pwd; printf 'env\\n'; env | LC_ALL=C sort; "
        // The cover is locked in the build's nested user namespace (main.go
        // ~1030-1038): unmounting it must fail, or the store underneath shows.
        "if umount \"$1\" 2>/dev/null; then printf 'umount-state=allowed\\n'; else printf 'umount-state=refused\\n'; fi";
    const Result go = fixture.run(WS_GO_WORKSPACED, fixture.go_config,
                                  {"-commit", "isolation-go", "--", "sh", "-ec", script, "sh", fixture.dir("service/go-state")},
                                  "go");
    const Result cpp = fixture.run(WS_CONTROL, fixture.cpp_config,
                                   {"-commit", "isolation-cpp", "--", "sh", "-ec", script, "sh", fixture.dir("service/cpp-state")},
                                   "cpp");
    go_serve.stop();
    cpp_serve.stop();
    ASSERT_EQ(go.code, 0) << go.err;
    EXPECT_EQ(cpp.code, go.code) << cpp.err;
    EXPECT_EQ(normalize(cpp.out), normalize(go.out));
    // The state directory is a cover: Go's build sees it as an empty tmpfs.
    // Listing it with -a must succeed (no stderr, "." and "..") and must not
    // show the marker written on the host, so a missing path cannot pass.
    for (const Result *side : {&go, &cpp}) {
        constexpr std::string_view head = "state\nstate-err=\n";
        const std::size_t begin = side->out.find(head);
        const std::size_t end = side->out.find("state-end\n");
        ASSERT_NE(begin, std::string::npos) << side->out;
        ASSERT_NE(end, std::string::npos) << side->out;
        const std::string listing = side->out.substr(begin + head.size(), end - begin - head.size());
        EXPECT_EQ(listing, ".\n..\n");
        EXPECT_EQ(side->out.find("isolation-listing-marker"), std::string::npos);
        EXPECT_NE(side->out.find("umount-state=refused\n"), std::string::npos) << side->out;
    }
}

TEST(RunGoParity, FailingCommandAbortsActiveSnapshot) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    assert_equal_run(fixture, {"-commit", "failed", "--", "sh", "-ec", "exit 23"}, 23);
}

TEST(RunGoParity, SigtermDuringBuild) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    Process go_serve, cpp_serve, go_run, cpp_run;
    ASSERT_TRUE(fixture.start_serves(&go_serve, &cpp_serve));
    const std::vector<std::string> args{"run", "-config", fixture.go_config, "-commit", "term", "--", "sh", "-c", "echo build-started >&2; sleep 30"};
    const std::string go_capture = fixture.dir("go-run");
    const std::string cpp_capture = fixture.dir("cpp-run");
    std::filesystem::create_directories(go_capture);
    std::filesystem::create_directories(cpp_capture);
    ASSERT_TRUE(go_run.start(WS_GO_WORKSPACED, args, go_capture, fixture.environment));
    auto cpp_args = args;
    cpp_args[2] = fixture.cpp_config;
    ASSERT_TRUE(cpp_run.start(WS_CONTROL, cpp_args, cpp_capture, fixture.environment));
    // TERM once the build command itself runs on both sides; a TERM between
    // "build prepared" and the exec is a different, racy outcome in Go too
    // ("context canceled" instead of "signal: killed").
    ASSERT_TRUE(go_run.wait_stderr("build-started"));
    ASSERT_TRUE(cpp_run.wait_stderr("build-started"));
    ASSERT_EQ(::kill(go_run.pid, SIGTERM), 0);
    ASSERT_EQ(::kill(cpp_run.pid, SIGTERM), 0);
    EXPECT_EQ(cpp_run.wait(), go_run.wait());
    const std::string go_err = go_run.err.empty() ? std::string{} : ws::test::read_file(go_run.err);
    const std::string cpp_err = cpp_run.err.empty() ? std::string{} : ws::test::read_file(cpp_run.err);
    go_serve.stop();
    cpp_serve.stop();
    EXPECT_EQ(normalize(cpp_err), normalize(go_err));
    EXPECT_EQ(normalize(request_records(fixture.dir("service/cpp-audit/audit.jsonl"), cpp_err)),
              normalize(request_records(fixture.dir("service/go-audit/audit.jsonl"), go_err)));
    EXPECT_EQ(snapshots(fixture.dir("cpp/backend")), snapshots(fixture.dir("go/backend")));
}

TEST(RunGoParity, CommandKilledBySignal) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    assert_equal_run(fixture, {"-commit", "signal", "--", "sh", "-c", "kill -TERM $$"}, 1);
}

TEST(RunGoParity, CheckpointCompactsAtConfiguredDepth) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    fixture.set_config_string("fuse_overlayfs", WS_FUSE_BIN);
    fixture.set_checkpoint_depth(2);
    assert_equal_run(fixture, {"-commit", "one", "--", "/bin/true"}, 0);
    assert_equal_run(fixture, {"-generation", "one", "-commit", "two", "--", "/bin/true"}, 0);
    assert_equal_run(fixture, {"-generation", "two", "-commit", "three", "--", "/bin/true"}, 0);
    const auto cpp = snapshots(fixture.dir("cpp/backend"));
    const auto go = snapshots(fixture.dir("go/backend"));
    EXPECT_EQ(cpp, go);
    EXPECT_NE(std::find(cpp.begin(), cpp.end(), "flat-two:Committed:"), cpp.end());
}

TEST(RunGoParity, LowSpaceWaitsForBackgroundSweep) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    fixture.set_min_free_bytes(UINT64_MAX);
    Process go_serve, cpp_serve;
    ASSERT_TRUE(fixture.start_serves(&go_serve, &cpp_serve));
    const Result go = fixture.run(WS_GO_WORKSPACED, fixture.go_config, {"-commit", "short", "--", "/bin/true"}, "go");
    const Result cpp = fixture.run(WS_CONTROL, fixture.cpp_config, {"-commit", "short", "--", "/bin/true"}, "cpp");
    go_serve.stop();
    cpp_serve.stop();
    ASSERT_EQ(go.code, 75) << go.err;
    EXPECT_EQ(cpp.code, go.code);
    EXPECT_EQ(cpp.out, go.out);
    EXPECT_EQ(normalize(cpp.err), normalize(go.err));
    EXPECT_EQ(normalize(request_records(fixture.dir("service/cpp-audit/audit.jsonl"), cpp.err)),
              normalize(request_records(fixture.dir("service/go-audit/audit.jsonl"), go.err)));
    EXPECT_TRUE(std::filesystem::exists(fixture.dir("service/go-state/maintenance.ran")));
    EXPECT_TRUE(std::filesystem::exists(fixture.dir("service/cpp-state/maintenance.ran")));
}

#ifdef WS_TESTHOOKS
TEST(RunGoParity, KillPointRecoversActiveSnapshot) {
    Fixture fixture;
    ASSERT_TRUE(fixture.start());
    std::string worker_error;
    const WorkerProbe worker = mount_worker_available(fixture.dir, &worker_error);
    ASSERT_NE(worker, WorkerProbe::LaunchFailed) << worker_error;
    if (worker == WorkerProbe::NamespaceRefused) GTEST_SKIP() << worker_error;
    const std::vector<std::string> args{"-commit", "killed", "--", "sh", "-ec", "printf partial > result"};
    const Result go = fixture.run(WS_GO_WORKSPACED, fixture.go_config, args, "go",
                                  {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "vfolder-ran"}});
    const Result cpp = fixture.run(WS_CONTROL, fixture.cpp_config, args, "cpp",
                                   {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "vfolder-ran"}});
    EXPECT_EQ(cpp.code, go.code);
    EXPECT_EQ(normalize(cpp.err), normalize(go.err));
    Process go_serve, cpp_serve;
    ASSERT_TRUE(fixture.start_serves(&go_serve, &cpp_serve));
    go_serve.stop();
    cpp_serve.stop();
    EXPECT_EQ(normalize(ws::test::read_file(fixture.dir("service/cpp-audit/audit.jsonl"))),
              normalize(ws::test::read_file(fixture.dir("service/go-audit/audit.jsonl"))));
    EXPECT_EQ(snapshots(fixture.dir("cpp/backend")), snapshots(fixture.dir("go/backend")));
}
#endif
} // namespace
