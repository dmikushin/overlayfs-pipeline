// SPDX-License-Identifier: GPL-2.0-or-later
//
// The cgroup oracle is tests/jobcgroup/record.py. It invokes this test and its
// Go counterpart in separate systemd transient scopes: production code sees
// the literal host paths just as Go does, and only that disposable scope moves.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <unistd.h>

#include "core/commands.hpp"
#include "core/json_go.hpp"
#include "support.hpp"

namespace {

std::string read_file(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

ws::json::Value snapshot(const std::string &service) {
    std::vector<std::pair<std::string, ws::json::Value>> values;
    for (const char *name : {"cgroup.subtree_control", "memory.max", "daemon/cgroup.procs", "daemon/memory.max", "daemon/memory.swap.max"}) {
        const std::string path = service + "/" + name;
        const std::string value = read_file(path);
        if (!value.empty() || std::filesystem::exists(path)) {
            values.emplace_back(name, ws::json::Value::string(value));
        }
    }
    return ws::json::Value::object(std::move(values));
}

std::map<std::string, std::string> values_of(const ws::json::Value &record, const char *key) {
    std::map<std::string, std::string> values;
    const ws::json::Value *object = record.field(key);
    if (object == nullptr || !object->is_object()) return values;
    for (const auto &[name, value] : object->object()) {
        if (value.kind() == ws::json::Value::Kind::String) values.emplace(name, value.str());
    }
    return values;
}

std::map<std::string, std::string> delta_of(const ws::json::Value &record) {
    const auto before = values_of(record, "before_values");
    const auto after = values_of(record, "after_values");
    std::map<std::string, std::string> delta;
    for (const auto &[name, value] : after) {
        if (const auto prior = before.find(name); prior == before.end() || prior->second != value) {
            delta.emplace(name, value);
        }
    }
    return delta;
}

std::string mask_scope(std::string text) {
    constexpr std::string_view marker = "jobcgroup-record-";
    std::size_t at = 0;
    while ((at = text.find(marker, at)) != std::string::npos) {
        const std::size_t end = text.find(".scope", at);
        if (end == std::string::npos) break;
        text.replace(at, end + std::string(".scope").size() - at, "<scope>");
        at += std::string("<scope>").size();
    }
    return text;
}

std::string masked_delta(const ws::json::Value &record) {
    auto delta = delta_of(record);
    auto pid = delta.find("daemon/cgroup.procs");
    if (pid != delta.end()) pid->second = "<pid>\n";
    std::vector<std::pair<std::string, ws::json::Value>> fields;
    for (const auto &[name, value] : delta) fields.emplace_back(name, ws::json::Value::string(value));
    return ws::json::Value::object(std::move(fields)).dump();
}

ws::json::Value parse_record(const std::string &path) {
    auto record = ws::json::parse(read_file(path));
    EXPECT_TRUE(record.has_value()) << path << ": " << (record ? "" : record.error());
    return record ? std::move(*record) : ws::json::Value::null();
}

TEST(JobCgroup, HostDeltaMatchesGoGolden) {
    const std::string host = std::string(WS_REPO) + "/tests/jobcgroup/host/";
    for (const char *name : {"go", "go-deleg", "go-nomem"}) {
        const ws::json::Value go = parse_record(host + name + ".json");
        const std::string cpp_name = std::string(name) == "go" ? "cpp" :
                                     std::string(name) == "go-deleg" ? "cpp-deleg" : "cpp-nomem";
        const ws::json::Value cpp = parse_record(host + cpp_name + ".json");
        EXPECT_EQ(masked_delta(cpp), masked_delta(go)) << name;
        const ws::json::Value *go_error = go.field("error");
        const ws::json::Value *cpp_error = cpp.field("error");
        ASSERT_NE(go_error, nullptr) << name;
        ASSERT_NE(cpp_error, nullptr) << name;
        EXPECT_EQ(mask_scope(cpp_error->dump()), mask_scope(go_error->dump())) << name;
        const ws::json::Value *go_files = go.field("files");
        const ws::json::Value *cpp_files = cpp.field("files");
        ASSERT_NE(go_files, nullptr) << name;
        ASSERT_NE(cpp_files, nullptr) << name;
        EXPECT_EQ(cpp_files->dump(), go_files->dump()) << name;
    }
}

TEST(JobCgroup, RealScopeRecorder) {
    const char *output = std::getenv("JOBCGROUP_RECORD");
    const char *scope = std::getenv("JOBCGROUP_TRANSIENT_SCOPE");
    if (output == nullptr || output[0] == '\0' || scope == nullptr || std::string(scope) != "1") {
        GTEST_SKIP() << "tests/jobcgroup/record.py did not mark a transient scope";
    }
    const std::string before = read_file("/proc/self/cgroup");
    std::string service = ws::self_cgroup(ws::EnginePaths{});
    if (std::filesystem::path(service).filename() == "daemon") {
        service = std::filesystem::path(service).parent_path().string();
    }
    const ws::json::Value before_values = snapshot(service);
    const auto cgroups = ws::commands::setup_job_cgroups();
    if (cgroups.error.empty()) {
        ASSERT_TRUE(ws::commands::limit_daemon_leaf(cgroups.service, uint64_t{4} << 20));
    }
    const std::string after = read_file("/proc/self/cgroup");
    std::vector<std::pair<std::string, ws::json::Value>> record = {
        {"before", ws::json::Value::string(before)},
        {"after", ws::json::Value::string(after)},
        {"service", ws::json::Value::string(cgroups.service)},
        {"error", ws::json::Value::string(cgroups.error)},
        {"before_values", before_values},
        {"after_values", snapshot(service)},
    };
    if (!cgroups.service.empty()) {
        std::vector<std::string> files;
        for (const auto &entry : std::filesystem::directory_iterator(cgroups.service)) {
            files.push_back(entry.path().filename().string());
        }
        std::sort(files.begin(), files.end());
        std::vector<ws::json::Value> values;
        for (const auto &name : files) values.push_back(ws::json::Value::string(name));
        record.emplace_back("files", ws::json::Value::array(std::move(values)));
    }
    std::ofstream out(output, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out) << output;
    out << ws::json::Value::object(std::move(record)).dump() << '\n';
}

} // namespace
