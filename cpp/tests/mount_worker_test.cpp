// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/mount_worker.hpp"
#include "tests/support.hpp"

#include <fstream>

#ifndef WS_CONTROL
#error "WS_CONTROL"
#endif

TEST(MountWorker, RunsInPrivateNamespaceAndLeavesTargetEmpty) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string source = dir.walk("source");
    const std::string target = dir.walk("target");
    ASSERT_FALSE(source.empty());
    ASSERT_FALSE(target.empty());
    {
        std::ofstream file(source + "/input");
        file << "Go-owned source\n";
    }
    const int status = ws::run_mount_worker(target, {ws::SnapMount{"bind", source, "", {"ro", "rbind"}}},
                                             {"/bin/sh", "-c", "test \"$(cat input)\" = 'Go-owned source'"});
    ASSERT_EQ(status, 0);
    EXPECT_TRUE(std::filesystem::is_empty(target));
}

TEST(MountWorker, SubcommandConsumesGoMountJSON) {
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
    ws::test::Exec child(WS_CONTROL,
                         {"mount-worker", target,
                          "[{\"Type\":\"bind\",\"Source\":\"" + source +
                              "\",\"Target\":\"\",\"Options\":[\"ro\",\"rbind\"]}]",
                          "null", "/bin/sh", "-c", "test \"$(cat input)\" = 'same Go JSON'"});
    EXPECT_EQ(child.wait(), 0);
    EXPECT_TRUE(std::filesystem::is_empty(target));
}

TEST(MountWorker, PropagatesCommandFailureAndCleansNamespace) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string source = dir.walk("source");
    const std::string target = dir.walk("target");
    ASSERT_EQ(ws::run_mount_worker(target, {ws::SnapMount{"bind", source, "", {"ro", "rbind"}}},
                                   {"/bin/sh", "-c", "exit 23"}), 23);
    EXPECT_TRUE(std::filesystem::is_empty(target));
}
