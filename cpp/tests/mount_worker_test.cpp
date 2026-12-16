// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/json_go.hpp"
#include "core/mount_worker.hpp"
#include "core/path_util.hpp"
#include "tests/support.hpp"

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
