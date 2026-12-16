// SPDX-License-Identifier: GPL-2.0-or-later
//
// The daemon identity writers against the Go goldens (tests/formats, README
// normalization) and against the line shapes identity.go emits.

#include <sys/stat.h>

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>

#include "core/identity.hpp"
#include "core/store_loss.hpp"
#include "core/json_go.hpp"
#include "core/sysx.hpp"
#include "support.hpp"

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR: tests/formats of this source tree"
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

// daemon-record.golden: the volatile JSON keys pid (jsonNumber), started
// (clockZ), release (any JSON string), rewritten in place; every other byte
// stays. This is replaceVolatileKeys of format_corpus_norm_test.go for the
// three keys corpusDaemonRecord registers.
std::string normalize_daemon_record(const std::string &bytes) {
    static const std::regex re(R"-("((?:\\.|[^"\\])*)"\s*:\s*("(?:\\.|[^"\\])*"|-?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?))-");
    static const std::regex clock_z(R"-(^"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?Z"$)-");
    static const std::regex json_number(R"(^-?\d+$)");
    std::string out;
    auto begin = std::sregex_iterator(bytes.begin(), bytes.end(), re);
    const auto end = std::sregex_iterator();
    std::size_t last = 0;
    for (auto it = begin; it != end; ++it) {
        const std::smatch &m = *it;
        const std::string key = m[1].str();
        const std::string value = m[2].str();
        std::string repl;
        if (key == "pid" && std::regex_match(value, json_number)) {
            repl = "<volatile:pid>";
        } else if (key == "started" && std::regex_match(value, clock_z)) {
            repl = "\"<volatile:clock>\"";
        } else if (key == "release" && value.starts_with('"') && value.ends_with('"') &&
                   value != "\"<volatile:release>\"") {
            repl = "\"<volatile:release>\"";
        } else {
            continue;
        }
        const std::string whole = m.str();
        const std::size_t colon = whole.find(':');
        std::string space;
        if (colon + 1 < whole.size() && whole[colon + 1] == ' ') {
            space = " ";
        }
        out.append(bytes, last, m.position() + colon + 1 - last);
        out.append(space);
        out.append(repl);
        last = static_cast<std::size_t>(m.position()) + whole.size();
    }
    out.append(bytes, last, std::string::npos);
    return out;
}

// format-migrations.golden: applyVolatileText rule "migration-line".
std::string normalize_migration_line(const std::string &bytes) {
    static const std::regex re(R"(^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z release=\S+ )");
    if (std::regex_search(bytes, re)) {
        return std::regex_replace(bytes, re, "<volatile:clock> release=<volatile:release> ");
    }
    return bytes;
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

// The release this build carries. WS_RELEASE_COMMIT is the commit of this
// tree as the configure step stamped it (cpp/CMakeLists.txt); configure refuses
// a tree with no commit, so this is always a release stamp, never a fallback.
std::string configured_release() { return ws::release_id(WS_RELEASE_COMMIT, WS_RELEASE_DIRTY != 0); }

} // namespace

TEST(Identity, ReleaseIdKeepsTwelveHexAndMarksDirty) {
    EXPECT_EQ(ws::release_id("dc1b48ab12cd34ef", false), "dc1b48ab12cd");
    EXPECT_EQ(ws::release_id("dc1b48ab12cd34ef", true), "dc1b48ab12cd+dirty");
    EXPECT_EQ(ws::release_id("abc", true), "abc+dirty");
    EXPECT_EQ(ws::release_id("", false), "unknown");
    EXPECT_EQ(ws::release_id("", true), "unknown");
}

TEST(Identity, Rfc3339NanoMatchesGo) {
    EXPECT_EQ(ws::rfc3339_nano(0, 0), "1970-01-01T00:00:00Z");
    EXPECT_EQ(ws::rfc3339_nano(1796724000, 0), "2026-12-08T10:00:00Z");
    EXPECT_EQ(ws::rfc3339_nano(1796724000, 123456789), "2026-12-08T10:00:00.123456789Z");
    EXPECT_EQ(ws::rfc3339_nano(1796724000, 100000000), "2026-12-08T10:00:00.1Z");
    EXPECT_EQ(ws::rfc3339_nano(1796724000, 5000), "2026-12-08T10:00:00.000005Z");
}

TEST(Identity, DaemonRecordGolden) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    const ws::sysx::Realtime now = ws::sysx::realtime_clock();
    // Go writes started with time.RFC3339 (identity.go:202): seconds, no fraction.
    const ws::DaemonRecord rec{ws::sysx::get_pid(), ws::utc_rfc3339(now.sec), configured_release()};
    ASSERT_TRUE(ws::write_daemon_record(layout, rec));
    const std::string bytes = ws::test::read_file(ws::daemon_record_path(layout));
    EXPECT_EQ(normalize_daemon_record(bytes), golden_body("daemon-record")) << bytes;
    // The volatile keys carry this process's identity, not placeholders.
    auto parsed = ws::json::parse(bytes);
    ASSERT_TRUE(parsed) << parsed.error();
    ASSERT_TRUE(parsed->is_object());
    const ws::json::Value *pid = parsed->field("pid");
    ASSERT_NE(pid, nullptr);
    EXPECT_EQ(pid->integer(), ws::sysx::get_pid());
    const ws::json::Value *release = parsed->field("release");
    ASSERT_NE(release, nullptr);
    EXPECT_EQ(release->str(), configured_release());
    EXPECT_TRUE(bytes.ends_with("}\n"));
}

TEST(Identity, DaemonRecordBodyIsTheGoFieldOrder) {
    const ws::DaemonRecord rec{4242, "2026-12-08T10:00:00Z", "dc1b48ab12cd"};
    EXPECT_EQ(ws::daemon_record_body(rec),
              R"({"pid":4242,"started":"2026-12-08T10:00:00Z","release":"dc1b48ab12cd"})");
}

TEST(Identity, FormatVersionGolden) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    ASSERT_TRUE(ws::write_format_version(layout, ws::kStateFormatVersion));
    const std::string bytes = ws::test::read_file(ws::format_version_path(layout));
    EXPECT_EQ(bytes, golden_body("format-version")) << bytes;
    // A second record replaces the first rather than appending.
    ASSERT_TRUE(ws::write_format_version(layout, 2));
    EXPECT_EQ(ws::test::read_file(ws::format_version_path(layout)), "2\n");
    // writeAtomic leaves no temporary behind.
    EXPECT_EQ(ws::test::list_dir(layout.state), (std::vector<std::string>{"format_version"}));
}

TEST(Identity, FormatMigrationsGolden) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    ASSERT_TRUE(ws::journal_format(layout, 1, "started", configured_release()));
    const std::string bytes = ws::test::read_file(ws::format_journal_path(layout));
    EXPECT_EQ(normalize_migration_line(bytes), golden_body("format-migrations")) << bytes;
    EXPECT_FALSE(bytes.empty());
    EXPECT_TRUE(bytes.ends_with(" from=1 to=2 started\n")) << bytes;
    // A second line appends: the journal is one line per step, not a record.
    ASSERT_TRUE(ws::journal_format(layout, 1, "done", configured_release()));
    const std::string two = ws::test::read_file(ws::format_journal_path(layout));
    EXPECT_TRUE(two.starts_with(bytes)) << two;
    EXPECT_TRUE(two.ends_with(" from=1 to=2 done\n")) << two;
}

TEST(Identity, FormatMigrationsRotatesAtTheBoundKeepingOneGeneration) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    const std::string path = ws::format_journal_path(layout);
    ASSERT_TRUE(ws::journal_format(layout, 5, "failed: step broke", configured_release(), 1024));
    const std::string first = ws::test::read_file(path);
    EXPECT_TRUE(first.ends_with(" from=5 to=6 failed: step broke\n")) << first;
    // Below the bound: no rotation.
    ASSERT_TRUE(ws::journal_format(layout, 6, "started", configured_release(), 1024));
    EXPECT_FALSE(std::filesystem::exists(path + ".1"));
    // At the bound the rename rotates, and the append recreates the journal.
    const std::size_t size = ws::test::read_file(path).size();
    ASSERT_TRUE(ws::journal_format(layout, 7, "started", configured_release(), static_cast<int64_t>(size)));
    EXPECT_EQ(ws::test::read_file(path + ".1").size(), size);
    const std::string rotated = ws::test::read_file(path);
    EXPECT_TRUE(rotated.ends_with(" from=7 to=8 started\n")) << rotated;
    EXPECT_EQ(rotated.find('\n'), rotated.size() - 1) << "the recreated journal holds one line";
    // A second rotation replaces .1: one generation is kept, never more.
    const std::size_t size2 = rotated.size();
    ASSERT_TRUE(ws::journal_format(layout, 8, "started", configured_release(), static_cast<int64_t>(size2)));
    EXPECT_EQ(ws::test::read_file(path + ".1"), rotated);
    EXPECT_FALSE(std::filesystem::exists(path + ".2"));
}

TEST(Identity, FormatMigrationsCreatesTheFileIn0600) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    ASSERT_TRUE(ws::journal_format(layout, 1, "started", configured_release()));
    struct stat st {};
    ASSERT_EQ(::stat(ws::format_journal_path(layout).c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
}

TEST(Identity, MissingStateDirectoryIsAnError) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    // No state directory: writeAtomic and the journal open fail, and each
    // carries the path so an operator sees which record was refused.
    auto wrote = ws::write_daemon_record(layout, ws::DaemonRecord{1, "1970-01-01T00:00:00Z", "unknown"});
    ASSERT_FALSE(wrote);
    EXPECT_EQ(wrote.error().errno_value, ENOENT) << wrote.error().to_string();
    auto journaled = ws::journal_format(layout, 1, "started", "unknown");
    ASSERT_FALSE(journaled);
    EXPECT_TRUE(journaled.error().to_string().starts_with("state format journal: "))
        << journaled.error().to_string();
}
