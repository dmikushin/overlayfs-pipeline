// SPDX-License-Identifier: GPL-2.0-or-later
//
// atomic_write against the kill points (CPPD-CRASH gates G0.1/G0.2, the port of
// the engine's writeAtomic contract): a process killed at "atomic-temp" or
// "atomic-temp:<base>" leaves the old file, its abandoned temporary and nothing
// else, the temporary in the shape the lifecycle table's row matches
// (b6_match: `*` does not cross '/', so `.base-<digits>` matches `.*-[0-9]*`);
// a written file is the new bytes with the requested mode; the temporary's name
// matches ^\\.[^/]+-[0-9]+$.
//
// The processes that die are exec'd from this test binary in its helper modes
// (tests/main.cpp): exec gives them exactly the environment they are given, so
// the test does not depend on how setenv() in the test process resolves (see
// tests/support.hpp). The kill cases need the real hook and run in the testhooks
// build only (WS_TESTHOOKS defined); the release runs the rest and checks that
// the hook is a no-op there.

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <regex>
#include <string>
#include <vector>

#include "core/atomic_write.hpp"
#include "support.hpp"

#ifndef WS_SELF
#error "WS_SELF: the path of the wscore_tests binary of this configuration"
#endif

namespace {

using ws::atomic_write;

TEST(AtomicWrite, ReplacesFileWithBytesAndMode) {
    ws::test::TempDir dir;
    const std::string path = dir("record.json");
    EXPECT_TRUE(ws::test::read_file(path).empty());

    const auto first = atomic_write(path, "{\"a\":1}\n");
    ASSERT_TRUE(first.has_value()) << first.error().to_string();
    EXPECT_EQ(ws::test::read_file(path), "{\"a\":1}\n");

    const auto second = atomic_write(path, "{\"a\":2}\n", 0644);
    ASSERT_TRUE(second.has_value()) << second.error().to_string();
    EXPECT_EQ(ws::test::read_file(path), "{\"a\":2}\n");

    struct stat st {};
    ASSERT_EQ(::stat(path.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0644u);

    // No temporary survives a successful write.
    EXPECT_EQ(ws::test::list_dir(dir.path()), std::vector<std::string>{"record.json"});
}

TEST(AtomicWrite, EmptyBytesReplaceOldContent) {
    ws::test::TempDir dir;
    const std::string path = dir("marker");
    ASSERT_TRUE(atomic_write(path, "old").has_value());
    const auto r = atomic_write(path, "");
    ASSERT_TRUE(r.has_value()) << r.error().to_string();
    EXPECT_TRUE(ws::test::read_file(path).empty());
}

TEST(AtomicWrite, MissingDirectoryIsAnErrorAndLeavesNothing) {
    ws::test::TempDir dir;
    const auto r = atomic_write(dir("absent/record"), "x");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().errno_value, ENOENT);
    EXPECT_TRUE(ws::test::list_dir(dir.path()).empty());
}

TEST(AtomicWrite, ReplacementLeavesTheNewBytesUnderTheName) {
    ws::test::TempDir dir;
    const std::string path = dir("record");
    ASSERT_TRUE(atomic_write(path, "old").has_value());
    ASSERT_TRUE(atomic_write(path, "new").has_value());
    EXPECT_EQ(ws::test::read_file(path), "new");
    // The rename publishes a new file: a reader that opened the old one still
    // reads the old bytes, which is why the rename is the atomic step.
    EXPECT_EQ(ws::test::list_dir(dir.path()), std::vector<std::string>{"record"});
}

#if defined(WS_TESTHOOKS)

struct KilledWrite {
    int status = 0;               // 0 completed, -SIGKILL from the hook, else child's code
    std::string final_content;
    std::vector<std::string> names;
};

// exec this test binary in its --write-kill helper mode (tests/main.cpp:
// --write-kill PATH BYTES POINT sets the point in the helper's own environment,
// writes, and exits 0 or 1; the hook kills it).
KilledWrite killed_write(const std::string &dir, const std::string &path,
                         const std::string &bytes, const std::string &kill_at) {
    KilledWrite result;
    ws::test::Exec helper(WS_SELF, {"--write-kill", path, bytes, kill_at});
    result.status = helper.wait();
    result.final_content = ws::test::read_file(path);
    result.names = ws::test::list_dir(dir);
    return result;
}

// The kill leaves PATH and exactly one temporary named ".<base>-<digits>".
std::string expect_single_temporary(const KilledWrite &r, const std::string &base) {
    std::vector<std::string> others;
    for (const std::string &name : r.names) {
        if (name != base) {
            others.push_back(name);
        }
    }
    EXPECT_EQ(others.size(), 1u) << "exactly one temporary is abandoned";
    if (others.size() != 1) {
        return "";
    }
    const std::regex shape("^\\." + base + "-[0-9]+$");
    EXPECT_TRUE(std::regex_match(others[0], shape)) << others[0];
    return others[0];
}

TEST(AtomicWrite, ChildKilledAtAtomicTempLeavesOldFileAndSyncedTemporary) {
    ws::test::TempDir dir;
    const std::string path = dir("metadata.db");
    ASSERT_TRUE(atomic_write(path, "old\n").has_value());

    const KilledWrite r = killed_write(dir.path(), path, "new\n", "atomic-temp");
    EXPECT_EQ(r.status, -SIGKILL);
    EXPECT_EQ(r.final_content, "old\n");
    const std::string leftover = expect_single_temporary(r, "metadata.db");
    // The temporary holds the new bytes: write and fsync ran, the rename did not.
    EXPECT_EQ(ws::test::read_file(dir(leftover)), "new\n");
}

TEST(AtomicWrite, ChildKilledAtAtomicTempOfBaseLeavesOldFileAndTemporary) {
    ws::test::TempDir dir;
    const std::string path = dir("state");
    ASSERT_TRUE(atomic_write(path, "old").has_value());

    const KilledWrite r = killed_write(dir.path(), path, "new", "atomic-temp:state");
    EXPECT_EQ(r.status, -SIGKILL);
    EXPECT_EQ(r.final_content, "old");
    EXPECT_EQ(ws::test::read_file(dir(expect_single_temporary(r, "state"))), "new");
}

TEST(AtomicWrite, AtomicTempOfAnotherBaseDoesNotKill) {
    // "atomic-temp:<base>" is a point of its own: the kill configured for
    // state.json must not fire on a write of record.json.
    ws::test::TempDir dir;
    const KilledWrite r = killed_write(dir.path(), dir("record.json"), "new", "atomic-temp:state.json");
    EXPECT_EQ(r.status, 0);
    EXPECT_EQ(r.final_content, "new");
    EXPECT_EQ(r.names, std::vector<std::string>{"record.json"});
}

TEST(AtomicWrite, ChildWithAnUnrelatedPointCompletes) {
    ws::test::TempDir dir;
    const KilledWrite r = killed_write(dir.path(), dir("record"), "new", "some-other-point");
    EXPECT_EQ(r.status, 0);
    EXPECT_EQ(r.final_content, "new");
}

TEST(AtomicWrite, WriteAfterAClaimedKillSucceedsUnderKillOnce) {
    // The r4_once contract: the request that checks the recovery must not be
    // killed in turn. The first helper claims the marker and dies; the second,
    // same KILL_ONCE directory, completes the very same write.
    ws::test::TempDir dir;
    const std::string once = dir("once");
    ASSERT_EQ(::mkdir(once.c_str(), 0700), 0);
    const std::string path = dir("record");
    ASSERT_TRUE(atomic_write(path, "old").has_value());

    // Both helpers run with the same environment, except the second one is
    // started after the first claimed the marker: the only difference is the
    // marker on disk.
    ws::test::Exec first_helper(WS_SELF, {"--write-kill", path, "new", "atomic-temp"},
                                {{"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once}});
    const int first = first_helper.wait();
    ws::test::Exec second_helper(WS_SELF, {"--write-kill", path, "new", "atomic-temp"},
                                 {{"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once}});
    const int second = second_helper.wait();

    EXPECT_EQ(first, -SIGKILL);
    EXPECT_EQ(second, 0);
    EXPECT_EQ(ws::test::read_file(path), "new");
    EXPECT_EQ(ws::test::list_dir(once), std::vector<std::string>{"atomic-temp.killed"});
    // The killed helper's abandoned temporary stays where it left it; the
    // completed one's was renamed over PATH. Both files of the directory are
    // named for what they are.
    std::vector<std::string> others;
    for (const std::string &name : ws::test::list_dir(dir.path())) {
        if (name != "record" && name != "once") {
            others.push_back(name);
        }
    }
    EXPECT_EQ(others.size(), 1u) << "the abandoned temporary of the killed helper";
}

TEST(AtomicWrite, KillOnceMarkerNameReplacesSlashInThePoint) {
    // journal.go:33: POINT's '/' becomes '_' in DIR/POINT.killed, so the marker
    // of a point carrying a slash is one flat file name.
    ws::test::TempDir dir;
    const std::string once = dir("once");
    ASSERT_EQ(::mkdir(once.c_str(), 0700), 0);
    ws::test::Exec helper(WS_SELF, {"--die", "fs/some-family"},
                          {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "fs/some-family"},
                           {"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once}});
    EXPECT_EQ(helper.wait(), -SIGKILL);
    EXPECT_EQ(ws::test::list_dir(once), std::vector<std::string>{"fs_some-family.killed"});
}

#endif // WS_TESTHOOKS

#if !defined(WS_TESTHOOKS)

TEST(AtomicWrite, ReleaseIgnoresTheKillEnvironment) {
    // A release has no hook: the point a testhooks build dies on completes here.
    ws::test::TempDir dir;
    ws::test::Exec helper(WS_SELF, {"--write-kill", dir("record"), "new", "atomic-temp"});
    EXPECT_EQ(helper.wait(), 0);
    EXPECT_EQ(ws::test::read_file(dir("record")), "new");
}

#endif // !WS_TESTHOOKS

} // namespace
