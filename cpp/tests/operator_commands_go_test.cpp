// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fcntl.h>
#include <poll.h>

#include <cstdlib>
#include <memory>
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
    int out[2] = {-1, -1};
    int err[2] = {-1, -1};
    if (::pipe2(out, O_CLOEXEC) != 0 || ::pipe2(err, O_CLOEXEC) != 0) {
        return {127, {}, "pipe2 failed\n"};
    }
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::close(out[0]);
        ::close(err[0]);
        if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent || ::dup2(out[1], STDOUT_FILENO) < 0 ||
            ::dup2(err[1], STDERR_FILENO) < 0 || (cwd != nullptr && ::chdir(cwd) != 0)) {
            ::_exit(127);
        }
        ::close(out[1]);
        ::close(err[1]);
        ::setenv("GO111MODULE", "on", 1);
        std::vector<char *> argv;
        for (const std::string &word : words) {
            argv.push_back(const_cast<char *>(word.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(argv[0], argv.data());
        ::_exit(127);
    }
    ::close(out[1]);
    ::close(err[1]);
    Result result{-1, {}, {}};
    for (int fd : {out[0], err[0]}) {
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
    pollfd fds[] = {{out[0], POLLIN | POLLHUP, 0}, {err[0], POLLIN | POLLHUP, 0}};
    int open = 2;
    char buffer[4096];
    while (open != 0) {
        if (::poll(fds, 2, -1) < 0) {
            continue;
        }
        for (pollfd &fd : fds) {
            if (fd.fd < 0 || (fd.revents & (POLLIN | POLLHUP)) == 0) {
                continue;
            }
            for (;;) {
                const ssize_t n = ::read(fd.fd, buffer, sizeof(buffer));
                if (n > 0) {
                    (fd.fd == out[0] ? result.out : result.err).append(buffer, static_cast<std::size_t>(n));
                    continue;
                }
                if (n == 0) {
                    ::close(fd.fd);
                    fd.fd = -1;
                    --open;
                }
                break;
            }
        }
    }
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

class OperatorCommandsGo : public ::testing::Test {
protected:
    static inline std::unique_ptr<ws::test::TempDir> go_dir;
    static inline std::string go_bin;

    static void SetUpTestSuite() {
        go_dir = std::make_unique<ws::test::TempDir>();
        go_bin = (*go_dir)("go-workspaced");
        const Result built = invoke({"/usr/bin/go", "build", "-o", go_bin, "./cmd/workspaced"}, WS_REPO);
        ASSERT_EQ(built.code, 0) << built.out << built.err;
    }

    static void TearDownTestSuite() { go_dir.reset(); }

    void equal_command(const std::string &name, const std::vector<std::string> &args) {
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
};

TEST_F(OperatorCommandsGo, Pause) { equal_command("pause", {"-bad"}); }
TEST_F(OperatorCommandsGo, Resume) { equal_command("resume", {"-bad"}); }
TEST_F(OperatorCommandsGo, Generation) { equal_command("generation", {"-bad"}); }
TEST_F(OperatorCommandsGo, Project) { equal_command("project", {"-bad"}); }
TEST_F(OperatorCommandsGo, CheckState) { equal_command("check-state", {"-bad"}); }
TEST_F(OperatorCommandsGo, JournalPoints) { equal_command("journal-points", {}); }
TEST_F(OperatorCommandsGo, Init) { equal_command("init", {"-bad"}); }

} // namespace
