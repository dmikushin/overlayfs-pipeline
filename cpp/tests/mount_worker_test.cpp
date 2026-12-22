// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/json_go.hpp"
#include "core/mount_worker.hpp"
#include "core/path_util.hpp"
#include "tests/support.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <fstream>

#ifndef WS_CONTROL
#error "WS_CONTROL"
#endif
#ifndef WS_GOLDENS
#error "WS_GOLDENS"
#endif

namespace {

std::string bind_json(const std::string &source) {
    return "[{\"Type\":\"bind\",\"Source\":\"" + source +
           "\",\"Target\":\"\",\"Options\":[\"ro\",\"rbind\"]}]";
}

int mount_worker(const std::string &target, const std::string &mounts, const std::vector<std::string> &command) {
    std::vector<std::string> args{"mount-worker", target, mounts, "null"};
    args.insert(args.end(), command.begin(), command.end());
    ws::test::Exec child(WS_CONTROL, args);
    return child.wait();
}

} // namespace

// This host refuses MS_PRIVATE in both Go and C++ workers (EPERM). The control
// binary remains the end-to-end parent: it must re-exec itself as mount-worker,
// and the re-exec must return Go's failure status rather than 127.
TEST(MountWorker, ControlBinaryReturnsGoMountFailureStatus) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string source = dir.walk("source");
    const std::string target = dir.walk("target");
    ASSERT_FALSE(source.empty());
    ASSERT_FALSE(target.empty());
    {
        std::ofstream file(source + "/input");
        file << "same Go JSON\n";
    }
    EXPECT_EQ(mount_worker(target, bind_json(source), {"/bin/sh", "-c", "test \"$(cat input)\" = 'same Go JSON'"}), 1);
    EXPECT_TRUE(std::filesystem::is_empty(target));
}

TEST(MountWorker, AcceptsGoMissingIsolationFields) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string target = dir.walk("target");
    const std::string output = dir("worker.log");
    ws::test::Exec child(WS_CONTROL, {"mount-worker", target, "[]", "{}", "/bin/true"}, {}, ws::test::ExecEnv::Inherit, output);
    EXPECT_EQ(child.wait(), 1);
    // Go accepts omitted fields as zero values, then this host refuses MS_PRIVATE.
    EXPECT_EQ(ws::test::read_file(output).find("json:"), std::string::npos);
}

TEST(MountWorker, IsolationDecodeErrorsMatchGo) {
    const auto rows = ws::json::parse(ws::test::read_file(std::string(WS_GOLDENS) + "/isolation_go_errors.json"));
    ASSERT_TRUE(rows && rows->is_array());
    ASSERT_EQ(rows->array().size(), 9U);
    for (const auto &row : rows->array()) {
        ASSERT_TRUE(row.is_object());
        const auto *name = row.field("name");
        const auto *input = row.field("input");
        const auto *want = row.field("error");
        ASSERT_NE(name, nullptr); ASSERT_NE(input, nullptr); ASSERT_NE(want, nullptr);
        SCOPED_TRACE(name->str());
        ws::test::TempDir dir;
        ASSERT_FALSE(dir.path().empty());
        const std::string output = dir("worker.log");
        const std::vector<std::string> args{"mount-worker", dir.walk("target"), "[]", input->str(), "/bin/true"};
        ws::test::Exec child(WS_CONTROL, args, {}, ws::test::ExecEnv::Inherit, output);
        EXPECT_EQ(child.wait(), 1);
        // Go's main writes one slog record whose msg is the decode error.
        const std::string log = ws::test::read_file(output);
        EXPECT_NE(log.find(" level=ERROR msg=" + ws::slog_text_value(want->str()) + " component=workspaced exit=1\n"),
                  std::string::npos) << log;
        EXPECT_EQ(std::count(log.begin(), log.end(), '\n'), 1) << log;
    }
}

namespace {

#ifndef WS_GO_WORKSPACED
#define WS_GO_WORKSPACED "/home/marcusmae/scratch/overlayfs-pipeline/swarm/run3/workspaced"
#endif

struct WorkerRun { int code; std::string log; };

// BIN's mount-worker as the init of a new PID namespace in a new user and
// mount namespace (what run_mount_worker gives it), the user namespace built
// by unshare(1) with UNSHARE_MAPS. The log's time= is the only varying field.
WorkerRun namespaced_worker(const char *bin, const std::vector<std::string> &maps, const std::string &target,
                            const std::string &isolation, const std::vector<std::string> &command,
                            const std::string &log) {
    std::vector<std::string> args{"-U", "-m", "-p", "--fork"};
    args.insert(args.end(), maps.begin(), maps.end());
    args.insert(args.end(), {bin, "mount-worker", target, "[]", isolation});
    args.insert(args.end(), command.begin(), command.end());
    ws::test::Exec child("/usr/bin/unshare", args, {}, ws::test::ExecEnv::Inherit, log);
    const int code = child.wait();
    std::string text = ws::test::read_file(log);
    if (text.starts_with("time=")) text.erase(0, text.find(' '));
    return {code, text};
}

} // namespace

// syscall.forkAndExecInChild waits for the parent's uid_map/setgroups/gid_map
// writes and fails the start with their errno: cmd.Run returns "fork/exec
// PATH: errno" and the command never runs. Inside a namespace whose gid 0 is
// unmapped, the worker's "0 0 1" gid_map write is refused; Go's own binary is
// the reference for the record and for the command not running.
TEST(MountWorker, MapWriteFailureStopsTheBuildAsGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string isolation = "{\"covers\":[],\"exposes\":null,\"network\":true,\"forbidden\":[],\"minimal_root\":false}";
    const std::vector<std::string> maps{"--map-user=0", "--map-group=5"};
    for (const auto &[side, bin] : {std::pair<std::string, const char *>{"go", WS_GO_WORKSPACED}, {"cpp", WS_CONTROL}}) {
        SCOPED_TRACE(side);
        const std::string ran = dir(side + "-ran");
        const std::string target = dir.walk(side + "-target");
        const WorkerRun got = namespaced_worker(bin, maps, target, isolation,
                                                {"/bin/sh", "-c", "touch \"$0\"", ran}, dir(side + ".log"));
        EXPECT_EQ(got.code, 1);
        EXPECT_EQ(got.log, " level=ERROR msg=\"fork/exec /bin/sh: operation not permitted\" component=workspaced exit=1\n");
        EXPECT_FALSE(std::filesystem::exists(ran));
    }
}

// isolation.apply's per-step errors (isolation.go apply): a cover over a file
// is "mount worker: cover F: not a directory", an expose that is a file below
// a cover is "mount worker: open F to bind it back: not a directory".
TEST(MountWorker, IsolationStepErrorsMatchGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string covered = dir.walk("covered");
    { std::ofstream(covered + "/file") << "x"; }
    { std::ofstream(dir("plain")) << "x"; }
    const auto payload = [](const std::string &covers, const std::string &exposes) {
        return "{\"covers\":[" + covers + "],\"exposes\":[" + exposes +
               "],\"network\":true,\"forbidden\":[],\"minimal_root\":false}";
    };
    const auto cover = [](const std::string &path) { return "{\"dir\":\"" + path + "\",\"writable\":false}"; };
    const std::vector<std::pair<std::string, std::string>> cases{
        {payload(cover(dir("plain")), ""), "mount worker: cover " + dir("plain") + ": not a directory"},
        {payload(cover(covered), cover(covered + "/file")),
         "mount worker: open " + covered + "/file to bind it back: not a directory"},
    };
    const std::vector<std::string> maps{"--map-root-user"};
    int index = 0;
    for (const auto &[isolation, want] : cases) {
        SCOPED_TRACE(want);
        std::vector<std::string> logs;
        for (const auto &[side, bin] : {std::pair<std::string, const char *>{"go", WS_GO_WORKSPACED}, {"cpp", WS_CONTROL}}) {
            const std::string name = side + std::to_string(index);
            const WorkerRun got = namespaced_worker(bin, maps, dir.walk(name + "-target"), isolation, {"/bin/true"},
                                                    dir(name + ".log"));
            EXPECT_EQ(got.code, 1) << side;
            logs.push_back(got.log);
        }
        EXPECT_EQ(logs[0], " level=ERROR msg=" + ws::slog_text_value(want) + " component=workspaced exit=1\n");
        EXPECT_EQ(logs[1], logs[0]);
        ++index;
    }
}

TEST(MountWorker, ControlBinaryReturnsGoMountFailureBeforeCommand) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string source = dir.walk("source");
    const std::string target = dir.walk("target");
    EXPECT_EQ(mount_worker(target, bind_json(source), {"/bin/sh", "-c", "exit 23"}), 1);
    EXPECT_TRUE(std::filesystem::is_empty(target));
}

namespace {

std::string layout_payload(const std::string &view, const std::string &source, const std::string &repo, bool network) {
    const auto quote = [](const std::string &text) { return ws::json::Value::string(text).dump(); };
    std::string exposes = "{\"dir\":" + quote(view) + ",\"writable\":true}";
    if (!source.empty()) exposes += ",{\"dir\":" + quote(source) + ",\"writable\":true,\"single\":true}";
    if (!repo.empty()) exposes += ",{\"dir\":" + quote(repo) + ",\"writable\":false}";
    return "{\"covers\":[],\"exposes\":[" + exposes + "],\"network\":" + (network ? "true" : "false") +
           ",\"forbidden\":[],\"minimal_root\":true}";
}

struct WorkerLayout {
    int code;
    std::string text;
};

WorkerLayout run_minimal_mounts(const char *bin, const std::string &script, const std::string &mounts,
                                const std::string &payload, const std::string &target,
                                const std::vector<std::string> &probe_args, const std::string &log) {
    std::vector<std::string> args{"-w", "/usr/bin/unshare", "-Ur", "-m", "-p", "--fork", bin,
                                  "mount-worker", target, mounts, payload, "/bin/sh", "-c", script, "sh"};
    args.insert(args.end(), probe_args.begin(), probe_args.end());
    ws::test::Exec child("/usr/bin/setsid", args, {}, ws::test::ExecEnv::Inherit, log);
    const int code = child.wait();
    return {code, ws::test::read_file(log)};
}

WorkerLayout run_minimal_layout(const char *bin, const std::string &script, const std::string &payload,
                                const std::string &target, const std::vector<std::string> &probe_args,
                                const std::string &log) {
    return run_minimal_mounts(bin, script, "[]", payload, target, probe_args, log);
}

std::string normalize_worker_log(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (text.starts_with("time=")) {
        const std::string rest = text.substr(5);
        const std::size_t space = rest.find(' ');
        if (space != std::string::npos) text = rest.substr(space);
    }
    return text;
}

void setup_fork_fixture(const std::string &base) {
    for (const char *sub : {"/view", "/lower", "/upper", "/work"}) {
        const std::string path = base + sub;
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
        ::chmod(path.c_str(), 0755);
    }
    std::ofstream(base + "/lower/hello") << "from-lower\n";
    ::chmod((base + "/lower/hello").c_str(), 0644);
}

std::string fork_mount_json(const std::string &source, const std::string &base) {
    const auto quote = [](const std::string &text) { return ws::json::Value::string(text).dump(); };
    return "[{\"Type\":\"fuse-overlayfs-fork\",\"Source\":" + quote(source) + ",\"Target\":\"\",\"Options\":[" +
           "\"lowerdir=" + base + "/lower\",\"upperdir=" + base + "/upper\",\"workdir=" + base +
           "/work\",\"verify_cost\"]}]";
}

bool namespaces_available_for(const ws::test::TempDir &dir) {
    ws::test::Exec probe("/usr/bin/unshare", {"-Ur", "-m", "-p", "--fork", "/bin/true"}, {},
                         ws::test::ExecEnv::Inherit, dir("unshare-probe.log"));
    return probe.wait() == 0;
}

} // namespace

// isolation.go pivot(): the Go mount-worker and the C++ mount-worker build the
// same minimal root for the same payload under a user/mount/PID namespace.
TEST(MountWorker, ProjectMinimalRootLayoutMatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    {
        ws::test::Exec probe("/usr/bin/unshare", {"-Ur", "-m", "-p", "--fork", "/bin/true"}, {},
                             ws::test::ExecEnv::Inherit, dir("unshare-probe.log"));
        if (probe.wait() != 0) GTEST_SKIP() << "user/mount/PID namespaces unavailable";
    }
    const std::string script = ws::test::read_file(std::string(WS_GOLDENS) + "/root_layout_probe.sh");
    ASSERT_FALSE(script.empty());
    const std::string go_worker = dir("go-workspaced"), cpp_worker = dir("cpp-workspaced");
    ASSERT_TRUE(ws::test::private_program_copy(WS_GO_WORKSPACED, go_worker));
    ASSERT_TRUE(ws::test::private_program_copy(WS_CONTROL, cpp_worker));
    for (const bool network : {false, true}) {
        SCOPED_TRACE(network ? "network" : "project");
        const std::string view = dir.walk("layout-view");
        std::string source, repo;
        if (!network) {
            source = dir.walk("layout-source");
            repo = dir.walk("layout-repo");
        }
        ASSERT_EQ(::chmod(view.c_str(), 0755), 0);
        if (!source.empty()) {
            ASSERT_EQ(::chmod(source.c_str(), 0755), 0);
        }
        if (!repo.empty()) {
            ASSERT_EQ(::chmod(repo.c_str(), 0755), 0);
        }
        const std::string payload = layout_payload(view, source, repo, network);
        std::vector<std::string> probe_args{view};
        if (network) {
            probe_args.push_back("/run/systemd/resolve");
        } else {
            probe_args.push_back(source);
            probe_args.push_back(repo);
        }
        const WorkerLayout go = run_minimal_layout(go_worker.c_str(), script, payload, view, probe_args,
                                                   dir(network ? "go-net.log" : "go.log"));
        const WorkerLayout cpp = run_minimal_layout(cpp_worker.c_str(), script, payload, view, probe_args,
                                                    dir(network ? "cpp-net.log" : "cpp.log"));
        ASSERT_EQ(go.code, 0) << go.text;
        EXPECT_EQ(cpp.code, go.code) << cpp.text;
        EXPECT_EQ(cpp.text, go.text);
    }
}

// forkmount.go + isolation.go ForkDevice/ForkLayers/ForkBinary: a project
// build's verification folder is mounted by the post-pivot fork helper, its
// binds detached, and the build sees the FUSE mount.
TEST(MountWorker, ProjectForkFolderMatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    if (!namespaces_available_for(dir)) GTEST_SKIP() << "user/mount/PID namespaces unavailable";
    const std::string script = ws::test::read_file(std::string(WS_GOLDENS) + "/fork_mount_probe.sh");
    ASSERT_FALSE(script.empty());
    const std::string base = dir("fork");
    const std::string view = base + "/view";
    setup_fork_fixture(base);
    const std::string mounts = fork_mount_json(WS_FUSE_BIN, base);
    const std::string payload = layout_payload(view, "", "", false);
    const WorkerLayout go = run_minimal_mounts(WS_GO_WORKSPACED, script, mounts, payload, view, {view},
                                               dir("go-fork.log"));
    ASSERT_EQ(go.code, 0) << go.text;
    EXPECT_EQ(ws::test::read_file(base + "/upper/added"), "new\n");
    setup_fork_fixture(base);
    const WorkerLayout cpp = run_minimal_mounts(WS_CONTROL, script, mounts, payload, view, {view},
                                                dir("cpp-fork.log"));
    ASSERT_EQ(cpp.code, 0) << cpp.text;
    EXPECT_EQ(ws::test::read_file(base + "/upper/added"), "new\n");
    EXPECT_EQ(cpp.text, go.text);
}

TEST(MountWorker, ProjectForkErrorsMatchGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    if (!namespaces_available_for(dir)) GTEST_SKIP() << "user/mount/PID namespaces unavailable";
    const std::string base = dir("fork");
    const std::string view = base + "/view";
    setup_fork_fixture(base);
    const std::string mounts = fork_mount_json(WS_FUSE_BIN, base);
    const std::string payload = layout_payload(view, "", "", false);
    const std::string missing_layer =
        "[{\"Type\":\"fuse-overlayfs-fork\",\"Source\":" + ws::json::Value::string(WS_FUSE_BIN).dump() +
        ",\"Target\":\"\",\"Options\":[\"lowerdir=" + base + "/missing\",\"upperdir=" + base +
        "/upper\",\"workdir=" + base + "/work\",\"verify_cost\"]}]";
    const std::string missing_source = fork_mount_json(base + "/no-such-fork", base);
    const std::string non_mounting_source = fork_mount_json("/bin/true", base);
    const std::vector<std::pair<std::string, std::string>> cases{
        {"[" + mounts.substr(1, mounts.size() - 2) + "," + mounts.substr(1, mounts.size() - 2) + "]", "two-folders"},
        {missing_layer, "missing-layer"},
        {missing_source, "missing-source"},
        {non_mounting_source, "non-mounting"},
    };
    for (const auto &[mount_json, label] : cases) {
        SCOPED_TRACE(label);
        setup_fork_fixture(base);
        const WorkerLayout go = run_minimal_mounts(WS_GO_WORKSPACED, "", mount_json, payload, view, {},
                                                   dir("go-" + label + ".log"));
        setup_fork_fixture(base);
        const WorkerLayout cpp = run_minimal_mounts(WS_CONTROL, "", mount_json, payload, view, {},
                                                    dir("cpp-" + label + ".log"));
        EXPECT_EQ(go.code, 1) << go.text;
        EXPECT_EQ(cpp.code, go.code) << cpp.text;
        const std::string go_log = normalize_worker_log(go.text);
        const std::string cpp_log = normalize_worker_log(cpp.text);
        EXPECT_EQ(cpp_log, go_log);
    }
}

// forkMountHelper's refusals on the host: wrong argument count and the
// missing bound fork.
TEST(MountWorker, ForkHelperRefusalsMatchGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    int index = 0;
    for (const std::vector<std::string> &tail : {std::vector<std::string>{}, std::vector<std::string>{"T"},
                                                 std::vector<std::string>{"T", "verify_cost"}}) {
        SCOPED_TRACE(tail.size());
        const std::string suffix = std::to_string(index++);
        auto run = [&](const char *bin, const std::string &log) {
            std::vector<std::string> args{"fork-mount-helper"};
            args.insert(args.end(), tail.begin(), tail.end());
            ws::test::Exec child(bin, args, {}, ws::test::ExecEnv::Inherit, log);
            return child.wait();
        };
        const std::string go_path = dir("go-helper-" + suffix + ".log");
        const std::string cpp_path = dir("cpp-helper-" + suffix + ".log");
        const int go_code = run(WS_GO_WORKSPACED, go_path);
        const int cpp_code = run(WS_CONTROL, cpp_path);
        EXPECT_EQ(cpp_code, go_code);
        const std::string go_log = normalize_worker_log(ws::test::read_file(go_path));
        const std::string cpp_log = normalize_worker_log(ws::test::read_file(cpp_path));
        EXPECT_EQ(cpp_log, go_log);
    }
}
