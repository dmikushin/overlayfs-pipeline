// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/commands.hpp"
#include "core/json_go.hpp"
#include "tests/support.hpp"

#include <filesystem>
#include <fstream>

#ifndef WS_GOLDENS
#error "WS_GOLDENS"
#endif

namespace {

TEST(Isolation, ConfigCasesMatchGoGolden) {
    const auto golden = ws::json::parse(ws::test::read_file(std::string(WS_GOLDENS) + "/isolation_go.json"));
    ASSERT_TRUE(golden && golden->is_array());
    constexpr std::string_view root = "/dev/shm/isolation-golden";
    std::filesystem::create_directories(std::string(root) + "/projects");
    { std::ofstream claim(std::string(root) + "/projects/other.claim"); ASSERT_TRUE(claim); claim << "[\"/claimed/a\",\"worktree:retired\"]"; }
    int checked = 0;
    for (const ws::json::Value &row : golden->array()) {
        ASSERT_TRUE(row.is_object());
        const auto *name = row.field("name");
        const auto *config = row.field("config");
        const auto *validation = row.field("validation");
        ASSERT_NE(name, nullptr); ASSERT_NE(config, nullptr); ASSERT_NE(validation, nullptr);
        SCOPED_TRACE(name->str());
        ws::test::TempDir dir;
        ASSERT_FALSE(dir.path().empty());
        const std::string path = dir("config.json");
        { std::ofstream file(path); ASSERT_TRUE(file); file << config->dump(); }
        auto loaded = ws::commands::load_config(path);
        if (!validation->str().empty()) {
            ASSERT_FALSE(loaded);
            EXPECT_NE(loaded.error().find(validation->str()), std::string::npos) << loaded.error();
        } else {
            ASSERT_TRUE(loaded) << loaded.error();
            const auto *want = row.field("isolation");
            ASSERT_NE(want, nullptr);
            EXPECT_EQ(ws::commands::run_isolation_json(*loaded), want->dump());
        }
        ++checked;
    }
    EXPECT_EQ(checked, 8);
}

} // namespace
