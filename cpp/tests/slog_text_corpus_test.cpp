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
