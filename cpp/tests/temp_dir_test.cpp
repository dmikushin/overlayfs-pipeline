// SPDX-License-Identifier: GPL-2.0-or-later
//
// ws::test::TempDir keeps every test temp dir under $TMPDIR and never falls
// back to /tmp. Before this test, TempDir used temp_directory_path (=$TMPDIR or
// /tmp), so the dirs of failed runs collected in /tmp (122 on 2026-12-14), and
// a forked child's own TempDir could remove the parent's dir. ctest gives the
// tests TMPDIR=<build>/tmp (cpp/CMakeLists.txt), cpp/run-tests.sh creates it,
// and the refusal without it is the case CTest.NoTmpdirFailsWhenAsked.

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "support.hpp"

namespace fs = std::filesystem;

namespace {

/// PATH is at or under ROOT as a path on disk, so a symlinked ROOT is the
/// directory it names and "/tmpx" is not under "/tmp".
bool under(const std::string &path, const std::string &root) {
    std::error_code ec;
    const fs::path p = fs::weakly_canonical(fs::absolute(path), ec);
    if (ec) {
        return false;
    }
    const fs::path r = fs::weakly_canonical(fs::absolute(root), ec);
    if (ec) {
        return false;
    }
    auto it = p.begin();
    for (auto rit = r.begin(); rit != r.end(); ++rit, ++it) {
        if (rit->empty()) {
            continue; // a trailing slash
        }
        if (it == p.end() || *it != *rit) {
            return false;
        }
    }
    return true;
}

} // namespace

TEST(TempDir, LivesUnderTmpdirAndNotUnderTmp) {
    const char *tmpdir = std::getenv(ws::test::kTempDirEnv);
    ASSERT_NE(tmpdir, nullptr) << "TempDir: TMPDIR unset; ctest sets it (cpp/CMakeLists.txt)";
    ASSERT_NE(tmpdir[0], '\0') << "TempDir: TMPDIR empty";
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty()) << "TempDir created no directory";
    EXPECT_TRUE(fs::is_directory(dir.path())) << dir.path();
    EXPECT_TRUE(under(dir.path(), tmpdir)) << dir.path() << " is not under TMPDIR=" << tmpdir;
    EXPECT_FALSE(under(dir.path(), "/tmp")) << dir.path() << " is under /tmp";
    EXPECT_EQ(fs::path(dir.path()).filename().string().rfind("wscore-test-", 0), 0u) << dir.path();
    EXPECT_EQ(dir("probe"), std::string(dir.path()) + "/probe");
    // The comparison above is only worth the assertion if it tells a prefix
    // from a neighbour.
    EXPECT_FALSE(under("/tmp", "/tmp/x")) << "'/tmp' is under '/tmp/x'";
    EXPECT_FALSE(under("/tmpx", "/tmp")) << "'/tmpx' is under '/tmp'";
}

TEST(TempDir, RemovedWhenTheTestReturnsEarly) {
    // ASSERT_* returns from the test body; the fixture's destructor still runs,
    // and that is what keeps a failed run from leaving its dir behind.
    const std::string path = [&] {
        ws::test::TempDir dir;
        EXPECT_FALSE(dir.path().empty());
        std::ofstream(dir("file")) << "x\n";
        fs::create_directories(dir("deep"));
        std::ofstream(dir("deep/inside")) << "x\n";
        EXPECT_TRUE(fs::exists(dir("deep/inside")));
        return dir.path();
    }();
    EXPECT_FALSE(path.empty());
    EXPECT_FALSE(fs::exists(path)) << "TempDir outlived its destructor: " << path;
}

TEST(TempDir, UnwindsInAForkedChildWithoutTouchingTheParentsDir) {
    // Every fork site of the suite ends its child with _exit or exec. This is
    // the one that lets ASSERT_* return through the child's copy of the setup
    // instead, as ControlCorpus.ServerDiesWithTheTestProcessThatStartedIt does
    // after its first ASSERT_TRUE: the copy must not remove the parent's dir,
    // which the parent checks when the child is back.
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    fs::create_directories(dir("inner"));
    std::ofstream(dir("inner/file")) << "x\n";
    const std::string path = dir.path();
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        // The copy the child unwinds is released before the parent forks in
        // every site that lets a child return, so this copy is released too.
        dir.release();
        std::ofstream(dir("inner/child-wrote")) << "x\n";
        ASSERT_TRUE(fs::exists(path)) << "the child removed the dir before its assertion returned";
        ::_exit(0);
    }
    int status = 0;
    // ASSERT_TRUE, not ASSERT_EQ: ASSERT_EQ streams both sides when it fails,
    // after waitpid has reaped the child, and streaming a pid_fd forks under
    // the fast-pidfd ctest environment, so the test would fail inside its own
    // failure report.
    ASSERT_TRUE(::waitpid(child, &status, 0) == child) << "status " << status;
    // A child that returned from the test body exits through the copy, which
    // removes nothing: exit 0 means the assertion passed.
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << "child exit " << WEXITSTATUS(status);
    EXPECT_TRUE(fs::is_directory(path)) << "a forked child removed the parent's dir";
    EXPECT_TRUE(fs::exists(path + "/inner/child-wrote")) << "the child's write did not land in the dir";
}
