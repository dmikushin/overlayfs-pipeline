// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_pass.hpp"
#include "core/json_go.hpp"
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
        script << "#!/bin/sh\n"
               << "printf '%s\\n' \"$*\" >>'" << dir("argv") << "'\n"
               << "if [ ! -e '" << dir("gate") << "' ]; then\n"
               << "  : > '" << dir("started") << "'\n"
               << "  while [ ! -e '" << dir("gate") << "' ]; do sleep 0.01; done\n"
               << "fi\n"
               << "printf 'failure line\\n' >&2\nexit 1\n";
    }
    ASSERT_EQ(::chmod(dir("tick").c_str(), 0700), 0);
    std::vector<std::string> logs;
    ws::FolderPass pass(dir("tick"), dir("config.yaml"), dir("state"),
                        [&logs](const std::string &message, const std::string &error, const std::string &output) {
                            logs.push_back(message + "|" + error + "|" + output);
                        });
    pass.start();
    for (int i = 0; i < 1000 && ::access(dir("started").c_str(), F_OK) != 0; ++i) ::usleep(1000);
    ASSERT_EQ(::access(dir("started").c_str(), F_OK), 0);
    // Both kicks arrive while the start pass runs, so the buffered single
    // pending delivery coalesces them into one more pass.
    pass.kick();
    pass.kick();
    std::ofstream(dir("gate")) << "go\n";
    for (int i = 0; i < 1000 && logs.size() < 2; ++i) ::usleep(1000);
    for (int i = 0; i < 50 && logs.size() == 2; ++i) ::usleep(1000);
    pass.stop();
    EXPECT_EQ(logs.size(), 2U);
    EXPECT_EQ(logs[0], "folder pass failed; retried next period|exit status 1|failure line");
    EXPECT_EQ(logs[1], logs[0]);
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

TEST(FolderPass, GoGoldenMatchesEveryRecordedPass) {
    const std::string golden = ws::test::read_file(std::string(WS_CPP_GOLDENS) + "/folder_pass_go.golden");
    ASSERT_FALSE(golden.empty());
    const auto parsed = ws::json::parse(golden);
    ASSERT_TRUE(parsed) << parsed.error();
    ASSERT_TRUE(parsed->is_object());
    ASSERT_EQ(parsed->object().size(), 2U);
    const auto *coalesced = parsed->field("coalesced_replies");
    ASSERT_NE(coalesced, nullptr);
    ASSERT_EQ(coalesced->kind(), ws::json::Value::Kind::Int);
    EXPECT_EQ(coalesced->integer(), 2);
    const auto *passes = parsed->field("passes");
    ASSERT_NE(passes, nullptr);
    ASSERT_TRUE(passes->is_array());
    ASSERT_EQ(passes->array().size(), 4U);
    const std::vector<std::string> triggers = {
        "start", "folder lease reply", "folder unlease reply", "coalesced folder replies"};
    const std::vector<std::string> want_argv = {"<self>", "folder", "-config", "<config>", "-op", "tick"};
    const std::vector<std::string> want_env = {"-FOLDER_PASS_TEST_ENV=kept"};
    const std::string bad_log =
        "time=<time> level=WARN msg=\"folder pass failed; retried next period\" component=workspaced op=daemon invocation=<id> pid=<pid> error=\"exit status 1\" output=\"{\\\"error\\\":\\\"folder bad: its record <fixture>/state/folders/bad.json predates this release's format (no \\\\\\\"git\\\\\\\" object) and is not migrated; release the folder and create it again\\\",\\\"id\\\":\\\"bad\\\"}\\ntime=<time> level=ERROR msg=\\\"folder bad: folder bad: its record <fixture>/state/folders/bad.json predates this release's format (no \\\\\\\"git\\\\\\\" object) and is not migrated; release the folder and create it again\\\" component=workspaced op=folder request=<id> invocation=<id> pid=<pid> exit=1\\ntime=<time> level=ERROR msg=\\\"folder bad: folder bad: its record <fixture>/state/folders/bad.json predates this release's format (no \\\\\\\"git\\\\\\\" object) and is not migrated; release the folder and create it again\\\" component=workspaced op=folder request=<id> invocation=<id> pid=<pid> exit=1\"";
    for (std::size_t i = 0; i < passes->array().size(); ++i) {
        const ws::json::Value &pass = passes->array()[i];
        ASSERT_TRUE(pass.is_object());
        ASSERT_EQ(pass.object().size(), 5U);
        const auto *order = pass.field("order");
        const auto *trigger = pass.field("trigger");
        const auto *argv = pass.field("argv");
        const auto *env = pass.field("env_diff");
        const auto *log = pass.field("log");
        ASSERT_NE(order, nullptr);
        ASSERT_NE(trigger, nullptr);
        ASSERT_NE(argv, nullptr);
        ASSERT_NE(env, nullptr);
        ASSERT_NE(log, nullptr);
        EXPECT_EQ(order->kind(), ws::json::Value::Kind::Int);
        EXPECT_EQ(order->integer(), static_cast<int64_t>(i));
        EXPECT_EQ(trigger->kind(), ws::json::Value::Kind::String);
        EXPECT_EQ(trigger->str(), triggers[i]);
        ASSERT_TRUE(argv->is_array());
        ASSERT_EQ(argv->array().size(), want_argv.size());
        for (std::size_t j = 0; j < want_argv.size(); ++j) {
            EXPECT_EQ(argv->array()[j].str(), want_argv[j]);
        }
        ASSERT_TRUE(env->is_array());
        ASSERT_EQ(env->array().size(), want_env.size());
        for (std::size_t j = 0; j < want_env.size(); ++j) {
            EXPECT_EQ(env->array()[j].str(), want_env[j]);
        }
        EXPECT_EQ(log->str(), bad_log);
    }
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
