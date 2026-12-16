// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_pass.hpp"
#include "core/json_go.hpp"
#include "support.hpp"

#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::optional<ws::json::Value> read_golden() {
    const std::string golden = ws::test::read_file(std::string(WS_CPP_GOLDENS) + "/folder_pass_go.golden");
    if (golden.empty()) return std::nullopt;
    auto parsed = ws::json::parse(golden);
    if (!parsed) return std::nullopt;
    return std::move(*parsed);
}

std::string read_text_file(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string proc_session_and_stdin(pid_t pid, pid_t &session, std::string &stdin_link) {
    const std::string stat = read_text_file("/proc/" + std::to_string(pid) + "/stat");
    if (stat.empty()) return "stat unreadable";
    const auto close = stat.rfind(')');
    if (close == std::string::npos) return "stat malformed";
    std::istringstream fields(stat.substr(close + 1));
    std::string state, ppid, pgrp, sid;
    fields >> state >> ppid >> pgrp >> sid;
    if (sid.empty()) return "stat has no session";
    session = static_cast<pid_t>(std::stoll(sid));
    char target[4096];
    const ssize_t len = ::readlink(("/proc/" + std::to_string(pid) + "/fd/0").c_str(), target, sizeof target - 1);
    if (len < 0) return "stdin unreadable";
    target[len] = '\0';
    stdin_link = target;
    return {};
}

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

// The stop-cancel expectation is Go's: the golden's stop_cancel row is
// recorded by tests/folder_pass_probe with Go's exec settings (Cancel
// SIGTERM, WaitDelay 15 s, setsid, stdin /dev/null), not a C++-only string.
TEST(FolderPass, StopTerminatesTheTickChildAndReportsGoSignalText) {
    auto golden = read_golden();
    ASSERT_TRUE(golden) << "folder_pass_go.golden must parse";
    const auto *stop_cancel = golden->field("stop_cancel");
    ASSERT_NE(stop_cancel, nullptr);
    ASSERT_TRUE(stop_cancel->is_object());
    const auto *want_error = stop_cancel->field("error");
    ASSERT_NE(want_error, nullptr);
    ASSERT_EQ(want_error->kind(), ws::json::Value::Kind::String);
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
    EXPECT_EQ(logs[0], "folder pass failed; retried next period|" + want_error->str() + "|");
    EXPECT_EQ(want_error->str(), "signal: terminated") << "the Go probe's recorded cancel error";
}

// setsid and stdin=/dev/null are Go's (sessionCommandContext, ops.go:48-52);
// the golden records both from Go's daemon tick child and the probe.
TEST(FolderPass, ChildIsInItsOwnSessionWithDevNullStdin) {
    auto golden = read_golden();
    ASSERT_TRUE(golden);
    const auto *child = golden->field("child");
    ASSERT_NE(child, nullptr);
    ASSERT_TRUE(child->is_object());
    const auto *want_setsid = child->field("setsid");
    const auto *want_stdin = child->field("stdin");
    ASSERT_NE(want_setsid, nullptr);
    ASSERT_NE(want_stdin, nullptr);
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    ASSERT_EQ(::mkdir(dir("state").c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(dir("state/folders").c_str(), 0700), 0);
    std::ofstream(dir("state/folders/f.json")) << "{}\n";
    {
        std::ofstream script(dir("tick"));
        script << "#!/bin/sh\nprintf '%s\\n' \"$$\" >'" << dir("child_pid") << "'\nexec sleep 60\n";
    }
    ASSERT_EQ(::chmod(dir("tick").c_str(), 0700), 0);
    ws::FolderPass pass(dir("tick"), dir("config.yaml"), dir("state"),
                        [](const std::string &, const std::string &, const std::string &) {});
    pass.start();
    std::string pid_text;
    for (int i = 0; i < 2000 && pid_text.empty(); ++i) {
        pid_text = read_text_file(dir("child_pid"));
        if (pid_text.empty()) ::usleep(1000);
    }
    ASSERT_FALSE(pid_text.empty());
    const pid_t pid = static_cast<pid_t>(std::stoll(pid_text));
    pid_t session = 0;
    std::string stdin_link;
    const std::string failure = proc_session_and_stdin(pid, session, stdin_link);
    pass.stop();
    ASSERT_EQ(failure, "") << "child " << pid;
    EXPECT_EQ(session == pid, want_setsid->boolean()) << "session=" << session << " pid=" << pid;
    EXPECT_EQ(stdin_link, want_stdin->str());
}

TEST(FolderPass, GoGoldenMatchesEveryRecordedPass) {
    auto golden = read_golden();
    ASSERT_TRUE(golden) << "folder_pass_go.golden must parse";
    ASSERT_TRUE(golden->is_object());
    ASSERT_EQ(golden->object().size(), 4U);
    const auto *coalesced = golden->field("coalesced_replies");
    ASSERT_NE(coalesced, nullptr);
    ASSERT_EQ(coalesced->kind(), ws::json::Value::Kind::Int);
    EXPECT_EQ(coalesced->integer(), 2);
    const auto *child = golden->field("child");
    ASSERT_NE(child, nullptr);
    ASSERT_TRUE(child->is_object());
    EXPECT_EQ(child->field("setsid")->boolean(), true);
    EXPECT_EQ(child->field("stdin")->str(), "/dev/null");
    const auto *stop_cancel = golden->field("stop_cancel");
    ASSERT_NE(stop_cancel, nullptr);
    ASSERT_TRUE(stop_cancel->is_object());
    EXPECT_EQ(stop_cancel->field("error")->str(), "signal: terminated");
    const auto *passes = golden->field("passes");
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

// roundCancel sets WaitDelay (folder.go:1524). Go's exec.Cmd waits at most
// WaitDelay after the child exits for its stdout/stderr pipe to reach EOF:
// a grandchild that inherited the pipe (a unit outliving the tick child, as
// systemd-run --user --wait --pipe can leave) does not hold the pass forever.
// A successful exit reports Go's ErrWaitDelay; a failing exit keeps its own
// error, as r3's Go probe measured ("exit status 3"). The short wait delay is
// this test's; the daemon default is kFolderPassWaitDelay (15 s).
TEST(FolderPass, WaitDelayBoundsAGrandchildHoldingTheOutputPipe) {
    EXPECT_EQ(ws::kFolderPassWaitDelay, std::chrono::milliseconds{15000})
        << "roundCancel: folderJobCancelBound (3 s + 2 s) + 10 s";
    struct Case {
        int exit_code;
        const char *want_error;
    };
    for (const Case &c : {Case{0, "exec: WaitDelay expired before I/O complete"}, Case{3, "exit status 3"}}) {
        ws::test::TempDir dir;
        ASSERT_FALSE(dir.path().empty());
        ASSERT_EQ(::mkdir(dir("state").c_str(), 0700), 0);
        ASSERT_EQ(::mkdir(dir("state/folders").c_str(), 0700), 0);
        std::ofstream(dir("state/folders/f.json")) << "{}\n";
        {
            std::ofstream script(dir("tick"));
            script << "#!/bin/sh\n"
                   << "/bin/sh -c 'printf \"%s\\n\" $$ >\"" << dir("grandchild_pid") << "\"; exec sleep 60' &\n"
                   << "printf 'hi\\n'\n"
                   << "exit " << c.exit_code << "\n";
        }
        ASSERT_EQ(::chmod(dir("tick").c_str(), 0700), 0);
        std::vector<std::string> logs;
        ws::FolderPass pass(dir("tick"), dir("config.yaml"), dir("state"),
                            [&logs](const std::string &message, const std::string &error, const std::string &output) {
                                logs.push_back(message + "|" + error + "|" + output);
                            },
                            {}, std::chrono::milliseconds{300});
        const auto began = std::chrono::steady_clock::now();
        pass.start();
        for (int i = 0; i < 3000 && logs.empty(); ++i) ::usleep(1000);
        const auto elapsed = std::chrono::steady_clock::now() - began;
        pass.stop();
        std::string pid_text = read_text_file(dir("grandchild_pid"));
        for (int i = 0; i < 1000 && pid_text.empty(); ++i) {
            ::usleep(1000);
            pid_text = read_text_file(dir("grandchild_pid"));
        }
        if (!pid_text.empty()) ::kill(static_cast<pid_t>(std::stoll(pid_text)), SIGKILL);
        ASSERT_EQ(logs.size(), 1U) << "error=" << c.want_error;
        EXPECT_EQ(logs[0], std::string("folder pass failed; retried next period|") + c.want_error + "|hi");
        EXPECT_GE(elapsed, std::chrono::milliseconds{250}) << "waited for WaitDelay before closing the pipe";
        EXPECT_LT(elapsed, std::chrono::milliseconds{5000}) << "did not wait for the grandchild's sleep";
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
