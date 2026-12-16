// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host-only Go comparisons for the two internal service-manager modes. The
// Python recorders own every process they start and write their artifacts under
// OVERLAYFS_PIPELINE_SCRATCH, never /tmp.

#include "core/killpoint.hpp"
#include "support.hpp"

#include <filesystem>
#include <string>
#include <vector>

#ifndef WS_CONTROL
#error "WS_CONTROL is required"
#endif
#ifndef WS_REPO
#error "WS_REPO is required"
#endif

namespace {

int run_program(const char *program, const std::vector<std::string> &args, const std::string &log) {
    ws::test::Exec child(program, args, {{"GO111MODULE", "on"}}, ws::test::ExecEnv::Inherit, log);
    return child.wait();
}

int run_recorder(const std::string &script, const std::vector<std::string> &args, const std::string &log) {
    std::vector<std::string> words{script};
    words.insert(words.end(), args.begin(), args.end());
    return run_program("/usr/bin/python3", words, log);
}

TEST(FolderMountExecArgvEnv, MatchesGoWithRecordingShim) {
    ws::test::TempDir dir;
    const std::string output = dir("mount-exec.json");
    const std::string log = dir("mount-exec.log");
    const std::string go = dir("workspaced");
    const std::string build_log = dir("go-build.log");
    std::vector<std::string> build{"-C", WS_REPO, "build"};
    if (ws::testhooks_built()) {
        build.insert(build.end(), {"-tags", "testhooks"});
    }
    build.insert(build.end(), {"-o", go, "./cmd/workspaced"});
    const int built = run_program("/usr/bin/go", build, build_log);
    ASSERT_EQ(built, 0) << ws::test::read_file(build_log);
    ::setenv("FOLDERMOUNT_TEST_ENV", "present", 1);
    const int status = run_recorder(std::string(WS_REPO) + "/tests/folderjob/record_mount_exec.py",
                                    {"--go", go, "--cpp", WS_CONTROL, "--output", output}, log);
    ::unsetenv("FOLDERMOUNT_TEST_ENV");
    ASSERT_EQ(status, 0) << ws::test::read_file(log);
    EXPECT_FALSE(ws::test::read_file(output).empty());
}

TEST(FolderJobSigtermTransientScope, MatchesGoRecorder) {
    ws::test::TempDir dir;
    const std::string go = dir("workspaced");
    const std::string build_log = dir("go-build.log");
    std::vector<std::string> build{"-C", WS_REPO, "build"};
    if (ws::testhooks_built()) {
        build.insert(build.end(), {"-tags", "testhooks"});
    }
    build.insert(build.end(), {"-o", go, "./cmd/workspaced"});
    const int built = run_program("/usr/bin/go", build, build_log);
    ASSERT_EQ(built, 0) << ws::test::read_file(build_log);
    const std::string go_record = dir("go.json");
    const std::string cpp_record = dir("cpp.json");
    const std::string log = dir("sigterm.log");
    const std::string script = std::string(WS_REPO) + "/tests/folderjob/record_sigterm.py";
    const int go_status = run_recorder(script, {"--side", "go", "--binary", go, "--output", go_record}, log);
    const std::string go_log = ws::test::read_file(log);
    if (go_status == 77) {
        GTEST_SKIP() << go_log;
    }
    ASSERT_EQ(go_status, 0) << go_log;
    const int cpp_status = run_recorder(script, {"--side", "cpp", "--binary", WS_CONTROL, "--output", cpp_record,
                                                  "--compare", go_record}, log);
    const std::string cpp_log = ws::test::read_file(log);
    if (cpp_status == 77) {
        GTEST_SKIP() << cpp_log;
    }
    ASSERT_EQ(cpp_status, 0) << cpp_log;
}

} // namespace
