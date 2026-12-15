// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fcntl.h>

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

// Regular files avoid pipe backpressure while retaining each program's exact
// stdout and stderr bytes. The child owns both descriptors and closes neither
// end inherited from a parent pipe.
Result invoke(const std::vector<std::string> &words, const std::string &dir, const char *cwd = nullptr) {
    const std::string out_path = dir + "/stdout";
    const std::string err_path = dir + "/stderr";
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::mkdir(dir.c_str(), 0700);
        const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (out < 0 || err < 0 || !ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent ||
            ::dup2(out, STDOUT_FILENO) < 0 || ::dup2(err, STDERR_FILENO) < 0 || (cwd != nullptr && ::chdir(cwd) != 0)) {
            ::_exit(127);
        }
        ::close(out);
        ::close(err);
        ::setenv("GO111MODULE", "on", 1);
        std::vector<char *> argv;
        for (const std::string &word : words) argv.push_back(const_cast<char *>(word.c_str()));
        argv.push_back(nullptr);
        ::execv(argv[0], argv.data());
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, ws::test::read_file(out_path), ws::test::read_file(err_path)};
}

std::string normalize_time(std::string text) {
    const std::string key = "time=";
    for (std::size_t at = 0; (at = text.find(key, at)) != std::string::npos;) {
        const std::size_t end = text.find(' ', at);
        if (end == std::string::npos) break;
        text.replace(at + key.size(), end - at - key.size(), "<time>");
        at += key.size() + sizeof("<time>") - 1;
    }
    return text;
}

class OperatorCommandsGo : public ::testing::Test {
protected:
    static inline std::unique_ptr<ws::test::TempDir> go_dir;
    static inline std::string go_bin;

    static void SetUpTestSuite() {
        go_dir = std::make_unique<ws::test::TempDir>();
        go_bin = (*go_dir)("workspaced");
        std::vector<std::string> build{"/usr/bin/go", "build"};
#if defined(WS_TESTHOOKS)
        build.insert(build.end(), {"-tags", "testhooks"});
#endif
        build.insert(build.end(), {"-o", go_bin, "./cmd/workspaced"});
        const Result built = invoke(build, (*go_dir)("build"), WS_REPO);
        ASSERT_EQ(built.code, 0) << built.out << built.err;
    }

    static void TearDownTestSuite() { go_dir.reset(); }

    void equal_command(const std::string &name, const std::vector<std::string> &args) {
        ws::test::TempDir dir;
        std::vector<std::string> go{go_bin, name};
        std::vector<std::string> cpp{WS_CONTROL, name};
        go.insert(go.end(), args.begin(), args.end());
        cpp.insert(cpp.end(), args.begin(), args.end());
        const Result expected = invoke(go, dir("go"));
        const Result actual = invoke(cpp, dir("cpp"));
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
