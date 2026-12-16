// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host-only Go comparisons for the two internal service-manager modes. The
// Python recorders own every process they start and write their artifacts under
// OVERLAYFS_PIPELINE_SCRATCH, never /tmp.

#include "support.hpp"

#include <filesystem>
#include <fstream>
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
    ::setenv("FOLDERMOUNT_TEST_ENV", "present", 1);
    const int status = run_recorder(std::string(WS_REPO) + "/tests/folderjob/record_mount_exec.py",
                                    {"--cpp", WS_CONTROL, "--output", output}, log);
    ::unsetenv("FOLDERMOUNT_TEST_ENV");
    ASSERT_EQ(status, 0) << ws::test::read_file(log);
    EXPECT_FALSE(ws::test::read_file(output).empty());
}

TEST(FolderJobSigtermTransientScope, MatchesGoRecorder) {
    ws::test::TempDir dir;
    const std::string output = dir("sigterm.json");
    const std::string log = dir("sigterm.log");
    const std::string script = std::string(WS_REPO) + "/tests/folderjob/record_sigterm.py";
    const int status = run_recorder(script, {"--both", "--go", WS_FOLDERJOB_GO, "--cpp", WS_CONTROL,
                                             "--output", output}, log);
    const std::string text = ws::test::read_file(log);
    if (status == 77) GTEST_SKIP() << text;
    ASSERT_EQ(status, 0) << text;
}

} // namespace
