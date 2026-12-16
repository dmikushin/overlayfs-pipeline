// SPDX-License-Identifier: GPL-2.0-or-later
//
// Minimal-root layout golden rows: Go's mount-worker (isolation.go pivot())
// recorded each root layout row into cpp/tests/goldens/isolation_go.json; the
// C++ mount-worker under the same user/mount/PID namespace and payload must
// show the same entries, modes and symlinks.

#include "core/json_go.hpp"
#include "tests/support.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#ifndef WS_CONTROL
#error "WS_CONTROL"
#endif
#ifndef WS_GOLDENS
#error "WS_GOLDENS"
#endif

namespace {

std::vector<std::string> lines_of(const std::string &text) {
    std::vector<std::string> lines;
    std::size_t begin = 0;
    while (begin < text.size()) {
        const std::size_t end = text.find('\n', begin);
        const std::size_t stop = end == std::string::npos ? text.size() : end;
        if (stop > begin) lines.push_back(text.substr(begin, stop - begin));
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return lines;
}

bool namespaces_available(const ws::test::TempDir &dir) {
    const std::string log = dir("unshare-probe.log");
    ws::test::Exec probe("/usr/bin/unshare", {"-Ur", "-m", "-p", "--fork", "/bin/true"}, {},
                         ws::test::ExecEnv::Inherit, log);
    return probe.wait() == 0;
}

bool create_exposes(const ws::json::Value &payload, std::string &target, std::string &error) {
    const auto *exposes = payload.field("exposes");
    if (exposes == nullptr || !exposes->is_array() || exposes->array().empty()) {
        error = "payload has no exposes";
        return false;
    }
    bool first = true;
    for (const ws::json::Value &ex : exposes->array()) {
        const auto *dir = ex.field("dir");
        if (dir == nullptr || dir->kind() != ws::json::Value::Kind::String) continue;
        const std::string path = dir->str();
        if (!path.starts_with("/dev/shm/isolation-golden/")) {
            error = "expose " + path + " is not under the fixture root";
            return false;
        }
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
        if (ec) {
            error = "create " + path + ": " + ec.message();
            return false;
        }
        if (::chmod(path.c_str(), 0755) != 0) {
            error = "chmod " + path + ": " + std::strerror(errno);
            return false;
        }
        if (first) {
            target = path;
            first = false;
        }
    }
    if (first) {
        error = "payload exposes no directory";
        return false;
    }
    return true;
}

int run_layout_worker(const char *bin, const std::string &script, const std::string &payload,
                      const std::string &target, const std::vector<std::string> &probe_args,
                      const std::string &log) {
    std::vector<std::string> args{"-w", "/usr/bin/unshare", "-Ur", "-m", "-p", "--fork", bin,
                                  "mount-worker", target, "[]", payload,
                                  "/bin/sh", "-c", script, "sh"};
    args.insert(args.end(), probe_args.begin(), probe_args.end());
    ws::test::Exec child("/usr/bin/setsid", args, {}, ws::test::ExecEnv::Inherit, log);
    return child.wait();
}

TEST(Isolation, RootLayoutMatchesGoGolden) {
    const auto golden = ws::json::parse(ws::test::read_file(std::string(WS_GOLDENS) + "/isolation_go.json"));
    ASSERT_TRUE(golden && golden->is_array());
    const std::string script = ws::test::read_file(std::string(WS_GOLDENS) + "/root_layout_probe.sh");
    ASSERT_FALSE(script.empty());
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    if (!namespaces_available(dir)) GTEST_SKIP() << "user/mount/PID namespaces unavailable";
    int rows_equal = 0, rows_total = 0, lines_equal = 0, lines_total = 0;
    for (const ws::json::Value &row : golden->array()) {
        ASSERT_TRUE(row.is_object());
        const auto *name = row.field("name");
        const auto *payload = row.field("payload");
        if (name == nullptr || payload == nullptr) continue;
        const auto *want = row.field("root_layout");
        ASSERT_NE(want, nullptr);
        ASSERT_TRUE(want->is_array());
        SCOPED_TRACE(name->str());
        std::string target, error;
        ASSERT_TRUE(create_exposes(*payload, target, error)) << error;
        std::vector<std::string> probe_args;
        if (const auto *args = row.field("probe_args"); args != nullptr && args->is_array()) {
            for (const ws::json::Value &arg : args->array()) probe_args.push_back(arg.str());
        }
        const std::string log = dir(name->str() + ".log");
        const int code = run_layout_worker(WS_CONTROL, script, payload->dump(), target, probe_args, log);
        ASSERT_EQ(code, 0) << ws::test::read_file(log);
        const std::vector<std::string> got = lines_of(ws::test::read_file(log));
        const std::vector<ws::json::Value> &expected = want->array();
        const std::size_t n = std::min(got.size(), expected.size());
        std::size_t row_equal = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const std::string text = expected[i].str();
            if (got[i] == text) {
                ++row_equal;
                ++lines_equal;
            } else {
                ADD_FAILURE() << name->str() << " line " << i << "\n want: " << text << "\n  got: " << got[i];
            }
        }
        if (got.size() != expected.size()) {
            ADD_FAILURE() << name->str() << " has " << got.size() << " layout lines, want " << expected.size();
        }
        lines_total += static_cast<int>(expected.size());
        ++rows_total;
        if (got.size() == expected.size() && row_equal == expected.size()) ++rows_equal;
    }
    ASSERT_GT(rows_total, 0);
    std::cout << "isolation root-layout rows=" << rows_equal << "/" << rows_total
              << " lines=" << lines_equal << "/" << lines_total << std::endl;
    EXPECT_EQ(rows_equal, rows_total);
    EXPECT_EQ(lines_equal, lines_total);
}

} // namespace
