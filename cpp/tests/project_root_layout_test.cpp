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
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifndef WS_CONTROL
#error "WS_CONTROL"
#endif
#ifndef WS_GOLDENS
#error "WS_GOLDENS"
#endif
#ifndef WS_FUSE_BIN
#error "WS_FUSE_BIN"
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

bool setup_fork_fixtures(const ws::json::Value &mounts, std::string &error) {
    if (!mounts.is_array()) return true;
    for (const ws::json::Value &mount : mounts.array()) {
        if (!mount.is_object()) continue;
        const auto *type = mount.field("Type");
        if (type == nullptr || type->kind() != ws::json::Value::Kind::String ||
            type->str() != "fuse-overlayfs-fork") {
            continue;
        }
        const auto *options = mount.field("Options");
        if (options == nullptr || !options->is_array()) continue;
        for (const ws::json::Value &option : options->array()) {
            const std::string text = option.str();
            const std::size_t eq = text.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = text.substr(0, eq);
            if (key != "lowerdir" && key != "upperdir" && key != "workdir") continue;
            const std::string value = text.substr(eq + 1);
            for (std::size_t at = 0;;) {
                const std::size_t colon = value.find(':', at);
                const std::size_t stop = colon == std::string::npos ? value.size() : colon;
                const std::string dir = value.substr(at, stop - at);
                if (!dir.starts_with("/dev/shm/isolation-golden/")) {
                    error = "fork fixture " + dir + " is not under the fixture root";
                    return false;
                }
                std::error_code ec;
                std::filesystem::remove_all(dir, ec);
                std::filesystem::create_directories(dir, ec);
                if (ec) {
                    error = "create " + dir + ": " + ec.message();
                    return false;
                }
                if (::chmod(dir.c_str(), 0755) != 0) {
                    error = "chmod " + dir + ": " + std::strerror(errno);
                    return false;
                }
                if (key == "lowerdir") {
                    const std::string hello = dir + "/hello";
                    std::ofstream file(hello);
                    if (!file) {
                        error = "create " + hello;
                        return false;
                    }
                    file << "from-lower\n";
                    file.close();
                    if (::chmod(hello.c_str(), 0644) != 0) {
                        error = "chmod " + hello + ": " + std::strerror(errno);
                        return false;
                    }
                }
                if (colon == std::string::npos) break;
                at = colon + 1;
            }
        }
    }
    return true;
}

int run_layout_worker(const char *bin, const std::string &script, const std::string &mounts,
                      const std::string &payload, const std::string &target,
                      const std::vector<std::string> &probe_args, const std::string &log) {
    std::vector<std::string> args{"-w", "/usr/bin/unshare", "-Ur", "-m", "-p", "--fork", bin,
                                  "mount-worker", target, mounts, payload,
                                  "/bin/sh", "-c", script, "sh"};
    args.insert(args.end(), probe_args.begin(), probe_args.end());
    // The golden's modes are the worker's mkdir and open modes under the
    // recorder's umask, 0077; Go and the port both leave the umask alone here.
    const mode_t caller = ::umask(0077);
    ws::test::Exec child("/usr/bin/setsid", args, {}, ws::test::ExecEnv::Inherit, log);
    ::umask(caller);
    return child.wait();
}

TEST(Isolation, RootLayoutMatchesGoGolden) {
    const auto golden = ws::json::parse(ws::test::read_file(std::string(WS_GOLDENS) + "/isolation_go.json"));
    ASSERT_TRUE(golden && golden->is_array());
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    if (!namespaces_available(dir)) GTEST_SKIP() << "user/mount/PID namespaces unavailable";
    // The golden's worker binary was 0700.
    const std::string worker = dir("workspaced");
    ASSERT_TRUE(ws::test::private_program_copy(WS_CONTROL, worker));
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
        std::string script_name = "root_layout_probe.sh";
        if (const auto *script_field = row.field("probe_script");
            script_field != nullptr && script_field->kind() == ws::json::Value::Kind::String) {
            script_name = script_field->str();
        }
        const std::string script = ws::test::read_file(std::string(WS_GOLDENS) + "/" + script_name);
        ASSERT_FALSE(script.empty()) << script_name;
        std::string mounts = "[]";
        if (const auto *mounts_field = row.field("mounts"); mounts_field != nullptr) {
            mounts = mounts_field->dump();
            const std::string placeholder = "@FUSE_BIN@";
            for (std::size_t at = mounts.find(placeholder); at != std::string::npos;
                 at = mounts.find(placeholder, at + std::strlen(WS_FUSE_BIN))) {
                mounts.replace(at, placeholder.size(), WS_FUSE_BIN);
            }
            const auto parsed_mounts = ws::json::parse(mounts);
            ASSERT_TRUE(parsed_mounts.has_value()) << mounts;
            ASSERT_TRUE(setup_fork_fixtures(*parsed_mounts, error)) << error;
        }
        const std::string log = dir(name->str() + ".log");
        const int code = run_layout_worker(worker.c_str(), script, mounts, payload->dump(), target, probe_args, log);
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

namespace {

std::string normalize_wait(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (text.starts_with("time=")) {
        const std::string rest = text.substr(5);
        const std::size_t space = rest.find(' ');
        if (space != std::string::npos) text = rest.substr(space);
    }
    const std::string marker = "is pid ";
    const std::size_t at = text.find(marker);
    if (at != std::string::npos) {
        const std::size_t start = at + marker.size();
        std::size_t end = start;
        while (end < text.size() && text[end] >= '0' && text[end] <= '9') ++end;
        if (end > start && end < text.size() && text[end] == ',') text.replace(start, end - start, "<pid>");
    }
    return text;
}

int run_wait(const std::string &log, const bool in_namespace, const std::vector<std::string> &wait_args) {
    std::vector<std::string> args{"-w"};
    if (in_namespace) {
        args.insert(args.end(), {"/usr/bin/unshare", "-Ur", "-m", "-p", "--fork"});
    }
    args.push_back(WS_CONTROL);
    args.push_back("mount-worker-wait");
    args.insert(args.end(), wait_args.begin(), wait_args.end());
    ws::test::Exec child("/usr/bin/setsid", args, {}, ws::test::ExecEnv::Inherit, log);
    return child.wait();
}

} // namespace

TEST(Isolation, WaitRefusalsMatchGoGolden) {
    const auto golden = ws::json::parse(ws::test::read_file(std::string(WS_GOLDENS) + "/isolation_go.json"));
    ASSERT_TRUE(golden && golden->is_array());
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    bool needs_namespace = false;
    for (const ws::json::Value &row : golden->array()) {
        const auto *wait = row.field("wait");
        if (wait != nullptr && wait->field("namespace") != nullptr && wait->field("namespace")->boolean()) {
            needs_namespace = true;
        }
    }
    if (needs_namespace && !namespaces_available(dir)) {
        GTEST_SKIP() << "user/mount/PID namespaces unavailable";
    }
    int rows_equal = 0, rows_total = 0;
    for (const ws::json::Value &row : golden->array()) {
        ASSERT_TRUE(row.is_object());
        const auto *name = row.field("name");
        const auto *wait = row.field("wait");
        if (name == nullptr || wait == nullptr || !wait->is_object()) continue;
        SCOPED_TRACE(name->str());
        const auto *args_value = wait->field("args");
        ASSERT_NE(args_value, nullptr);
        ASSERT_TRUE(args_value->is_array());
        std::vector<std::string> wait_args;
        for (const ws::json::Value &arg : args_value->array()) wait_args.push_back(arg.str());
        const auto *space_value = wait->field("namespace");
        const bool in_namespace = space_value != nullptr && space_value->boolean();
        const auto *want_exit = wait->field("exit");
        const auto *want_error = wait->field("error");
        ASSERT_NE(want_exit, nullptr);
        ASSERT_NE(want_error, nullptr);
        const std::string log = dir(name->str() + ".log");
        const int code = run_wait(log, in_namespace, wait_args);
        const std::string got = normalize_wait(ws::test::read_file(log));
        EXPECT_EQ(code, static_cast<int>(want_exit->integer())) << got;
        EXPECT_EQ(got, want_error->str());
        ++rows_total;
        if (code == static_cast<int>(want_exit->integer()) && got == want_error->str()) ++rows_equal;
    }
    ASSERT_GT(rows_total, 0);
    std::cout << "isolation wait-refusal rows=" << rows_equal << "/" << rows_total << std::endl;
    EXPECT_EQ(rows_equal, rows_total);
}

namespace {

bool write_fixture_file(const std::string &path, const std::string &body, const mode_t mode, std::string &error) {
    std::ofstream file(path);
    if (!file) {
        error = "create " + path;
        return false;
    }
    file << body;
    file.close();
    if (::chmod(path.c_str(), mode) != 0) {
        error = "chmod " + path + ": " + std::strerror(errno);
        return false;
    }
    return true;
}

bool setup_worker_fixture(const std::string &setup, std::string &error) {
    const std::string root = "/dev/shm/isolation-golden/err";
    (void)::chmod(root.c_str(), 0755);
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    if (ec) {
        error = "create " + root + ": " + ec.message();
        return false;
    }
    if (::chmod(root.c_str(), 0755) != 0) {
        error = "chmod " + root;
        return false;
    }
    const auto mk = [&](const std::string &path) {
        std::filesystem::create_directories(path, ec);
        ::chmod(path.c_str(), 0755);
    };
    if (setup.empty() || setup == "none") return true;
    if (setup == "file") return write_fixture_file(root + "/file", "x", 0644, error);
    mk(root + "/empty");
    if (setup == "empty" || setup == "missing") return true;
    if (setup == "symlink") {
        mk(root + "/target");
        if (::symlink((root + "/target").c_str(), (root + "/link").c_str()) != 0) {
            error = "symlink link: " + std::string(std::strerror(errno));
            return false;
        }
        return true;
    }
    if (setup == "nonempty") {
        mk(root + "/nonempty");
        return write_fixture_file(root + "/nonempty/x", "x", 0644, error);
    }
    if (setup == "expose-symlink") {
        mk(root + "/expose-real");
        if (::symlink((root + "/expose-real").c_str(), (root + "/expose-link").c_str()) != 0) {
            error = "symlink expose-link: " + std::string(std::strerror(errno));
            return false;
        }
        return true;
    }
    if (setup == "expose-file") return write_fixture_file(root + "/expose-file", "x", 0644, error);
    if (setup == "covered-file") {
        mk(root + "/covered");
        return write_fixture_file(root + "/covered/file", "x", 0644, error);
    }
    if (setup == "fork" || setup == "fork-fail-script" || setup == "fork-fail-signal") {
        mk(root + "/view");
        mk(root + "/lower");
        mk(root + "/upper");
        mk(root + "/work");
        if (!write_fixture_file(root + "/lower/hello", "from-lower\n", 0644, error)) return false;
        if (setup == "fork-fail-script") return write_fixture_file(root + "/forkfail", "#!/bin/sh\nexit 3\n", 0755, error);
        if (setup == "fork-fail-signal") return write_fixture_file(root + "/forksig", "#!/bin/sh\nkill -TERM $$\n", 0755, error);
        return true;
    }
    error = "unknown worker fixture setup " + setup;
    return false;
}

} // namespace

TEST(Isolation, MountWorkerRefusalsMatchGoGolden) {
    const auto golden = ws::json::parse(ws::test::read_file(std::string(WS_GOLDENS) + "/isolation_go.json"));
    ASSERT_TRUE(golden && golden->is_array());
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    bool needs_namespace = false;
    for (const ws::json::Value &row : golden->array()) {
        const auto *worker = row.field("worker");
        if (worker != nullptr && worker->field("namespace") != nullptr && worker->field("namespace")->boolean()) {
            needs_namespace = true;
        }
    }
    if (needs_namespace && !namespaces_available(dir)) {
        GTEST_SKIP() << "user/mount/PID namespaces unavailable";
    }
    int rows_equal = 0, rows_total = 0;
    for (const ws::json::Value &row : golden->array()) {
        ASSERT_TRUE(row.is_object());
        const auto *name = row.field("name");
        const auto *worker = row.field("worker");
        if (name == nullptr || worker == nullptr || !worker->is_object()) continue;
        SCOPED_TRACE(name->str());
        const auto *args_value = worker->field("args");
        ASSERT_NE(args_value, nullptr);
        ASSERT_TRUE(args_value->is_array());
        const auto *space_value = worker->field("namespace");
        const bool in_namespace = space_value != nullptr && space_value->boolean();
        const auto *setup_value = worker->field("setup");
        const std::string setup =
            setup_value != nullptr && setup_value->kind() == ws::json::Value::Kind::String ? setup_value->str() : "";
        const auto *want_exit = worker->field("exit");
        const auto *want_error = worker->field("error");
        ASSERT_NE(want_exit, nullptr);
        ASSERT_NE(want_error, nullptr);
        std::string error;
        ASSERT_TRUE(setup_worker_fixture(setup, error)) << error;
        std::vector<std::string> args{"-w"};
        if (in_namespace) args.insert(args.end(), {"/usr/bin/unshare", "-Ur", "-m", "-p", "--fork"});
        args.push_back(WS_CONTROL);
        const std::string placeholder = "@FUSE_BIN@";
        for (const ws::json::Value &arg : args_value->array()) {
            std::string text = arg.str();
            for (std::size_t at = text.find(placeholder); at != std::string::npos;
                 at = text.find(placeholder, at + std::strlen(WS_FUSE_BIN))) {
                text.replace(at, placeholder.size(), WS_FUSE_BIN);
            }
            args.push_back(text);
        }
        const std::string log = dir(name->str() + ".log");
        ws::test::Exec child("/usr/bin/setsid", args, {}, ws::test::ExecEnv::Inherit, log);
        const int code = child.wait();
        const std::string got = normalize_wait(ws::test::read_file(log));
        const int expected_exit = static_cast<int>(want_exit->integer());
        EXPECT_EQ(code, expected_exit) << got;
        EXPECT_EQ(got, want_error->str());
        ++rows_total;
        if (code == expected_exit && got == want_error->str()) ++rows_equal;
    }
    ASSERT_GT(rows_total, 0);
    std::cout << "isolation worker-refusal rows=" << rows_equal << "/" << rows_total << std::endl;
    EXPECT_EQ(rows_equal, rows_total);
}

} // namespace
