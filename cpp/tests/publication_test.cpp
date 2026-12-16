// SPDX-License-Identifier: GPL-2.0-or-later
//
// countAdmission and publishHead against the Go goldens (tests/formats), Go's
// stale-head sentence, and the counter under concurrent writers. The
// concurrency cases fork real children that each run countAdmission on one
// state directory: the flock is the only thing between them and a lost count.

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "core/journal.hpp"
#include "core/publication.hpp"
#include "core/snapstore.hpp"
#include "core/sysx.hpp"
#include "support.hpp"

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR: tests/formats of this source tree"
#endif
#ifndef WS_SELF
#error "WS_SELF: this test binary"
#endif
#ifndef WS_CONTROL
#error "WS_CONTROL: control binary"
#endif

namespace {

std::string golden_body(const std::string &name) {
    const std::string path = std::string(WS_FORMATS_DIR) + "/" + name + ".golden";
    const std::string raw = ws::test::read_file(path);
    EXPECT_FALSE(raw.empty()) << "missing golden " << path;
    EXPECT_TRUE(raw.starts_with("# golden ")) << path;
    std::string_view rest = raw;
    while (rest.starts_with('#')) {
        const std::size_t nl = rest.find('\n');
        if (nl == std::string_view::npos) {
            return {};
        }
        rest.remove_prefix(nl + 1);
    }
    return std::string(rest);
}

// Go's atoiFile count: positive decimal, no line ends.
std::int64_t counter_of(const std::string &state) {
    const std::string text = ws::test::read_file(ws::admissions_path(state));
    EXPECT_FALSE(text.empty()) << "the counter file is missing";
    return text.empty() ? -1 : std::stoll(text);
}

// The corpus name of the golden recorded after ADMISSION admissions.
std::string admission_golden(int after) { return "admission-counter-after-" + std::to_string(after); }

constexpr std::chrono::milliseconds kLockWait{5000};

} // namespace

TEST(Publication, BuildExecGateMatchesGoRefusalsAndHandoff) {
    ws::test::TempDir dir;
    const std::string log = dir("gate.log");
    ws::test::Exec usage(WS_CONTROL, {"build-exec-gate"}, {}, ws::test::ExecEnv::Inherit, log);
    EXPECT_EQ(usage.wait(), 2);
    EXPECT_NE(ws::test::read_file(log).find("level=ERROR msg=\"build-exec-gate -- COMMAND [ARG...]\" component=workspaced exit=2\n"), std::string::npos);

    int gate[2];
    ASSERT_EQ(::pipe2(gate, O_CLOEXEC), 0);
    const pid_t closed = ::fork();
    ASSERT_NE(closed, -1);
    if (closed == 0) {
        ::close(gate[1]);
        const int error = ::open(log.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0600);
        if (error < 0 || ::dup2(error, STDERR_FILENO) < 0 || ::dup2(gate[0], 3) < 0) ::_exit(127);
        ::close(error);
        ::close(gate[0]);
        const char *argv[] = {WS_CONTROL, "build-exec-gate", "--", "/bin/true", nullptr};
        ::execv(WS_CONTROL, const_cast<char **>(argv));
        ::_exit(127);
    }
    ::close(gate[0]);
    ::close(gate[1]);
    int status = 0;
    ASSERT_EQ(::waitpid(closed, &status, 0), closed);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 1);

    ASSERT_EQ(::pipe2(gate, O_CLOEXEC), 0);
    const pid_t opened = ::fork();
    ASSERT_NE(opened, -1);
    if (opened == 0) {
        ::close(gate[1]);
        const int error = ::open(log.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0600);
        if (error < 0 || ::dup2(error, STDERR_FILENO) < 0 || ::dup2(gate[0], 3) < 0) ::_exit(127);
        ::close(error);
        ::close(gate[0]);
        const char *argv[] = {WS_CONTROL, "build-exec-gate", "--", "/bin/true", nullptr};
        ::execv(WS_CONTROL, const_cast<char **>(argv));
        ::_exit(127);
    }
    ::close(gate[0]);
    ASSERT_EQ(::write(gate[1], "x", 1), 1);
    ::close(gate[1]);
    ASSERT_EQ(::waitpid(opened, &status, 0), opened);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);

    const std::string denied = dir("g");
    const std::string no_shebang = dir("noshebang");
    ::unlink(denied.c_str());
    const int denied_fd = ::open(denied.c_str(), O_CREAT | O_WRONLY | O_EXCL, 0600);
    ASSERT_GE(denied_fd, 0);
    ASSERT_EQ(::close(denied_fd), 0);
    const int script = ::open(no_shebang.c_str(), O_CREAT | O_WRONLY, 0700);
    ASSERT_GE(script, 0);
    ASSERT_EQ(::write(script, "no interpreter\n", 15), 15);
    ASSERT_EQ(::close(script), 0);
    const auto run_failure = [&](const char *command) {
        ASSERT_EQ(::pipe2(gate, O_CLOEXEC), 0);
        const pid_t child = ::fork();
        ASSERT_NE(child, -1);
        if (child == 0) {
            ::close(gate[1]);
            const int error = ::open(log.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0600);
            if (error < 0 || ::dup2(error, STDERR_FILENO) < 0 || ::dup2(gate[0], 3) < 0 || ::chdir(dir.path().c_str()) != 0) ::_exit(127);
            ::close(error);
            const char *argv[] = {WS_CONTROL, "build-exec-gate", "--", command, nullptr};
            ::execv(WS_CONTROL, const_cast<char **>(argv));
            ::_exit(127);
        }
        ::close(gate[0]);
        ASSERT_EQ(::write(gate[1], "x", 1), 1);
        ::close(gate[1]);
        ASSERT_EQ(::waitpid(child, &status, 0), child);
        ASSERT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 1);
    };
    run_failure("does-not-exist");
    run_failure("./g");
    run_failure("./noshebang");
    const std::string records = ws::test::read_file(log);
    EXPECT_NE(records.find("msg=\"exec: \\\"does-not-exist\\\": executable file not found in $PATH\" component=workspaced exit=1"), std::string::npos);
    EXPECT_NE(records.find("msg=\"exec: \\\"./g\\\": permission denied\" component=workspaced exit=1"), std::string::npos) << records;
    EXPECT_NE(records.find("msg=\"exec format error\" component=workspaced exit=1"), std::string::npos);
}

TEST(Publication, CheckSnapshotNameMatchesGoProbe) {
    for (const std::string &name : std::vector<std::string>{"generation", "x.1-2_3", std::string(201, 'a'), "build-id", "ckpt-id", "arch-id", "rest-id", "flat-id", "flat-x"}) {
        EXPECT_TRUE(ws::check_snapshot_name("snapshot name", name)) << name;
    }
    const std::string long_name(202, 'a');
    for (const std::pair<std::string, std::string> &sample : std::vector<std::pair<std::string, std::string>>{
             {"", "\"\""}, {".hidden", "\".hidden\""}, {"has/slash", "\"has/slash\""},
             {long_name, "\"" + std::string(64, 'a') + "...(138 more bytes)\""},
             {"build-0123456789abcdef0123456789abcdef", "\"build-0123456789abcdef0123456789abcdef\""},
             {"rest-0123456789abcdef0123456789abcdefX", "\"rest-0123456789abcdef0123456789abcdefX\""},
             {std::string(70, 'b') + "/", "\"" + std::string(64, 'b') + "...(7 more bytes)\""}}) {
        auto refused = ws::check_snapshot_name("snapshot name", sample.first);
        ASSERT_FALSE(refused) << sample.first;
        EXPECT_EQ(refused.error().text, "snapshot name " + sample.second +
                                            " must match ^[A-Za-z0-9][A-Za-z0-9._-]{0,200}$ and must not use a managed prefix (build-, ckpt-, arch-, rest-)");
    }
}

TEST(Publication, ResolveBuildMatchesGoParentRules) {
    ws::test::TempDir dir;
    auto opened = ws::SnapshotStore::open_meta(dir.path());
    ASSERT_TRUE(opened) << opened.error().text;
    ws::SnapshotStore store = std::move(*opened);
    ASSERT_TRUE(store.prepare("active-root", ""));
    ASSERT_TRUE(store.commit("root", "active-root"));
    ASSERT_TRUE(store.prepare("active-child", "root"));
    ASSERT_TRUE(store.commit("child", "active-child"));

    auto root = ws::resolve_build(store, "next", "root", 2);
    ASSERT_TRUE(root) << root.error().to_string();
    EXPECT_EQ(root->physical, "root");
    EXPECT_EQ(root->parent, "root");
    EXPECT_FALSE(root->compact);

    auto deep = ws::resolve_build(store, "next", "child", 2);
    ASSERT_TRUE(deep) << deep.error().to_string();
    EXPECT_EQ(deep->physical, "");
    EXPECT_EQ(deep->parent, "child");
    EXPECT_TRUE(deep->compact);

    ASSERT_TRUE(store.prepare("active-flat", ""));
    ASSERT_TRUE(store.commit("flat-child", "active-flat"));
    auto flattened_at_one = ws::resolve_build(store, "next", "child", 1);
    ASSERT_TRUE(flattened_at_one) << flattened_at_one.error().to_string();
    EXPECT_EQ(flattened_at_one->physical, "");
    EXPECT_EQ(flattened_at_one->parent, "child");
    EXPECT_TRUE(flattened_at_one->compact);
    auto flattened = ws::resolve_build(store, "next", "child", 2);
    ASSERT_TRUE(flattened) << flattened.error().to_string();
    EXPECT_EQ(flattened->physical, "flat-child");
    EXPECT_FALSE(flattened->compact);

    ASSERT_TRUE(store.prepare("active-open", ""));
    auto not_committed = ws::resolve_build(store, "next", "active-open", 2);
    ASSERT_FALSE(not_committed);
    EXPECT_EQ(not_committed.error().classification, ws::IoError::Classification::Default);
    EXPECT_EQ(not_committed.error().errno_value, 0);
    EXPECT_EQ(not_committed.error().text, "parent \"active-open\" is not committed");

    ASSERT_TRUE(store.prepare("active-flat-root", "root"));
    ASSERT_TRUE(store.commit("flat-root", "active-flat-root"));
    auto bad_checkpoint = ws::resolve_build(store, "next", "root", 2);
    ASSERT_FALSE(bad_checkpoint);
    EXPECT_EQ(bad_checkpoint.error().classification, ws::IoError::Classification::Default);
    EXPECT_EQ(bad_checkpoint.error().errno_value, 0);
    EXPECT_EQ(bad_checkpoint.error().text, "invalid checkpoint \"flat-root\"");

    auto duplicate = ws::resolve_build(store, "root", "", 2);
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().text, "snapshot \"root\" already exists; refusing to run build");
    auto missing = ws::resolve_build(store, "next", "absent", 2);
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().text, "inspect parent \"absent\": snapshot: not found");
}

TEST(Publication, CheckpointReturnsExistingFlatAndRefusesShortSpaceLikeGo) {
    ws::test::TempDir dir;
    const ws::Layout layout{dir("root"), dir("state"), dir("projects"), dir("control.sock")};
    auto opened = ws::SnapshotStore::open_meta(layout.root);
    ASSERT_TRUE(opened) << opened.error().text;
    ws::SnapshotStore store = std::move(*opened);
    ASSERT_TRUE(store.prepare("active-root", ""));
    ASSERT_TRUE(store.commit("root", "active-root"));
    ASSERT_TRUE(store.prepare("active-child", "root"));
    ASSERT_TRUE(store.commit("child", "active-child"));

    const ws::ArchiveAdmissionConfig admission{layout.root, 1, 0};
    const ws::ArchiveHeadroom no_space{};
    auto refused = ws::checkpoint_snapshot(layout, store, admission, no_space, dir("view"), "child", kLockWait);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().text,
              "checkpoint of \"child\" (2 layers, up to 0 bytes) refused: filesystem of " + layout.root +
                  " has 0 bytes available, need 1");
    EXPECT_FALSE(store.stat("flat-child"));

    ASSERT_TRUE(store.prepare("active-flat", ""));
    ASSERT_TRUE(store.commit("flat-child", "active-flat"));
    auto existing = ws::checkpoint_snapshot(layout, store, admission, no_space, dir("view"), "child", kLockWait);
    ASSERT_TRUE(existing) << existing.error().text;
    EXPECT_EQ(existing->name, "flat-child");
    EXPECT_FALSE(existing->compacted);
}

TEST(Publication, AdmissionMaintenanceRequestMatchesGoTouch) {
    ws::test::TempDir dir;
    const std::string state = dir("state");
    ASSERT_EQ(::mkdir(state.c_str(), 0700), 0);
    ASSERT_TRUE(ws::request_maintenance(state));
    const std::string request = state + "/maintenance.request";
    struct stat st {};
    ASSERT_EQ(::stat(request.c_str(), &st), 0);
    EXPECT_TRUE(S_ISREG(st.st_mode));
    EXPECT_EQ(st.st_mode & 07777, 0600u);
    EXPECT_TRUE(ws::test::read_file(request).empty());
    // Go's touch takes the existing-file Chtimes branch: its inode and bytes
    // survive a second request rather than an admission writing a payload.
    ASSERT_TRUE(ws::request_maintenance(state));
    EXPECT_TRUE(ws::test::read_file(request).empty());
}

TEST(Publication, CounterAfterEveryAdmissionMatchesGoGolden) {
    ws::test::TempDir dir;
    // The state does not exist yet: countAdmission's MkdirAll of the lock
    // directory is what creates it, as on a first admission after a wipe.
    const std::string state = dir("state");

    // The corpus's cfg.MaintenanceEvery (format_corpus_test.go:224).
    constexpr int kEvery = 10;
    for (int i = 1; i <= kEvery; ++i) {
        auto due = ws::count_admission(state, kEvery, kLockWait);
        ASSERT_TRUE(due) << "admission " << i << ": " << due.error().to_string();
        EXPECT_EQ(*due, i == 1) << "each admission but the first follows a counter that is not 0";
        const std::string bytes = ws::test::read_file(ws::admissions_path(state));
        EXPECT_EQ(bytes, golden_body(admission_golden(i))) << "after admission " << i;
    }
    EXPECT_EQ(counter_of(state), 0) << "the tenth admission follows count 9, is not due, and resets the file";

    // The lock directory is the writer's, created 0700 by MkdirAll.
    struct stat st {};
    ASSERT_EQ(::stat(ws::locks_dir(state).c_str(), &st), 0);
    EXPECT_TRUE(S_ISDIR(st.st_mode));
    EXPECT_EQ(st.st_mode & 07777, 0700u);
    ASSERT_EQ(::stat((ws::locks_dir(state) + "/admission.lock").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 07777, 0600u);
}

TEST(Publication, CounterDefaultsToZeroWhenTheFileIsMissingOrInvalid) {
    ws::test::TempDir dir;
    const std::string state = dir.path();
    auto first = ws::count_admission(state, 10, kLockWait);
    ASSERT_TRUE(first);
    EXPECT_TRUE(*first);
    EXPECT_EQ(counter_of(state), 1);

    // Go's Atoi takes a sign and a range; atoiFile then wants value >= 0.
    for (const char *invalid : {"-3\n", "abc\n", "99999999999999999999999\n", "3.5\n"}) {
        std::ofstream out(ws::admissions_path(state), std::ios::binary | std::ios::trunc);
        out << invalid;
        out.close();
        auto due = ws::count_admission(state, 10, kLockWait);
        ASSERT_TRUE(due) << invalid;
        EXPECT_TRUE(*due) << "an invalid count reads as 0, which is due: " << invalid;
        EXPECT_EQ(counter_of(state), 1);
    }

    // " 7 \n" is what writeAtomic of 7 writes with a stray space: a valid 7.
    std::ofstream out(ws::admissions_path(state), std::ios::binary | std::ios::trunc);
    out << " 7 \n";
    out.close();
    auto eighth = ws::count_admission(state, 10, kLockWait);
    ASSERT_TRUE(eighth);
    EXPECT_FALSE(*eighth);
    EXPECT_EQ(counter_of(state), 8);

    // strconv.Atoi accepts both signs; atoiFile then rejects only the negative
    // result, while an explicitly positive counter remains valid.
    out.open(ws::admissions_path(state), std::ios::binary | std::ios::trunc);
    out << "+5\n";
    out.close();
    auto sixth = ws::count_admission(state, 10, kLockWait);
    ASSERT_TRUE(sixth);
    EXPECT_FALSE(*sixth);
    EXPECT_EQ(counter_of(state), 6);
}

// Go's counter is an int64 and (count + 1) wraps at MaxInt64; the C++ port
// must wrap the same way instead of overflowing a signed int, which is
// undefined behavior. A hand-written file holds the largest count.
TEST(Publication, CounterWrapsAtInt64MaxLikeGo) {
    ws::test::TempDir dir;
    const std::string state = dir.path();
    {
        std::ofstream out(ws::admissions_path(state), std::ios::binary | std::ios::trunc);
        out << "9223372036854775807\n";
    }
    // MaxInt64 mod 10 == 7: not due. MaxInt64 + 1 wraps to MinInt64, whose
    // remainder mod 10 is the int64 -8, and countAdmission hands writeAtomic
    // fmt.Sprintln of it: a go run probe of fmt.Sprintln((count+1)%int64(10))
    // reports count=9223372036854775807 due=false sprintln="-8\n"
    // (swarm/w4d1b/goprobe.txt).
    auto not_due = ws::count_admission(state, 10, kLockWait);
    ASSERT_TRUE(not_due) << not_due.error().to_string();
    EXPECT_FALSE(*not_due);
    EXPECT_EQ(ws::test::read_file(ws::admissions_path(state)), "-8\n")
        << "Go: fmt.Sprintln((MaxInt64 + 1) % 10) == fmt.Sprintln(MinInt64 % 10) == \"-8\\n\"";
}

// Same bytes when MkdirAll of the lock directory has nothing to create: the
// state exists already, as in the corpus's own case.
TEST(Publication, CounterWritesIntoAnExistingState) {
    ws::test::TempDir dir;
    const std::string state = dir.path();
    auto due = ws::count_admission(state, 10, kLockWait);
    ASSERT_TRUE(due) << due.error().to_string();
    EXPECT_TRUE(*due);
    EXPECT_EQ(ws::test::read_file(ws::admissions_path(state)), golden_body("admission-counter-after-1"));
}

TEST(Publication, MaintenanceEveryBelowOneIsRefused) {
    ws::test::TempDir dir;
    const std::string state = dir.path();
    auto refused = ws::count_admission(state, 0, kLockWait);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().text, "maintenance_every must be at least 1")
        << "the config validation rule reads the same";
    EXPECT_FALSE(std::filesystem::exists(ws::admissions_path(state)));
}

TEST(Publication, HeadCasAdvancesOnTheMatchingGeneration) {
    ws::test::TempDir dir;
    const std::string state = dir.path();
    // No head file yet: readHead reads a missing head as "".
    ASSERT_TRUE(ws::publish_head(state, "", "published-1"));
    EXPECT_EQ(ws::test::read_file(ws::head_path(state)), golden_body("publication-head"))
        << "publication-head.golden is publishHead's first write";
    // The lock file publishHead created, 0600, as os.OpenFile(0700 omitted) 0600.
    struct stat st {};
    ASSERT_EQ(::stat(ws::publish_lock_path(state).c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 07777, 0600u);

    ASSERT_TRUE(ws::publish_head(state, "published-1", "published-2"));
    EXPECT_EQ(ws::test::read_file(ws::head_path(state)), "published-2\n");
    // Trailing whitespace is trimmed by readHead, so "published-2\n" is the
    // expected generation the next build holds.
    ASSERT_TRUE(ws::publish_head(state, "published-2", "published-3"));
    EXPECT_EQ(ws::test::read_file(ws::head_path(state)), "published-3\n");

    auto head = ws::read_head(state);
    ASSERT_TRUE(head);
    EXPECT_EQ(*head, "published-3");
}

TEST(Publication, HeadCasRefusesAStaleGenerationWithGoWording) {
    ws::test::TempDir dir;
    const std::string state = dir.path();
    ASSERT_TRUE(ws::publish_head(state, "", "published-1"));
    ASSERT_TRUE(ws::publish_head(state, "published-1", "published-2"));

    // publication.go:517, fmt.Errorf("%w: built on %q, head is %q; %q was not published").
    // The values are the shapes a generation name has: a semver tag, a dated
    // name with a leading dash. None of them needs %q's escaping, so the
    // sentence is plain quoting around each.
    auto stale = ws::publish_head(state, "v1.20.9", "-2023-01-15");
    ASSERT_FALSE(stale);
    EXPECT_EQ(stale.error().text,
              "stale generation: built on \"v1.20.9\", head is \"published-2\"; "
              "\"-2023-01-15\" was not published");
    EXPECT_EQ(ws::test::read_file(ws::head_path(state)), "published-2\n") << "a refused publish writes nothing";

    // An empty expected against a head that exists is the same refusal.
    auto empty_expected = ws::publish_head(state, "", "published-4");
    ASSERT_FALSE(empty_expected);
    EXPECT_EQ(empty_expected.error().text,
              "stale generation: built on \"\", head is \"published-2\"; \"published-4\" was not published");
}

TEST(Publication, HeadRefusesAnEmptyHeadFile) {
    ws::test::TempDir dir;
    const std::string state = dir.path();
    // TempDir's itself is the state directory.
    std::ofstream(state + "/head", std::ios::binary) << " \n";
    // readHead (publication.go:38-41): an existing blank head is an error.
    auto refused = ws::read_head(state);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().text, "generation head file " + state +
                                        "/head is empty; restore it with `restore -head` or remove it to "
                                        "reseed");
    auto publish = ws::publish_head(state, "", "published-1");
    ASSERT_FALSE(publish);
    EXPECT_EQ(publish.error().text, refused.error().text);
}

// The read-compare-write of publishHead is one critical section: of ten
// writers that all expect the same generation, exactly one advances the head
// and nine are refused stale. Without the lock two read the same head and both
// write, and the head then names a generation no writer was admitted on.
//
// The window between the read and the write is otherwise a few microseconds
// wide, and a build without the lock passed this test 32 of 40 runs. The
// testhooks build widens it inside publishHead with
// BUILD_SNAPSHOTTER_TEST_PUBLISH_DELAY_MS (core/killpoint.hpp); measured with
// the flock removed in a scratch copy, this test failed 10 of 10 runs with the
// delay and caught the lost update in 8 of 40 without it.
TEST(Publication, ConcurrentPublishKeepsOneWinner) {
    ws::test::TempDir dir;
    const std::string state = dir.path();
    ASSERT_TRUE(ws::publish_head(state, "", "base"));

    // The children inherit it, as with the admission count below; the release
    // reads no environment and runs the test unwidened.
    setenv("BUILD_SNAPSHOTTER_TEST_PUBLISH_DELAY_MS", "50", 1);
    std::vector<std::unique_ptr<ws::test::Exec>> writers;
    for (int i = 0; i < 10; ++i) {
        writers.push_back(std::make_unique<ws::test::Exec>(
            WS_SELF, std::vector<std::string>{"--publish-cas", state, "base", "w" + std::to_string(i)}));
    }
    unsetenv("BUILD_SNAPSHOTTER_TEST_PUBLISH_DELAY_MS");
    int won = 0;
    int stale = 0;
    for (auto &writer : writers) {
        const int status = writer->wait();
        if (status == 0) {
            ++won;
        } else if (status == 2) {
            ++stale;
        } else {
            ADD_FAILURE() << "a writer exited " << status;
        }
    }
    EXPECT_EQ(won, 1) << "lost update: two publishes advanced the same generation";
    EXPECT_EQ(stale, 9);
    const std::string head = ws::test::read_file(ws::head_path(state));
    ASSERT_EQ(head.size(), 3u) << head;
    EXPECT_EQ(head[0], 'w') << head;
    EXPECT_EQ(head[2], '\n') << head;
}

TEST(Publication, ConcurrentAdmissionsLoseNoCount) {
    ws::test::TempDir dir;
    const std::string state = dir.path();
    // EVERY 10 and 17 admissions per child: the last per-child counter is
    // (children * perChild) mod 10, while every intermediate count differs
    // from it, so a lost or duplicated admission lands on another number.
    constexpr int kEvery = 10;
    constexpr int kChildren = 8;
    constexpr int kPerChild = 17;
    // countAdmission receives Config.lockTimeout(). Go's default is 600 s
    // (internal/engine/config.go), so the concurrent regression must use that
    // production value. The former 30 s test-only value refused children when
    // atomic_write's fsyncs kept a sibling's lock through its shorter deadline.
    constexpr std::chrono::milliseconds kWait{std::chrono::minutes{10}};

    std::vector<std::unique_ptr<ws::test::Exec>> children;
    for (int i = 0; i < kChildren; ++i) {
        // Inherited env: the release and testhooks binaries both run this mode.
        children.push_back(std::make_unique<ws::test::Exec>(
            WS_SELF, std::vector<std::string>{"--admission-count", state, std::to_string(kPerChild),
                                              std::to_string(kEvery), std::to_string(kWait.count())}));
    }
    for (std::size_t i = 0; i < children.size(); ++i) {
        // Timed, because a child that exits 1 reports no reason of its own:
        // measured 2026-12-14 in swarm/tmpx, two of eight children exited 1
        // after 60 s and 69 s of the 30 s wait below, which is head-of-line
        // waiting, not a lost count.
        const auto started = std::chrono::steady_clock::now();
        const int status = children[i]->wait();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                              started)
                            .count();
        EXPECT_EQ(status, 0) << "child " << i << " after " << ms << " ms (its wait bound is " << kWait.count()
                             << " ms per admission)";
    }
    const std::int64_t total = static_cast<std::int64_t>(kChildren) * kPerChild;
    EXPECT_EQ(counter_of(state), total % kEvery)
        << "a lost count leaves the counter at something else; " << total << " serialized admissions from "
        << kChildren << " processes";
}
