// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fcntl.h>

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
Result invoke(const std::vector<std::string> &words, const std::string &dir, const char *cwd = nullptr,
              std::optional<mode_t> umask = std::nullopt) {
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
        if (umask) {
            ::umask(*umask);
        }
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
    // The Go binary is built from this worktree while it is intentionally
    // dirty during the differential run; the configured C++ binary has its
    // last configure's clean release stamp.
    for (std::size_t at = 0; (at = text.find("+dirty", at)) != std::string::npos;) {
        text.erase(at, sizeof("+dirty") - 1);
    }
    for (const std::string_view key : {"time=", "request=", "invocation=", "pid="}) {
        for (std::size_t at = 0; (at = text.find(key, at)) != std::string::npos;) {
            const std::size_t end = text.find(' ', at);
            const std::size_t value_end = end == std::string::npos ? text.find('\n', at) : end;
            if (value_end == std::string::npos) break;
            text.replace(at + key.size(), value_end - at - key.size(), "<value>");
            at += key.size() + sizeof("<value>") - 1;
        }
    }
    // os.CreateTemp chooses a random decimal suffix; compare the operation and
    // path shape, not independent random names.
    for (std::size_t at = 0; (at = text.find(".paused-", at)) != std::string::npos;) {
        std::size_t end = at + sizeof(".paused-") - 1;
        while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end]))) ++end;
        text.replace(at, end - at, ".paused-<random>");
        at += sizeof(".paused-<random>") - 1;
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
        equal_command_in(dir, name, args);
    }

    void equal_command_in(const ws::test::TempDir &dir, const std::string &name, const std::vector<std::string> &args) {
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

    std::string config_with_format(ws::test::TempDir &dir, int format) {
        const std::string root = std::filesystem::canonical(dir.path()).string();
        const std::string state = root + "/state";
        const std::string config = root + "/config.json";
        EXPECT_EQ(::mkdir(state.c_str(), 0700), 0);
        std::ofstream(state + "/format_version") << format << '\n';
        std::ofstream(config) << "{\"root\":\"" << root << "/root\",\"socket\":\"" << root << "/socket"
                              << "\",\"state\":\"" << state << "\",\"view\":\"" << root << "/view"
                              << "\",\"log_max_bytes\":4096,\"log_keep\":1,\"checkpoint_depth\":2,\"maintenance_every\":1,\"lock_timeout_seconds\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"sweep_timeout_seconds\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,\"control\":\"" << root << "/control.sock\",\"user_quota\":\"off\"}\n";
        return config;
    }

    void equal_with_format(const std::string &command) {
        ws::test::TempDir dir;
        const std::string config = config_with_format(dir, 2);
        std::vector<std::string> args{"-config", config};
        if (command == "pause") {
            args.insert(args.end(), {"-reason", "maintenance"});
        }
        equal_command_in(dir, command, args);
    }

    void equal_init_modes(mode_t caller_umask) {
        ws::test::TempDir dir;
        const std::string root = std::filesystem::canonical(dir.path()).string();
        const auto args_for = [](const std::string &base) {
            return std::vector<std::string>{"-config", base + "/config.json", "-root", base + "/root", "-socket",
                                            base + "/socket/plugin.sock", "-state", base + "/state", "-view", base + "/view",
                                            "-projects", base + "/projects", "-user-quota", "off", "-min-free-bytes", "0"};
        };
        std::vector<std::string> go{go_bin, "init"};
        std::vector<std::string> cpp{WS_CONTROL, "init"};
        const auto go_args = args_for(root + "/go-tree");
        const auto cpp_args = args_for(root + "/cpp-tree");
        go.insert(go.end(), go_args.begin(), go_args.end());
        cpp.insert(cpp.end(), cpp_args.begin(), cpp_args.end());
        const Result expected = invoke(go, dir("go"), nullptr, caller_umask);
        const Result actual = invoke(cpp, dir("cpp"), nullptr, caller_umask);
        EXPECT_EQ(actual.code, expected.code);
        EXPECT_EQ(normalize_time(actual.err), normalize_time(expected.err));
        struct stat go_st {}, cpp_st {};
        ASSERT_EQ(::stat((root + "/go-tree/projects").c_str(), &go_st), 0);
        ASSERT_EQ(::stat((root + "/cpp-tree/projects").c_str(), &cpp_st), 0);
        EXPECT_EQ(cpp_st.st_mode & 0777, go_st.st_mode & 0777);
        EXPECT_EQ(cpp_st.st_mode & 0777, 0750);
    }
};

TEST_F(OperatorCommandsGo, Pause) { equal_command("pause", {"-bad"}); }
TEST_F(OperatorCommandsGo, Resume) { equal_command("resume", {"-bad"}); }
TEST_F(OperatorCommandsGo, Generation) { equal_command("generation", {"-bad"}); }
TEST_F(OperatorCommandsGo, Project) { equal_command("project", {"-bad"}); }
TEST_F(OperatorCommandsGo, CheckState) { equal_command("check-state", {"-bad"}); }
TEST_F(OperatorCommandsGo, JournalPoints) { equal_command("journal-points", {}); }
TEST_F(OperatorCommandsGo, Init) { equal_command("init", {"-bad"}); }
TEST_F(OperatorCommandsGo, InitHelp) { equal_command("init", {"-h"}); }
TEST_F(OperatorCommandsGo, InitLongHelp) { equal_command("init", {"-help"}); }
TEST_F(OperatorCommandsGo, InitDirectoriesIgnoreUmask0077) { equal_init_modes(0077); }
TEST_F(OperatorCommandsGo, InitDirectoriesIgnoreUmask0000) { equal_init_modes(0000); }
TEST_F(OperatorCommandsGo, PauseRefusesNewerState) { equal_with_format("pause"); }
TEST_F(OperatorCommandsGo, ResumeRefusesNewerState) { equal_with_format("resume"); }
TEST_F(OperatorCommandsGo, GenerationRefusesNewerState) { equal_with_format("generation"); }
TEST_F(OperatorCommandsGo, ProjectRefusesNewerState) { equal_with_format("project"); }
TEST_F(OperatorCommandsGo, ConfigOperatorPrintsNoRequestBanner) {
    ws::test::TempDir dir;
    const std::string config = config_with_format(dir, 1);
    const Result expected = invoke({go_bin, "config", "-config", config}, dir("go"));
    const Result actual = invoke({WS_CONTROL, "config", "-config", config}, dir("cpp"));
    ASSERT_EQ(expected.code, 0) << expected.err;
    EXPECT_EQ(expected.err, "");
    EXPECT_EQ(actual.code, expected.code);
    EXPECT_EQ(actual.err, expected.err);
}

TEST_F(OperatorCommandsGo, ProjectStopsConfigScanAtDoubleDash) { equal_command("project", {"--", "-config"}); }
TEST_F(OperatorCommandsGo, ProjectAcceptsThreeDashConfig) { equal_command("project", {"---config"}); }
TEST_F(OperatorCommandsGo, PauseFormatGatePrecedesPositionals) {
    ws::test::TempDir dir;
    equal_command_in(dir, "pause", {"-reason", "x", "-config", config_with_format(dir, 2), "extra"});
}
TEST_F(OperatorCommandsGo, ProjectFormatGatePrecedesPositionals) {
    ws::test::TempDir dir;
    equal_command_in(dir, "project", {"-config", config_with_format(dir, 2), "extra"});
}
TEST_F(OperatorCommandsGo, GenerationFormatGatePrecedesPositionals) {
    ws::test::TempDir dir;
    equal_command_in(dir, "generation", {"-config", config_with_format(dir, 2), "extra"});
}
TEST_F(OperatorCommandsGo, StateFormatReadDirectory) {
    ws::test::TempDir dir;
    const std::string config = config_with_format(dir, 1);
    ASSERT_EQ(::unlink((dir.path() + "/state/format_version").c_str()), 0);
    ASSERT_EQ(::mkdir((dir.path() + "/state/format_version").c_str(), 0700), 0);
    equal_command_in(dir, "check-state", {"-config", config});
    equal_command_in(dir, "pause", {"-reason", "x", "-config", config});
}
TEST_F(OperatorCommandsGo, PauseWriteErrorNamesCreateTempPath) {
    ws::test::TempDir dir;
    const std::string config = config_with_format(dir, 1);
    ASSERT_EQ(::unlink((dir.path() + "/state/format_version").c_str()), 0);
    ASSERT_EQ(::rmdir((dir.path() + "/state").c_str()), 0);
    equal_command_in(dir, "pause", {"-reason", "x", "-config", config});
}
TEST_F(OperatorCommandsGo, ResumeRemovesEmptyPausedDirectory) {
    ws::test::TempDir dir;
    const std::string config = config_with_format(dir, 1);
    ASSERT_EQ(::mkdir((dir.path() + "/state/paused").c_str(), 0700), 0);
    equal_command_in(dir, "resume", {"-config", config});
}
TEST_F(OperatorCommandsGo, ResumeRefusesNonemptyPausedDirectory) {
    ws::test::TempDir dir;
    const std::string config = config_with_format(dir, 1);
    ASSERT_EQ(::mkdir((dir.path() + "/state/paused").c_str(), 0700), 0);
    std::ofstream(dir.path() + "/state/paused/item") << "x";
    equal_command_in(dir, "resume", {"-config", config});
}
TEST_F(OperatorCommandsGo, InitFileAncestorNamesFullDirectory) {
    ws::test::TempDir dir;
    const std::string root = std::filesystem::canonical(dir.path()).string();
    std::ofstream(root + "/file") << "x";
    equal_command_in(dir, "init", {"-config", root + "/config.json", "-root", root + "/file/root", "-socket", root + "/socket", "-state", root + "/state", "-view", root + "/view", "-user-quota", "off", "-min-free-bytes", "0"});
}

} // namespace
