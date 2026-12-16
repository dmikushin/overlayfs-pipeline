// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_pass.hpp"
#include "support.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <fstream>
#include <string>
#include <vector>

namespace {

TEST(FolderPass, StartsWithTheGoTickArgvAndCoalescesKicks) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    ASSERT_EQ(::mkdir(dir("state").c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(dir("state/folders").c_str(), 0700), 0);
    {
        std::ofstream(dir("state/folders/f.json")) << "{}\n";
        std::ofstream script(dir("tick"));
        script << "#!/bin/sh\nprintf '%s\\n' \"$*\" >>'" << dir("argv") << "'\nprintf 'failure line\\n' >&2\nexit 1\n";
    }
    ASSERT_EQ(::chmod(dir("tick").c_str(), 0700), 0);
    std::vector<std::string> logs;
    ws::FolderPass pass(dir("tick"), dir("config.yaml"), dir("state"),
                        [&logs](const std::string &message, const std::string &error, const std::string &output) {
                            logs.push_back(message + "|" + error + "|" + output);
                        });
    pass.start();
    for (int i = 0; i < 100 && logs.empty(); ++i) ::usleep(1000);
    ASSERT_EQ(logs.size(), 1U);
    pass.kick();
    pass.kick();
    for (int i = 0; i < 100 && logs.size() < 2; ++i) ::usleep(1000);
    pass.stop();
    EXPECT_EQ(logs.size(), 2U);
    EXPECT_EQ(logs[0], "folder pass failed; retried next period|exit status 1|failure line");
    std::ifstream recorded(dir("argv"));
    std::vector<std::string> lines;
    for (std::string line; std::getline(recorded, line);) lines.push_back(line);
    ASSERT_EQ(lines.size(), 2U);
    EXPECT_EQ(lines[0], "folder -config " + dir("config.yaml") + " -op tick");
    EXPECT_EQ(lines[1], lines[0]);
}

TEST(FolderPass, StopTerminatesTheTickChildAndReportsGoSignalText) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    ASSERT_EQ(::mkdir(dir("state").c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(dir("state/folders").c_str(), 0700), 0);
    std::ofstream(dir("state/folders/f.json")) << "{}\n";
    std::ofstream script(dir("tick"));
    script << "#!/bin/sh\nexec sleep 60\n";
    script.close();
    ASSERT_EQ(::chmod(dir("tick").c_str(), 0700), 0);
    std::vector<std::string> logs;
    ws::FolderPass pass(dir("tick"), dir("config.yaml"), dir("state"),
                        [&logs](const std::string &message, const std::string &error, const std::string &output) {
                            logs.push_back(message + "|" + error + "|" + output);
                        });
    pass.start();
    ::usleep(20000);
    pass.stop();
    ASSERT_EQ(logs.size(), 1U);
    EXPECT_EQ(logs[0], "folder pass failed; retried next period|signal: terminated|");
}

TEST(FolderPass, GoStartPassGoldenRecordsScrubbedTickChild) {
    const std::string golden = ws::test::read_file(std::string(WS_CPP_GOLDENS) + "/folder_pass_go.golden");
    EXPECT_NE(golden.find("\"trigger\": \"start\""), std::string::npos);
    EXPECT_NE(golden.find("\"folder\""), std::string::npos);
    EXPECT_NE(golden.find("\"-config\""), std::string::npos);
    EXPECT_NE(golden.find("\"tick\""), std::string::npos);
    EXPECT_NE(golden.find("\"folder pass failed; retried next period\""), std::string::npos);
    // Go's scrubEnv removes recorder-only values before its child exec.
    EXPECT_EQ(golden.find("FOLDER_PASS_TEST_ENV"), std::string::npos);
}

TEST(FolderPass, DoesNotStartTheChildWithoutAFolderRecord) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    ASSERT_EQ(::mkdir(dir("state").c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(dir("state/folders").c_str(), 0700), 0);
    {
        std::ofstream script(dir("tick"));
        script << "#!/bin/sh\ntouch '" << dir("ran") << "'\n";
    }
    ASSERT_EQ(::chmod(dir("tick").c_str(), 0700), 0);
    ws::FolderPass pass(dir("tick"), dir("config.yaml"), dir("state"),
                        [](const std::string &, const std::string &, const std::string &) {});
    pass.start();
    ::usleep(20000);
    pass.stop();
    EXPECT_NE(::access(dir("ran").c_str(), F_OK), 0);
}

} // namespace
