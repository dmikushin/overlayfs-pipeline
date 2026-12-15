// SPDX-License-Identifier: GPL-2.0-or-later
//
// The cgroup oracle is tests/jobcgroup/record.py. It invokes this test and its
// Go counterpart in separate systemd transient scopes: production code sees
// the literal host paths just as Go does, and only that disposable scope moves.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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

void add_file(std::vector<std::pair<std::string, ws::json::Value>> &out, const std::string &service,
              const std::string &name) {
    const std::string value = read_file(service + "/" + name);
    if (!value.empty() || std::filesystem::exists(service + "/" + name)) {
        out.emplace_back(name, ws::json::Value::string(value));
    }
}

TEST(JobCgroup, RealScopeRecorder) {
    const char *output = std::getenv("JOBCGROUP_RECORD");
    const char *scope = std::getenv("JOBCGROUP_TRANSIENT_SCOPE");
    if (output == nullptr || output[0] == '\0' || scope == nullptr || std::string(scope) != "1") {
        GTEST_SKIP() << "tests/jobcgroup/record.py did not mark a transient scope";
    }
    const std::string before = read_file("/proc/self/cgroup");
    const auto cgroups = ws::commands::setup_job_cgroups();
    if (cgroups.error.empty()) {
        ASSERT_TRUE(ws::commands::limit_daemon_leaf(cgroups.service, static_cast<uint64_t>(::getpid() + 1)));
    }
    const std::string after = read_file("/proc/self/cgroup");
    std::vector<std::pair<std::string, ws::json::Value>> record = {
        {"before", ws::json::Value::string(before)},
        {"after", ws::json::Value::string(after)},
        {"service", ws::json::Value::string(cgroups.service)},
        {"error", ws::json::Value::string(cgroups.error)},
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
        for (const char *name : {"cgroup.subtree_control", "memory.max", "daemon/cgroup.procs", "daemon/memory.max", "daemon/memory.swap.max"}) {
            add_file(record, cgroups.service, name);
        }
    }
    std::ofstream out(output, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out) << output;
    out << ws::json::Value::object(std::move(record)).dump() << '\n';
}

} // namespace
