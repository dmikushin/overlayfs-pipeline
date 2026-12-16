// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/mount_worker.hpp"
#include "tests/support.hpp"

#include <fstream>

#ifndef WS_CONTROL
#error "WS_CONTROL"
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

TEST(MountWorker, AcceptsGoNullExposesPayload) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string target = dir.walk("target");
    const std::string isolation = "{\"covers\":[],\"exposes\":null,\"network\":true,\"forbidden\":[],\"minimal_root\":false}";
    const std::string output = dir("worker.log");
    ws::test::Exec child(WS_CONTROL, {"mount-worker", target, "[]", isolation, "/bin/true"}, {}, ws::test::ExecEnv::Inherit, output);
    const int code = child.wait();
    // The host may reject namespace setup, but the worker must get past JSON parsing.
    EXPECT_EQ(code, 1);
    EXPECT_EQ(ws::test::read_file(output).find("invalid character in isolation JSON"), std::string::npos);
}

TEST(MountWorker, ControlBinaryReturnsGoMountFailureBeforeCommand) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string source = dir.walk("source");
    const std::string target = dir.walk("target");
    EXPECT_EQ(mount_worker(target, bind_json(source), {"/bin/sh", "-c", "exit 23"}), 1);
    EXPECT_TRUE(std::filesystem::is_empty(target));
}
