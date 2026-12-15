// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <string>
#include <vector>

#ifndef WS_CONTROL
#error "WS_CONTROL must name wscore_control"
#endif
#ifndef WS_REPO
#error "WS_REPO must name repository root"
#endif

namespace {

struct Result {
    int code;
    std::string out;
    std::string err;
};

Result invoke(const std::vector<std::string> &words, const char *cwd = nullptr) {
    int out[2];
    int err[2];
    EXPECT_EQ(::pipe2(out, O_CLOEXEC), 0);
    EXPECT_EQ(::pipe2(err, O_CLOEXEC), 0);
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
            ::_exit(127);
        }
        ::dup2(out[1], STDOUT_FILENO);
        ::dup2(err[1], STDERR_FILENO);
        if (cwd != nullptr && ::chdir(cwd) != 0) {
            ::_exit(127);
        }
        ::setenv("GO111MODULE", "on", 1);
        std::vector<char *> argv;
        for (const std::string &word : words) argv.push_back(const_cast<char *>(word.c_str()));
        argv.push_back(nullptr);
        ::execv(argv[0], argv.data());
        ::_exit(127);
    }
    ::close(out[1]);
    ::close(err[1]);
    Result result{-1, {}, {}};
    char buffer[4096];
    for (ssize_t n; (n = ::read(out[0], buffer, sizeof(buffer))) > 0;) result.out.append(buffer, n);
    for (ssize_t n; (n = ::read(err[0], buffer, sizeof(buffer))) > 0;) result.err.append(buffer, n);
    ::close(out[0]);
    ::close(err[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    result.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return result;
}

std::string normalize_time(std::string text) {
    const std::string key = "time=";
    for (std::size_t at; (at = text.find(key)) != std::string::npos;) {
        const std::size_t end = text.find(' ', at);
        if (end == std::string::npos) break;
        text.replace(at + key.size(), end - at - key.size(), "<time>");
    }
    return text;
}

void equal_command(const std::string &name, const std::vector<std::string> &args) {
    ws::test::TempDir dir;
    const std::string go_bin = dir("go-workspaced");
    const Result built = invoke({"/usr/bin/go", "build", "-o", go_bin, "./cmd/workspaced"}, WS_REPO);
    ASSERT_EQ(built.code, 0) << built.err;
    std::vector<std::string> go{go_bin, name};
    std::vector<std::string> cpp{WS_CONTROL, name};
    go.insert(go.end(), args.begin(), args.end());
    cpp.insert(cpp.end(), args.begin(), args.end());
    const Result expected = invoke(go);
    const Result actual = invoke(cpp);
    EXPECT_EQ(actual.code, expected.code);
    EXPECT_EQ(actual.out, expected.out);
    EXPECT_EQ(normalize_time(actual.err), normalize_time(expected.err));
}

TEST(OperatorCommandsGo, Pause) { equal_command("pause", {"-bad"}); }
TEST(OperatorCommandsGo, Resume) { equal_command("resume", {"-bad"}); }
TEST(OperatorCommandsGo, Generation) { equal_command("generation", {"-bad"}); }
TEST(OperatorCommandsGo, Project) { equal_command("project", {"-bad"}); }
TEST(OperatorCommandsGo, CheckState) { equal_command("check-state", {"-bad"}); }
TEST(OperatorCommandsGo, JournalPoints) { equal_command("journal-points", {}); }
TEST(OperatorCommandsGo, Init) { equal_command("init", {"-bad"}); }

} // namespace
