// SPDX-License-Identifier: GPL-2.0-or-later
//
// The persisted restore series against restore-state.golden (tests/formats) and
// against Go's own output (measured, /home/marcusmae/scratch/overlayfs-pipeline/
// swarm/w4i1/z_probe_restore_test.go: since/next as time.RFC3339, failed
// omitted when empty, mode 0600, a bad time skips the record), and
// readRestoreShadow's record check. That check refuses a record whose modes
// is absent or null, but a real commit body has one blank line, so Go's SplitN
// gives two parts and every record of a real shadow is refused there: one
// defect covering the whole check (README-format defects list in the port's
// report). The port keeps Go's two-part behaviour.

#include <sys/stat.h>
#include <sys/wait.h>

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>


#include "core/folder_restore_state.hpp"
#include "support.hpp"

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR: tests/formats of this source tree"
#endif
#ifndef WS_SELF
#error "WS_SELF: this test binary"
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

ws::Layout layout_of(const std::string &root) {
    ws::Layout layout;
    layout.root = root + "/root";
    layout.state = root + "/state";
    layout.projects = root + "/projects";
    return layout;
}

void make_layout(const ws::Layout &layout) {
    ASSERT_EQ(::mkdir(layout.root.c_str(), 0700), 0) << layout.root;
    ASSERT_EQ(::mkdir(layout.state.c_str(), 0700), 0) << layout.state;
    ASSERT_EQ(::mkdir(layout.projects.c_str(), 0700), 0) << layout.projects;
}

void write_text(const std::string &path, const std::string &bytes) {
    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out) << path;
    out << bytes;
}

// The case's own values, exactly as format_corpus_more_test.go's
// corpusRestoreState passes them (2026-12-08T10:00:00Z, 2026-12-08T11:00:00Z).
ws::RestoreState golden_state() {
    ws::RestoreState s;
    s.since = 1796724000; // 2026-12-08T10:00:00Z
    s.failed = "generation missing";
    s.attempts = 2;
    s.next = 1796727600; // 2026-12-08T11:00:00Z
    return s;
}

const char *kGoGolden =
    "{\"since\":\"2026-12-08T10:00:00Z\",\"failed\":\"generation missing\",\"attempts\":2,\"next\":"
    "\"2026-12-08T11:00:00Z\"}\n";

// A shadow ref's commit body: "<commit>\n\n<record>", the real one-blank-line
// shape (git's header, author, committer, then the record).
std::string shadow_body(const std::string &commit, const std::string &record) {
    return "tree " + commit + "\nparent 1111111111111111111111111111111111111111\nauthor A <a@b> 0 +0000\n"
           "committer A <a@b> 0 +0000\n\n" +
           record;
}

const char *kCommit = "0123456789abcdef0123456789abcdef01234567";

// Two blank lines: the only body shape whose record part is read.
std::string two_blank_lines(const std::string &commit, const std::string &record) {
    return std::string("tree ") + commit + "\n\n" + "parent 1111111111111111111111111111111111111111\n\n" + record;
}

} // namespace

TEST(FolderRestoreState, TimeIsGoRfc3339) {
    EXPECT_EQ(ws::restore_time_rfc3339(1796724000, 0), "2026-12-08T10:00:00Z");
    EXPECT_EQ(ws::restore_time_rfc3339(0, 0), "1970-01-01T00:00:00Z");
    // Measured Go: a time with .123456789 formats without it (RFC3339 has no
    // fractional element); the zero time writes 0001-01-01T00:00:00Z.
    EXPECT_EQ(ws::restore_time_rfc3339(1796724000, 123456789), "2026-12-08T10:00:00Z");
    EXPECT_EQ(ws::restore_time_rfc3339(-62135596800, 0), "0001-01-01T00:00:00Z");
    // Go's time.Parse: an offset converts to UTC, a fraction is kept.
    auto plain = ws::parse_restore_time("2026-12-08T10:00:00Z");
    ASSERT_TRUE(plain);
    EXPECT_EQ(plain->first, 1796724000);
    EXPECT_EQ(plain->second, 0);
    auto offset = ws::parse_restore_time("2026-12-08T10:00:00+02:00");
    ASSERT_TRUE(offset);
    EXPECT_EQ(offset->first, 1796716800);
    auto frac = ws::parse_restore_time("2026-12-08T10:00:00.5+02:00");
    ASSERT_TRUE(frac);
    EXPECT_EQ(frac->first, 1796716800);
    EXPECT_EQ(frac->second, 500000000);
    auto nano = ws::parse_restore_time("2026-12-08T10:00:00.123456789Z");
    ASSERT_TRUE(nano);
    EXPECT_EQ(nano->second, 123456789);
    EXPECT_FALSE(ws::parse_restore_time("nope"));
    EXPECT_FALSE(ws::parse_restore_time(""));
    EXPECT_FALSE(ws::parse_restore_time("2026-12-08T10:00:00"));
    EXPECT_FALSE(ws::parse_restore_time("2026-13-08T10:00:00Z"));
    // Go's zero time, which a null since is.
    auto zero = ws::parse_restore_time("0001-01-01T00:00:00Z");
    ASSERT_TRUE(zero);
    EXPECT_EQ(zero->first, -62135596800);
}

TEST(FolderRestoreState, SavedFileEqualsGolden) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    ws::RestoreState state = golden_state();
    ASSERT_TRUE(ws::persist_restore(layout, "demo", &state));
    const std::string path = ws::restore_state_path(layout, "demo");
    const std::string saved = ws::test::read_file(path);
    EXPECT_EQ(saved, golden_body("restore-state")) << path;
    EXPECT_EQ(saved, kGoGolden) << "Go's own bytes (PROBE write)";
    // The file is written by atomic_write: 0600, as Go's CreateTemp (measured
    // PROBE mode=600).
    struct stat st {};
    ASSERT_EQ(::lstat(path.c_str(), &st), 0) << path;
    EXPECT_EQ(st.st_mode & 0777, 0600) << path;
}

TEST(FolderRestoreState, FailedIsOmittedAndNilRemoves) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    ws::RestoreState clean;
    clean.since = 1796724000;
    clean.next = 1796724000;
    ASSERT_TRUE(ws::persist_restore(layout, "demo", &clean));
    // Measured Go (PROBE empty): failed absent, attempts always written.
    EXPECT_EQ(ws::test::read_file(ws::restore_state_path(layout, "demo")),
              "{\"since\":\"2026-12-08T10:00:00Z\",\"attempts\":0,\"next\":\"2026-12-08T10:00:00Z\"}\n");
    // A nil series ends: the file goes, and a missing file is not an error.
    ASSERT_TRUE(ws::persist_restore(layout, "demo", nullptr));
    EXPECT_FALSE(std::filesystem::exists(ws::restore_state_path(layout, "demo")));
    EXPECT_TRUE(ws::persist_restore(layout, "demo", nullptr));
}

TEST(FolderRestoreState, LoadRestoresResumesAndSkipsUnreadable) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    ws::RestoreState state = golden_state();
    ASSERT_TRUE(ws::persist_restore(layout, "demo", &state));
    // A record Go refuses: its since does not parse (measured: Unmarshal
    // fails, loadRestores logs and the series starts again).
    write_text(ws::restore_state_path(layout, "badtime"),
               "{\"since\":\"nope\",\"attempts\":3,\"next\":\"2026-12-08T11:00:00Z\"}\n");
    // A record with no failed: the series still resumes with an empty one.
    write_text(ws::restore_state_path(layout, "good"),
               "{\"since\":\"2026-12-08T10:00:00Z\",\"attempts\":4,\"next\":\"2026-12-08T11:00:00Z\"}\n");
    // A zero time writes null; Go reads it as the zero time, not a failure.
    write_text(ws::restore_state_path(layout, "nulltime"), "{\"since\":null,\"attempts\":1,\"next\":null}\n");
    // A non-JSON file is skipped as Go's does.
    write_text(ws::restore_state_path(layout, "garbage"), "not json\n");
    write_text(dir("state/restore/ignored.txt"), "{\"since\":\"2026-12-08T10:00:00Z\"}\n");

    const ws::LoadedRestores loaded = ws::load_restores(layout);
    ASSERT_EQ(loaded.series.size(), 3u);
    // Go's os.ReadDir order: the names ascending.
    EXPECT_EQ(loaded.series[0].first, "demo");
    EXPECT_EQ(loaded.series[0].second, state);
    EXPECT_EQ(loaded.series[1].first, "good");
    EXPECT_EQ(loaded.series[1].second.since, 1796724000);
    EXPECT_EQ(loaded.series[1].second.failed, "");
    EXPECT_EQ(loaded.series[1].second.attempts, 4);
    EXPECT_EQ(loaded.series[1].second.next, 1796727600);
    EXPECT_EQ(loaded.series[2].first, "nulltime");
    EXPECT_EQ(loaded.series[2].second.since, 0);
    EXPECT_EQ(loaded.series[2].second.next, 0);
    ASSERT_EQ(loaded.unreadable.size(), 2u);
    EXPECT_EQ(loaded.unreadable[0], "badtime");
    EXPECT_EQ(loaded.unreadable[1], "garbage");

    // No directory at all: no series, not an error.
    ws::Layout empty;
    empty.state = dir("empty-state");
    ASSERT_EQ(::mkdir(empty.state.c_str(), 0700), 0);
    EXPECT_TRUE(ws::load_restores(empty).series.empty());
}

// A real shadow commit has ONE blank line (header\n\nrecord), so
// strings.SplitN(body, "\n\n", 3) gives two parts and readRestoreShadow
// refuses every record of a real shadow with "its record does not parse"
// (measured on main: z_probe_real_test.go, len(parts)=2). The port reproduces
// that, so a body shaped like a real commit is refused before any modes check.
TEST(FolderRestoreState, RealCommitBodyIsRefusedAsInGo) {
    const std::string commit(kCommit);
    auto real = ws::read_shadow_snapshot(commit, shadow_body(commit, "{\"modes\":{}}"));
    ASSERT_FALSE(real);
    EXPECT_EQ(real.error().reason, "shadow " + commit + ": its record does not parse");
}

// Two blank lines: parts[1] is the header and parts[2] the record, the only
// shape that reaches the modes check. There absent and null modes are Go's
// refusal sentence; {} is accepted and a list fails the Unmarshal.
TEST(FolderRestoreState, TwoBlankLinesReachTheModesCheck) {
    const std::string commit(kCommit);
    // std::string, not a literal chain: a const char[] of the same content may
    // share the needle's storage, which reads past the buffer.
    auto two = [&](const std::string &record) { return two_blank_lines(commit, record); };
    auto no_modes = ws::read_shadow_snapshot(commit, two("{\"head\":\"h\",\"base\":\"b\"}"));
    ASSERT_FALSE(no_modes);
    EXPECT_EQ(no_modes.error().reason, "shadow " + commit + ": its record names no modes");
    auto null_modes = ws::read_shadow_snapshot(commit, two("{\"head\":\"h\",\"modes\":null}"));
    ASSERT_FALSE(null_modes);
    EXPECT_EQ(null_modes.error().reason, "shadow " + commit + ": its record names no modes");
    // A record that does not parse, Go's wording.
    auto bad = ws::read_shadow_snapshot(commit, two("{\"head\":"));
    ASSERT_FALSE(bad);
    EXPECT_TRUE(bad.error().reason.starts_with("shadow " + commit + ": its record does not parse ("))
        << bad.error().reason;
    // A record that is not an object is an Unmarshal error for Go's struct too.
    auto list_record = ws::read_shadow_snapshot(commit, two("[1]"));
    ASSERT_FALSE(list_record);
    EXPECT_TRUE(list_record.error().reason.starts_with("shadow " + commit + ": its record does not parse ("));
}

TEST(FolderRestoreState, TwoBlankLinesReaderTakesTheRecordFields) {
    const std::string commit(kCommit);
    const std::string body = two_blank_lines(
        commit, "{\"head\":\"h\",\"base\":\"b\",\"index_tree\":\"i\",\"modes\":{\"a\":\"100755\"},\"taken\":\"t\"}");
    auto snap = ws::read_shadow_snapshot(commit, body);
    ASSERT_TRUE(snap) << snap.error().reason;
    EXPECT_EQ(snap->commit, commit);
    EXPECT_EQ(snap->w_tree, commit) << "the second word of the commit's header";
    EXPECT_EQ(snap->head, "h");
    EXPECT_EQ(snap->base, "b");
    EXPECT_EQ(snap->index_tree, "i");
    EXPECT_EQ(snap->taken, "t");
    EXPECT_TRUE(snap->modes_present);
    // {} is a map: accepted, as Go's Unmarshal accepts it (measured PROBE
    // rec[emptyobj]); a list is not: Go fails the Unmarshal (PROBE rec[modeslist]).
    EXPECT_TRUE(ws::read_shadow_snapshot(commit, two_blank_lines(commit, "{\"modes\":{}}")));
    auto list = ws::read_shadow_snapshot(commit, two_blank_lines(commit, "{\"modes\":[1]}"));
    ASSERT_FALSE(list);
    EXPECT_TRUE(list.error().reason.find("of type map[string]string") != std::string::npos)
        << list.error().reason;
}

// A restore job that refuses prints the sentence on stderr and ends with 3
// (folder_restore_go.go's read_shadow contract). The refusal comes before
// anything of the plan: no store directory is created. Probed: the Go job's
// own path returns 1 (measured, restoreRuntime with an unloadable project);
// the 3 is the Python's contract the comment names, which Go has not reached
// through readRestoreShadow on main.
TEST(FolderRestoreState, RefusalPrintsItsLineAndExits) {
    ws::test::TempDir dir;
    const std::string store = dir("store");
    const std::string line = "shadow " + std::string(kCommit) + ": its record names no modes";
    const std::string err_file = dir("stderr");
    // The child's stderr is FD 2 of this fork: the test redirects its own FD 2
    // around the fork and reads the file back, so no pipe has to be drained.
    ::fflush(stderr);
    const int saved = ::dup(2);
    ASSERT_GE(saved, 0);
    const int sink = ::open(err_file.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    ASSERT_GE(sink, 0);
    ASSERT_EQ(::dup2(sink, 2), 2);
    ::close(sink);
    const int status = ws::test::Exec(WS_SELF, {"--restore-refuse", store, ws::restore_no_modes_reason(kCommit)}, {})
                           .wait();
    ::fflush(stderr);
    ASSERT_EQ(::dup2(saved, 2), 2);
    ::close(saved);
    EXPECT_EQ(status, ws::kRestoreRefusalExit);
    EXPECT_EQ(ws::test::read_file(err_file), line + "\n")
        << "the job's stderr carries the refusal's sentence and nothing else";
    EXPECT_FALSE(std::filesystem::exists(store)) << "a refused restore created " << store;
}
