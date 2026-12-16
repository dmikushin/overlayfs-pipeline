// SPDX-License-Identifier: GPL-2.0-or-later
//
// The persisted restore series against restore-state.golden (tests/formats) and
// against Go's own output (measured by the slice w4i1's z_probe_restore_test.go:
// since/next as time.RFC3339, failed
// omitted when empty, mode 0600, a bad time skips the record), and
// readRestoreShadow's record check over the body of a real shadow commit (the
// subject line takeShadow writes between git's header and the record).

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

// A shadow ref's `git cat-file commit` body, laid out by git itself: the tree,
// the author and committer lines, a blank line, the subject line takeShadow
// writes (folder_rechain_go.go:1257: "overlayfs-pipeline folder shadow <id>"),
// a blank line, then the record and the message's final newline.
std::string shadow_commit_body(const std::string &tree, const std::string &record) {
    return std::string("tree ") + tree + "\nauthor A <a@b> 1797196314 +0100\n" +
           "committer A <a@b> 1797196314 +0100\n\n" +
           "overlayfs-pipeline folder shadow demo\n\n" + record + "\n";
}

const char *kCommit = "0123456789abcdef0123456789abcdef01234567";
const char *kTree = "4b825dc642cb6eb9a060e54bf8d69288fbee4904";

} // namespace

TEST(FolderRestoreState, TimeIsGoRfc3339NanoJson) {
    // Go's encoding/json marshals time.Time with RFC3339Nano in the value's
    // zone: fractional seconds with trailing zeros dropped, Z for a zero
    // offset. UTC times (the corpus' time.Date(..., time.UTC)) write "Z"; a
    // live time.Now() in time.Local writes the local offset.
    EXPECT_EQ(ws::restore_time_rfc3339(1796724000, 0), "2026-12-08T10:00:00Z");
    EXPECT_EQ(ws::restore_time_rfc3339(0, 0), "1970-01-01T00:00:00Z");
    EXPECT_EQ(ws::restore_time_rfc3339(1796724000, 123456789), "2026-12-08T10:00:00.123456789Z");
    EXPECT_EQ(ws::restore_time_rfc3339(1796724000, 123000000), "2026-12-08T10:00:00.123Z");
    EXPECT_EQ(ws::restore_time_rfc3339(1796724000, 964944010, 3600), "2026-12-08T11:00:00.96494401+01:00");
    EXPECT_EQ(ws::restore_time_rfc3339(1796724000, 0, 3600), "2026-12-08T11:00:00+01:00");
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

// What Go's time.Parse(time.RFC3339) refuses, measured on this host
// 2026-12-13 (go-probe-parse.log): a lowercase t or z ("cannot parse \"t10...
// as \"T\""), a day the month does not have ("day out of range"), a second
// 60 ("second out of range", no leap-second clamp), an offset minute over 60
// (checked first) and an offset hour over 24. Measured on go1.27.1: +02:60 and
// +24:60 parse; +24:61 and +99:99 refuse the minute; +25:00 and +99:00 the hour.
TEST(FolderRestoreState, ParseRefusesWhatGoRefuses) {
    EXPECT_FALSE(ws::parse_restore_time("2026-12-08t10:00:00Z")) << "lowercase t";
    EXPECT_FALSE(ws::parse_restore_time("2026-12-08T10:00:00z")) << "lowercase z";
    auto feb29 = ws::parse_restore_time("2026-02-29T00:00:00Z");
    ASSERT_FALSE(feb29) << "2026 is not a leap year: 29 February is a day out of range";
    EXPECT_EQ(feb29.error(), R"(time "2026-02-29T00:00:00Z": day out of range)");
    EXPECT_FALSE(ws::parse_restore_time("2026-02-30T00:00:00Z")) << "day out of range";
    EXPECT_FALSE(ws::parse_restore_time("2026-12-08T10:00:60Z")) << "second out of range, not clamped to 59";
    EXPECT_FALSE(ws::parse_restore_time("2026-12-08T10:00:00+99:99")) << "offset minute out of range";
    EXPECT_FALSE(ws::parse_restore_time("2026-12-08T10:00:00+24:61")) << "offset minute out of range";
    auto big_hour = ws::parse_restore_time("2026-12-08T10:00:00+99:00");
    ASSERT_FALSE(big_hour);
    EXPECT_EQ(big_hour.error(), R"(time "2026-12-08T10:00:00+99:00": time zone offset hour out of range)");
    EXPECT_FALSE(ws::parse_restore_time("2026-12-08T10:00:00+25:00")) << "offset hour out of range";
    auto edge = ws::parse_restore_time("2026-12-08T10:00:00+24:60");
    ASSERT_TRUE(edge) << "Go accepts hour 24 and minute 60";
    EXPECT_EQ(edge->first, 1796724000 - (24 * 3600 + 60 * 60));
    EXPECT_TRUE(ws::parse_restore_time("2026-12-08T10:00:00+02:60")) << "Go accepts minute 60";
    // A leap year's 29 February is a real day.
    auto leap_2028 = ws::parse_restore_time("2028-02-29T00:00:00Z");
    ASSERT_TRUE(leap_2028);
    // The out-of-range wording is Go's exactly (probe: "2026-02-30T00:00:00Z": day out of range).
    auto feb30 = ws::parse_restore_time("2026-02-30T00:00:00Z");
    ASSERT_FALSE(feb30);
    EXPECT_EQ(feb30.error(), R"(time "2026-02-30T00:00:00Z": day out of range)");
}

// A restore record with a field of the wrong type is skipped whole, as Go's
// Unmarshal fails it (measured 2026-12-13: "json: cannot unmarshal string into
// Go struct field restoreRecord.attempts of type int"; a null field is its
// zero value and loads). Before this the record loaded with zero values.
TEST(FolderRestoreState, LoadSkipsRecordsGoRefuses) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    const std::string good =
        "{\"since\":\"2026-12-08T10:00:00Z\",\"failed\":\"x\",\"attempts\":3,\"next\":\"2026-12-08T11:00:00Z\"}\n";
    ASSERT_EQ(::mkdir((layout.state + "/restore").c_str(), 0700), 0);
    write_text(ws::restore_state_path(layout, "good"), good);
    write_text(ws::restore_state_path(layout, "attempts-string"),
               "{\"since\":\"2026-12-08T10:00:00Z\",\"attempts\":\"x\",\"next\":\"2026-12-08T11:00:00Z\"}\n");
    write_text(ws::restore_state_path(layout, "failed-number"),
               "{\"since\":\"2026-12-08T10:00:00Z\",\"failed\":3,\"attempts\":2,\"next\":\"2026-12-08T11:00:00Z\"}\n");
    write_text(ws::restore_state_path(layout, "since-number"),
               "{\"since\":3,\"attempts\":1,\"next\":\"2026-12-08T11:00:00Z\"}\n");
    write_text(ws::restore_state_path(layout, "nullls"),
               "{\"since\":null,\"failed\":null,\"attempts\":null,\"next\":null}\n");
    const ws::LoadedRestores loaded = ws::load_restores(layout);
    ASSERT_EQ(loaded.series.size(), 2u);
    EXPECT_EQ(loaded.series[0].first, "good");
    EXPECT_EQ(loaded.series[0].second.attempts, 3);
    EXPECT_EQ(loaded.series[1].first, "nullls") << "null is each field's zero value in Go";
    EXPECT_EQ(loaded.series[1].second.attempts, 0);
    ASSERT_EQ(loaded.unreadable.size(), 3u);
    EXPECT_EQ(loaded.unreadable[0], "attempts-string");
    EXPECT_EQ(loaded.unreadable[1], "failed-number");
    EXPECT_EQ(loaded.unreadable[2], "since-number");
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

// A real shadow commit is accepted: its body splits into the header, the
// subject and the record, and the reader takes the record's fields and the
// commit's tree. Measured: `git cat-file commit` of a commit-tree with the same
// message, read back by this function (w4i1/dbg5.cpp), gives w_tree and head.
TEST(FolderRestoreState, RealShadowCommitIsAccepted) {
    const std::string commit(kCommit);
    const std::string body = shadow_commit_body(
        kTree, "{\"head\":\"h\",\"base\":\"b\",\"index_tree\":\"i\",\"modes\":{\"a\":\"100755\"},\"taken\":\"t\"}");
    auto snap = ws::read_shadow_snapshot(commit, body);
    ASSERT_TRUE(snap) << snap.error().reason;
    EXPECT_EQ(snap->commit, commit);
    EXPECT_EQ(snap->w_tree, kTree) << "the second word of the commit's header";
    EXPECT_EQ(snap->head, "h");
    EXPECT_EQ(snap->base, "b");
    EXPECT_EQ(snap->index_tree, "i");
    EXPECT_EQ(snap->taken, "t");
    EXPECT_TRUE(snap->modes_present);
    // The record's modes map itself: path -> mode text (folder_restore_go.go
    // shadowSnapshot.Modes, map[string]string).
    ASSERT_EQ(snap->modes.size(), 1u);
    EXPECT_EQ(snap->modes[0].first, "a");
    EXPECT_EQ(snap->modes[0].second, "100755");
    // {} is a map: accepted, as Go's Unmarshal accepts it (measured PROBE
    // rec[emptyobj]).
    EXPECT_TRUE(ws::read_shadow_snapshot(commit, shadow_commit_body(kTree, "{\"modes\":{}}")));
}

// Where Go refuses, in a real commit's shape: absent and null modes give the
// "names no modes" sentence; a record that does not parse and a list for modes
// fail the Unmarshal and carry Go's type word. (Measured with the same bodies
// through Go's json.Unmarshal into shadowSnapshot.)
TEST(FolderRestoreState, RealShadowCommitRefusalsMatchGo) {
    const std::string commit(kCommit);
    auto snap_of = [&](const std::string &record) { return ws::read_shadow_snapshot(commit, shadow_commit_body(kTree, record)); };
    auto no_modes = snap_of("{\"head\":\"h\",\"base\":\"b\"}");
    ASSERT_FALSE(no_modes);
    EXPECT_EQ(no_modes.error().reason, "shadow " + commit + ": its record names no modes");
    auto null_modes = snap_of("{\"head\":\"h\",\"modes\":null}");
    ASSERT_FALSE(null_modes);
    EXPECT_EQ(null_modes.error().reason, "shadow " + commit + ": its record names no modes");
    auto bad = snap_of("{\"head\":");
    ASSERT_FALSE(bad);
    EXPECT_TRUE(bad.error().reason.starts_with("shadow " + commit + ": its record does not parse (json: "))
        << bad.error().reason;
    // Not an object: Go's Unmarshal refuses a struct too, but its message is a
    // type error; the port says so in words (not byte-compared).
    auto list_record = snap_of("[1]");
    ASSERT_FALSE(list_record);
    EXPECT_TRUE(list_record.error().reason.starts_with("shadow " + commit + ": its record does not parse ("));
    // A list is not a map: Go fails the Unmarshal (Go probe 2026-12-13: json.Unmarshal fails on a list).
    auto list = snap_of("{\"modes\":[1]}");
    ASSERT_FALSE(list);
    EXPECT_TRUE(list.error().reason.find("of type map[string]string") != std::string::npos)
        << list.error().reason;
}

// The modes map as Go's json.Unmarshal reads it: keys sorted by path, and a
// non-string value refused with Go's UnmarshalTypeError text (measured
// 2026-12-13, go1.27.1: {"a":1} is "json: cannot unmarshal number into Go
// struct field shadowSnapshot.modes.a of type string").
TEST(FolderRestoreState, ModesMapIsParsedAndTyped) {
    const std::string commit(kCommit);
    auto snap_of = [&](const std::string &record) { return ws::read_shadow_snapshot(commit, shadow_commit_body(kTree, record)); };
    auto many = snap_of("{\"modes\":{\"b/c\":\"100755\",\"a\":\"100644\",\"z\":\"100700\"}}");
    ASSERT_TRUE(many) << many.error().reason;
    std::vector<std::pair<std::string, std::string>> want = {
        {"a", "100644"}, {"b/c", "100755"}, {"z", "100700"}};
    EXPECT_EQ(many->modes, want) << "encoding/json sorts a map's keys";
    auto empty = snap_of("{\"modes\":{}}");
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->modes.empty());
    auto number = snap_of("{\"modes\":{\"a\":1}}");
    ASSERT_FALSE(number);
    EXPECT_EQ(number.error().reason, "shadow " + commit +
                                         ": its record does not parse (json: cannot unmarshal number into Go struct field "
                                         "shadowSnapshot.modes.a of type string)");
    auto object = snap_of("{\"modes\":{\"a\":{}}}");
    ASSERT_FALSE(object);
    EXPECT_EQ(object.error().reason, "shadow " + commit +
                                         ": its record does not parse (json: cannot unmarshal object into Go struct field "
                                         "shadowSnapshot.modes.a of type string)");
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
