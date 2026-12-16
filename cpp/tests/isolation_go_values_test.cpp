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
    // Every case's Go recording sets the OVERLAY_LAND_* environment and the
    // claim files its config names; the C++ side reads the same inputs.
    const char *env_names[] = {"OVERLAY_LAND_PROJECT", "OVERLAY_LAND_PATH", "OVERLAY_LAND_REPO", "OVERLAY_LAND_MODULES", "OVERLAY_LAND_TAR"};
    struct EnvRestore {
        std::vector<std::pair<std::string, std::optional<std::string>>> saved;
        ~EnvRestore() {
            for (const auto &[key, value] : saved) {
                if (value) ::setenv(key.c_str(), value->c_str(), 1);
                else ::unsetenv(key.c_str());
            }
        }
    } restore;
    for (const char *key : env_names) {
        const char *was = ::getenv(key);
        restore.saved.emplace_back(key, was != nullptr ? std::optional<std::string>(was) : std::nullopt);
    }
    const auto set_case_env = [&](const ws::json::Value *env) {
        for (const char *key : env_names) {
            const ws::json::Value *value = env != nullptr && env->is_object() ? env->field(key) : nullptr;
            const std::string text = value != nullptr && value->kind() == ws::json::Value::Kind::String ? value->str() : "";
            ::setenv(key, text.c_str(), 1);
        }
    };
    const auto write_claims = [&](const ws::json::Value *config, const ws::json::Value *claims) {
        const ws::json::Value *projects = config != nullptr && config->is_object() ? config->field("projects") : nullptr;
        if (projects == nullptr || projects->kind() != ws::json::Value::Kind::String || projects->str().empty()) return;
        const std::filesystem::path dir(projects->str());
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        ASSERT_FALSE(ec) << dir << ": " << ec.message();
        for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) break;
            const std::string file = entry.path().string();
            if (file.ends_with(".claim")) std::filesystem::remove(entry.path(), ec);
        }
        if (claims == nullptr || !claims->is_object()) return;
        for (const auto &[name, body] : claims->object()) {
            ASSERT_EQ(body.kind(), ws::json::Value::Kind::String) << name;
            std::ofstream file(dir / name);
            ASSERT_TRUE(file) << (dir / name);
            file << body.str();
        }
    };
    int checked = 0;
    for (const ws::json::Value &row : golden->array()) {
        ASSERT_TRUE(row.is_object());
        // Root-layout and mount-worker-wait/refusal rows carry recorded worker
        // inputs, not a Config case for run_isolation_json.
        if (row.field("payload") != nullptr || row.field("wait") != nullptr || row.field("worker") != nullptr) continue;
        const auto *name = row.field("name");
        const auto *config = row.field("config");
        const auto *validation = row.field("validation");
        ASSERT_NE(name, nullptr); ASSERT_NE(config, nullptr); ASSERT_NE(validation, nullptr);
        SCOPED_TRACE(name->str());
        set_case_env(row.field("env"));
        write_claims(config, row.field("claims"));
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
    EXPECT_EQ(checked, 12);
}

} // namespace
