// SPDX-License-Identifier: GPL-2.0-or-later
//
// restore-runtime command body: Go-recorded golden rows
// (cpp/tests/goldens/restore_runtime_go.json, recorded by
// cpp/tests/restore_runtime/record_go.py) against the C++ dispatch, command
// body, persisted marker and audit record.

#include "core/json_go.hpp"
#include "core/project.hpp"
#include "tests/support.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <string>
#include <vector>

#ifndef WS_CONTROL
#error "WS_CONTROL"
#endif
#ifndef WS_GOLDENS
#error "WS_GOLDENS"
#endif

namespace {

struct CaptureResult {
    int code = 0;
    std::string out;
    std::string err;
};

CaptureResult run_capture(const std::string &program, const std::vector<std::string> &args,
                          const std::vector<std::pair<std::string, std::string>> &env_add,
                          const std::string &cwd, const std::string &tmp, const std::string &tag) {
    CaptureResult result;
    const std::string out_path = tmp + "/" + tag + ".out";
    const std::string err_path = tmp + "/" + tag + ".err";
    const int ofd = ::open(out_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    const int efd = ::open(err_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (ofd < 0 || efd < 0) {
        result.code = 127;
        return result;
    }
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        (void)ws::test::set_parent_death_signal(SIGKILL);
        if (::getppid() != parent) ::_exit(127);
        ::dup2(ofd, STDOUT_FILENO);
        ::dup2(efd, STDERR_FILENO);
        ::close(ofd);
        ::close(efd);
        for (const auto &[key, value] : env_add) ::setenv(key.c_str(), value.c_str(), 1);
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) ::_exit(127);
        std::vector<char *> argv;
        argv.push_back(const_cast<char *>(program.c_str()));
        for (const std::string &arg : args) argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        ::execvp(program.c_str(), argv.data());
        ::_exit(127);
    }
    ::close(ofd);
    ::close(efd);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    result.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    result.out = ws::test::read_file(out_path);
    result.err = ws::test::read_file(err_path);
    return result;
}

struct ServeProcess {
    pid_t pid = -1;
    ~ServeProcess() { stop(); }

    bool start(const std::string &binary, const std::string &config, const std::string &cwd,
               const std::string &log_path) {
        const int fd = ::open(log_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        const pid_t parent = ::getpid();
        pid = ::fork();
        if (pid == 0) {
            (void)ws::test::set_parent_death_signal(SIGKILL);
            if (::getppid() != parent) ::_exit(127);
            ::dup2(fd, STDOUT_FILENO);
            ::dup2(fd, STDERR_FILENO);
            ::close(fd);
            if (::chdir(cwd.c_str()) != 0) ::_exit(127);
            std::vector<char *> argv{const_cast<char *>(binary.c_str()), const_cast<char *>("serve"),
                                     const_cast<char *>("-config"), const_cast<char *>(config.c_str()), nullptr};
            ::execv(binary.c_str(), argv.data());
            ::_exit(127);
        }
        ::close(fd);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            if (ws::test::read_file(log_path).find("msg=serving") != std::string::npos) return true;
            int status = 0;
            const pid_t observed = ::waitpid(pid, &status, WNOHANG);
            if (observed == pid) {
                pid = -1;
                return false;
            }
            ::usleep(1000);
        }
        return false;
    }

    void stop() {
        if (pid <= 0) return;
        ::kill(pid, SIGTERM);
        int status = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (::waitpid(pid, &status, WNOHANG) == 0 && std::chrono::steady_clock::now() < deadline) {
            ::usleep(1000);
        }
        if (::waitpid(pid, &status, WNOHANG) == 0) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
        }
        pid = -1;
    }
};

void replace_all(std::string &text, const std::string &from, const std::string &to) {
    if (from.empty()) return;
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
}

std::string norm_text(std::string text, const std::string &root, const std::string &binary) {
    replace_all(text, root, "<root>");
    replace_all(text, binary, "<self>");
    text = std::regex_replace(text, std::regex(R"re(time=\S+)re"), "time=<time>");
    text = std::regex_replace(text, std::regex(R"re("time":"[^"]*")re"), R"re("time":"<time>")re");
    text = std::regex_replace(text, std::regex(R"re(\b(request|invocation|pid)=[^ \n"]+)re"), "$1=<$1>");
    text = std::regex_replace(text, std::regex(R"re("(request|invocation)":"[^"]*")re"), R"re("$1":"<$1>")re");
    text = std::regex_replace(text, std::regex(R"re("pid":\d+)re"), R"re("pid":<pid>)re");
    text = std::regex_replace(text, std::regex(R"re(\b[0-9a-f]{40}\b)re"), "<oid>");
    return text;
}

std::string trim_newlines(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return text;
}

std::vector<std::string> split_lines(const std::string &text) {
    std::vector<std::string> lines;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t end = text.find('\n', at);
        const std::size_t stop = end == std::string::npos ? text.size() : end;
        if (stop > at) lines.push_back(text.substr(at, stop - at));
        if (end == std::string::npos) break;
        at = end + 1;
    }
    return lines;
}

std::string path_state(const std::string &path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) return "missing";
    if (S_ISLNK(st.st_mode)) return "symlink";
    char mode[16];
    if (S_ISDIR(st.st_mode)) {
        std::snprintf(mode, sizeof mode, "dir:%03o", st.st_mode & 07777);
        return mode;
    }
    if (S_ISREG(st.st_mode)) {
        std::snprintf(mode, sizeof mode, "file:%03o", st.st_mode & 07777);
        return mode;
    }
    return "other";
}

void write_text(const std::string &path, const std::string &text, mode_t mode = 0600) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
    file.close();
    ::chmod(path.c_str(), mode);
}

struct Scenario {
    bool seed = false;
    bool down = false;
    bool no_record = false;
    bool published = true;
    std::string kind = "git";
    std::string path = "missing";
    bool hold_lock = false;
    std::string cli;
};

Scenario scenario_of(const std::string &name) {
    if (name == "success-generation-present") return Scenario{true, false, false, true, "git", "present", false, ""};
    if (name == "success-generation-present-path-missing") return Scenario{true, false, false, true, "git", "missing", false, ""};
    if (name == "success-down") return Scenario{false, true, false, true, "git", "missing", false, ""};
    if (name == "failure-symlink-path") return Scenario{true, false, false, true, "git", "symlink", false, ""};
    if (name == "failure-unknown-kind") return Scenario{false, false, false, true, "bzr", "missing", false, ""};
    if (name == "failure-project-missing") return Scenario{false, false, true, true, "git", "missing", false, ""};
    if (name == "failure-no-published-ref") return Scenario{false, false, false, false, "git", "missing", false, ""};
    if (name == "failure-busy-up-lock") return Scenario{true, false, false, true, "git", "missing", true, ""};
    if (name == "refusal-no-project") return Scenario{false, false, false, true, "git", "missing", false, "no-project"};
    if (name == "refusal-positional") return Scenario{false, false, false, true, "git", "missing", false, "positional"};
    return {};
}

std::string config_json(const std::string &root) {
    using V = ws::json::Value;
    const auto str = [](const std::string &value) { return V::string(value); };
    return V::object({
                          {"root", str(root + "/backend")},
                          {"socket", str(root + "/socket/plugin.sock")},
                          {"state", str(root + "/state")},
                          {"view", str(root + "/view")},
                          {"projects", str(root + "/projects")},
                          {"log_file", str(root + "/log/audit.jsonl")},
                          {"control", str(root + "/control/control.sock")},
                          {"project_paths", V::strings({root + "/src"})},
                          {"lock_timeout_seconds", V::integer(1)},
                          {"sweep_timeout_seconds", V::integer(1)},
                          {"checkpoint_depth", V::integer(2)},
                          {"user_quota", str("off")},
                          {"maintenance_every", V::integer(1)},
                          {"publication_wait_seconds", V::integer(1)},
                          {"max_clients", V::integer(1)},
                          {"reap_interval_seconds", V::integer(1)},
                          {"request_timeout_seconds", V::integer(1)},
                          {"cleanup_timeout_seconds", V::integer(1)},
                          {"log_max_bytes", V::integer(4096)},
                          {"log_keep", V::integer(1)},
                      })
        .dump();
}

std::string make_repo(const std::string &root, const bool published, const std::string &work) {
    const std::string bare = root + "/projects/p.git";
    std::filesystem::create_directories(root + "/projects");
    if (run_capture("git", {"init", "-q", "--bare", bare}, {}, root, work, "git-init-bare").code != 0) return "";
    if (!published) return "";
    const std::string work_repo = root + "/workrepo";
    std::filesystem::create_directories(work_repo);
    const std::vector<std::pair<std::string, std::string>> env = {
        {"GIT_AUTHOR_NAME", "t"}, {"GIT_AUTHOR_EMAIL", "t@e"},
        {"GIT_COMMITTER_NAME", "t"}, {"GIT_COMMITTER_EMAIL", "t@e"},
        {"GIT_AUTHOR_DATE", "2020-01-01T00:00:00Z"}, {"GIT_COMMITTER_DATE", "2020-01-01T00:00:00Z"}};
    if (run_capture("git", {"init", "-q", work_repo}, env, root, work, "git-init-work").code != 0) return "";
    write_text(work_repo + "/hello", "hello\n", 0644);
    if (run_capture("git", {"-C", work_repo, "add", "hello"}, env, root, work, "git-add").code != 0) return "";
    if (run_capture("git", {"-C", work_repo, "-c", "user.name=t", "-c", "user.email=t@e", "commit", "-q", "-m", "seed"},
                    env, root, work, "git-commit")
            .code != 0) {
        return "";
    }
    const CaptureResult head = run_capture("git", {"-C", work_repo, "rev-parse", "HEAD"}, env, root, work, "git-head");
    const std::string tip = trim_newlines(head.out);
    if (run_capture("git", {"-C", bare, "fetch", "-q", "--no-tags", work_repo, "HEAD:refs/heads/published"}, env, root,
                    work, "git-fetch")
            .code != 0) {
        return "";
    }
    std::error_code ec;
    std::filesystem::remove_all(work_repo, ec);
    return tip;
}

struct Row {
    int exit = 0;
    std::string stdout_text;
    std::string stderr_text;
    std::vector<std::string> audit;
    std::string path;
    std::vector<std::string> path_entries;
    bool up_marker = false;
    bool restore_state = false;
    int snapshots = 0;
    std::vector<std::string> snapshot_entries;
    std::vector<std::string> leases;
};

Row build_row(const std::string &name, const std::string &root_path, const std::string &work) {
    Row row;
    const Scenario scenario = scenario_of(name);
    const std::string root = root_path;
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    if (!ws::test::make_socket_dir(root + "/socket")) {
        row.exit = -1;
        return row;
    }
    std::filesystem::create_directories(root + "/view");
    const std::string config = root + "/config.json";
    write_text(config, config_json(root) + "\n", 0600);
    const std::string target = root + "/src/p";
    ServeProcess serve;
    int lock_fd = -1;
    std::vector<std::string> restore_args{"restore-runtime", "-config", config};
    if (!scenario.cli.empty()) {
        if (scenario.cli == "positional") {
            restore_args.insert(restore_args.end(), {"-project", "p", "extra"});
        }
    } else {
        if (!serve.start(WS_CONTROL, config, root, root + "/serve.log")) {
            row.exit = -1;
            return row;
        }
        std::string tip;
        if (!scenario.no_record) {
            tip = make_repo(root, scenario.published, work);
            const std::string file = "version: 1\nproject: p\npath: " + root + "/src/p\n";
            write_text(root + "/projects/p.json", ws::project_state_bytes(file, 1, scenario.down, 0, scenario.kind), 0600);
        }
        if (scenario.seed) {
            const CaptureResult seeded = run_capture(
                WS_CONTROL, {"run", "-config", config, "-commit", "p.1.git-" + tip, "--", "/bin/true"}, {}, root, work,
                "seed-" + name);
            if (seeded.code != 0) {
                row.exit = -2;
                return row;
            }
        }
        if (scenario.path == "present") {
            std::filesystem::create_directories(target);
            ::chmod(target.c_str(), 0700);
        } else if (scenario.path == "symlink") {
            std::filesystem::create_directories(root + "/elsewhere");
            std::filesystem::create_directories(root + "/src");
            if (::symlink((root + "/elsewhere").c_str(), target.c_str()) != 0) {
                row.exit = -3;
                return row;
            }
        }
        if (scenario.hold_lock) {
            std::filesystem::create_directories(root + "/state/locks");
            lock_fd = ::open((root + "/state/locks/project-p.up.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            if (lock_fd >= 0) (void)::flock(lock_fd, LOCK_EX | LOCK_NB);
        }
        restore_args.insert(restore_args.end(), {"-project", "p"});
    }
    const CaptureResult result = run_capture(WS_CONTROL, restore_args, {}, root, work, "restore-" + name);
    if (lock_fd >= 0) {
        (void)::flock(lock_fd, LOCK_UN);
        ::close(lock_fd);
    }
    row.exit = result.code;
    row.stdout_text = norm_text(result.out, root, WS_CONTROL);
    row.stderr_text = norm_text(result.err, root, WS_CONTROL);
    const std::string audit_path = root + "/log/audit.jsonl";
    if (std::filesystem::exists(audit_path)) {
        for (const std::string &line : split_lines(ws::test::read_file(audit_path))) {
            if (line.find("\"op\":\"restore-runtime\"") != std::string::npos) {
                row.audit.push_back(norm_text(line, root, WS_CONTROL));
            }
        }
    }
    row.path = path_state(target);
    if (row.path.starts_with("dir:") && std::filesystem::is_directory(target)) {
        for (const auto &entry : std::filesystem::directory_iterator(target)) {
            row.path_entries.push_back(entry.path().filename().string());
        }
        std::sort(row.path_entries.begin(), row.path_entries.end());
    }
    row.up_marker = std::filesystem::exists(root + "/state/runtime/p.up.json");
    row.restore_state = std::filesystem::exists(root + "/state/restore/p.json");
    const std::string snaps_dir = root + "/backend/snapshots";
    if (std::filesystem::is_directory(snaps_dir)) {
        for (const auto &entry : std::filesystem::directory_iterator(snaps_dir)) {
            if (!entry.is_directory()) continue;
            ++row.snapshots;
            const std::string fs = entry.path().string() + "/fs";
            if (std::filesystem::is_directory(fs)) {
                for (const auto &item : std::filesystem::directory_iterator(fs)) {
                    row.snapshot_entries.push_back(item.path().filename().string());
                }
            }
        }
        std::sort(row.snapshot_entries.begin(), row.snapshot_entries.end());
    }
    const std::string lease_dir = root + "/state/leases";
    if (std::filesystem::is_directory(lease_dir)) {
        for (const auto &entry : std::filesystem::directory_iterator(lease_dir)) {
            row.leases.push_back(norm_text(entry.path().filename().string(), root, WS_CONTROL));
        }
        std::sort(row.leases.begin(), row.leases.end());
    }
    serve.stop();
    return row;
}

Row row_from_json(const ws::json::Value &row) {
    Row out;
    if (const auto *v = row.field("exit")) out.exit = static_cast<int>(v->integer());
    if (const auto *v = row.field("stdout")) out.stdout_text = v->str();
    if (const auto *v = row.field("stderr")) out.stderr_text = v->str();
    if (const auto *v = row.field("audit"); v != nullptr && v->is_array()) {
        for (const auto &item : v->array()) out.audit.push_back(item.str());
    }
    if (const auto *v = row.field("path")) out.path = v->str();
    if (const auto *v = row.field("path_entries"); v != nullptr && v->is_array()) {
        for (const auto &item : v->array()) out.path_entries.push_back(item.str());
    }
    if (const auto *v = row.field("up_marker")) out.up_marker = v->boolean();
    if (const auto *v = row.field("restore_state")) out.restore_state = v->boolean();
    if (const auto *v = row.field("snapshots")) out.snapshots = static_cast<int>(v->integer());
    if (const auto *v = row.field("snapshot_entries"); v != nullptr && v->is_array()) {
        for (const auto &item : v->array()) out.snapshot_entries.push_back(item.str());
    }
    if (const auto *v = row.field("leases"); v != nullptr && v->is_array()) {
        for (const auto &item : v->array()) out.leases.push_back(item.str());
    }
    return out;
}

bool namespaces_available(const ws::test::TempDir &dir) {
    const CaptureResult probe = run_capture("/usr/bin/unshare", {"-Ur", "-m", "-p", "--fork", "/bin/true"}, {},
                                            dir.path(), dir.path(), "unshare-probe");
    return probe.code == 0;
}

} // namespace

TEST(RestoreRuntime, CommandRowsMatchGoGolden) {
    const auto golden = ws::json::parse(ws::test::read_file(std::string(WS_GOLDENS) + "/restore_runtime_go.json"));
    ASSERT_TRUE(golden && golden->is_array());
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    if (!namespaces_available(dir)) GTEST_SKIP() << "user/mount/PID namespaces unavailable";
    int rows_equal = 0, rows_total = 0;
    int fixture_index = 0;
    for (const ws::json::Value &row : golden->array()) {
        ASSERT_TRUE(row.is_object());
        const auto *name = row.field("name");
        ASSERT_NE(name, nullptr);
        SCOPED_TRACE(name->str());
        const Row want = row_from_json(row);
        const Row got = build_row(name->str(), dir.path() + "/r" + std::to_string(fixture_index++), dir.path());
        EXPECT_EQ(got.exit, want.exit);
        EXPECT_EQ(got.stdout_text, want.stdout_text);
        EXPECT_EQ(got.stderr_text, want.stderr_text);
        EXPECT_EQ(got.audit, want.audit);
        EXPECT_EQ(got.path, want.path);
        EXPECT_EQ(got.path_entries, want.path_entries);
        EXPECT_EQ(got.up_marker, want.up_marker);
        EXPECT_EQ(got.restore_state, want.restore_state);
        EXPECT_EQ(got.snapshots, want.snapshots);
        EXPECT_EQ(got.snapshot_entries, want.snapshot_entries);
        EXPECT_EQ(got.leases, want.leases);
        ++rows_total;
        if (got.exit == want.exit && got.stdout_text == want.stdout_text && got.stderr_text == want.stderr_text &&
            got.audit == want.audit && got.path == want.path && got.path_entries == want.path_entries &&
            got.up_marker == want.up_marker && got.restore_state == want.restore_state &&
            got.snapshots == want.snapshots && got.snapshot_entries == want.snapshot_entries &&
            got.leases == want.leases) {
            ++rows_equal;
        }
    }
    ASSERT_GT(rows_total, 0);
    std::cout << "restore-runtime rows=" << rows_equal << "/" << rows_total << std::endl;
    EXPECT_EQ(rows_equal, rows_total);
}
