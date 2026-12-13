// SPDX-License-Identifier: GPL-2.0-or-later
//
// The two runtime state writers against tests/formats: runtime-state.golden
// (showRuntime, core/runtime_state.hpp) and up-marker.golden (upLockWithin,
// journal.cpp write_up_marker), with the README normalization. On the marker,
// pid and since are the writer's own values, so the golden is also inverted:
// the body, with those two substituted, is the exact prefix the writer must
// emit. "what" is pinned: it is the value the case passes in.

#include <unistd.h>

#include <chrono>
#include <regex>
#include <string>

#include "core/journal.hpp"
#include "core/runtime_state.hpp"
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

// README: <volatile:clock> is a writer-filled timestamp ending in Z, and
// <volatile:clock_offset> one with a zone offset; both are RFC3339Nano.
std::string replace_all(std::string text, std::string_view from, std::string_view to) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t at = text.find(from, i);
        if (at == std::string::npos) {
            out.append(text.substr(i));
            break;
        }
        out.append(text.substr(i, at - i));
        out.append(to);
        i = at + from.size();
    }
    return out;
}

// The JSON string value of KEY in a one-object document: every byte up to the
// closing quote (a negated class, so no '-' can form an invalid range, which
// libstdc++ rejects with a std::regex_error while matching).
const char *kStringValue = R"REGEX("KEY":"([^"]*)")REGEX";

std::string string_value(const std::string &bytes, std::string_view key) {
    std::regex re(replace_all(kStringValue, "KEY", key));
    std::smatch m;
    if (!std::regex_search(bytes, m, re)) {
        return {};
    }
    return m[1].str();
}

// The decimal value of a JSON number KEY (pid is an int, not a string).
std::string number_value(const std::string &bytes, std::string_view key) {
    static const char *kNumberValue = R"REGEX("KEY":([0-9]+))REGEX";
    std::regex re(replace_all(kNumberValue, "KEY", key));
    std::smatch m;
    if (!std::regex_search(bytes, m, re)) {
        return {};
    }
    return m[1].str();
}

// The bytes with the writer-filled values replaced by the header's
// placeholders: what a comparison against the full golden body checks.
std::string normalize_clock(std::string bytes, std::string_view key) {
    const std::string value = string_value(bytes, key);
    if (value.empty()) {
        return bytes;
    }
    const bool utc = !value.empty() && value.back() == 'Z';
    const std::string token = utc ? "<volatile:clock>" : "<volatile:clock_offset>";
    return replace_all(std::move(bytes), "\"" + value + "\"", "\"" + token + "\"");
}

bool rfc3339_utc_seconds(const std::string &text) {
    static const std::regex re(R"REGEX(^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z$)REGEX");
    return std::regex_match(text, re);
}

ws::Layout layout_of(const std::string &corpus) {
    ws::Layout layout;
    layout.root = corpus + "/root";
    layout.state = corpus + "/state";
    layout.projects = corpus + "/projects";
    return layout;
}

const char *kRestoring = "restoring";
const char *kCleared = "the store was cleared";

} // namespace

TEST(RuntimeState, ShowRuntimeGolden) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    const auto wrote = ws::show_runtime(layout, "demo", kRestoring, kCleared,
                                        std::chrono::system_clock::now());
    ASSERT_TRUE(wrote) << wrote.error().to_string();

    const std::string path = ws::runtime_state_path(layout, "demo");
    ASSERT_EQ(path, dir.path() + "/state/runtime/demo.json");
    const std::string bytes = ws::test::read_file(path);
    ASSERT_FALSE(bytes.empty()) << "no file at " << path;

    const std::string time = string_value(bytes, "time");
    EXPECT_TRUE(rfc3339_utc_seconds(time)) << "time is " << time
                                           << "; showRuntime writes time.RFC3339, to the second";
    EXPECT_EQ(normalize_clock(bytes, "time"), golden_body("runtime-state"));
}

TEST(RuntimeState, ShowRuntimeKeepsTheTimeOfTheSameState) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    const auto first = ws::show_runtime(layout, "demo", kRestoring, kCleared,
                                        std::chrono::system_clock::now() - std::chrono::hours(1));
    ASSERT_TRUE(first);
    // A different state starts its own series...
    const auto moved = ws::show_runtime(layout, "demo", "up", "", std::chrono::system_clock::now());
    ASSERT_TRUE(moved);
    EXPECT_NE(moved->time, first->time);
    // ...and returning to the first state, which the caller read, keeps the
    // previous record's time only when that record had the same state.
    const auto same = ws::show_runtime(layout, "demo", kRestoring, "again", std::chrono::system_clock::now(),
                                       first);
    ASSERT_TRUE(same);
    EXPECT_EQ(same->time, first->time);
    EXPECT_EQ(same->detail, "again");
    const std::string bytes = ws::test::read_file(ws::runtime_state_path(layout, "demo"));
    EXPECT_EQ(string_value(bytes, "time"), first->time);
    EXPECT_EQ(string_value(bytes, "detail"), "again");
}

TEST(RuntimeState, ShowRuntimeReadsBackWhatItWrote) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    const auto wrote = ws::show_runtime(layout, "demo", kRestoring, kCleared,
                                        std::chrono::system_clock::now());
    ASSERT_TRUE(wrote);
    const auto read = ws::read_runtime_state(layout, "demo");
    ASSERT_TRUE(read);
    EXPECT_EQ(*read, *wrote);
}

TEST(RuntimeState, UpMarkerGolden) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    auto held = ws::write_up_marker(layout, "demo", "bringing up");
    ASSERT_TRUE(held) << held.error().to_string();
    const std::string path = held->marker_path();
    ASSERT_EQ(path, dir.path() + "/state/runtime/demo.up.json");

    const std::string bytes = ws::test::read_file(path);
    ASSERT_FALSE(bytes.empty()) << "no file at " << path;
    const std::string pid = number_value(bytes, "pid");
    const std::string since = string_value(bytes, "since");
    EXPECT_EQ(pid, std::to_string(::getpid()));
    EXPECT_TRUE(rfc3339_utc_seconds(since)) << "since is " << since;

    std::string normalized = normalize_clock(bytes, "since");
    normalized = replace_all(std::move(normalized), ":" + pid, ":<volatile:pid>");
    EXPECT_EQ(normalized, golden_body("up-marker"));

    // The order and the separators are the writer's, so the pinned "what" and
    // the volatile keys must sit in the golden's positions.
    const std::size_t at_pid = bytes.find("\"pid\":");
    const std::size_t at_since = bytes.find("\"since\":\"");
    const std::size_t at_what = bytes.find("\"what\":\"bringing up\"");
    ASSERT_NE(at_pid, std::string::npos);
    ASSERT_NE(at_since, std::string::npos);
    ASSERT_NE(at_what, std::string::npos);
    EXPECT_LT(at_pid, at_since);
    EXPECT_LT(at_since, at_what);
    EXPECT_EQ(bytes.find("\"pid\":"), bytes.rfind("\"pid\":"));
    EXPECT_EQ(bytes.find("\"since\":"), bytes.rfind("\"since\":"));
    EXPECT_EQ(bytes.find("\"what\":"), bytes.rfind("\"what\":"));

    // The hold owns the lock and the marker; release leaves neither.
    held->release();
    EXPECT_TRUE(ws::test::read_file(path).empty());
    EXPECT_TRUE(!held->held());
}

TEST(RuntimeState, UpMarkerIsKeptWhileTheLockIsHeldAndRefused) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    auto held = ws::write_up_marker(layout, "demo", "bringing up");
    ASSERT_TRUE(held);
    const std::string path = held->marker_path();
    ASSERT_FALSE(ws::test::read_file(path).empty());

    const auto second = ws::write_up_marker(layout, "demo", "restoring");
    EXPECT_FALSE(second) << "a second up lock must be refused while the first is held";
    // The refused caller wrote nothing: the marker still names the first.
    const std::string after_refusal = ws::test::read_file(path);
    EXPECT_EQ(string_value(after_refusal, "what"), "bringing up") << "marker is " << after_refusal;

    held->release();
    auto third = ws::write_up_marker(layout, "demo", "restoring");
    ASSERT_TRUE(third);
    EXPECT_EQ(string_value(ws::test::read_file(path), "what"), "restoring");
    third->release();
}
