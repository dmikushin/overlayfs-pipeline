// SPDX-License-Identifier: GPL-2.0-or-later
//
// The checked-in oracle is produced by tests/slog_text_recorder/main.go through
// Go 1.27's log/slog TextHandler. Each row pairs source bytes (hex) with the
// exact time-less TextHandler line; this test exercises the sole C++ writer.

#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "core/path_util.hpp"

#ifndef WS_CPP_GOLDENS
#error "WS_CPP_GOLDENS: C++ golden directory is required"
#endif

namespace {

unsigned hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return static_cast<unsigned>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return static_cast<unsigned>(c - 'a' + 10);
    }
    return static_cast<unsigned>(c - 'A' + 10);
}

std::string decode_hex(std::string_view encoded) {
    std::string value;
    value.reserve(encoded.size() / 2);
    for (std::size_t i = 0; i < encoded.size(); i += 2) {
        value.push_back(static_cast<char>((hex_digit(encoded[i]) << 4) | hex_digit(encoded[i + 1])));
    }
    return value;
}

} // namespace

TEST(Slog, TextHandlerCorpusMatchesRecordedGoLines) {
    const std::string root = WS_CPP_GOLDENS;
    std::ifstream corpus(root + "/slog_text_values.golden", std::ios::binary);
    ASSERT_TRUE(corpus) << root;

    std::string row;
    std::size_t checked = 0;
    while (std::getline(corpus, row)) {
        const std::size_t tab = row.find('\t');
        ASSERT_NE(tab, std::string::npos) << row;
        const std::string value = decode_hex(std::string_view(row).substr(0, tab));
        const std::string actual = "level=ERROR msg=" + ws::slog_text_value(value) + " v=" + ws::slog_text_value(value);
        EXPECT_EQ(actual, row.substr(tab + 1)) << "hex=" << row.substr(0, tab);
        ++checked;
    }
    EXPECT_EQ(checked, 61U);
}

// These suffixes were recorded with Go 1.27 log/slog TextHandler after dropping
// only its volatile time= field. They cover every maintenance-record attribute
// family that commands.cpp routes through slog_text_line.
TEST(Slog, MaintenanceFamiliesMatchRecordedGoLines) {
    struct Case {
        std::string message;
        std::vector<std::pair<std::string, std::string>> attrs;
        std::string_view level;
        std::string_view recorded;
    };
    const std::vector<Case> cases{
        {"durability: core.fsync was missing and is now set", {{"component", "workspaced"}, {"repo", "/r"}, {"core.fsync", "committed"}}, "WARN",
         "level=WARN msg=\"durability: core.fsync was missing and is now set\" component=workspaced repo=/r core.fsync=committed\n"},
        {"adoption check failed; retried next period", {{"component", "workspaced"}, {"error", "adoption check of p: no runtime"}}, "ERROR",
         "level=ERROR msg=\"adoption check failed; retried next period\" component=workspaced error=\"adoption check of p: no runtime\"\n"},
        {"stale lease check: records", {{"component", "workspaced"}, {"error", "walk failed"}}, "ERROR",
         "level=ERROR msg=\"stale lease check: records\" component=workspaced error=\"walk failed\"\n"},
        {"runtime state not shown: status and worktree ls read a stale one",
         {{"component", "workspaced"}, {"project", "p"}, {"state", "down (runtime missing)"}, {"path", "/s/p.runtime"}, {"error", "write failed"}}, "ERROR",
         "level=ERROR msg=\"runtime state not shown: status and worktree ls read a stale one\" component=workspaced project=p state=\"down (runtime missing)\" path=/s/p.runtime error=\"write failed\"\n"},
        {"runtime check failed; retried next period", {{"component", "workspaced"}, {"project", "p"}, {"error", "runtime failed"}}, "ERROR",
         "level=ERROR msg=\"runtime check failed; retried next period\" component=workspaced project=p error=\"runtime failed\"\n"},
        {"restoring the project's runtime (restart policy)", {{"component", "workspaced"}, {"project", "p"}, {"missing", "container"}, {"attempt", "2"}}, "WARN",
         "level=WARN msg=\"restoring the project's runtime (restart policy)\" component=workspaced project=p missing=container attempt=2\n"},
    };
    for (const Case &test : cases) {
        const std::string line = ws::slog_text_line(test.message, test.attrs, test.level);
        ASSERT_TRUE(line.starts_with("time=")) << line;
        const std::size_t level = line.find(" level=");
        ASSERT_NE(level, std::string::npos) << line;
        EXPECT_EQ(line.substr(level + 1), test.recorded) << test.message;
    }
}
