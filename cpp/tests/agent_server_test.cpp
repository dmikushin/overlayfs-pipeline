// SPDX-License-Identifier: GPL-2.0-or-later
//
// The C++ daemon's folder agent channel against the Go daemon (folder_agent.go
// listener and the simplest request, `agent status`). Both daemons run on the
// same fixture and the Go workspace client binary drives each one; stdout,
// stderr, exit status, audit.jsonl, audit-argv.jsonl and the folder's
// .requests file are compared after the volatile values are normalized.
//
// Host-only cases, named and not emulated here: connecting as a folder owner
// whose uid differs from the daemon's (ACL); the real systemd user-manager
// unit state (this fixture puts a fake systemd-run first on PATH); setfacl
// absent or failing on a filesystem without ACLs; periodic sync, channel
// reopen after the socket is removed, and close on folder release/create.

#include "core/json_go.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <regex>
#include <string>
#include <vector>

#ifndef WS_CONTROL
#error "WS_CONTROL must name the C++ workspaced binary"
#endif
#ifndef WS_REPO
#error "WS_REPO must name the source checkout"
#endif
#ifndef WS_FUSE_BIN
#error "WS_FUSE_BIN must name the fork binary"
#endif

namespace {

using namespace std::chrono_literals;
using ws::json::Value;

pid_t run_process(const std::vector<std::string> &words, const std::vector<std::string> &env,
                  const std::vector<std::pair<int, std::string>> &redirect = {}, const std::string &cwd = "") {
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() == 1) {
            ::_exit(1);
        }
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
            ::_exit(127);
        }
        for (const auto &[fd, path] : redirect) {
            const int flags = fd == 0 ? O_RDONLY : (O_CREAT | O_TRUNC | O_WRONLY);
            const int file = ::open(path.c_str(), flags | O_CLOEXEC, 0644);
            if (file < 0) {
                ::_exit(127);
            }
            ::dup2(file, fd);
            if (file > 2) {
                ::close(file);
            }
        }
        std::vector<char *> argv;
        for (const std::string &w : words) {
            argv.push_back(const_cast<char *>(w.c_str()));
        }
        argv.push_back(nullptr);
        std::vector<char *> envp;
        for (const std::string &e : env) {
            envp.push_back(const_cast<char *>(e.c_str()));
        }
        envp.push_back(nullptr);
        ::execve(argv[0], argv.data(), envp.data());
        ::_exit(127);
    }
    return pid;
}

int wait_code(pid_t pid, std::chrono::milliseconds time) {
    const auto deadline = std::chrono::steady_clock::now() + time;
    for (;;) {
        int status = 0;
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid) {
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, nullptr, 0);
            return -1;
        }
        ::usleep(10000);
    }
}

void stop_process(pid_t pid) {
    if (pid <= 0) {
        return;
    }
    ::kill(pid, SIGTERM);
    if (wait_code(pid, 2000ms) < 0) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
    }
}

bool go_build(const std::string &target, const std::string &bin, const std::string &log) {
    std::vector<std::string> env = {"GO111MODULE=on"};
    for (const char *key : {"PATH", "HOME", "GOCACHE", "GOPATH", "GOROOT", "GOPROXY", "GOSUMDB"}) {
        if (const char *value = std::getenv(key); value != nullptr && value[0] != '\0') {
            env.push_back(std::string(key) + "=" + value);
        }
    }
    const pid_t pid = run_process({"/usr/bin/go", "build", "-tags", "testhooks", "-o", bin, target}, env,
                                  {{STDOUT_FILENO, log}, {STDERR_FILENO, log}}, WS_REPO);
    if (wait_code(pid, 300000ms) != 0) {
        ADD_FAILURE() << "go build " << target << " failed:\n" << ws::test::read_file(log);
        return false;
    }
    return true;
}

std::string base_env(const std::string &scripts) {
    const char *path = std::getenv("PATH");
    return std::string("PATH=") + scripts + ":" + (path != nullptr ? path : "/usr/bin:/bin");
}

void write_file(const std::string &path, const std::string &body) {
    std::ofstream out(path, std::ios::binary);
    out << body;
}

std::string make_dir(const std::string &path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return ec ? std::string() : path;
}

std::string replace_all(std::string text, const std::string &from, const std::string &to) {
    if (from.empty()) {
        return text;
    }
    for (std::size_t at = 0; (at = text.find(from, at)) != std::string::npos;) {
        text.replace(at, from.size(), to);
        at += to.size();
    }
    return text;
}

std::string tail_from(const std::string &data, std::size_t from) {
    return from < data.size() ? data.substr(from) : std::string();
}

// The daemon's records about the agent channel and the requests it forwarded;
// the daemon's own maintenance and stop records (which the control audit test
// also leaves out) are not part of this comparison.
std::vector<std::string> lifecycle_audit_lines(const std::string &data) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < data.size()) {
        std::size_t end = data.find('\n', at);
        if (end == std::string::npos) end = data.size();
        const std::string line = data.substr(at, end - at);
        if (line.find("\"msg\":\"agent channel open\"") != std::string::npos ||
            line.find("\"msg\":\"agent channel closed: the folder is gone\"") != std::string::npos ||
            line.find("\"msg\":\"agent channel not opened; retried at the next sync\"") != std::string::npos ||
            line.find("\"msg\":\"agent channel accept failed; the channel is reopened at the next sync\"") !=
                std::string::npos) {
            out.push_back(line);
        }
        at = end + 1;
    }
    return out;
}

std::vector<std::string> agent_audit_lines(const std::string &data) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < data.size()) {
        std::size_t end = data.find('\n', at);
        if (end == std::string::npos) end = data.size();
        const std::string line = data.substr(at, end - at);
        if (line.find("\"msg\":\"agent request") != std::string::npos ||
            line.find("\"msg\":\"client request") != std::string::npos) {
            out.push_back(line);
        }
        at = end + 1;
    }
    return out;
}

bool clock_value(std::string_view value) {
    if (value.size() < 21 || value.front() != '"' || value.back() != '"') {
        return false;
    }
    const std::string_view body = value.substr(1, value.size() - 2);
    if (body.find('T') != 10) {
        return false;
    }
    for (std::size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (i == 4 || i == 7) {
            if (c != '-') return false;
        } else if (i == 10) {
            if (c != 'T') return false;
        } else if (i == 13 || i == 16) {
            if (c != ':') return false;
        } else if (c < '0' || c > '9') {
            if (c != '.' && c != '+' && c != '-' && c != ':' && c != 'Z') return false;
        }
    }
    return true;
}

bool hex_id(std::string_view value) {
    if (value.size() != 14 || value.front() != '"' || value.back() != '"') {
        return false;
    }
    for (std::size_t i = 1; i < 13; ++i) {
        const char c = value[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

bool json_int(std::string_view value) {
    if (value.empty()) {
        return false;
    }
    for (std::size_t i = value[0] == '-' ? 1 : 0; i < value.size(); ++i) {
        if (value[i] < '0' || value[i] > '9') return false;
    }
    return value.size() > (value[0] == '-' ? 1u : 0u);
}

std::string normalize_audit(const std::string &data) {
    static const std::vector<std::pair<std::string, std::string>> keys = {
        {"time", "clock"},       {"pid", "pid"},      {"invocation", "short_id"},
        {"request", "short_id"}, {"ref", "short_id"}, {"child", "pid"},
        {"peer_pid", "pid"},     {"daemon_pid", "pid"}};
    std::string out;
    out.reserve(data.size());
    for (std::size_t i = 0; i < data.size();) {
        if (data[i] != '"') {
            out.push_back(data[i]);
            ++i;
            continue;
        }
        std::size_t j = i + 1;
        while (j < data.size() && data[j] != '"') {
            j += data[j] == '\\' ? 2 : 1;
        }
        if (j >= data.size()) {
            out.append(data, i);
            break;
        }
        const std::string key = data.substr(i + 1, j - i - 1);
        std::size_t k = j + 1;
        if (k >= data.size() || data[k] != ':') {
            out.append(data, i, j - i + 1);
            i = j + 1;
            continue;
        }
        ++k;
        std::string kind;
        for (const auto &[name, how] : keys) {
            if (name == key) kind = how;
        }
        if (kind.empty() || k >= data.size()) {
            out.append(data, i, j - i + 1);
            i = j + 1;
            continue;
        }
        std::size_t vend = k;
        if (data[k] == '"') {
            vend = k + 1;
            while (vend < data.size() && data[vend] != '"') {
                vend += data[vend] == '\\' ? 2 : 1;
            }
            vend = std::min(vend + 1, data.size());
        } else {
            while (vend < data.size() && data[vend] != ',' && data[vend] != '}') {
                ++vend;
            }
        }
        const std::string_view value(data.data() + k, vend - k);
        std::string repl;
        if (kind == "clock" && clock_value(value)) {
            repl = "\"<volatile:clock>\"";
        } else if (kind == "pid" && json_int(value)) {
            repl = "0";
        } else if (kind == "short_id" && hex_id(value)) {
            repl = "\"<volatile:short_id>\"";
        }
        if (repl.empty()) {
            out.append(data, i, j - i + 1);
            i = j + 1;
            continue;
        }
        out.append(data, i, k - i);
        out += repl;
        i = vend;
    }
    return out;
}

bool word_char(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

std::string mask_daemon_pid(std::string text) {
    static const std::string needle = "daemon pid ";
    for (std::size_t at = 0; (at = text.find(needle, at)) != std::string::npos;) {
        const std::size_t begin = at + needle.size();
        std::size_t end = begin;
        while (end < text.size() && text[end] >= '0' && text[end] <= '9') {
            ++end;
        }
        if (end > begin) {
            text.replace(begin, end - begin, "<pid>");
            at = begin + 5;
        } else {
            at = begin;
        }
    }
    return text;
}

std::string mask_request_ids(std::string text) {
    const auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const bool start_boundary = i == 0 || !word_char(text[i - 1]);
        if (start_boundary && i + 12 <= text.size()) {
            bool is_id = true;
            for (std::size_t k = 0; k < 12; ++k) {
                if (!hex(text[i + k])) {
                    is_id = false;
                    break;
                }
            }
            const bool end_boundary = i + 12 == text.size() || !word_char(text[i + 12]);
            if (is_id && end_boundary) {
                out += "<request>";
                i += 12;
                continue;
            }
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

std::string mask_plain_field(std::string text, std::string_view prefix, std::string_view placeholder) {
    for (std::size_t at = 0; (at = text.find(prefix, at)) != std::string::npos;) {
        if (at > 0 && !std::isspace(static_cast<unsigned char>(text[at - 1]))) {
            at += prefix.size();
            continue;
        }
        const std::size_t begin = at + prefix.size();
        std::size_t end = begin;
        while (end < text.size() && !std::isspace(static_cast<unsigned char>(text[end]))) {
            ++end;
        }
        if (end > begin) {
            text.replace(begin, end - begin, placeholder);
            at = begin + placeholder.size();
        } else {
            at = begin;
        }
    }
    return text;
}

std::string mask_pid_numbers(std::string text) {
    static const std::string needle = "pid ";
    for (std::size_t at = 0; (at = text.find(needle, at)) != std::string::npos;) {
        const std::size_t begin = at + needle.size();
        std::size_t end = begin;
        while (end < text.size() && text[end] >= '0' && text[end] <= '9') ++end;
        if (end > begin) {
            text.replace(begin, end - begin, "<pid>");
            at = begin + 5;
        } else {
            at = begin;
        }
    }
    return text;
}

std::string mask_timestamps(std::string text) {
    const auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        if (i + 19 <= text.size() && is_digit(text[i]) && is_digit(text[i + 1]) && is_digit(text[i + 2]) &&
            is_digit(text[i + 3]) && text[i + 4] == '-' && is_digit(text[i + 5]) && is_digit(text[i + 6]) &&
            text[i + 7] == '-' && is_digit(text[i + 8]) && is_digit(text[i + 9]) && text[i + 10] == 'T' &&
            is_digit(text[i + 11]) && is_digit(text[i + 12]) && text[i + 13] == ':' && is_digit(text[i + 14]) &&
            is_digit(text[i + 15]) && text[i + 16] == ':' && is_digit(text[i + 17]) && is_digit(text[i + 18])) {
            std::size_t end = i + 19;
            if (end < text.size() && text[end] == '.') {
                std::size_t frac = end + 1;
                while (frac < text.size() && is_digit(text[frac])) ++frac;
                if (frac > end + 1) end = frac;
            }
            if (end < text.size() && text[end] == 'Z') {
                ++end;
            } else if (end + 6 <= text.size() && (text[end] == '+' || text[end] == '-') &&
                       is_digit(text[end + 1]) && is_digit(text[end + 2]) && text[end + 3] == ':' &&
                       is_digit(text[end + 4]) && is_digit(text[end + 5])) {
                end += 6;
            }
            out += "<time>";
            i = end;
            continue;
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

std::string normalize_output(std::string text, const std::string &root) {
    text = replace_all(std::move(text), root, "<root>");
    text = mask_daemon_pid(std::move(text));
    text = mask_plain_field(std::move(text), "time=", "<time>");
    text = mask_plain_field(std::move(text), "pid=", "<pid>");
    text = mask_pid_numbers(std::move(text));
    text = mask_timestamps(std::move(text));
    return mask_request_ids(std::move(text));
}

std::string normalize_audit_for(std::string text, const std::string &root) {
    text = replace_all(std::move(text), root, "<root>");
    text = mask_daemon_pid(std::move(text));
    return mask_request_ids(normalize_audit(text));
}

struct RunResult {
    int code = -1;
    std::string out;
    std::string err;
};

RunResult run_client(const std::string &client, const std::vector<std::string> &args, const std::string &cwd,
                     const std::string &scripts, const std::string &socket, const std::string &out_dir,
                     const std::string &tag, const std::string &control_socket = "/never-used") {
    const std::string out_path = out_dir + "/" + tag + ".out";
    const std::string err_path = out_dir + "/" + tag + ".err";
    ::unlink(out_path.c_str());
    ::unlink(err_path.c_str());
    std::vector<std::string> env = {base_env(scripts), std::string("HOME=") + (std::getenv("HOME") ? std::getenv("HOME") : ""),
                                    "BUILD_SNAPSHOTTER_CONTROL=" + control_socket, "BUILD_SNAPSHOTTER_AGENT=" + socket};
    std::vector<std::string> words{client};
    words.insert(words.end(), args.begin(), args.end());
    const pid_t pid = run_process(words, env,
                                  {{0, "/dev/null"}, {STDOUT_FILENO, out_path}, {STDERR_FILENO, err_path}}, cwd);
    RunResult result;
    result.code = wait_code(pid, 30000ms);
    result.out = ws::test::read_file(out_path);
    result.err = ws::test::read_file(err_path);
    return result;
}

std::size_t file_size_of(const std::string &path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 ? static_cast<std::size_t>(st.st_size) : 0;
}

void write_record(const std::string &root, const std::string &id, int64_t owner_uid, bool with_trash,
                  int64_t max_upper_bytes = 4096, const std::string &repo_parent_override = "", bool lost = false) {
    const std::string parent = root + "/folders/" + id;
    make_dir(parent);
    const std::string store = root + "/store/" + id;
    make_dir(store);
    make_dir(store + "/upper");
    if (with_trash) {
        make_dir(store + "/trash/1-1");
        write_file(store + "/trash/1-1/old.txt", "old\n");
        make_dir(store + "/trash/2-1/dir");
        write_file(store + "/trash/2-1/a.txt", "z");
        write_file(store + "/trash/2-1/dir/file.txt", "abc");
    }
    const std::string repo_parent =
        repo_parent_override.empty() ? root + "/projects/p/folders" : repo_parent_override;
    const std::string repo = repo_parent + "/" + id + ".git";
    const std::string canonical = root + "/projects/p";
    const Value git = Value::object({
        {"base", Value::string("")},
        {"gen_commit", Value::string("")},
        {"head", Value::string("")},
        {"sent_objects", Value::string("")},
        {"repo", Value::string(repo)},
        {"repo_parent", Value::string(repo_parent)},
        {"repo_mount", Value::string(repo)},
        {"empty_hooks", Value::string(canonical + "/hooks")},
        {"canonical", Value::string(canonical)},
        {"rechains", Value::integer(0)},
    });
    std::vector<std::pair<std::string, Value>> record_fields{
        {"id", Value::string(id)},
        {"project", Value::string("p")},
        {"owner_uid", Value::integer(owner_uid)},
        {"owner_gid", Value::integer(static_cast<int64_t>(::getegid()))},
        {"kind", Value::string("git")},
        {"generation", Value::string("")},
        {"lowers", Value::array({})},
        {"view", Value::string("")},
        {"views", Value::integer(0)},
        {"mount", Value::string(parent + "/tree")},
        {"parent", Value::string(parent)},
        {"path_in_container", Value::string("/work/" + id)},
        {"store", Value::string(store)},
        {"max_upper_bytes", Value::integer(max_upper_bytes)},
        {"trash_max_bytes", Value::integer(1024)},
        {"created", Value::string("2026-12-16T00:00:00Z")},
        {"pending", Value::object({{"op", Value::string("prepare")}})},
    };
    if (lost) {
        record_fields.emplace_back(
            "lost", Value::object({{"at", Value::string("2026-12-16T00:00:00Z")},
                                   {"reason", Value::string("test lost")},
                                   {"store", Value::string(store)}}));
    }
    record_fields.emplace_back("git", git);
    write_file(root + "/state/folders/" + id + ".json", Value::object(std::move(record_fields)).dump() + "\n");
}

std::string git_trim(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) {
        text.pop_back();
    }
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == '\n' || text[begin] == '\r' || text[begin] == ' ' || text[begin] == '\t')) {
        ++begin;
    }
    return text.substr(begin);
}

bool run_git_fixture(const std::vector<std::string> &args, const std::string &cwd, const std::string &stdin_path,
                     const std::string &log_path, std::string &out) {
    const char *path = std::getenv("PATH");
    const char *home = std::getenv("HOME");
    std::vector<std::string> env = {
        std::string("PATH=") + (path != nullptr ? path : "/usr/bin:/bin"),
        std::string("HOME=") + (home != nullptr ? home : ""),
        "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null", "GIT_CONFIG_NOSYSTEM=1",
        "GIT_AUTHOR_NAME=a", "GIT_AUTHOR_EMAIL=a@b", "GIT_COMMITTER_NAME=a", "GIT_COMMITTER_EMAIL=a@b",
        "GIT_AUTHOR_DATE=1700000000 +0000", "GIT_COMMITTER_DATE=1700000000 +0000"};
    ::unlink(log_path.c_str());
    const pid_t pid = run_process(args, env,
                                  {{0, stdin_path.empty() ? "/dev/null" : stdin_path},
                                   {STDOUT_FILENO, log_path},
                                   {STDERR_FILENO, log_path}},
                                  cwd);
    if (wait_code(pid, 30000ms) != 0) {
        ADD_FAILURE() << "git " << args[0] << " failed:\n" << ws::test::read_file(log_path);
        return false;
    }
    out = git_trim(ws::test::read_file(log_path));
    return true;
}

std::string make_pack_repo(const std::string &root, const std::string &id) {
    const std::string repo = root + "/projects/p/folders/" + id + ".git";
    make_dir(root + "/projects/p");
    make_dir(root + "/projects/p/folders");
    make_dir(root + "/projects/p/objects");
    const std::string log = root + "/git-" + id + ".log";
    std::string out;
    if (!run_git_fixture({"/usr/bin/git", "init", "-q", "--bare", repo}, root, "", log, out)) return {};
    make_dir(repo + "/refs/heads");
    const std::string seed = root + "/seed-" + id;
    write_file(seed, "hello\n");
    std::string blob;
    if (!run_git_fixture({"/usr/bin/git", "--git-dir", repo, "hash-object", "-w", seed}, root, "", log, blob))
        return {};
    const std::string tree_in = root + "/tree-" + id;
    write_file(tree_in, "100644 blob " + blob + "\tfile.txt\n");
    std::string tree;
    if (!run_git_fixture({"/usr/bin/git", "--git-dir", repo, "mktree"}, root, tree_in, log, tree)) return {};
    std::string commit;
    if (!run_git_fixture({"/usr/bin/git", "--git-dir", repo, "commit-tree", tree, "-m", "c"}, root, "", log, commit))
        return {};
    write_file(repo + "/refs/heads/main", commit + "\n");
    write_file(repo + "/HEAD", "ref: refs/heads/main\n");
    const std::string work = root + "/work/" + id;
    make_dir(work);
    write_file(work + "/.git", "gitdir: " + repo + "\n");
    return commit;
}

std::string make_published_repo(const std::string &root, const std::string &project) {
    const std::string repo = root + "/projects/" + project + ".git";
    make_dir(root + "/projects");
    const std::string log = root + "/git-" + project + ".log";
    std::string out;
    if (!run_git_fixture({"/usr/bin/git", "init", "-q", "--bare", repo}, root, "", log, out)) return {};
    make_dir(repo + "/refs/heads");
    const std::string seed = root + "/seed-" + project;
    write_file(seed, "hello\n");
    std::string blob;
    if (!run_git_fixture({"/usr/bin/git", "--git-dir", repo, "hash-object", "-w", seed}, root, "", log, blob))
        return {};
    const std::string tree_in = root + "/tree-" + project;
    write_file(tree_in, "100644 blob " + blob + "\tfile.txt\n");
    std::string tree;
    if (!run_git_fixture({"/usr/bin/git", "--git-dir", repo, "mktree"}, root, tree_in, log, tree)) return {};
    std::string commit;
    if (!run_git_fixture({"/usr/bin/git", "--git-dir", repo, "commit-tree", tree, "-m", "c"}, root, "", log, commit))
        return {};
    write_file(repo + "/refs/heads/published", commit + "\n");
    write_file(repo + "/refs/heads/main", commit + "\n");
    write_file(repo + "/HEAD", "ref: refs/heads/main\n");
    return commit;
}

// Adds the folders config, an overlay version for p, and a git project g with
// a published line and a committed snapshot for the create chord.
std::string prepare_create_side(const std::string &root, const std::string &source) {
    const std::string config_path = root + "/config.json";
    auto parsed = ws::json::parse(ws::test::read_file(config_path));
    if (!parsed || !parsed->is_object()) {
        ADD_FAILURE() << "config.json does not parse: " << config_path;
        return {};
    }
    auto fields = parsed->object();
    bool replaced = false;
    bool paths_replaced = false;
    for (auto &[key, value] : fields) {
        if (key == "folders") {
            value = Value::string(root + "/folders");
            replaced = true;
        }
        if (key == "project_paths") {
            value = Value::array({Value::string(source)});
            paths_replaced = true;
        }
    }
    if (!replaced) fields.emplace_back("folders", Value::string(root + "/folders"));
    if (!paths_replaced) fields.emplace_back("project_paths", Value::array({Value::string(source)}));
    write_file(config_path, Value::object(std::move(fields)).dump() + "\n");
    write_file(root + "/projects/p.json",
               Value::object({
                   {"file", Value::string("version: 1\nproject: p\npath: " + source + "/p\n")},
                   {"epoch", Value::integer(1)},
                   {"down", Value::boolean(false)},
                   {"kind", Value::string("overlay")},
               }).dump() +
                   "\n");
    make_dir(root + "/root");
    make_dir(root + "/root/snapshots/1/fs");
    make_dir(root + "/root/snapshots/2/fs");
    const std::string commit = make_published_repo(root, "g");
    if (commit.empty()) return {};
    auto snap = [](const char *id, const std::string &name) {
        return Value::object({
            {"id", Value::string(id)},
            {"name", Value::string(name)},
            {"parent", Value::string("")},
            {"kind", Value::string("committed")},
            {"size", Value::integer(0)},
            {"inodes", Value::integer(1)},
            {"created", Value::integer(0)},
            {"updated", Value::integer(0)},
        });
    };
    write_file(root + "/root/metadata.db",
               Value::object({
                   {"version", Value::integer(1)},
                   {"next", Value::integer(3)},
                   {"snaps", Value::array({snap("1", "p.1.dir-1"), snap("2", "g.1.git-" + commit)})},
               }).dump() + "\n");
    make_dir(root + "/projects/p.overlay");
    write_file(root + "/projects/p.overlay/versions.json",
               Value::object({{"versions", Value::array({Value::object({
                                  {"n", Value::integer(1)}, {"key", Value::string("p.1.dir-1")}})})}})
                       .dump() +
                   "\n");
    write_file(root + "/projects/g.json",
               Value::object({
                   {"file", Value::string("version: 1\nproject: g\npath: " + source + "/p\n")},
                   {"epoch", Value::integer(1)},
                   {"down", Value::boolean(false)},
                   {"kind", Value::string("git")},
               }).dump() +
                   "\n");
    return commit;
}

std::string prepare_side(const std::string &root, const std::string &workspaced, const std::string &scripts,
                         int reap_interval = 3600) {
    make_dir(root);
    const std::vector<std::string> init{
        workspaced, "init", "-config", root + "/config.json", "-root", root + "/root", "-socket",
        root + "/s/plugin.sock", "-state", root + "/state", "-view", root + "/view", "-projects",
        root + "/projects", "-project-path", "/source", "-control", root + "/s/control.sock", "-log-file",
        root + "/audit.jsonl", "-user-quota", "off", "-min-free-bytes", "0", "-request-timeout", "5", "-cleanup-timeout",
        "1", "-readonly-plugin-timeout", "5", "-reap-interval", std::to_string(reap_interval), "-maintenance-interval",
        "3600", "-maintenance-min-interval", "3600", "-max-clients", "4", "-max-clients-per-uid", "4",
        "-read-only-clients", "4"};
    const std::vector<std::string> env = {base_env(scripts),
                                          std::string("HOME=") + (std::getenv("HOME") ? std::getenv("HOME") : "")};
    if (wait_code(run_process(init, env, {{STDOUT_FILENO, root + "/init.log"}, {STDERR_FILENO, root + "/init.log"}}),
                  60000ms) != 0) {
        ADD_FAILURE() << "workspaced init:\n" << ws::test::read_file(root + "/init.log");
        return {};
    }
    make_dir(root + "/state/folders");
    make_dir(root + "/folders");
    {
        const std::string config_path = root + "/config.json";
        auto parsed = ws::json::parse(ws::test::read_file(config_path));
        if (!parsed || !parsed->is_object()) {
            ADD_FAILURE() << "config.json does not parse: " << config_path;
            return {};
        }
        auto fields = parsed->object();
        fields.emplace_back("fuse_overlayfs", Value::string(WS_FUSE_BIN));
        write_file(config_path, Value::object(std::move(fields)).dump() + "\n");
    }
    write_file(root + "/projects/p.json",
               "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n");
    write_record(root, "f1", static_cast<int64_t>(::geteuid()), true);
    write_record(root, "foreign", static_cast<int64_t>(::geteuid()) + 1, false);
    write_record(root, "fpack", static_cast<int64_t>(::geteuid()), false, 64 << 20);
    write_record(root, "fcap", static_cast<int64_t>(::geteuid()), false, 1);
    write_record(root, "frel", static_cast<int64_t>(::geteuid()), false, 4096, root + "/projects/p/frel/folders", true);
    std::string commit = make_pack_repo(root, "fpack");
    if (commit.empty()) return {};
    if (make_pack_repo(root, "fcap") != commit) {
        ADD_FAILURE() << "the fixture repositories' commits differ";
        return {};
    }
    return commit;
}

struct Daemon {
    std::string root;
    std::string binary;
    std::string scripts;
    pid_t pid = -1;

    std::string control_sock() const { return root + "/s/control.sock"; }
    std::string agent_sock(const std::string &id) const { return root + "/folders/" + id + "/agent.sock"; }
    std::string audit() const { return root + "/audit.jsonl"; }
    std::string argv_audit() const { return root + "/audit-argv.jsonl"; }

    bool start() {
        std::vector<std::string> env = {base_env(scripts),
                                        std::string("HOME=") + (std::getenv("HOME") ? std::getenv("HOME") : ""), "TZ=UTC"};
        pid = run_process({binary, "daemon", "-config", root + "/config.json"}, env,
                          {{STDOUT_FILENO, root + "/daemon.log"}, {STDERR_FILENO, root + "/daemon.log"}}, root);
        return pid > 0;
    }

    void stop() {
        stop_process(pid);
        pid = -1;
    }
};

bool probe_ready(const Daemon &daemon, const std::string &workspace, const std::string &scripts) {
    for (int i = 0; i < 240; ++i) {
        if (::waitpid(daemon.pid, nullptr, WNOHANG) == daemon.pid) {
            ADD_FAILURE() << daemon.root << ": the daemon exited:\n" << ws::test::read_file(daemon.root + "/daemon.log");
            return false;
        }
        if (::access(daemon.control_sock().c_str(), R_OK) == 0) {
            std::vector<std::string> env = {
                base_env(scripts),
                std::string("HOME=") + (std::getenv("HOME") ? std::getenv("HOME") : ""),
                "BUILD_SNAPSHOTTER_CONTROL=" + daemon.control_sock()};
            const pid_t probe = run_process({workspace, "status"}, env,
                                            {{0, "/dev/null"},
                                             {STDOUT_FILENO, daemon.root + "/probe.out"},
                                             {STDERR_FILENO, daemon.root + "/probe.out"}},
                                            daemon.root);
            if (wait_code(probe, 30000ms) == 0) {
                return true;
            }
        }
        ::usleep(250000);
    }
    ADD_FAILURE() << daemon.root << ": the daemon did not serve:\n" << ws::test::read_file(daemon.root + "/daemon.log");
    return false;
}

bool wait_until(const std::function<bool()> &ready, std::chrono::milliseconds bound) {
    const auto deadline = std::chrono::steady_clock::now() + bound;
    for (;;) {
        if (ready()) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        ::usleep(50000);
    }
}

void write_fake_systemd(const std::string &scripts) {
    write_file(scripts + "/systemd-run",
               "#!/bin/bash\n"
               "args=(\"$@\")\n"
               "for ((i=0; i<${#args[@]}; i++)); do\n"
               "  if [ \"${args[i]}\" = \"folder-job\" ]; then\n"
               "    exec \"${args[@]:$((i-1))}\"\n"
               "  fi\n"
               "done\n"
               "printf 'active\\n'\n"
               "exit 0\n");
    (void)::chmod((scripts + "/systemd-run").c_str(), 0755);
}

// Same fake systemd-run, recording each invocation's argv in the scripts
// directory: the folder pass's shadow jobs are what the delivery kick starts.
void write_recording_systemd(const std::string &scripts) {
    write_file(scripts + "/systemd-run",
               "#!/bin/bash\n"
               "printf '%s\\n' \"$*\" >> \"$(dirname \"$0\")/systemd-run.log\"\n"
               "args=(\"$@\")\n"
               "for ((i=0; i<${#args[@]}; i++)); do\n"
               "  if [ \"${args[i]}\" = \"folder-job\" ]; then\n"
               "    exec \"${args[@]:$((i-1))}\"\n"
               "  fi\n"
               "done\n"
               "printf 'active\\n'\n"
               "exit 0\n");
    (void)::chmod((scripts + "/systemd-run").c_str(), 0755);
}

std::vector<std::string> split_lines(const std::string &data) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < data.size()) {
        std::size_t end = data.find('\n', at);
        if (end == std::string::npos) end = data.size();
        out.push_back(data.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

std::string mask_unit_suffix(std::string text) {
    const std::string prefix = "--unit=s-folder-job@fpack.";
    for (std::size_t at = text.find(prefix); at != std::string::npos; at = text.find(prefix, at + 1)) {
        const std::size_t begin = at + prefix.size();
        const std::size_t end = text.find(".service", begin);
        if (end != std::string::npos && end > begin) {
            text.replace(begin, end - begin, "<attempt>");
            at = begin + 9;
        }
    }
    return text;
}

std::string canonical_json(const Value &value) {
    if (value.is_object()) {
        std::vector<std::pair<std::string, Value>> fields = value.object();
        std::sort(fields.begin(), fields.end(),
                  [](const auto &a, const auto &b) { return a.first < b.first; });
        std::string out = "{";
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (i > 0) out += ",";
            out += Value::string(fields[i].first).dump();
            out += ":";
            out += canonical_json(fields[i].second);
        }
        return out + "}";
    }
    if (value.is_array()) {
        std::string out = "[";
        for (std::size_t i = 0; i < value.array().size(); ++i) {
            if (i > 0) out += ",";
            out += canonical_json(value.array()[i]);
        }
        return out + "]";
    }
    return value.dump();
}

Value normalize_record_value(const Value &value, const std::string &root) {
    if (value.is_object()) {
        std::vector<std::pair<std::string, Value>> fields;
        for (const auto &[key, field] : value.object()) {
            const bool string_field = field.kind() == Value::Kind::String;
            if (string_field && key == "commit") {
                fields.emplace_back(key, Value::string("<commit>"));
            } else if (string_field && key == "gitstate") {
                fields.emplace_back(key, Value::string("<gitstate>"));
            } else if (string_field && (key == "taken" || key == "checked")) {
                fields.emplace_back(key, Value::string("<time>"));
            } else if (key == "stamp" && field.kind() == Value::Kind::Int) {
                fields.emplace_back(key, Value::integer(0));
            } else {
                fields.emplace_back(key, normalize_record_value(field, root));
            }
        }
        return Value::object(std::move(fields));
    }
    if (value.is_array()) {
        std::vector<Value> out;
        for (const Value &item : value.array()) out.push_back(normalize_record_value(item, root));
        return Value::array(std::move(out));
    }
    if (value.kind() == Value::Kind::String) {
        return Value::string(replace_all(value.str(), root, "<root>"));
    }
    return value;
}

std::string normalized_folder_record(const std::string &path, const std::string &root) {
    auto parsed = ws::json::parse(ws::test::read_file(path));
    if (!parsed || !parsed->is_object()) {
        return "<unparseable:" + path + ">";
    }
    return canonical_json(normalize_record_value(*parsed, root));
}

std::vector<std::string> folder_shadow_audit(const Daemon &daemon) {
    std::vector<std::string> out;
    for (const std::string &line : split_lines(ws::test::read_file(daemon.audit()))) {
        auto parsed = ws::json::parse(line);
        if (!parsed || !parsed->is_object()) continue;
        const Value *msg = parsed->field("msg");
        if (msg == nullptr || msg->kind() != Value::Kind::String) continue;
        if (msg->str() != "folder shadow waits for the folder's next request: objects the client has not delivered" &&
            msg->str() != "folder shadow taken") {
            continue;
        }
        std::vector<std::pair<std::string, Value>> fields;
        for (const auto &[key, value] : parsed->object()) {
            if (key == "time" || key == "request" || key == "invocation") {
                fields.emplace_back(key, Value::string("<volatile>"));
            } else if (key == "pid") {
                fields.emplace_back(key, Value::string("0"));
            } else if (key == "commit") {
                fields.emplace_back(key, Value::string("<commit>"));
            } else if (value.kind() == Value::Kind::String) {
                fields.emplace_back(key, Value::string(replace_all(value.str(), daemon.root, "<root>")));
            } else {
                // C++ slog writes numeric and boolean fields as strings; Go
                // writes them typed. Compare the values, not the JSON type.
                fields.emplace_back(key, Value::string(value.dump()));
            }
        }
        out.push_back(canonical_json(Value::object(std::move(fields))));
    }
    return out;
}

void settle(const std::vector<const Daemon *> &daemons) {
    auto sizes = [&]() {
        std::vector<std::size_t> out;
        for (const Daemon *daemon : daemons) {
            out.push_back(file_size_of(daemon->audit()));
            out.push_back(file_size_of(daemon->argv_audit()));
        }
        return out;
    };
    std::vector<std::size_t> quiet = sizes();
    int steady = 0;
    for (int k = 0; k < 500 && steady < 50; ++k) {
        ::usleep(10000);
        const std::vector<std::size_t> now = sizes();
        steady = now == quiet ? steady + 1 : 0;
        quiet = now;
    }
    ::usleep(200000);
}

// Sends one unframed request line with NFDS copies of /dev/null (Go's client
// does the same with its descriptor set) and reads the reply line.
std::string raw_request(const std::string &socket_path, const std::string &payload, int nfds,
                        const std::function<void()> &before_send = {}) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return "SOCKET-FAILED";
    }
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, socket_path.data(), socket_path.size());
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        const int err = errno;
        ::close(fd);
        return "CONNECT-FAILED errno=" + std::to_string(err);
    }
    if (before_send) {
        before_send();
    }
    std::vector<int> fds;
    for (int i = 0; i < nfds; ++i) {
        fds.push_back(::open("/dev/null", O_RDWR | O_CLOEXEC));
    }
    iovec iov {const_cast<char *>(payload.data()), payload.size()};
    std::vector<char> control;
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (!fds.empty()) {
        control.resize(CMSG_SPACE(sizeof(int) * fds.size()));
        msg.msg_control = control.data();
        msg.msg_controllen = control.size();
        cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
        std::memcpy(CMSG_DATA(c), fds.data(), sizeof(int) * fds.size());
    }
    const ssize_t sent = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
    for (int f : fds) {
        ::close(f);
    }
    std::string reply;
    if (sent > 0) {
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0) {
                break;
            }
            reply.append(buf, static_cast<std::size_t>(n));
            if (reply.find('\n') != std::string::npos) {
                break;
            }
        }
    }
    ::close(fd);
    return reply;
}

TEST(AgentServer, DescriptorCountRefusalMatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string workspaced = dir("workspaced");
    const std::string workspace = dir("workspace");
    ASSERT_TRUE(go_build("./cmd/workspaced", workspaced, dir("go-build-daemon.log")));
    ASSERT_TRUE(go_build("./cmd/workspace", workspace, dir("go-build-client.log")));
    const std::string scripts = make_dir(dir("scripts"));
    ASSERT_FALSE(scripts.empty());
    write_fake_systemd(scripts);

    Daemon go{dir("go"), workspaced, scripts};
    Daemon cpp{dir("cpp"), WS_CONTROL, scripts};
    ASSERT_FALSE(prepare_side(go.root, workspaced, scripts).empty());
    ASSERT_FALSE(prepare_side(cpp.root, workspaced, scripts).empty());
    struct StopBoth {
        Daemon *go;
        Daemon *cpp;
        ~StopBoth() {
            go->stop();
            cpp->stop();
        }
    } stop_both{&go, &cpp};
    ASSERT_TRUE(go.start());
    ASSERT_TRUE(cpp.start());
    ASSERT_TRUE(probe_ready(go, workspace, scripts)) << ws::test::read_file(go.root + "/daemon.log");
    ASSERT_TRUE(probe_ready(cpp, workspace, scripts)) << ws::test::read_file(cpp.root + "/daemon.log");
    settle({&go, &cpp});

    const auto compare = [&](const char *name, const std::string &payload, int nfds, const std::string &expected) {
        const std::string go_reply = normalize_output(raw_request(go.agent_sock("f1"), payload, nfds), go.root);
        const std::string cpp_reply = normalize_output(raw_request(cpp.agent_sock("f1"), payload, nfds), cpp.root);
        EXPECT_EQ(cpp_reply, go_reply) << name;
        EXPECT_NE(go_reply.find(expected), std::string::npos) << name << " Go reply: " << go_reply;
    };
    compare("five-fds", "{\"argv\":[\"status\"]}\n", 5, "got 5");
    compare("sync-three-fds", "{\"argv\":[\"sync\"]}\n", 3, "got 3");
}

int open_agent_connection(const std::string &socket_path) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, socket_path.data(), socket_path.size());
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool send_request_with_fds(int fd, const std::string &payload, const std::vector<int> &fds) {
    iovec iov {const_cast<char *>(payload.data()), payload.size()};
    std::vector<char> control;
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (!fds.empty()) {
        control.resize(CMSG_SPACE(sizeof(int) * fds.size()));
        msg.msg_control = control.data();
        msg.msg_controllen = control.size();
        cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
        std::memcpy(CMSG_DATA(c), fds.data(), sizeof(int) * fds.size());
    }
    return ::sendmsg(fd, &msg, MSG_NOSIGNAL) > 0;
}

std::string read_reply_line(int fd) {
    std::string reply;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        reply.append(buf, static_cast<std::size_t>(n));
        if (reply.find('\n') != std::string::npos) {
            break;
        }
    }
    return reply;
}

TEST(AgentServer, UnreadSlotHeldThroughPackDeliveryMatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string workspaced = dir("workspaced");
    const std::string workspace = dir("workspace");
    ASSERT_TRUE(go_build("./cmd/workspaced", workspaced, dir("go-build-daemon.log")));
    ASSERT_TRUE(go_build("./cmd/workspace", workspace, dir("go-build-client.log")));
    const std::string scripts = make_dir(dir("scripts"));
    ASSERT_FALSE(scripts.empty());
    write_fake_systemd(scripts);

    Daemon go{dir("go"), workspaced, scripts};
    Daemon cpp{dir("cpp"), WS_CONTROL, scripts};
    ASSERT_FALSE(prepare_side(go.root, workspaced, scripts).empty());
    ASSERT_FALSE(prepare_side(cpp.root, workspaced, scripts).empty());
    for (const Daemon *daemon : {&go, &cpp}) {
        const std::string config_path = daemon->root + "/config.json";
        auto parsed = ws::json::parse(ws::test::read_file(config_path));
        ASSERT_TRUE(parsed && parsed->is_object());
        auto fields = parsed->object();
        for (auto &field : fields) {
            if (field.first == "max_clients_per_uid") {
                field.second = Value::integer(1);
            }
        }
        write_file(config_path, Value::object(std::move(fields)).dump() + "\n");
    }
    struct StopBoth {
        Daemon *go;
        Daemon *cpp;
        ~StopBoth() {
            go->stop();
            cpp->stop();
        }
    } stop_both{&go, &cpp};
    ASSERT_TRUE(go.start());
    ASSERT_TRUE(cpp.start());
    ASSERT_TRUE(probe_ready(go, workspace, scripts)) << ws::test::read_file(go.root + "/daemon.log");
    ASSERT_TRUE(probe_ready(cpp, workspace, scripts)) << ws::test::read_file(cpp.root + "/daemon.log");
    settle({&go, &cpp});

    std::string go_second;
    std::string cpp_second;
    std::string go_first;
    std::string cpp_first;
    for (Daemon *daemon : {&go, &cpp}) {
        // A sync whose pack pipe never ends: the daemon sits in the delivery,
        // and Go's defer unread() keeps the owner's unread slot held.
        int pack_pipe[2];
        ASSERT_EQ(::pipe2(pack_pipe, O_CLOEXEC), 0);
        const int fd = open_agent_connection(daemon->agent_sock("fpack"));
        ASSERT_GE(fd, 0);
        std::vector<int> fds{::open("/dev/null", O_RDWR), ::open("/dev/null", O_RDWR),
                             ::open("/dev/null", O_RDWR), pack_pipe[0]};
        ASSERT_TRUE(send_request_with_fds(fd, "{\"argv\":[\"sync\"]}\n", fds));
        for (const int f : fds) {
            ::close(f);
        }
        ::usleep(500000);
        const std::string second =
            raw_request(daemon->agent_sock("f1"), "{\"argv\":[\"status\"],\"quiet\":true}\n", 3);
        ::close(pack_pipe[1]);
        const std::string first = read_reply_line(fd);
        ::close(fd);
        if (daemon == &go) {
            go_second = second;
            go_first = first;
        } else {
            cpp_second = second;
            cpp_first = first;
        }
    }
    const std::string go_second_norm = normalize_output(go_second, go.root);
    const std::string cpp_second_norm = normalize_output(cpp_second, cpp.root);
    EXPECT_EQ(cpp_second_norm, go_second_norm) << "second request while the delivery holds the slot";
    EXPECT_NE(go_second_norm.find("max_clients_per_uid=1"), std::string::npos) << go_second_norm;
    const std::string go_first_norm = normalize_output(go_first, go.root);
    const std::string cpp_first_norm = normalize_output(cpp_first, cpp.root);
    EXPECT_EQ(cpp_first_norm, go_first_norm) << "first request's delivery reply";
}

int socket_fd_count(pid_t daemon_pid) {
    int count = 0;
    std::error_code ec;
    const std::string dir = "/proc/" + std::to_string(daemon_pid) + "/fd";
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        char target[256]{};
        const ssize_t n = ::readlink(entry.path().c_str(), target, sizeof target - 1);
        if (n > 0 && std::string(target, static_cast<std::size_t>(n)).starts_with("socket:[")) {
            ++count;
        }
    }
    return count;
}

TEST(AgentServer, SweepDeadRequestViewsMatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string workspaced = dir("workspaced");
    const std::string workspace = dir("workspace");
    ASSERT_TRUE(go_build("./cmd/workspaced", workspaced, dir("go-build-daemon.log")));
    ASSERT_TRUE(go_build("./cmd/workspace", workspace, dir("go-build-client.log")));
    const std::string scripts = make_dir(dir("scripts"));
    ASSERT_FALSE(scripts.empty());
    write_fake_systemd(scripts);

    Daemon go{dir("go"), workspaced, scripts};
    Daemon cpp{dir("cpp"), WS_CONTROL, scripts};
    ASSERT_FALSE(prepare_side(go.root, workspaced, scripts).empty());
    ASSERT_FALSE(prepare_side(cpp.root, workspaced, scripts).empty());
    struct StopBoth {
        Daemon *go;
        Daemon *cpp;
        ~StopBoth() {
            go->stop();
            cpp->stop();
        }
    } stop_both{&go, &cpp};
    ASSERT_TRUE(go.start());
    ASSERT_TRUE(cpp.start());
    ASSERT_TRUE(probe_ready(go, workspace, scripts)) << ws::test::read_file(go.root + "/daemon.log");
    ASSERT_TRUE(probe_ready(cpp, workspace, scripts)) << ws::test::read_file(cpp.root + "/daemon.log");
    settle({&go, &cpp});
    const std::string out_dir = make_dir(dir("out"));
    ASSERT_FALSE(out_dir.empty());

    // A request view whose pid is init (pid 1, root's): kill(1, 0) is EPERM
    // for the daemon's uid, and Go's processAlive treats EPERM as not alive.
    const std::string stale_rel = "/projects/p/gitviews/fpack.request-1-deadbeef.git";
    for (const Daemon *daemon : {&go, &cpp}) {
        ASSERT_FALSE(make_dir(daemon->root + stale_rel).empty());
        write_file(daemon->root + stale_rel + "/marker", "stale\n");
    }
    const RunResult go_sync =
        run_client(workspace, {"agent", "sync"}, go.root + "/work/fpack", scripts, go.agent_sock("fpack"), out_dir,
                   "go-sweep-sync");
    const RunResult cpp_sync =
        run_client(workspace, {"agent", "sync"}, cpp.root + "/work/fpack", scripts, cpp.agent_sock("fpack"),
                   out_dir, "cpp-sweep-sync");
    EXPECT_EQ(go_sync.code, 0) << go_sync.err;
    EXPECT_EQ(cpp_sync.code, go_sync.code) << cpp_sync.err;
    EXPECT_EQ(normalize_output(cpp_sync.out, cpp.root), normalize_output(go_sync.out, go.root));
    EXPECT_EQ(normalize_output(cpp_sync.err, cpp.root), normalize_output(go_sync.err, go.root));
    for (const Daemon *daemon : {&go, &cpp}) {
        EXPECT_NE(::access((daemon->root + stale_rel).c_str(), F_OK), 0)
            << daemon->root << ": dead request view was not swept";
    }
}

TEST(AgentServer, DaemonConfigAdmissionCapsMatchGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string workspaced = dir("workspaced");
    const std::string workspace = dir("workspace");
    ASSERT_TRUE(go_build("./cmd/workspaced", workspaced, dir("go-build-daemon.log")));
    ASSERT_TRUE(go_build("./cmd/workspace", workspace, dir("go-build-client.log")));
    const std::string scripts = make_dir(dir("scripts"));
    ASSERT_FALSE(scripts.empty());
    write_fake_systemd(scripts);

    Daemon go{dir("go"), workspaced, scripts};
    Daemon cpp{dir("cpp"), WS_CONTROL, scripts};
    ASSERT_FALSE(prepare_side(go.root, workspaced, scripts).empty());
    ASSERT_FALSE(prepare_side(cpp.root, workspaced, scripts).empty());
    const int64_t caps[3] = {4, 2, 3};
    for (const Daemon *daemon : {&go, &cpp}) {
        const std::string config_path = daemon->root + "/config.json";
        auto parsed = ws::json::parse(ws::test::read_file(config_path));
        ASSERT_TRUE(parsed && parsed->is_object());
        auto fields = parsed->object();
        for (auto &field : fields) {
            if (field.first == "max_clients") field.second = Value::integer(caps[0]);
            if (field.first == "max_clients_per_uid") field.second = Value::integer(caps[1]);
            if (field.first == "read_only_clients") field.second = Value::integer(caps[2]);
        }
        write_file(config_path, Value::object(std::move(fields)).dump() + "\n");
    }
    struct StopBoth {
        Daemon *go;
        Daemon *cpp;
        ~StopBoth() {
            go->stop();
            cpp->stop();
        }
    } stop_both{&go, &cpp};
    ASSERT_TRUE(go.start());
    ASSERT_TRUE(cpp.start());
    ASSERT_TRUE(probe_ready(go, workspace, scripts)) << ws::test::read_file(go.root + "/daemon.log");
    ASSERT_TRUE(probe_ready(cpp, workspace, scripts)) << ws::test::read_file(cpp.root + "/daemon.log");
    settle({&go, &cpp});

    std::string go_reply;
    std::string cpp_reply;
    for (Daemon *daemon : {&go, &cpp}) {
        // Two connections whose requests are not read fill
        // max_clients_per_uid=2; the third is refused at accept.
        const int before = socket_fd_count(daemon->pid);
        const int hold1 = open_agent_connection(daemon->control_sock());
        ASSERT_GE(hold1, 0);
        ASSERT_TRUE(wait_until([&] { return socket_fd_count(daemon->pid) >= before + 1; }, 5000ms))
            << daemon->root << " first connection not accepted";
        const int hold2 = open_agent_connection(daemon->control_sock());
        ASSERT_GE(hold2, 0);
        ASSERT_TRUE(wait_until([&] { return socket_fd_count(daemon->pid) >= before + 2; }, 5000ms))
            << daemon->root << " second connection not accepted";
        const int third = open_agent_connection(daemon->control_sock());
        ASSERT_GE(third, 0);
        const std::string reply = read_reply_line(third);
        ::close(third);
        ::close(hold1);
        ::close(hold2);
        if (daemon == &go) {
            go_reply = reply;
        } else {
            cpp_reply = reply;
        }
    }
    const std::string go_norm = normalize_output(go_reply, go.root);
    const std::string cpp_norm = normalize_output(cpp_reply, cpp.root);
    EXPECT_EQ(cpp_norm, go_norm) << "third control connection under max_clients_per_uid=2";
    EXPECT_NE(go_norm.find("max_clients_per_uid=2"), std::string::npos) << go_norm;
}

TEST(AgentServer, GoAndCppStatusOverAgentChannel) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string workspaced = dir("workspaced");
    const std::string workspace = dir("workspace");
    ASSERT_TRUE(go_build("./cmd/workspaced", workspaced, dir("go-build-daemon.log")));
    ASSERT_TRUE(go_build("./cmd/workspace", workspace, dir("go-build-client.log")));

    const std::string scripts = make_dir(dir("scripts"));
    ASSERT_FALSE(scripts.empty());
    write_file(scripts + "/systemd-run",
               "#!/bin/bash\n"
               "args=(\"$@\")\n"
               "for ((i=0; i<${#args[@]}; i++)); do\n"
               "  if [ \"${args[$i]}\" = \"folder-job\" ]; then\n"
               "    exec \"${args[@]:$((i-1))}\"\n"
               "  fi\n"
               "done\n"
               "printf 'active\\n'\n"
               "exit 0\n");
    ASSERT_EQ(::chmod((scripts + "/systemd-run").c_str(), 0755), 0);

    Daemon go{dir("go"), workspaced, scripts};
    Daemon cpp{dir("cpp"), WS_CONTROL, scripts};
    const std::string go_commit = prepare_side(go.root, workspaced, scripts);
    ASSERT_FALSE(go_commit.empty());
    const std::string cpp_commit = prepare_side(cpp.root, workspaced, scripts);
    ASSERT_EQ(cpp_commit, go_commit);
    struct StopBoth {
        Daemon *go;
        Daemon *cpp;
        ~StopBoth() {
            go->stop();
            cpp->stop();
        }
    } stop_both{&go, &cpp};
    ASSERT_TRUE(go.start());
    ASSERT_TRUE(cpp.start());
    ASSERT_TRUE(probe_ready(go, workspace, scripts)) << ws::test::read_file(go.root + "/daemon.log");
    ASSERT_TRUE(probe_ready(cpp, workspace, scripts)) << ws::test::read_file(cpp.root + "/daemon.log");
    settle({&go, &cpp});

    // Both listeners exist with Go's mode: chmod 0600 then setfacl -m
    // u:<owner>:rw, whose ACL mask shows as the group bits (0660, recorded by
    // the Go daemon here). The ACL effect on a different uid is host-only.
    for (const Daemon *daemon : {&go, &cpp}) {
        for (const char *id : {"f1", "foreign"}) {
            struct stat st {};
            ASSERT_EQ(::lstat(daemon->agent_sock(id).c_str(), &st), 0) << daemon->root << " " << id;
            EXPECT_TRUE(S_ISSOCK(st.st_mode)) << daemon->root << " " << id;
            EXPECT_EQ(st.st_mode & 0777, 0660u) << daemon->root << " " << id;
        }
    }

    const std::size_t go_audit_mark = file_size_of(go.audit());
    const std::size_t go_argv_mark = file_size_of(go.argv_audit());
    const std::size_t cpp_audit_mark = file_size_of(cpp.audit());
    const std::size_t cpp_argv_mark = file_size_of(cpp.argv_audit());
    const std::string out_dir = make_dir(dir("out"));
    ASSERT_FALSE(out_dir.empty());

    struct Case {
        const char *name;
        const char *folder;
        std::vector<std::string> args;
        int exit_code;
        std::string cwd;
    };
    const std::vector<Case> cases{
        {"status", "f1", {"agent", "status"}, 0, ""},
        {"status-extra", "f1", {"agent", "status", "extra"}, 2, ""},
        {"status-unknown-op", "f1", {"agent", "frobnicate"}, 2, ""},
        {"status-foreign-owner", "foreign", {"agent", "status"}, 2, ""},
        {"ls", "f1", {"agent", "ls"}, 0, ""},
        {"ls-json", "f1", {"agent", "ls", "-json"}, 0, ""},
        {"ls-bad-arg", "f1", {"agent", "ls", "extra"}, 2, ""},
        {"undelete-bad-path", "f1", {"agent", "undelete", "/absolute"}, 2, ""},
        {"undelete-dotdot", "f1", {"agent", "undelete", "a/../b"}, 2, ""},
        {"undelete-one", "f1", {"agent", "undelete", "a.txt"}, 0, ""},
        {"undelete-rest", "f1", {"agent", "undelete"}, 0, ""},
        {"undelete-missing", "f1", {"agent", "undelete", "missing"}, 0, ""},
        {"fpack-status", "fpack", {"agent", "status"}, 0, ""},
        {"fpack-sync", "fpack", {"agent", "sync"}, 0, "work/fpack"},
        {"fpack-sync-again", "fpack", {"agent", "sync"}, 0, "work/fpack"},
        {"fpack-explain-request", "fpack", {"agent", "explain", "@FPACK_REQUEST@"}, 0, "work/fpack"},
        {"fpack-explain-unknown-request", "fpack", {"agent", "explain", "0123456789ab"}, 2, "work/fpack"},
        {"fcap-sync-cap", "fcap", {"agent", "sync"}, 2, "work/fcap"},
    };
    const auto side_args = [](const std::vector<std::string> &args, const std::string &root) {
        std::vector<std::string> out;
        for (const std::string &arg : args) {
            if (arg == "@FPACK_REQUEST@") {
                const std::string data = ws::test::read_file(root + "/state/folders/fpack.requests");
                const std::size_t nl = data.find('\n');
                out.push_back(data.substr(0, nl));
            } else {
                out.push_back(arg);
            }
        }
        return out;
    };
    for (const Case &test_case : cases) {
        const std::vector<std::string> go_args = side_args(test_case.args, go.root);
        const std::vector<std::string> cpp_args = side_args(test_case.args, cpp.root);
        const std::string go_cwd = test_case.cwd.empty() ? go.root : go.root + "/" + test_case.cwd;
        const std::string cpp_cwd = test_case.cwd.empty() ? cpp.root : cpp.root + "/" + test_case.cwd;
        const RunResult go_result = run_client(workspace, go_args, go_cwd, scripts, go.agent_sock(test_case.folder),
                                               out_dir, std::string("go-") + test_case.name);
        const RunResult cpp_result = run_client(workspace, cpp_args, cpp_cwd, scripts, cpp.agent_sock(test_case.folder),
                                                out_dir, std::string("cpp-") + test_case.name);
        EXPECT_EQ(go_result.code, test_case.exit_code) << test_case.name << " Go exit";
        EXPECT_EQ(cpp_result.code, go_result.code) << test_case.name << " exit";
        const std::string go_out = normalize_output(go_result.out, go.root);
        const std::string cpp_out = normalize_output(cpp_result.out, cpp.root);
        EXPECT_EQ(cpp_out, go_out) << test_case.name << " stdout";
        const std::string go_err = normalize_output(go_result.err, go.root);
        const std::string cpp_err = normalize_output(cpp_result.err, cpp.root);
        EXPECT_EQ(cpp_err, go_err) << test_case.name << " stderr";
        if (test_case.exit_code == 0) {
            if (std::find(test_case.args.begin(), test_case.args.end(), "sync") == test_case.args.end()) {
                EXPECT_FALSE(go_out.empty()) << test_case.name << " stdout";
            } else {
                EXPECT_TRUE(go_out.empty()) << test_case.name << " stdout";
            }
        } else {
            EXPECT_TRUE(go_out.empty()) << test_case.name << " stdout";
        }
    }

    for (const Daemon *daemon : {&go, &cpp}) {
        const std::string head = ws::test::read_file(daemon->root +
                                                     "/projects/p/folders/fpack.git/overlayfs-pipeline-folder-head");
        EXPECT_EQ(head, go_commit + "\n") << daemon->root << " client head file";
        const std::string shadow_head =
            ws::test::read_file(daemon->root + "/projects/p/shadows/fpack.git/overlayfs-pipeline-folder-head");
        EXPECT_EQ(shadow_head, go_commit + "\n") << daemon->root << " shadow head file";
    }

    // Releasing frel (a lost git folder: its shadow is not taken, the fake
    // systemd-run executes the remove job) closes its channel in the request's
    // post-reply sync (daemon.go:1389-1390).
    const RunResult go_release = run_client(workspace, {"folder", "release", "frel"}, go.root, scripts,
                                            go.agent_sock("frel"), out_dir, "go-release", go.control_sock());
    const RunResult cpp_release = run_client(workspace, {"folder", "release", "frel"}, cpp.root, scripts,
                                             cpp.agent_sock("frel"), out_dir, "cpp-release", cpp.control_sock());
    EXPECT_EQ(go_release.code, 0) << "Go release: " << go_release.err;
    EXPECT_EQ(cpp_release.code, go_release.code) << "release exit: " << cpp_release.err;
    EXPECT_EQ(normalize_output(go_release.out, go.root), "released frel\n");
    EXPECT_EQ(normalize_output(cpp_release.out, cpp.root), normalize_output(go_release.out, go.root));
    EXPECT_EQ(normalize_output(cpp_release.err, cpp.root), normalize_output(go_release.err, go.root));
    const auto closed_logged = [&](const Daemon &daemon) {
        const std::string audit = ws::test::read_file(daemon.audit());
        return audit.find("\"msg\":\"agent channel closed: the folder is gone\"") != std::string::npos &&
               audit.find("\"folder\":\"frel\"") != std::string::npos;
    };
    ASSERT_TRUE(wait_until([&] { return closed_logged(go) && closed_logged(cpp); }, 5000ms))
        << "release did not close frel's channel: " << ws::test::read_file(go.root + "/daemon.log") << "\n"
        << ws::test::read_file(cpp.root + "/daemon.log");
    for (const Daemon *daemon : {&go, &cpp}) {
        EXPECT_NE(::access((daemon->root + "/state/folders/frel.json").c_str(), F_OK), 0);
        EXPECT_NE(::access(daemon->agent_sock("frel").c_str(), F_OK), 0);
        EXPECT_NE(::access((daemon->root + "/state/folders/frel.requests").c_str(), F_OK), 0);
    }

    go.stop();
    cpp.stop();

    const std::string go_audit_tail = normalize_audit_for(tail_from(ws::test::read_file(go.audit()), go_audit_mark), go.root);
    const std::string cpp_audit_tail = normalize_audit_for(tail_from(ws::test::read_file(cpp.audit()), cpp_audit_mark), cpp.root);
    const std::vector<std::string> go_lifecycle = lifecycle_audit_lines(go_audit_tail);
    const std::vector<std::string> cpp_lifecycle = lifecycle_audit_lines(cpp_audit_tail);
    EXPECT_EQ(cpp_lifecycle, go_lifecycle) << "lifecycle audit";
    EXPECT_EQ(go_lifecycle.size(), 1u) << go_audit_tail;
    const std::vector<std::string> go_lines = agent_audit_lines(go_audit_tail);
    const std::vector<std::string> cpp_lines = agent_audit_lines(cpp_audit_tail);
    EXPECT_EQ(cpp_lines, go_lines) << "audit.jsonl";
    std::size_t expected_audit_lines = 0;
    std::size_t expected_requests_f1 = 0;
    std::size_t expected_requests_fpack = 0;
    for (const Case &test_case : cases) {
        const bool agent_sync = test_case.args.size() >= 2 && test_case.args[1] == "sync";
        if (test_case.exit_code == 0) {
            expected_audit_lines += agent_sync ? 1 : 3;
            if (std::string(test_case.folder) == "f1" && !agent_sync) ++expected_requests_f1;
            if (std::string(test_case.folder) == "fpack" && !agent_sync) ++expected_requests_fpack;
        } else {
            expected_audit_lines += 1;
        }
    }
    expected_audit_lines += 2; // the control request `folder -op release frel`: started + finished
    EXPECT_EQ(go_lines.size(), expected_audit_lines) << go_audit_tail;

    const std::string go_argv_tail = normalize_audit_for(tail_from(ws::test::read_file(go.argv_audit()), go_argv_mark), go.root);
    const std::string cpp_argv_tail = normalize_audit_for(tail_from(ws::test::read_file(cpp.argv_audit()), cpp_argv_mark), cpp.root);
    EXPECT_EQ(cpp_argv_tail, go_argv_tail) << "audit-argv.jsonl";
    EXPECT_FALSE(go_argv_tail.empty());

    const auto check_requests = [&](const char *folder, std::size_t expected) {
        const std::string go_requests =
            normalize_output(ws::test::read_file(go.root + "/state/folders/" + folder + ".requests"), go.root);
        const std::string cpp_requests =
            normalize_output(ws::test::read_file(cpp.root + "/state/folders/" + folder + ".requests"), cpp.root);
        EXPECT_EQ(cpp_requests, go_requests) << "state/folders/" << folder << ".requests";
        EXPECT_EQ(static_cast<std::size_t>(std::count(go_requests.begin(), go_requests.end(), '\n')), expected)
            << folder << ": " << go_requests;
    };
    check_requests("f1", expected_requests_f1);
    check_requests("fpack", expected_requests_fpack);
    check_requests("fcap", 0);
}

TEST(AgentServer, ChannelLifecycleMatchesGoAfterPeriodicSyncAndReopen) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string workspaced = dir("workspaced");
    const std::string workspace = dir("workspace");
    ASSERT_TRUE(go_build("./cmd/workspaced", workspaced, dir("go-build-daemon.log")));
    ASSERT_TRUE(go_build("./cmd/workspace", workspace, dir("go-build-client.log")));
    const std::string scripts = make_dir(dir("scripts"));
    ASSERT_FALSE(scripts.empty());
    write_fake_systemd(scripts);

    Daemon go{dir("go"), workspaced, scripts};
    Daemon cpp{dir("cpp"), WS_CONTROL, scripts};
    const std::string go_commit = prepare_side(go.root, workspaced, scripts, 1);
    ASSERT_FALSE(go_commit.empty());
    ASSERT_EQ(prepare_side(cpp.root, workspaced, scripts, 1), go_commit);
    struct StopBoth {
        Daemon *go;
        Daemon *cpp;
        ~StopBoth() {
            go->stop();
            cpp->stop();
        }
    } stop_both{&go, &cpp};
    ASSERT_TRUE(go.start());
    ASSERT_TRUE(cpp.start());
    ASSERT_TRUE(probe_ready(go, workspace, scripts)) << ws::test::read_file(go.root + "/daemon.log");
    ASSERT_TRUE(probe_ready(cpp, workspace, scripts)) << ws::test::read_file(cpp.root + "/daemon.log");
    settle({&go, &cpp});

    const std::size_t go_audit_mark = file_size_of(go.audit());
    const std::size_t cpp_audit_mark = file_size_of(cpp.audit());
    const std::size_t go_argv_mark = file_size_of(go.argv_audit());
    const std::size_t cpp_argv_mark = file_size_of(cpp.argv_audit());
    const std::string out_dir = make_dir(dir("out"));
    ASSERT_FALSE(out_dir.empty());

    const auto compare_results = [&](const char *name, const RunResult &go_result, const RunResult &cpp_result,
                                     int expected_exit, bool expect_stdout) {
        EXPECT_EQ(go_result.code, expected_exit) << name << " Go exit";
        EXPECT_EQ(cpp_result.code, go_result.code) << name << " exit";
        const std::string go_out = normalize_output(go_result.out, go.root);
        const std::string cpp_out = normalize_output(cpp_result.out, cpp.root);
        EXPECT_EQ(cpp_out, go_out) << name << " stdout";
        const std::string go_err = normalize_output(go_result.err, go.root);
        const std::string cpp_err = normalize_output(cpp_result.err, cpp.root);
        EXPECT_EQ(cpp_err, go_err) << name << " stderr";
        EXPECT_EQ(!go_out.empty(), expect_stdout) << name << " stdout presence";
    };

    // A folder added after the daemon started gets its channel at the next
    // periodic sync (daemon.go:863, reap_interval_seconds=1 here).
    write_record(go.root, "flate", static_cast<int64_t>(::geteuid()), false, 4096);
    write_record(cpp.root, "flate", static_cast<int64_t>(::geteuid()), false, 4096);
    const auto flate_sock_ready = [&] {
        struct stat st {};
        return ::lstat(go.agent_sock("flate").c_str(), &st) == 0 &&
               ::lstat(cpp.agent_sock("flate").c_str(), &st) == 0;
    };
    ASSERT_TRUE(wait_until(flate_sock_ready, 10000ms))
        << "periodic sync did not open flate: " << ws::test::read_file(go.root + "/daemon.log") << "\n"
        << ws::test::read_file(cpp.root + "/daemon.log");
    const RunResult go_flate =
        run_client(workspace, {"agent", "status"}, go.root, scripts, go.agent_sock("flate"), out_dir, "go-flate");
    const RunResult cpp_flate =
        run_client(workspace, {"agent", "status"}, cpp.root, scripts, cpp.agent_sock("flate"), out_dir, "cpp-flate");
    compare_results("flate-status", go_flate, cpp_flate, 0, true);

    // A socket removed while the channel is open is recreated by the next
    // sync (folder_agent.go:97-104).
    struct stat go_before {};
    struct stat cpp_before {};
    ASSERT_EQ(::lstat(go.agent_sock("f1").c_str(), &go_before), 0);
    ASSERT_EQ(::lstat(cpp.agent_sock("f1").c_str(), &cpp_before), 0);
    ASSERT_EQ(::unlink(go.agent_sock("f1").c_str()), 0);
    ASSERT_EQ(::unlink(cpp.agent_sock("f1").c_str()), 0);
    const auto f1_reopened = [&] {
        struct stat go_now {};
        struct stat cpp_now {};
        return ::lstat(go.agent_sock("f1").c_str(), &go_now) == 0 &&
               ::lstat(cpp.agent_sock("f1").c_str(), &cpp_now) == 0 &&
               go_now.st_ino != go_before.st_ino && cpp_now.st_ino != cpp_before.st_ino;
    };
    ASSERT_TRUE(wait_until(f1_reopened, 10000ms))
        << "channel not reopened: " << ws::test::read_file(go.root + "/daemon.log") << "\n"
        << ws::test::read_file(cpp.root + "/daemon.log");
    const RunResult go_reopen =
        run_client(workspace, {"agent", "status"}, go.root, scripts, go.agent_sock("f1"), out_dir, "go-reopen");
    const RunResult cpp_reopen =
        run_client(workspace, {"agent", "status"}, cpp.root, scripts, cpp.agent_sock("f1"), out_dir, "cpp-reopen");
    compare_results("reopen-status", go_reopen, cpp_reopen, 0, true);

    // A folder whose record is gone has its channel closed at the next sync.
    ASSERT_EQ(::unlink((go.root + "/state/folders/flate.json").c_str()), 0);
    ASSERT_EQ(::unlink((cpp.root + "/state/folders/flate.json").c_str()), 0);
    const auto closed_logged = [&](const Daemon &daemon) {
        const std::string audit = ws::test::read_file(daemon.audit());
        return audit.find("\"msg\":\"agent channel closed: the folder is gone\"") != std::string::npos &&
               audit.find("\"folder\":\"flate\"") != std::string::npos;
    };
    ASSERT_TRUE(wait_until([&] { return closed_logged(go) && closed_logged(cpp); }, 10000ms))
        << "channel not closed: " << ws::test::read_file(go.root + "/daemon.log") << "\n"
        << ws::test::read_file(cpp.root + "/daemon.log");
    // The socket file is left behind (Go's SetUnlinkOnClose(false)); the
    // connection is refused by both clients with the same text.
    EXPECT_EQ(::access(go.agent_sock("flate").c_str(), F_OK), 0);
    EXPECT_EQ(::access(cpp.agent_sock("flate").c_str(), F_OK), 0);
    const RunResult go_closed =
        run_client(workspace, {"agent", "status"}, go.root, scripts, go.agent_sock("flate"), out_dir, "go-closed");
    const RunResult cpp_closed =
        run_client(workspace, {"agent", "status"}, cpp.root, scripts, cpp.agent_sock("flate"), out_dir, "cpp-closed");
    compare_results("closed-status", go_closed, cpp_closed, 1, false);

    go.stop();
    cpp.stop();

    const std::string go_audit_tail = normalize_audit_for(tail_from(ws::test::read_file(go.audit()), go_audit_mark), go.root);
    const std::string cpp_audit_tail = normalize_audit_for(tail_from(ws::test::read_file(cpp.audit()), cpp_audit_mark), cpp.root);
    const std::vector<std::string> go_lifecycle = lifecycle_audit_lines(go_audit_tail);
    const std::vector<std::string> cpp_lifecycle = lifecycle_audit_lines(cpp_audit_tail);
    EXPECT_EQ(cpp_lifecycle, go_lifecycle) << "lifecycle audit";
    EXPECT_EQ(go_lifecycle.size(), 3u) << go_audit_tail;
    const std::vector<std::string> go_lines = agent_audit_lines(go_audit_tail);
    const std::vector<std::string> cpp_lines = agent_audit_lines(cpp_audit_tail);
    EXPECT_EQ(cpp_lines, go_lines) << "audit.jsonl";
    EXPECT_EQ(go_lines.size(), 6u) << go_audit_tail;

    const std::string go_argv_tail = normalize_audit_for(tail_from(ws::test::read_file(go.argv_audit()), go_argv_mark), go.root);
    const std::string cpp_argv_tail = normalize_audit_for(tail_from(ws::test::read_file(cpp.argv_audit()), cpp_argv_mark), cpp.root);
    EXPECT_EQ(cpp_argv_tail, go_argv_tail) << "audit-argv.jsonl";
    EXPECT_FALSE(go_argv_tail.empty());

    for (const char *folder : {"f1", "flate"}) {
        const std::string go_requests =
            normalize_output(ws::test::read_file(go.root + "/state/folders/" + folder + ".requests"), go.root);
        const std::string cpp_requests =
            normalize_output(ws::test::read_file(cpp.root + "/state/folders/" + folder + ".requests"), cpp.root);
        EXPECT_EQ(cpp_requests, go_requests) << folder << ".requests";
        EXPECT_EQ(static_cast<std::size_t>(std::count(go_requests.begin(), go_requests.end(), '\n')), 1u)
            << folder << ": " << go_requests;
    }
}

// Like write_fake_systemd, but an undelete folder job never finishes: the
// forwarded child (`workspaced folder -op undelete`) waits for systemd-run, so
// it is still running when the client hangs up. Other jobs (the startup tick's
// prepare) still run normally. The marker file says the undelete job has
// started: the client hangs up only then, so the daemon cannot be racing the
// child's start.
void write_slow_job_systemd(const std::string &scripts) {
    write_file(scripts + "/systemd-run",
               "#!/bin/bash\n"
               "args=(\"$@\")\n"
               "for ((i=0; i<${#args[@]}; i++)); do\n"
               "  if [ \"${args[i]}\" = \"folder-job\" ]; then\n"
               "    config=\"\"; id=\"\"\n"
               "    for ((j=0; j<${#args[@]}; j++)); do\n"
               "      if [ \"${args[j]}\" = \"-config\" ]; then config=\"${args[$((j+1))]}\"; fi\n"
               "      if [ \"${args[j]}\" = \"-id\" ]; then id=\"${args[$((j+1))]}\"; fi\n"
               "    done\n"
               "    if [ -n \"$config\" ] && [ -n \"$id\" ] &&\n"
               "       grep -q undelete \"$(dirname \"$config\")/state/folders/$id.json\" 2>/dev/null; then\n"
               "      : > \"$(dirname \"$0\")/job-started\"\n"
               "      exec sleep 60\n"
               "    fi\n"
               "    exec \"${args[@]:$((i-1))}\"\n"
               "  fi\n"
               "done\n"
               "printf 'active\\n'\n"
               "exit 0\n");
    (void)::chmod((scripts + "/systemd-run").c_str(), 0755);
}

std::vector<std::string> lines_with(const std::string &data, const std::string &needle) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < data.size()) {
        std::size_t end = data.find('\n', at);
        if (end == std::string::npos) end = data.size();
        const std::string line = data.substr(at, end - at);
        if (line.find(needle) != std::string::npos) {
            out.push_back(line);
        }
        at = end + 1;
    }
    return out;
}

TEST(AgentServer, HangupTerminatesForwardedChildMatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string workspaced = dir("workspaced");
    const std::string workspace = dir("workspace");
    ASSERT_TRUE(go_build("./cmd/workspaced", workspaced, dir("go-build-daemon.log")));
    ASSERT_TRUE(go_build("./cmd/workspace", workspace, dir("go-build-client.log")));
    const std::string go_scripts = make_dir(dir("scripts-go"));
    const std::string cpp_scripts = make_dir(dir("scripts-cpp"));
    ASSERT_FALSE(go_scripts.empty());
    ASSERT_FALSE(cpp_scripts.empty());
    write_slow_job_systemd(go_scripts);
    write_slow_job_systemd(cpp_scripts);

    Daemon go{dir("go"), workspaced, go_scripts};
    Daemon cpp{dir("cpp"), WS_CONTROL, cpp_scripts};
    ASSERT_FALSE(prepare_side(go.root, workspaced, go_scripts).empty());
    ASSERT_FALSE(prepare_side(cpp.root, workspaced, cpp_scripts).empty());
    struct StopBoth {
        Daemon *go;
        Daemon *cpp;
        ~StopBoth() {
            go->stop();
            cpp->stop();
        }
    } stop_both{&go, &cpp};
    ASSERT_TRUE(go.start());
    ASSERT_TRUE(cpp.start());
    ASSERT_TRUE(probe_ready(go, workspace, go_scripts)) << ws::test::read_file(go.root + "/daemon.log");
    ASSERT_TRUE(probe_ready(cpp, workspace, cpp_scripts)) << ws::test::read_file(cpp.root + "/daemon.log");
    settle({&go, &cpp});

    const std::size_t go_audit_mark = file_size_of(go.audit());
    const std::size_t go_argv_mark = file_size_of(go.argv_audit());
    const std::size_t cpp_audit_mark = file_size_of(cpp.audit());
    const std::size_t cpp_argv_mark = file_size_of(cpp.argv_audit());

    for (Daemon *daemon : {&go, &cpp}) {
        const std::string scripts = daemon == &go ? go_scripts : cpp_scripts;
        const std::string marker = scripts + "/job-started";
        const int fd = open_agent_connection(daemon->agent_sock("f1"));
        ASSERT_GE(fd, 0) << daemon->root;
        std::vector<int> fds;
        for (int i = 0; i < 3; ++i) {
            fds.push_back(::open("/dev/null", O_RDWR | O_CLOEXEC));
        }
        ASSERT_TRUE(send_request_with_fds(fd, "{\"argv\":[\"undelete\",\"a.txt\"]}\n", fds)) << daemon->root;
        for (const int f : fds) {
            ::close(f);
        }
        // The forwarded child runs the fake systemd-run, which blocks.
        ASSERT_TRUE(wait_until([&] { return ::access(marker.c_str(), F_OK) == 0; }, 10000ms))
            << daemon->root << " job never started:\n"
            << ws::test::read_file(daemon->audit()) << "\n"
            << ws::test::read_file(daemon->root + "/daemon.log");
        // A trailing byte before the hang-up: read_request is done with the
        // line, so the daemon's hang-up watcher sees this byte and must keep
        // reading until the socket fails (Go's conn.Read loop, daemon.go:1182-1189).
        const char trailing = 'x';
        ASSERT_EQ(::send(fd, &trailing, 1, MSG_NOSIGNAL), 1) << daemon->root;
        ASSERT_EQ(::close(fd), 0);
        const auto finished = [&] {
            const std::string audit = tail_from(ws::test::read_file(daemon->audit()), daemon == &go ? go_audit_mark : cpp_audit_mark);
            return !lines_with(audit, "\"msg\":\"client request finished\"").empty();
        };
        ASSERT_TRUE(wait_until(finished, 15000ms))
            << daemon->root << " request did not finish after the client hung up:\n"
            << tail_from(ws::test::read_file(daemon->audit()), daemon == &go ? go_audit_mark : cpp_audit_mark)
            << "\n" << ws::test::read_file(daemon->root + "/daemon.log");
    }

    go.stop();
    cpp.stop();

    const std::string go_audit_tail = normalize_audit_for(tail_from(ws::test::read_file(go.audit()), go_audit_mark), go.root);
    const std::string cpp_audit_tail = normalize_audit_for(tail_from(ws::test::read_file(cpp.audit()), cpp_audit_mark), cpp.root);
    const std::string hangup_msg = "\"msg\":\"client hung up; terminating its command\"";
    const std::vector<std::string> go_hang = lines_with(go_audit_tail, hangup_msg);
    const std::vector<std::string> cpp_hang = lines_with(cpp_audit_tail, hangup_msg);
    EXPECT_EQ(cpp_hang, go_hang) << "hang-up record";
    ASSERT_EQ(go_hang.size(), 1u) << go_audit_tail;
    EXPECT_NE(go_hang.front().find("\"event\":\"client_gone\""), std::string::npos) << go_hang.front();
    EXPECT_NE(go_hang.front().find("\"argv\":{\"command\":\"folder\",\"args\":5,\"ref\":"), std::string::npos)
        << go_hang.front();

    const std::vector<std::string> go_lines = agent_audit_lines(go_audit_tail);
    const std::vector<std::string> cpp_lines = agent_audit_lines(cpp_audit_tail);
    EXPECT_EQ(cpp_lines, go_lines) << "audit.jsonl";
    const std::vector<std::string> go_finished = lines_with(go_audit_tail, "\"msg\":\"client request finished\"");
    ASSERT_EQ(go_finished.size(), 1u) << go_audit_tail;
    EXPECT_NE(go_finished.front().find("\"exit\":137"), std::string::npos) << go_finished.front();
    EXPECT_NE(go_finished.front().find("\"supervisor_signal\":\"\""), std::string::npos) << go_finished.front();

    const std::string go_argv_tail = normalize_audit_for(tail_from(ws::test::read_file(go.argv_audit()), go_argv_mark), go.root);
    const std::string cpp_argv_tail = normalize_audit_for(tail_from(ws::test::read_file(cpp.argv_audit()), cpp_argv_mark), cpp.root);
    EXPECT_EQ(cpp_argv_tail, go_argv_tail) << "audit-argv.jsonl";
    EXPECT_FALSE(go_argv_tail.empty());
}

// A folder whose startup shadow finds its HEAD's objects missing from the
// service's repositories waits in git.waiting. The client's `agent sync`
// delivers a pack; deliveredToWaiting (folder_agent.go:1135-1153) kicks the
// folder pass, whose tick retries the shadow at once (the delivered marker
// moved the folder's stamp). Both daemons must run the same shadow job, log
// the same pass records and leave the same folder record.
TEST(AgentServer, DeliveryToWaitingFolderKicksTheFolderPassMatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string workspaced = dir("workspaced");
    const std::string workspace = dir("workspace");
    ASSERT_TRUE(go_build("./cmd/workspaced", workspaced, dir("go-build-daemon.log")));
    ASSERT_TRUE(go_build("./cmd/workspace", workspace, dir("go-build-client.log")));
    const std::string go_scripts = make_dir(dir("scripts-go"));
    const std::string cpp_scripts = make_dir(dir("scripts-cpp"));
    ASSERT_FALSE(go_scripts.empty());
    ASSERT_FALSE(cpp_scripts.empty());
    write_recording_systemd(go_scripts);
    write_recording_systemd(cpp_scripts);

    Daemon go{dir("go"), workspaced, go_scripts};
    Daemon cpp{dir("cpp"), WS_CONTROL, cpp_scripts};
    const std::string go_commit = prepare_side(go.root, workspaced, go_scripts);
    ASSERT_FALSE(go_commit.empty());
    ASSERT_EQ(prepare_side(cpp.root, workspaced, cpp_scripts), go_commit);
    // The startup fixture's pending prepare would make tick answer "busy";
    // fpack is a live folder whose HEAD is shadowed at the first pass.
    for (const Daemon *daemon : {&go, &cpp}) {
        const std::string path = daemon->root + "/state/folders/fpack.json";
        auto parsed = ws::json::parse(ws::test::read_file(path));
        ASSERT_TRUE(parsed && parsed->is_object());
        std::vector<std::pair<std::string, Value>> fields;
        for (const auto &field : parsed->object()) {
            if (field.first != "pending") fields.push_back(field);
        }
        write_file(path, Value::object(std::move(fields)).dump() + "\n");
    }
    struct StopBoth {
        Daemon *go;
        Daemon *cpp;
        ~StopBoth() {
            go->stop();
            cpp->stop();
        }
    } stop_both{&go, &cpp};
    ASSERT_TRUE(go.start());
    ASSERT_TRUE(cpp.start());
    ASSERT_TRUE(probe_ready(go, workspace, go_scripts)) << ws::test::read_file(go.root + "/daemon.log");
    ASSERT_TRUE(probe_ready(cpp, workspace, cpp_scripts)) << ws::test::read_file(cpp.root + "/daemon.log");

    const auto waiting_in = [](const Daemon &daemon) {
        auto parsed = ws::json::parse(ws::test::read_file(daemon.root + "/state/folders/fpack.json"));
        if (!parsed || !parsed->is_object()) return false;
        const Value *git = parsed->field("git");
        if (git == nullptr || !git->is_object()) return false;
        const Value *waiting = git->field("waiting");
        return waiting != nullptr && !waiting->is_null();
    };
    const auto shadow_in = [](const Daemon &daemon) {
        auto parsed = ws::json::parse(ws::test::read_file(daemon.root + "/state/folders/fpack.json"));
        if (!parsed || !parsed->is_object()) return false;
        const Value *git = parsed->field("git");
        if (git == nullptr || !git->is_object()) return false;
        const Value *waiting = git->field("waiting");
        const Value *shadow = git->field("shadow");
        return (waiting == nullptr || waiting->is_null()) && shadow != nullptr && shadow->is_object();
    };
    ASSERT_TRUE(wait_until([&] { return waiting_in(go) && waiting_in(cpp); }, 15000ms))
        << "startup folder pass did not leave fpack waiting:\n"
        << ws::test::read_file(go.root + "/daemon.log") << "\n" << ws::test::read_file(cpp.root + "/daemon.log");
    ASSERT_TRUE(wait_until(
                    [&] {
                        return file_size_of(go_scripts + "/systemd-run.log") > 0 &&
                               file_size_of(cpp_scripts + "/systemd-run.log") > 0;
                    },
                    5000ms));
    const std::size_t go_mark = split_lines(ws::test::read_file(go_scripts + "/systemd-run.log")).size();
    const std::size_t cpp_mark = split_lines(ws::test::read_file(cpp_scripts + "/systemd-run.log")).size();

    const std::string out_dir = make_dir(dir("out"));
    ASSERT_FALSE(out_dir.empty());
    const RunResult go_sync =
        run_client(workspace, {"agent", "sync"}, go.root + "/work/fpack", go_scripts, go.agent_sock("fpack"),
                   out_dir, "go-sync");
    const RunResult cpp_sync =
        run_client(workspace, {"agent", "sync"}, cpp.root + "/work/fpack", cpp_scripts, cpp.agent_sock("fpack"),
                   out_dir, "cpp-sync");
    EXPECT_EQ(go_sync.code, 0) << go_sync.err;
    EXPECT_EQ(cpp_sync.code, go_sync.code) << cpp_sync.err;
    EXPECT_EQ(normalize_output(cpp_sync.out, cpp.root), normalize_output(go_sync.out, go.root));
    EXPECT_EQ(normalize_output(cpp_sync.err, cpp.root), normalize_output(go_sync.err, go.root));

    ASSERT_TRUE(wait_until(
                    [&] {
                        const std::size_t go_now = split_lines(ws::test::read_file(go_scripts + "/systemd-run.log")).size();
                        const std::size_t cpp_now = split_lines(ws::test::read_file(cpp_scripts + "/systemd-run.log")).size();
                        return go_now > go_mark && cpp_now > cpp_mark && shadow_in(go) && shadow_in(cpp) &&
                               folder_shadow_audit(go).size() >= 2 && folder_shadow_audit(cpp).size() >= 2;
                    },
                    15000ms))
        << "the delivery did not kick the folder pass:\n"
        << ws::test::read_file(go.root + "/daemon.log") << "\n" << ws::test::read_file(cpp.root + "/daemon.log")
        << "\n" << ws::test::read_file(go.root + "/audit.jsonl") << "\n"
        << ws::test::read_file(cpp.root + "/audit.jsonl");

    go.stop();
    cpp.stop();

    const auto trigger = [](const std::string &path, std::size_t mark, const std::string &root,
                            const std::string &binary) {
        const std::vector<std::string> lines = split_lines(ws::test::read_file(path));
        std::vector<std::string> out;
        for (std::size_t i = mark; i < lines.size(); ++i) {
            std::string line = replace_all(lines[i], root, "<root>");
            line = replace_all(std::move(line), binary, "<bin>");
            out.push_back(mask_unit_suffix(std::move(line)));
        }
        return out;
    };
    const std::vector<std::string> go_triggers =
        trigger(go_scripts + "/systemd-run.log", go_mark, go.root, workspaced);
    const std::vector<std::string> cpp_triggers =
        trigger(cpp_scripts + "/systemd-run.log", cpp_mark, cpp.root, WS_CONTROL);
    EXPECT_EQ(cpp_triggers, go_triggers) << "systemd-run argv after the delivery";
    ASSERT_EQ(go_triggers.size(), 1u) << "one shadow job per delivery";

    const std::vector<std::string> go_pass = folder_shadow_audit(go);
    const std::vector<std::string> cpp_pass = folder_shadow_audit(cpp);
    EXPECT_EQ(cpp_pass, go_pass) << "folder pass records";
    ASSERT_EQ(go_pass.size(), 2u) << "startup waiting record then the retried shadow";

    const std::string go_record = normalized_folder_record(go.root + "/state/folders/fpack.json", go.root);
    const std::string cpp_record = normalized_folder_record(cpp.root + "/state/folders/fpack.json", cpp.root);
    EXPECT_EQ(cpp_record, go_record) << "fpack folder record";
}

// The create half of daemon.go's create/release agent-channel hook (AGENTSRV-PLAN
// scope note): a successful `folder create` syncs the agent channels after the
// reply. An overlay folder has no repository and no socket; a git folder opens
// its channel. Both daemons run the same create through the control socket.
TEST(FolderCreateChord, MatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string workspaced = dir("workspaced");
    const std::string workspace = dir("workspace");
    ASSERT_TRUE(go_build("./cmd/workspaced", workspaced, dir("go-build-daemon.log")));
    ASSERT_TRUE(go_build("./cmd/workspace", workspace, dir("go-build-client.log")));
    const std::string scripts = make_dir(dir("scripts"));
    ASSERT_FALSE(scripts.empty());
    write_fake_systemd(scripts);

    Daemon go{dir("go"), workspaced, scripts};
    Daemon cpp{dir("cpp"), WS_CONTROL, scripts};
    const std::string go_commit = prepare_side(go.root, workspaced, scripts);
    ASSERT_FALSE(go_commit.empty());
    ASSERT_EQ(prepare_side(cpp.root, workspaced, scripts), go_commit);
    const std::string source = make_dir(dir("source"));
    ASSERT_FALSE(source.empty());
    ASSERT_FALSE(make_dir(source + "/p").empty());
    const std::string go_create_commit = prepare_create_side(go.root, source);
    ASSERT_FALSE(go_create_commit.empty());
    const std::string cpp_create_commit = prepare_create_side(cpp.root, source);
    ASSERT_EQ(cpp_create_commit, go_create_commit);
    struct StopBoth {
        Daemon *go;
        Daemon *cpp;
        ~StopBoth() {
            go->stop();
            cpp->stop();
        }
    } stop_both{&go, &cpp};
    ASSERT_TRUE(go.start());
    ASSERT_TRUE(cpp.start());
    ASSERT_TRUE(probe_ready(go, workspace, scripts)) << ws::test::read_file(go.root + "/daemon.log");
    ASSERT_TRUE(probe_ready(cpp, workspace, scripts)) << ws::test::read_file(cpp.root + "/daemon.log");
    settle({&go, &cpp});
    const std::size_t go_audit_mark = file_size_of(go.audit());
    const std::size_t cpp_audit_mark = file_size_of(cpp.audit());
    const std::string out_dir = make_dir(dir("out"));
    ASSERT_FALSE(out_dir.empty());
    const auto record_without_pending = [](const std::string &path, const std::string &root) {
        auto parsed = ws::json::parse(ws::test::read_file(path));
        if (!parsed || !parsed->is_object()) {
            return "<unparseable:" + path + ">";
        }
        std::vector<std::pair<std::string, Value>> fields;
        for (const auto &[key, value] : parsed->object()) {
            if (key == "pending") continue;
            if (key == "created" && value.kind() == Value::Kind::String) {
                fields.emplace_back(key, Value::string("<created>"));
                continue;
            }
            if (key == "git" && value.is_object()) {
                std::vector<std::pair<std::string, Value>> git_fields;
                for (const auto &[gkey, gvalue] : value.object()) {
                    if (gkey != "shadow") git_fields.emplace_back(gkey, gvalue);
                }
                fields.emplace_back(key, Value::object(std::move(git_fields)));
                continue;
            }
            if (key == "snapshot_error" && value.is_object()) {
                const Value *reason = value.field("reason");
                std::string text = reason == nullptr ? "<none>" : reason->str();
                text = std::regex_replace(text, std::regex(R"((folder-job@[a-z0-9]+\.)[0-9a-f]{6})"), "$1<attempt>");
                text = std::regex_replace(text, std::regex(R"(time=\S+)"), "time=<time>");
                fields.emplace_back(key, Value::string(text));
                continue;
            }
            fields.emplace_back(key, value);
        }
        return canonical_json(normalize_record_value(Value::object(std::move(fields)), root));
    };

    struct CreateCase {
        const char *name;
        const char *project;
        bool expect_channel;
    };
    for (const CreateCase &test_case : {CreateCase{"newov", "p", false}, CreateCase{"newg", "g", true}}) {
        const std::string id = test_case.name;
        const RunResult go_create =
            run_client(workspace, {"folder", "create", "--project", test_case.project, "--name", id, "--json"},
                       go.root, scripts, go.agent_sock(id), out_dir, std::string("go-create-") + id,
                       go.control_sock());
        const RunResult cpp_create =
            run_client(workspace, {"folder", "create", "--project", test_case.project, "--name", id, "--json"},
                       cpp.root, scripts, cpp.agent_sock(id), out_dir, std::string("cpp-create-") + id,
                       cpp.control_sock());
        EXPECT_EQ(go_create.code, 0) << id << " Go create: " << go_create.err;
        EXPECT_EQ(cpp_create.code, go_create.code) << id << " exit: " << cpp_create.err;
        EXPECT_EQ(normalize_output(cpp_create.out, cpp.root), normalize_output(go_create.out, go.root))
            << id << " stdout";
        EXPECT_EQ(normalize_output(cpp_create.err, cpp.root), normalize_output(go_create.err, go.root))
            << id << " stderr";
        if (!test_case.expect_channel) {
            // The create kicks the folder pass, which snapshots an overlay folder; under the fake systemd nobody
            // serves it, so both daemons record the same failure.
            const auto tried = [&](const Daemon &d) {
                return ws::test::read_file(d.root + "/state/folders/" + id + ".json").find("snapshot_error") != std::string::npos;
            };
            EXPECT_TRUE(wait_until([&] { return tried(go) && tried(cpp); }, 20000ms)) << tried(go) << tried(cpp);
        }
        const std::string go_record = record_without_pending(go.root + "/state/folders/" + id + ".json", go.root);
        const std::string cpp_record = record_without_pending(cpp.root + "/state/folders/" + id + ".json", cpp.root);
        EXPECT_EQ(cpp_record, go_record) << id << " folder record";
        if (test_case.expect_channel) {
            ASSERT_TRUE(wait_until(
                [&] {
                    struct stat gs {};
                    struct stat cs {};
                    return ::lstat(go.agent_sock(id).c_str(), &gs) == 0 &&
                           ::lstat(cpp.agent_sock(id).c_str(), &cs) == 0;
                },
                5000ms))
                << id << ": create did not open its agent channel: " << ws::test::read_file(go.root + "/daemon.log")
                << "\n" << ws::test::read_file(cpp.root + "/daemon.log");
        } else {
            EXPECT_NE(::access(go.agent_sock(id).c_str(), F_OK), 0) << id << " Go channel";
            EXPECT_NE(::access(cpp.agent_sock(id).c_str(), F_OK), 0) << id << " C++ channel";
        }
    }
    EXPECT_EQ(::waitpid(go.pid, nullptr, WNOHANG), 0) << "Go daemon exited after create";
    EXPECT_EQ(::waitpid(cpp.pid, nullptr, WNOHANG), 0) << "C++ daemon exited after create";

    go.stop();
    cpp.stop();
    const std::string go_audit_tail = normalize_audit_for(tail_from(ws::test::read_file(go.audit()), go_audit_mark), go.root);
    const std::string cpp_audit_tail = normalize_audit_for(tail_from(ws::test::read_file(cpp.audit()), cpp_audit_mark), cpp.root);
    const auto chord_audit = [](const std::string &data) {
        std::vector<std::string> out;
        for (const std::string &line : split_lines(data)) {
            if (line.find("\"msg\":\"folder created\"") != std::string::npos ||
                line.find("\"msg\":\"agent channel open\"") != std::string::npos ||
                line.find("\"msg\":\"client request started\"") != std::string::npos ||
                line.find("\"msg\":\"client request finished\"") != std::string::npos) {
                out.push_back(line);
            }
        }
        return out;
    };
    EXPECT_EQ(chord_audit(cpp_audit_tail), chord_audit(go_audit_tail)) << "audit.jsonl";
}

} // namespace
