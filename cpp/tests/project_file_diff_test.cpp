// SPDX-License-Identifier: GPL-2.0-or-later
//
// Differential against the real parseProjectFile. The inputs are the review
// corpus; the verdicts were recorded by cpp/tests/projectfile_oracle (Go)
// with the config this test rebuilds. Accept/refuse and, on accept, the
// decoded values must match. A refusal must be the same sentence.

#include "core/project.hpp"

#include "core/json_go.hpp"
#include "support.hpp"

#include <cmath>
#include <fstream>
#include <string>

#ifndef WS_CPP_DIR
#error "WS_CPP_DIR"
#endif

namespace {

ws::ProjectConfig diff_config() {
    ws::ProjectConfig cfg;
    cfg.layout.root = "/engine/root";
    cfg.layout.state = "/engine/state";
    cfg.view = "/engine/view";
    cfg.layout.projects = "/engine/projects";
    cfg.project_paths = {"/srv", "/tmp", "/home", "/corpus", "/elsewhere", "/x", "/opt", "/git"};
    return cfg;
}

std::string float_text(const std::optional<double> &value) {
    if (!value) {
        return {};
    }
    if (std::isnan(*value)) {
        return "NaN";
    }
    if (std::isinf(*value)) {
        return *value < 0 ? "-Inf" : "+Inf";
    }
    std::string text = std::to_string(*value);
    if (text.find('.') != std::string::npos) {
        while (!text.empty() && text.back() == '0') {
            text.pop_back();
        }
        if (!text.empty() && text.back() == '.') {
            text.pop_back();
        }
    }
    return text;
}

} // namespace

TEST(ProjectFile, DifferentialAgainstGoParseProjectFile) {
    const std::string corpus = std::string(WS_CPP_DIR) + "/tests/testdata/project-file";
    const std::string verdicts = std::string(WS_CPP_DIR) + "/tests/testdata/project-file-verdicts.jsonl";
    std::ifstream in(verdicts);
    ASSERT_TRUE(in) << verdicts;
    const ws::ProjectConfig cfg = diff_config();
    int total = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) {
            continue;
        }
        ++total;
        auto row = ws::json::parse(line);
        ASSERT_TRUE(row) << line;
        const std::string name = row->field("name")->str();
        const bool want_ok = row->field("ok")->boolean();
        const std::string bytes = ws::test::read_file(corpus + "/" + name);
        auto got = ws::parse_project_file(cfg, bytes);
        if (want_ok) {
            EXPECT_TRUE(got) << name << " Go accepted, C++ refused: " << (got ? "" : got.error().to_string());
            if (!got) {
                continue;
            }
            const ws::json::Value *view = row->field("view");
            ASSERT_NE(view, nullptr) << name;
            EXPECT_EQ(got->version, static_cast<int>(view->field("version")->integer())) << name;
            EXPECT_EQ(got->project, view->field("project")->str()) << name;
            EXPECT_EQ(got->path, view->field("path")->str()) << name;
            EXPECT_EQ(got->restart, view->field("restart")->str()) << name;
            EXPECT_EQ(got->has_folder, view->field("has_folder")->boolean()) << name;
            if (got->has_folder) {
                EXPECT_EQ(got->folder.max_upper_bytes, view->field("max_upper_bytes")->str()) << name;
                EXPECT_EQ(got->folder.trash_max_bytes, view->field("trash_max_bytes")->str()) << name;
                const ws::json::Value *dirs = view->field("build_dirs");
                if (dirs != nullptr && !dirs->is_null()) {
                    ASSERT_EQ(got->folder.build_dirs.size(), dirs->array().size()) << name;
                    for (std::size_t i = 0; i < got->folder.build_dirs.size(); ++i) {
                        EXPECT_EQ(got->folder.build_dirs[i], dirs->array()[i].str()) << name;
                    }
                } else {
                    EXPECT_TRUE(got->folder.build_dirs.empty()) << name;
                }
                const ws::json::Value *ignored = view->field("ignored_work");
                if (ignored != nullptr && !ignored->is_null()) {
                    ASSERT_EQ(got->folder.ignored_work.size(), ignored->array().size()) << name;
                    for (std::size_t i = 0; i < got->folder.ignored_work.size(); ++i) {
                        EXPECT_EQ(got->folder.ignored_work[i], ignored->array()[i].str()) << name;
                    }
                } else {
                    EXPECT_TRUE(got->folder.ignored_work.empty()) << name;
                }
                const ws::json::Value *idle = view->field("idle_reap_hours");
                if (idle != nullptr && !idle->is_null()) {
                    ASSERT_TRUE(got->folder.idle_reap_hours) << name;
                    EXPECT_EQ(float_text(got->folder.idle_reap_hours), idle->str()) << name;
                }
                const ws::json::Value *lease = view->field("lease_idle_seconds");
                if (lease != nullptr && !lease->is_null()) {
                    ASSERT_TRUE(got->folder.lease_idle_seconds) << name;
                    EXPECT_EQ(float_text(got->folder.lease_idle_seconds), lease->str()) << name;
                }
            }
        } else {
            EXPECT_FALSE(got) << name << " Go refused, C++ accepted";
            if (!got) {
                EXPECT_EQ(got.error().to_string(), row->field("error")->str()) << name;
            }
        }
    }
    EXPECT_EQ(total, 141);
}
