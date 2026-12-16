// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/tar_writer.hpp"
#include "support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>

namespace {

std::string run_go_recorder() {
    const std::string command = "cd " + std::string(WS_REPO) + " && GO111MODULE=on /usr/bin/go run ./tests/tar_writer_record";
    FILE *pipe = ::popen(command.c_str(), "r");
    if (pipe == nullptr) return {};
    std::string bytes;
    std::array<char, 4096> buffer{};
    while (const std::size_t n = std::fread(buffer.data(), 1, buffer.size(), pipe)) bytes.append(buffer.data(), n);
    return ::pclose(pipe) == 0 ? bytes : std::string{};
}

TEST(Tar, WriterEqualsGoCorpus) {
    const std::string long_name = "dir/" + std::string(105, 'n');
    const std::vector<ws::TarWriteEntry> entries = {
        {"zero", "", 0644, 0, 0, 0, '0', {}, 0, ""},
        {"boundary", std::string(512, 'b'), 0755, 42, 0, 1700000000, '0', {}, 0, ""},
        {long_name, "pax", 0600, 1000, 0, 1700000001, '0', {{"OVERLAY.commit", "0123456789012345678901234567890123456789"}}, 0, ""},
        {std::string(101, 'x'), "long", 0640, 7, 0, 1700000002, '0', {}, 0, ""},
    };
    const auto cpp = ws::tar_write(entries);
    ASSERT_TRUE(cpp.has_value()) << cpp.error().to_string();
    const std::string go = run_go_recorder();
    ASSERT_FALSE(go.empty());
    ASSERT_EQ(cpp->size(), go.size());
    const auto diff = std::mismatch(cpp->begin(), cpp->end(), go.begin());
    EXPECT_EQ(diff.first, cpp->end()) << "first differing byte " << std::distance(cpp->begin(), diff.first)
                                     << " cpp=" << static_cast<int>(static_cast<unsigned char>(*diff.first))
                                     << " go=" << static_cast<int>(static_cast<unsigned char>(go[std::distance(cpp->begin(), diff.first)]));
}

} // namespace
