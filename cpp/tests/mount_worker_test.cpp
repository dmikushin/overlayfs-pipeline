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

TEST(MountWorker, ControlBinaryReturnsGoMountFailureBeforeCommand) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string source = dir.walk("source");
    const std::string target = dir.walk("target");
    EXPECT_EQ(mount_worker(target, bind_json(source), {"/bin/sh", "-c", "exit 23"}), 1);
    EXPECT_TRUE(std::filesystem::is_empty(target));
}
