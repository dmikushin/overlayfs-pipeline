// SPDX-License-Identifier: GPL-2.0-or-later

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "support.hpp"
#include "core/folder_lifecycle.hpp"

#ifndef WS_CONTROL
#error "WS_CONTROL must name wscore_control"
#endif
#ifndef WS_PROTOCOL
#error "WS_PROTOCOL must name tests/protocol"
#endif

namespace {

struct Result { int code; std::string out; std::string err; };

std::string fold(std::string text) {
    text = std::regex_replace(text, std::regex("time=[^ ]+"), "time=<time>");
    text = std::regex_replace(text, std::regex("request=[^ ]+"), "request=<request>");
    text = std::regex_replace(text, std::regex("invocation=[^ ]+"), "invocation=<invocation>");
    text = std::regex_replace(text, std::regex("pid=[0-9]+"), "pid=<pid>");
    return text;
}

std::optional<int64_t> self_start_ticks() {
    std::ifstream stat("/proc/self/stat");
    std::string text((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const auto close = text.rfind(')');
    if (close == std::string::npos) return std::nullopt;
    std::istringstream fields(text.substr(close + 1));
    std::string field;
    for (int i = 0; i < 20; ++i) {
        if (!(fields >> field)) return std::nullopt;
    }
    return std::stoll(field);
}

Result folder_refusal(const ws::test::TempDir &dir, const std::vector<std::string> &command) {
    const std::string state = dir("state");
    EXPECT_EQ(::mkdir(state.c_str(), 0700), 0);
    std::ofstream(state + "/format_version") << "1\n";
    const std::string config = dir("config.json");
    {
        std::ofstream file(config);
        file << "{\"root\":\"" << dir("root") << "\",\"state\":\"" << state
             << "\",\"view\":\"" << dir("view") << "\",\"projects\":\"" << dir("projects")
             << "\",\"socket\":\"" << dir("socket") << "\",\"control\":\"" << dir("control.sock")
             << "\",\"log_file\":\"" << dir("audit.jsonl")
             << "\",\"log_max_bytes\":4096,\"log_keep\":1,\"checkpoint_depth\":2,\"maintenance_every\":1,\"lock_timeout_seconds\":1,\"publication_wait_seconds\":1,\"sweep_timeout_seconds\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,\"max_clients\":1,\"user_quota\":\"off\",\"project_paths\":[\"/source\"]}\n";
    }
    EXPECT_EQ(::mkdir(dir("projects").c_str(), 0700), 0);
    std::ofstream(dir("projects/p.json")) << "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n";
    if (std::find(command.begin(), command.end(), "leased") != command.end() ||
        std::find(command.begin(), command.end(), "foreign") != command.end()) {
        ws::FolderRecord record;
        record.id = std::find(command.begin(), command.end(), "foreign") != command.end() ? "foreign" : "leased";
        record.project = "p";
        record.owner_uid = record.id == "foreign" ? ::geteuid() + 1 : ::geteuid();
        record.owner_gid = ::getegid();
        record.kind = "overlay";
        if ((std::find(command.begin(), command.end(), "release") != command.end() ||
             std::find(command.begin(), command.end(), "unlease") != command.end()) && record.id == "leased") {
            const auto start = self_start_ticks();
            if (!start) return {-1, {}, "cannot read test-holder start ticks"};
            record.lease = ws::FolderLease{::getpid(), *start, static_cast<int64_t>(::geteuid()), "go-holder",
                                            "2026-12-16T00:19:14Z", 0};
        }
        const auto saved = ws::save_folder(ws::Layout{dir("root"), state, dir("projects"), dir("control.sock")}, record);
        if (!saved) return {-1, {}, saved.error().text};
    }
    const std::string out_path = dir("stdout"), err_path = dir("stderr");
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (out < 0 || err < 0 || ::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent || ::dup2(out, 1) < 0 || ::dup2(err, 2) < 0) ::_exit(127);
        ::clearenv(); ::setenv("PATH", "/usr/bin:/bin", 1);
        if (std::find(command.begin(), command.end(), "foreign") != command.end() ||
            std::find(command.begin(), command.end(), "peer") != command.end()) {
            ::setenv("BUILD_SNAPSHOTTER_PEER_PID", std::to_string(parent).c_str(), 1);
            ::setenv("BUILD_SNAPSHOTTER_PEER_UID", std::to_string(::geteuid() + 2).c_str(), 1);
        }
        // Copy tests/record_folderops_go.py: it directly invokes folder.
        std::vector<std::string> arguments{WS_CONTROL, "folder", "-config", config};
        arguments.insert(arguments.end(), command.begin(), command.end());
        std::vector<char *> argv;
        for (auto &argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        ::execv(WS_CONTROL, argv.data()); ::_exit(127);
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) != pid) return {-1, {}, "waitpid failed"};
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, ws::test::read_file(out_path), ws::test::read_file(err_path)};
}

// Go's probe2 rechain-no-base output, recorded by Go's workspaced on the
// overlay project/folder fixture with no plugin socket (folder.go:1176-1200:
// lock, loadFolder, folderKindOf, folderAllowed, loadProject, dial).
std::string python_repr_unquote(std::string_view literal) {
    if (literal.size() < 2 || literal.front() != '\'' || literal.back() != '\'') {
        return std::string(literal);
    }
    std::string out;
    for (std::size_t i = 1; i + 1 < literal.size(); ++i) {
        if (literal[i] == '\\' && i + 2 < literal.size()) {
            const char next = literal[++i];
            out.push_back(next == 'n' ? '\n' : next == 't' ? '\t' : next);
        } else {
            out.push_back(literal[i]);
        }
    }
    return out;
}

std::string normalize_no_base(std::string text, const std::string &dir) {
    const auto replace_all = [](std::string &s, const std::string &from, const std::string &to) {
        for (std::size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) {
            s.replace(at, from.size(), to);
        }
    };
    replace_all(text, dir, "<fx>");
    text = std::regex_replace(text, std::regex(R"re((^|[[:space:]])time=[^ ]+)re"), "$1time=<t>");
    text = std::regex_replace(text, std::regex(R"re("time":"[^"]+")re"), "\"time\":\"<t>\"");
    text = std::regex_replace(text, std::regex(R"re((^|[[:space:]])(request|invocation)=[0-9a-f]+)re"), "$1$2=<id>");
    text = std::regex_replace(text, std::regex(R"re("(request|invocation)":"[0-9a-f]+")re"), "\"$1\":\"<id>\"");
    text = std::regex_replace(text, std::regex(R"re((^|[[:space:]])pid=[0-9]+)re"), "$1pid=<pid>");
    text = std::regex_replace(text, std::regex(R"re("pid":[0-9]+)re"), "\"pid\":<pid>");
    text = std::regex_replace(text, std::regex(R"re("owner_(uid|gid)": [0-9]+)re"), "\"owner_$1\": <n>");
    text = std::regex_replace(text, std::regex(R"re("owner_(uid|gid)":([0-9]+))re"), "\"owner_$1\":<n>");
    text = std::regex_replace(text, std::regex(R"re([0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(\.[0-9]+)?Z)re"), "<time>");
    text = std::regex_replace(text, std::regex(R"re("(created|updated)":[0-9]+)re"), "\"$1\":<n>");
    text = std::regex_replace(text, std::regex(R"re(/run/user/[0-9]+)re"), "/run/user/<uid>");
    text = std::regex_replace(text, std::regex(R"re((-folder-ctl@[^ ]*)-[0-9a-f]{6}\.service)re"), "$1-<attempt>.service");
    text = std::regex_replace(text, std::regex(R"re((-folder-job@[^ ]*)\.[0-9a-f]{6}\.service)re"), "$1.<attempt>.service");
    return text;
}

std::string state_snapshot(const std::string &fx) {
    std::vector<std::string> lines;
    std::error_code ec;
    const std::filesystem::path state = std::filesystem::path(fx) / "state";
    for (std::filesystem::recursive_directory_iterator it(state, ec), end; !ec && it != end; it.increment(ec)) {
        const std::filesystem::path p = it->path();
        const std::string rel = std::filesystem::relative(p, fx, ec).generic_string();
        if (ec) break;
        const bool is_dir = it->is_directory(ec);
        if (is_dir && p.filename() == ".reserve") {
            it.disable_recursion_pending();
        }
        if (rel.find("/.reserve") != std::string::npos || rel.ends_with("/.reserve")) {
            continue;
        }
        std::string line = rel + (is_dir ? "/" : "");
        if (!is_dir && p.parent_path().filename() != "locks") {
            std::ifstream in(p);
            std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.pop_back();
            line += " " + body;
        }
        lines.push_back(line);
    }
    std::sort(lines.begin(), lines.end());
    std::string out;
    for (const std::string &line : lines) {
        if (!out.empty()) out.push_back('\n');
        out += line;
    }
    return out;
}

TEST(FolderOpsGo, RechainNoBaseMatchesRecordedGo) {
    ws::test::TempDir dir;
    const std::string fx = dir.path();
    const std::string state = dir("state");
    ASSERT_EQ(::mkdir(state.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir((state + "/folders").c_str(), 0700), 0);
    std::ofstream(state + "/format_version") << "1\n";
    const std::string config = dir("config.json");
    {
        std::ofstream file(config);
        file << "{\"root\":\"" << dir("root") << "\",\"state\":\"" << state
             << "\",\"view\":\"" << dir("view") << "\",\"projects\":\"" << dir("projects")
             << "\",\"socket\":\"" << dir("socket") << "\",\"control\":\"" << dir("control.sock")
             << "\",\"log_file\":\"" << dir("audit.jsonl")
             << "\",\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,\"maintenance_every\":1,\"lock_timeout_seconds\":1,\"publication_wait_seconds\":1,\"sweep_timeout_seconds\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,\"max_clients\":1,\"user_quota\":\"off\",\"project_paths\":[\"/source\"]}\n";
    }
    ASSERT_EQ(::mkdir(dir("projects").c_str(), 0700), 0);
    std::ofstream(dir("projects/p.json"))
        << "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n";
    // The probe fixture's record bytes (compact, probe2.py fixture).
    {
        std::ofstream record(state + "/folders/leased.json");
        record << "{\"project\": \"p\", \"owner_gid\": " << ::getegid()
               << ", \"kind\": \"overlay\", \"generation\": \"\", \"lowers\": [], \"view\": \"\", \"views\": 0, \"mount\": \"\", \"parent\": \"\", \"path_in_container\": \"\", \"store\": \"\", \"max_upper_bytes\": 0, \"trash_max_bytes\": 0, \"created\": \"\", \"git\": null, \"id\": \"leased\", \"owner_uid\": "
               << ::geteuid() << "}\n";
    }
    const std::string out_path = dir("stdout"), err_path = dir("stderr");
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    ASSERT_NE(pid, -1);
    if (pid == 0) {
        const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (out < 0 || err < 0 || ::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent ||
            ::dup2(out, 1) < 0 || ::dup2(err, 2) < 0) {
            ::_exit(127);
        }
        ::clearenv();
        ::setenv("PATH", "/usr/bin:/bin", 1);
        std::vector<std::string> arguments = {WS_CONTROL, "folder", "-config", config,
                                              "-op", "rechain", "-id", "leased"};
        std::vector<char *> argv;
        for (auto &argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        ::execv(WS_CONTROL, argv.data());
        ::_exit(127);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    std::string stdout_text = normalize_no_base(ws::test::read_file(out_path), fx);
    std::string stderr_text = normalize_no_base(ws::test::read_file(err_path), fx);
    std::string audit_text = normalize_no_base(ws::test::read_file(dir("audit.jsonl")), fx);
    std::string disk_text = normalize_no_base(state_snapshot(fx), fx);

    const std::string golden = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-rechain-no-base.golden");
    std::istringstream in(golden);
    std::string line, want_exit, want_stdout, want_stderr, want_audit, want_disk;
    bool in_disk = false;
    while (std::getline(in, line)) {
        if (in_disk) {
            want_disk += line;
            want_disk.push_back('\n');
        } else if (line.starts_with("exit=")) {
            want_exit = line.substr(5);
        } else if (line.starts_with("stdout=")) {
            want_stdout = python_repr_unquote(line.substr(7));
        } else if (line.starts_with("stderr=")) {
            want_stderr = python_repr_unquote(line.substr(7));
        } else if (line.starts_with("audit=")) {
            want_audit = python_repr_unquote(line.substr(6));
        } else if (line == "disk:") {
            in_disk = true;
        }
    }
    ASSERT_FALSE(want_stderr.empty()) << "Go recording missing in " << WS_PROTOCOL;
    EXPECT_EQ(std::to_string(code), want_exit);
    EXPECT_EQ(stdout_text, want_stdout);
    EXPECT_EQ(stderr_text, want_stderr) << "Go golden:\n" << golden;
    EXPECT_EQ(audit_text, want_audit) << "Go golden:\n" << golden;
    EXPECT_EQ(disk_text + "\n", want_disk) << "Go golden:\n" << golden;
}

struct ServeChild {
    pid_t pid = -1;
    ~ServeChild() { stop(); }

    bool start(const std::string &config, const std::string &log_path, const std::string &socket) {
        const int fd = ::open(log_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        const pid_t parent = ::getpid();
        pid = ::fork();
        if (pid == 0) {
            if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) ::_exit(127);
            ::dup2(fd, STDOUT_FILENO);
            ::dup2(fd, STDERR_FILENO);
            ::close(fd);
            std::string binary = WS_CONTROL;
            std::string serve = "serve";
            std::string flag = "-config";
            std::string config_arg = config;
            char *argv[] = {binary.data(), serve.data(), flag.data(), config_arg.data(), nullptr};
            ::execv(WS_CONTROL, argv);
            ::_exit(127);
        }
        ::close(fd);
        for (int i = 0; i < 2500; ++i) {
            if (::access(socket.c_str(), F_OK) == 0 &&
                ws::test::read_file(log_path).find("msg=serving") != std::string::npos) {
                return true;
            }
            int status = 0;
            if (::waitpid(pid, &status, WNOHANG) == pid) {
                pid = -1;
                return false;
            }
            ::usleep(2000);
        }
        return false;
    }

    void stop() {
        if (pid <= 0) return;
        ::kill(pid, SIGTERM);
        int status = 0;
        for (int i = 0; i < 2500; ++i) {
            if (::waitpid(pid, &status, WNOHANG) == pid) {
                pid = -1;
                return;
            }
            ::usleep(2000);
        }
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
        pid = -1;
    }
};

struct GoldenBlock {
    std::string exit;
    std::string out;
    std::string err;
    std::string audit;
    std::string calls;
    std::string disk;
};

GoldenBlock parse_golden_block(const std::string &golden, const std::string &name) {
    const std::string header = "[" + name + "]\n";
    const auto at = golden.find(header);
    if (at == std::string::npos) return {};
    const auto end = golden.find("\n[", at + header.size());
    std::istringstream in(golden.substr(at + header.size(), end == std::string::npos ? std::string::npos : end - at - header.size()));
    GoldenBlock block;
    std::string line;
    bool in_disk = false;
    while (std::getline(in, line)) {
        if (in_disk) {
            block.disk += line;
            block.disk.push_back('\n');
        } else if (line.starts_with("exit=")) {
            block.exit = line.substr(5);
        } else if (line.starts_with("stdout=")) {
            block.out = python_repr_unquote(line.substr(7));
        } else if (line.starts_with("stderr=")) {
            block.err = python_repr_unquote(line.substr(7));
        } else if (line.starts_with("audit=")) {
            block.audit = python_repr_unquote(line.substr(6));
        } else if (line.starts_with("calls=")) {
            block.calls = python_repr_unquote(line.substr(6));
        } else if (line == "disk:") {
            in_disk = true;
        }
    }
    return block;
}

// Go's folderRechain after dial: walkRecords (project.go:999) and the base
// from kindOf(p).Generation (folder.go:1205-1218; git_base.go:66-94,
// overlay_base.go:416-429). Recorded by Go's workspaced with a live serve.
TEST(FolderOpsGo, RechainBaseResolutionMatchesRecordedGo) {
    const std::string golden =
        ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-rechain-base.golden");
    const std::vector<std::pair<std::string, std::string>> cases{
        {"rechain-no-generation-overlay", "overlay"},
        {"rechain-no-generation-git", "git"},
        {"rechain-unknown-project-kind", "cache"},
    };
    for (const auto &[name, project_kind] : cases) {
        SCOPED_TRACE(name);
        const GoldenBlock want = parse_golden_block(golden, name);
        ASSERT_FALSE(want.err.empty()) << "Go recording missing in " << WS_PROTOCOL;

        ws::test::TempDir dir;
        const std::string fx = dir.path();
        for (const char *sub : {"root", "state/folders", "view", "projects", "src"}) {
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/" + sub));
        }
        ASSERT_TRUE(ws::test::make_socket_dir(fx + "/run"));
        {
            std::ofstream(fx + "/state/format_version") << "1\n";
        }
        const std::string config = fx + "/config.json";
        {
            std::ofstream file(config);
            file << "{\"root\":\"" << fx << "/root\",\"socket\":\"" << fx
                 << "/run/plugin.sock\",\"state\":\"" << fx << "/state\",\"view\":\"" << fx
                 << "/view\",\"projects\":\"" << fx << "/projects\",\"log_file\":\"" << fx
                 << "/audit.jsonl\",\"control\":\"" << fx
                 << "/run/control.sock\",\"project_paths\":[\"/source\"],\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":5,\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":2}\n";
        }
        {
            std::ofstream(fx + "/projects/p.json")
                << "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\""
                << project_kind << "\"}\n";
        }
        {
            std::ofstream record(fx + "/state/folders/leased.json");
            record << "{\"project\": \"p\", \"owner_gid\": " << ::getegid()
                   << ", \"kind\": \"overlay\", \"generation\": \"\", \"lowers\": [], \"view\": \"\", \"views\": 0, \"mount\": \"\", \"parent\": \"\", \"path_in_container\": \"\", \"store\": \"\", \"max_upper_bytes\": 0, \"trash_max_bytes\": 0, \"created\": \"\", \"git\": null, \"id\": \"leased\", \"owner_uid\": "
                   << ::geteuid() << "}\n";
        }
        if (project_kind != "overlay") {
            ws::test::Exec git_init("/usr/bin/git", {"init", "-q", "--bare", fx + "/projects/p.git"});
            ASSERT_EQ(git_init.wait(), 0);
        }
        ServeChild serve;
        ASSERT_TRUE(serve.start(config, fx + "/serve.log", fx + "/run/plugin.sock"));

        const std::string out_path = fx + "/stdout", err_path = fx + "/stderr";
        const pid_t parent = ::getpid();
        const pid_t pid = ::fork();
        ASSERT_NE(pid, -1);
        if (pid == 0) {
            const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (out < 0 || err < 0 || ::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent ||
                ::dup2(out, 1) < 0 || ::dup2(err, 2) < 0) {
                ::_exit(127);
            }
            ::clearenv();
            ::setenv("PATH", "/usr/bin:/bin", 1);
            std::vector<std::string> arguments = {WS_CONTROL, "folder", "-config", config,
                                                  "-op", "rechain", "-id", "leased"};
            std::vector<char *> argv;
            for (auto &argument : arguments) argv.push_back(argument.data());
            argv.push_back(nullptr);
            ::execv(WS_CONTROL, argv.data());
            ::_exit(127);
        }
        int status = 0;
        ASSERT_EQ(::waitpid(pid, &status, 0), pid);
        serve.stop();
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

        std::string audit_text;
        {
            std::istringstream in(ws::test::read_file(fx + "/audit.jsonl"));
            for (std::string line; std::getline(in, line);) {
                if (line.find("\"op\":\"folder\"") != std::string::npos) audit_text += line + "\n";
            }
        }
        const std::string stdout_text = normalize_no_base(ws::test::read_file(out_path), fx);
        const std::string stderr_text = normalize_no_base(ws::test::read_file(err_path), fx);
        const std::string disk_text = normalize_no_base(state_snapshot(fx), fx);
        EXPECT_EQ(std::to_string(code), want.exit) << "Go golden:\n" << golden;
        EXPECT_EQ(stdout_text, want.out) << "Go golden:\n" << golden;
        EXPECT_EQ(stderr_text, want.err) << "Go golden:\n" << golden;
        EXPECT_EQ(normalize_no_base(audit_text, fx), want.audit) << "Go golden:\n" << golden;
        EXPECT_EQ(disk_text + "\n", want.disk) << "Go golden:\n" << golden;
    }
}

struct GitRunResult {
    int code = -1;
    std::string out;
    std::string err;
};

GitRunResult run_git(const std::vector<std::string> &args, const std::string &cwd, const std::string &log,
                     const std::vector<std::pair<std::string, std::string>> &env_add) {
    const std::string out_path = log + ".out", err_path = log + ".err";
    const int ofd = ::open(out_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    const int efd = ::open(err_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (ofd < 0 || efd < 0) return {-1, {}, "open git log"};
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) ::_exit(127);
        ::dup2(ofd, STDOUT_FILENO);
        ::dup2(efd, STDERR_FILENO);
        if (::chdir(cwd.c_str()) != 0) ::_exit(127);
        for (const auto &[key, value] : env_add) ::setenv(key.c_str(), value.c_str(), 1);
        std::vector<std::string> full{"git"};
        full.insert(full.end(), args.begin(), args.end());
        std::vector<char *> argv;
        for (auto &arg : full) argv.push_back(arg.data());
        argv.push_back(nullptr);
        ::execvp("git", argv.data());
        ::_exit(127);
    }
    ::close(ofd);
    ::close(efd);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    GitRunResult result;
    result.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    result.out = ws::test::read_file(out_path);
    while (!result.out.empty() && (result.out.back() == '\n' || result.out.back() == '\r')) result.out.pop_back();
    result.err = ws::test::read_file(err_path);
    return result;
}

// Go's folderRechain after the base: published line, descendant, snapshot
// checks, the equal-base printFolder and the journal write (folder.go:1221-1243).
// Recorded by Go's workspaced built with -tags testhooks (the journal case dies
// at the folder-journaled kill point).
TEST(FolderOpsGo, RechainBaseChecksMatchRecordedGo) {
    const std::string golden = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-rechain-checks.golden");
    struct Case {
        const char *name;
        const char *git_base;
        bool json;
        const char *base_ref;
        bool killed;
        bool generated_equal;
    };
    const std::vector<Case> cases = {
        {"rechain-generated-equal-json", "P", true, "", false, true},
        {"rechain-base-not-published", "B1", false, "S", false, false},
        {"rechain-base-not-descends", "B1", false, "R", false, false},
        {"rechain-base-no-snapshot", "B1", false, "B1", false, false},
        {"rechain-journal-killed", "B1", false, "P", true, false},
    };
    const std::vector<std::pair<std::string, std::string>> genv = {
        {"GIT_CONFIG_NOSYSTEM", "1"},
        {"GIT_CONFIG_GLOBAL", "/dev/null"},
        {"GIT_AUTHOR_NAME", "agent"},
        {"GIT_AUTHOR_EMAIL", "agent@x"},
        {"GIT_COMMITTER_NAME", "agent"},
        {"GIT_COMMITTER_EMAIL", "agent@x"},
        {"GIT_AUTHOR_DATE", "2020-01-01T00:00:00Z"},
        {"GIT_COMMITTER_DATE", "2020-01-01T00:00:00Z"},
    };
    for (const Case &c : cases) {
        SCOPED_TRACE(c.name);
        const GoldenBlock want = parse_golden_block(golden, c.name);
        ASSERT_FALSE(want.exit.empty()) << "Go recording missing in " << WS_PROTOCOL;
#if !defined(WS_TESTHOOKS)
        if (c.killed) continue;
#endif
        ws::test::TempDir dir;
        const std::string fx = dir.path();
        for (const char *sub : {"root", "state/folders", "view", "projects", "store"}) {
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/" + sub));
        }
        ASSERT_TRUE(ws::test::make_socket_dir(fx + "/run"));
        {
            std::ofstream(fx + "/state/format_version") << "1\n";
        }
        const std::string config = fx + "/config.json";
        {
            std::ofstream file(config);
            file << "{\"root\":\"" << fx << "/root\",\"socket\":\"" << fx
                 << "/run/plugin.sock\",\"state\":\"" << fx << "/state\",\"view\":\"" << fx
                 << "/view\",\"projects\":\"" << fx << "/projects\",\"log_file\":\"" << fx
                 << "/audit.jsonl\",\"control\":\"" << fx
                 << "/run/control.sock\",\"project_paths\":[\"/source\"],\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":5,\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":2}\n";
        }
        {
            std::ofstream(fx + "/projects/p.json")
                << "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\"git\"}\n";
        }
        const std::string bare = fx + "/projects/p.git";
        ASSERT_EQ(run_git({"init", "-q", "--bare", bare}, fx, fx + "/.g-bare", genv).code, 0);
        const std::string work = fx + "/_work";
        ASSERT_TRUE(std::filesystem::create_directories(work));
        ASSERT_EQ(run_git({"init", "-q", work}, fx, fx + "/.g-winit", genv).code, 0);
        const auto wg = [&](const std::vector<std::string> &args, const std::string &tag) {
            GitRunResult r = run_git(args, work, fx + "/.g-" + tag, genv);
            EXPECT_EQ(r.code, 0) << r.err;
            return r.out;
        };
        const auto wfile = [&](const char *name, const char *body) {
            std::ofstream out(work + "/" + name);
            out << body;
        };
        wfile("a.txt", "A\n");
        (void)wg({"add", "a.txt"}, "add1");
        const std::string R = wg({"commit-tree", wg({"write-tree"}, "tr"), "-m", "root"}, "cr");
        wfile("b.txt", "B1\n");
        (void)wg({"add", "b.txt"}, "add2");
        const std::string B1 = wg({"commit-tree", wg({"write-tree"}, "tb"), "-p", R, "-m", "base"}, "cb");
        wfile("c.txt", "C\n");
        (void)wg({"add", "c.txt"}, "add3");
        const std::string P = wg({"commit-tree", wg({"write-tree"}, "tp"), "-p", B1, "-m", "published"}, "cp");
        wfile("s.txt", "S\n");
        (void)wg({"add", "s.txt"}, "add4");
        const std::string S = wg({"commit-tree", wg({"write-tree"}, "ts"), "-p", R, "-m", "side"}, "cs");
        ASSERT_EQ(run_git({"--git-dir=" + bare, "fetch", "-q", work, P + ":refs/heads/published"}, fx,
                          fx + "/.g-fetch", genv).code, 0);
        std::filesystem::remove_all(work);
        const auto oid = [&](const char *ref) -> std::string {
            const std::string key(ref);
            return key == "R" ? R : key == "B1" ? B1 : key == "P" ? P : key == "S" ? S : std::string();
        };
        ASSERT_FALSE(oid(c.git_base).empty());
        std::filesystem::create_directories(fx + "/root/snapshots/1/fs");
        std::filesystem::create_directories(fx + "/root/snapshots/1/work");
        {
            std::ofstream meta(fx + "/root/metadata.db");
            meta << "{\"version\": 1, \"next\": 2, \"snaps\": [{\"id\": \"1\", \"name\": \"p.1.git-" << P
                 << "\", \"parent\": \"\", \"kind\": \"committed\", \"size\": 0, \"inodes\": 0, \"created\": 0, \"updated\": 0}]}\n";
        }
        const std::string generation = c.generated_equal ? "p.1.git-" + P : std::string();
        {
            std::ofstream record(fx + "/state/folders/leased.json");
            record << "{\"id\": \"leased\", \"project\": \"p\", \"owner_uid\": " << ::geteuid()
                   << ", \"owner_gid\": " << ::getegid() << ", \"kind\": \"git\", \"generation\": \"" << generation
                   << "\", \"lowers\": [], \"view\": \"folder-leased-1\", \"views\": 1, \"mount\": \"\", \"parent\": \"\", \"path_in_container\": \"\", \"store\": \""
                   << fx << "/store\", \"max_upper_bytes\": 0, \"trash_max_bytes\": 0, \"created\": \"2026-12-16T00:00:00Z\", \"git\": {\"base\": \""
                   << oid(c.git_base) << "\", \"gen_commit\": \"\", \"head\": \"" << P
                   << "\", \"materialized\": null, \"conflicts\": null, \"sent_objects\": \"\", \"repo\": \"" << fx
                   << "/folders/leased.repo/leased.git\", \"repo_parent\": \"" << fx
                   << "/folders/leased.repo\", \"repo_mount\": \"\", \"empty_hooks\": \"" << fx
                   << "/folders/hooks\", \"canonical\": \"" << fx
                   << "/projects/p.git\", \"rechains\": 0, \"cleaned\": null, \"shadow\": null, \"shadow_refused\": null, \"waiting\": null, \"waiting_rechain\": null}}\n";
        }
        ServeChild serve;
        ASSERT_TRUE(serve.start(config, fx + "/serve.log", fx + "/run/plugin.sock"));
        const std::string out_path = fx + "/stdout", err_path = fx + "/stderr";
        const pid_t parent = ::getpid();
        const pid_t pid = ::fork();
        ASSERT_NE(pid, -1);
        if (pid == 0) {
            const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (out < 0 || err < 0 || ::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent ||
                ::dup2(out, 1) < 0 || ::dup2(err, 2) < 0) {
                ::_exit(127);
            }
            ::clearenv();
            ::setenv("PATH", "/usr/bin:/bin", 1);
            if (c.killed) ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", "folder-journaled", 1);
            std::vector<std::string> arguments = {WS_CONTROL, "folder", "-config", config,
                                                  "-op", "rechain", "-id", "leased"};
            if (c.json) arguments.push_back("-json");
            if (c.base_ref != nullptr && c.base_ref[0] != '\0') {
                arguments.push_back("-base");
                arguments.push_back(oid(c.base_ref));
            }
            std::vector<char *> argv;
            for (auto &argument : arguments) argv.push_back(argument.data());
            argv.push_back(nullptr);
            ::execv(WS_CONTROL, argv.data());
            ::_exit(127);
        }
        int status = 0;
        ASSERT_EQ(::waitpid(pid, &status, 0), pid);
        serve.stop();
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? -WTERMSIG(status) : -1;

        std::string audit_text;
        {
            std::istringstream in(ws::test::read_file(fx + "/audit.jsonl"));
            for (std::string line; std::getline(in, line);) {
                if (line.find("\"op\":\"folder\"") != std::string::npos) audit_text += line + "\n";
            }
        }
        const auto norm = [&](std::string text) {
            const std::vector<std::pair<std::string, std::string>> oids = {
                {R, "<R>"}, {B1, "<B1>"}, {P, "<P>"}, {S, "<S>"}};
            for (const auto &[from, to] : oids) {
                for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
                    text.replace(at, from.size(), to);
                }
            }
            return normalize_no_base(std::move(text), fx);
        };
        EXPECT_EQ(std::to_string(code), want.exit) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(ws::test::read_file(out_path)), want.out) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(ws::test::read_file(err_path)), want.err) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(audit_text), want.audit) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(state_snapshot(fx)) + "\n", want.disk) << "Go golden:\n" << golden;
    }
}

std::string root_state_snapshot(const std::string &fx) {
    std::string out = state_snapshot(fx);
    const std::string meta = fx + "/root/metadata.db";
    if (std::filesystem::exists(meta)) {
        std::string body = ws::test::read_file(meta);
        while (!body.empty() && (body.back() == '\n' || body.back() == '\r' || body.back() == ' ')) body.pop_back();
        out += "\nroot/metadata.db " + body;
    }
    return out;
}

// Go's folderRechain after the journal: chainLowers via the SnapshotStore and
// the shared maintenance locks, stopFolderMount units, the folder-job unit
// with the pending rechain, the waiting/rollback arm and finishRechain, on a
// fake systemd-run fixture (folder.go:1244-1298). Recorded from Go's
// workspaced; the kill-recorded case from its testhooks build.
TEST(FolderOpsGo, RechainRunMatchesRecordedGo) {
    const std::string golden = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-rechain-run.golden");
    const std::string fake_script = R"SH(#!/bin/sh
echo "$@" >> "$FAKE_LOG"
case "$*" in
*"/usr/bin/systemctl --user is-active"*)
  echo inactive; exit 0 ;;
*"/usr/bin/systemctl"*)
  if [ -n "$FAKE_STOP_FAIL" ]; then
    case "$*" in
    *"-folder@leased.service"*) echo boom >&2; exit 1 ;;
    esac
  fi
  exit 0 ;;
*"-folder-job@"*)
  case "$*" in
  *"folder leased settle"*) exit 0 ;;
  *"folder leased rechain"*)
    if [ -n "$FAKE_REAL_JOB" ]; then
      while [ $# -gt 0 ]; do
        case "$1" in
        -E)
          export "$2"
          shift 2 ;;
        -p)
          shift 2 ;;
        --*)
          shift ;;
        *)
          break ;;
        esac
      done
      exec "$@"
    fi
    if [ -n "$FAKE_JOB_FAIL" ]; then echo boom >&2; exit 1; fi
    cat "$FAKE_REPORT"; exit 0 ;;
  esac
  exit 0 ;;
*-folder@*|*-folder-git@*)
  exit 0 ;;
esac
exit 0
)SH";
    const std::string success_report =
        R"({"base": "x", "conflicts": ["c.txt"], "deleted": ["old.txt"], "deleted_build_bytes": 123, "deleted_build_outputs": ["out.o"], "dropped_same_as_new_lower": ["lib.h"], "head": "headfix", "mode": "rechain", "resumed": false, "skipped_gitlinks": [], "touched": ["a.txt"], "written": ["a.txt"]})";
    const std::string waiting_report =
        R"({"mode": "rechain", "waiting": "objects of HEAD or the index: not in the store"})";
    const std::string no_head_report =
        R"({"mode": "rechain", "conflicts": ["c.txt", 7], "written": ["a", 1], "deleted_build_bytes": 5.0, "deleted_build_outputs": []})";
    struct Case {
        const char *name;
        bool json;
        const char *report;
        std::vector<std::string> env;
        bool plan_exists;
        const char *kill_point;
        bool real_job;
    };
    const std::vector<Case> cases = {
        {"rechain-success-json", true, success_report.c_str(), {}, false, nullptr, false},
        {"rechain-waiting-json", true, waiting_report.c_str(), {}, false, nullptr, false},
        {"rechain-job-fails-plan", false, waiting_report.c_str(), {"FAKE_JOB_FAIL=1"}, true, nullptr, false},
        {"rechain-job-fails-rollback", false, waiting_report.c_str(), {"FAKE_JOB_FAIL=1"}, false, nullptr, false},
        {"rechain-stop-fails-rollback", false, waiting_report.c_str(), {"FAKE_STOP_FAIL=1"}, false, nullptr, false},
        {"rechain-job-garbage-report", false, "not json at all", {}, false, nullptr, false},
        {"rechain-job-garbage-report-plan", false, "not json at all", {}, true, nullptr, false},
        {"rechain-report-without-head", true, no_head_report.c_str(), {}, false, nullptr, false},
        {"rechain-kill-recorded", false, success_report.c_str(), {}, false, "folder-recorded", false},
        {"rechain-kill-view", false, success_report.c_str(), {}, false, "folder-view", false},
        {"rechain-kill-stopped", false, success_report.c_str(), {}, false, "folder-stopped", false},
        {"rechain-kill-old-view-removed", false, success_report.c_str(), {}, false, "folder-old-view-removed", false},
        // The four job-body points, reached through the command: the fake
        // systemd-run executes the real folder-job (FAKE_REAL_JOB), which dies
        // at the point; the plan exists, so the command refuses to roll back.
        {"rechain-kill-planned", false, "{}", {"FAKE_REAL_JOB=1"}, false, "folder-planned", true},
        {"rechain-kill-applying", false, "{}", {"FAKE_REAL_JOB=1"}, false, "folder-applying", true},
        {"rechain-kill-written", false, "{}", {"FAKE_REAL_JOB=1"}, false, "folder-written", true},
        {"rechain-kill-applied", false, "{}", {"FAKE_REAL_JOB=1"}, false, "folder-applied", true},
    };
    const std::vector<std::pair<std::string, std::string>> genv = {
        {"GIT_CONFIG_NOSYSTEM", "1"},
        {"GIT_CONFIG_GLOBAL", "/dev/null"},
        {"GIT_AUTHOR_NAME", "agent"},
        {"GIT_AUTHOR_EMAIL", "agent@x"},
        {"GIT_COMMITTER_NAME", "agent"},
        {"GIT_COMMITTER_EMAIL", "agent@x"},
        {"GIT_AUTHOR_DATE", "2020-01-01T00:00:00Z"},
        {"GIT_COMMITTER_DATE", "2020-01-01T00:00:00Z"},
    };
    for (const Case &c : cases) {
        SCOPED_TRACE(c.name);
        const GoldenBlock want = parse_golden_block(golden, c.name);
        ASSERT_FALSE(want.exit.empty()) << "Go recording missing in " << WS_PROTOCOL;
#if !defined(WS_TESTHOOKS)
        if (c.kill_point != nullptr) continue;
#endif
        ws::test::TempDir dir;
        const std::string fx = dir.path();
        for (const char *sub : {"root", "state/folders", "view", "projects", "store", "fakebin"}) {
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/" + sub));
        }
        ASSERT_TRUE(ws::test::make_socket_dir(fx + "/run"));
        {
            std::ofstream(fx + "/state/format_version") << "1\n";
        }
        const std::string config = fx + "/config.json";
        {
            std::ofstream file(config);
            file << "{\"root\":\"" << fx << "/root\",\"socket\":\"" << fx
                 << "/run/plugin.sock\",\"state\":\"" << fx << "/state\",\"view\":\"" << fx
                 << "/view\",\"projects\":\"" << fx << "/projects\",\"log_file\":\"" << fx
                 << "/audit.jsonl\",\"control\":\"" << fx
                 << "/run/control.sock\",\"project_paths\":[\"/source\"]";
            if (c.real_job) {
                file << ",\"fuse_overlayfs\":\"" << fx << "/fakebin/fuse-overlayfs\"";
            }
            file << ",\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":5,\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":2}\n";
        }
        {
            std::ofstream(fx + "/projects/p.json")
                << "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\"git\"}\n";
        }
        {
            std::ofstream fake(fx + "/fakebin/systemd-run");
            fake << fake_script;
            ::chmod((fx + "/fakebin/systemd-run").c_str(), 0755);
        }
        const std::string bare = fx + "/projects/p.git";
        ASSERT_EQ(run_git({"init", "-q", "--bare", bare}, fx, fx + "/.g-bare", genv).code, 0);
        const std::string work = fx + "/_work";
        ASSERT_TRUE(std::filesystem::create_directories(work));
        ASSERT_EQ(run_git({"init", "-q", work}, fx, fx + "/.g-winit", genv).code, 0);
        const auto wg = [&](const std::vector<std::string> &args, const std::string &tag) {
            GitRunResult r = run_git(args, work, fx + "/.g-" + tag, genv);
            EXPECT_EQ(r.code, 0) << r.err;
            return r.out;
        };
        const auto wfile = [&](const char *name, const char *body) {
            std::ofstream out(work + "/" + name);
            out << body;
        };
        wfile("a.txt", "A\n");
        (void)wg({"add", "a.txt"}, "add1");
        const std::string R = wg({"commit-tree", wg({"write-tree"}, "tr"), "-m", "root"}, "cr");
        wfile("b.txt", "B1\n");
        (void)wg({"add", "b.txt"}, "add2");
        const std::string B1 = wg({"commit-tree", wg({"write-tree"}, "tb"), "-p", R, "-m", "base"}, "cb");
        wfile("c.txt", "C\n");
        (void)wg({"add", "c.txt"}, "add3");
        const std::string P = wg({"commit-tree", wg({"write-tree"}, "tp"), "-p", B1, "-m", "published"}, "cp");
        ASSERT_EQ(run_git({"--git-dir=" + bare, "fetch", "-q", work, P + ":refs/heads/published"}, fx,
                          fx + "/.g-fetch", genv).code, 0);
        std::filesystem::remove_all(work);
        std::filesystem::create_directories(fx + "/root/snapshots/1/fs");
        std::filesystem::create_directories(fx + "/root/snapshots/1/work");
        {
            std::ofstream meta(fx + "/root/metadata.db");
            meta << "{\"version\": 1, \"next\": 2, \"snaps\": [{\"id\": \"1\", \"name\": \"p.1.git-" << P
                 << "\", \"parent\": \"\", \"kind\": \"committed\", \"size\": 0, \"inodes\": 0, \"created\": 0, \"updated\": 0}]}\n";
        }
        if (c.real_job) {
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/folders/leased.repo/leased.git/refs/heads"));
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/folders/leased.repo/leased.git/objects/info"));
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/folders/hooks"));
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/store/upper"));
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/store/work"));
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/store/trash"));
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/lower1"));
            const std::string repo = fx + "/folders/leased.repo/leased.git";
            std::ofstream(repo + "/HEAD") << B1 << "\n";
            std::ofstream(repo + "/config") << "[core]\n\trepositoryformatversion = 0\n\tbare = false\n";
            std::ofstream(repo + "/objects/info/alternates") << bare << "/objects\n";
            std::vector<std::pair<std::string, std::string>> read_tree_env = genv;
            read_tree_env.emplace_back("GIT_DIR", repo);
            read_tree_env.emplace_back("GIT_INDEX_FILE", repo + "/index");
            ASSERT_EQ(run_git({"read-tree", B1}, fx, fx + "/.g-read-tree", read_tree_env).code, 0);
            std::ofstream(fx + "/store/upper/.git") << "gitdir: " << repo << "\n";
            std::ofstream(fx + "/lower1/a.txt") << "A\n";
            std::ofstream(fx + "/lower1/b.txt") << "B1\n";
            ASSERT_EQ(::symlink(WS_FUSE_BIN, (fx + "/fakebin/fuse-overlayfs").c_str()), 0);
        }
        if (c.plan_exists) {
            std::filesystem::create_directories(fx + "/store/rechain-plan");
            std::ofstream(fx + "/store/rechain-plan/plan.json") << "{}\n";
        }
        const std::string report_path = fx + "/report.json";
        {
            std::ofstream report(report_path);
            report << c.report << "\n";
        }
        {
            std::ofstream record(fx + "/state/folders/leased.json");
            record << "{\"id\": \"leased\", \"project\": \"p\", \"owner_uid\": " << ::geteuid()
                   << ", \"owner_gid\": " << ::getegid()
                   << ", \"kind\": \"git\", \"generation\": \"\", \"lowers\": "
                   << (c.real_job ? "[\"" + fx + "/lower1\"]" : "[]")
                   << ", \"view\": \"folder-leased-1\", \"views\": 1, \"mount\": \"\", \"parent\": \"\", \"path_in_container\": \"\", \"store\": \""
                   << fx << "/store\", \"max_upper_bytes\": 0, \"trash_max_bytes\": 0, \"created\": \"2026-12-16T00:00:00Z\", \"git\": {\"base\": \""
                   << B1 << "\", \"gen_commit\": \"\", \"head\": \"" << P
                   << "\", \"materialized\": null, \"conflicts\": null, \"sent_objects\": \"\", \"repo\": \"" << fx
                   << "/folders/leased.repo/leased.git\", \"repo_parent\": \"" << fx
                   << "/folders/leased.repo\", \"repo_mount\": \"\", \"empty_hooks\": \"" << fx
                   << "/folders/hooks\", \"canonical\": \"" << fx
                   << "/projects/p.git\", \"rechains\": 0, \"cleaned\": null, \"shadow\": null, \"shadow_refused\": null, \"waiting\": null, \"waiting_rechain\": null}}\n";
        }
        ServeChild serve;
        ASSERT_TRUE(serve.start(config, fx + "/serve.log", fx + "/run/plugin.sock"));
        const std::string out_path = fx + "/stdout", err_path = fx + "/stderr";
        const pid_t parent = ::getpid();
        const pid_t pid = ::fork();
        ASSERT_NE(pid, -1);
        if (pid == 0) {
            const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (out < 0 || err < 0 || ::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent ||
                ::dup2(out, 1) < 0 || ::dup2(err, 2) < 0) {
                ::_exit(127);
            }
            ::clearenv();
            ::setenv("PATH", (fx + "/fakebin:/usr/bin:/bin").c_str(), 1);
            ::setenv("FAKE_LOG", (fx + "/fake.log").c_str(), 1);
            ::setenv("FAKE_REPORT", report_path.c_str(), 1);
            for (const std::string &entry : c.env) {
                const auto eq = entry.find('=');
                if (eq != std::string::npos) ::setenv(entry.substr(0, eq).c_str(), entry.substr(eq + 1).c_str(), 1);
            }
            if (c.kill_point != nullptr) ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", c.kill_point, 1);
            std::vector<std::string> arguments = {WS_CONTROL, "folder", "-config", config,
                                                  "-op", "rechain", "-id", "leased", "-base", P};
            if (c.json) arguments.push_back("-json");
            std::vector<char *> argv;
            for (auto &argument : arguments) argv.push_back(argument.data());
            argv.push_back(nullptr);
            ::execv(WS_CONTROL, argv.data());
            ::_exit(127);
        }
        int status = 0;
        ASSERT_EQ(::waitpid(pid, &status, 0), pid);
        serve.stop();
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? -WTERMSIG(status) : -1;

        std::string audit_text;
        {
            std::istringstream in(ws::test::read_file(fx + "/audit.jsonl"));
            for (std::string line; std::getline(in, line);) {
                if (line.find("\"op\":\"folder\"") != std::string::npos) audit_text += line + "\n";
            }
        }
        const std::string self = WS_CONTROL;
        const std::string self_dir = std::filesystem::path(self).parent_path().string();
        const std::string fake_log = fx + "/fake.log";
        const auto norm = [&](std::string text) {
            const auto replace_all = [](std::string &s, const std::string &from, const std::string &to) {
                if (from.empty()) return;
                for (std::size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) {
                    s.replace(at, from.size(), to);
                }
            };
            replace_all(text, self, "<self>");
            replace_all(text, self_dir, "<bin>");
            replace_all(text, report_path, "<report>");
            replace_all(text, fake_log, "<fake-log>");
            const std::vector<std::pair<std::string, std::string>> oids = {
                {R, "<R>"}, {B1, "<B1>"}, {P, "<P>"}};
            for (const auto &[from, to] : oids) replace_all(text, from, to);
            return normalize_no_base(std::move(text), fx);
        };
        EXPECT_EQ(std::to_string(code), want.exit) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(ws::test::read_file(out_path)), want.out) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(ws::test::read_file(err_path)), want.err) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(audit_text), want.audit) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(ws::test::read_file(fake_log)), want.calls) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(root_state_snapshot(fx)) + "\n", want.disk) << "Go golden:\n" << golden;
    }
}

// recoverOne's rechain arms (folder.go:1470-1514) on the fake systemd-run
// fixture: rolled forward from the record, rolled forward from the plan,
// rolled back before the plan, and recovery's own dial. Recorded from Go's
// workspaced (release hooks).
TEST(FolderOpsGo, RechainRecoverMatchesRecordedGo) {
    const std::string golden = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-rechain-recover.golden");
    const std::string fake_script = R"SH(#!/bin/sh
echo "$@" >> "$FAKE_LOG"
case "$*" in
*"/usr/bin/systemctl --user is-active"*)
  echo inactive; exit 0 ;;
*"/usr/bin/systemctl"*)
  exit 0 ;;
*"-folder-job@"*)
  case "$*" in
  *"folder leased settle"*) exit 0 ;;
  *"folder leased rechain"*)
    cat "$FAKE_REPORT"; exit 0 ;;
  esac
  exit 0 ;;
*-folder@*|*-folder-git@*)
  exit 0 ;;
esac
exit 0
)SH";
    const std::string success_report =
        R"({"base": "x", "conflicts": ["c.txt"], "deleted": ["old.txt"], "deleted_build_bytes": 123, "deleted_build_outputs": ["out.o"], "dropped_same_as_new_lower": ["lib.h"], "head": "headfix", "mode": "rechain", "resumed": false, "skipped_gitlinks": [], "touched": ["a.txt"], "written": ["a.txt"]})";
    struct Case {
        const char *name;
        const char *state;
        bool view_exists;
        bool plan_exists;
        bool serve;
    };
    const std::vector<Case> cases = {
        {"recover-from-record", "finished", true, true, true},
        {"recover-from-plan", "pending", true, true, true},
        {"recover-rollback", "original", true, false, true},
        {"recover-dial-missing", "original", true, false, false},
    };
    const std::vector<std::pair<std::string, std::string>> genv = {
        {"GIT_CONFIG_NOSYSTEM", "1"},
        {"GIT_CONFIG_GLOBAL", "/dev/null"},
        {"GIT_AUTHOR_NAME", "agent"},
        {"GIT_AUTHOR_EMAIL", "agent@x"},
        {"GIT_COMMITTER_NAME", "agent"},
        {"GIT_COMMITTER_EMAIL", "agent@x"},
        {"GIT_AUTHOR_DATE", "2020-01-01T00:00:00Z"},
        {"GIT_COMMITTER_DATE", "2020-01-01T00:00:00Z"},
    };
    for (const Case &c : cases) {
        SCOPED_TRACE(c.name);
        const GoldenBlock want = parse_golden_block(golden, c.name);
        ASSERT_FALSE(want.exit.empty()) << "Go recording missing in " << WS_PROTOCOL;
        ws::test::TempDir dir;
        const std::string fx = dir.path();
        for (const char *sub : {"root", "state/folders", "view", "projects", "store", "fakebin"}) {
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/" + sub));
        }
        ASSERT_TRUE(ws::test::make_socket_dir(fx + "/run"));
        {
            std::ofstream(fx + "/state/format_version") << "1\n";
        }
        const std::string config = fx + "/config.json";
        {
            std::ofstream file(config);
            file << "{\"root\":\"" << fx << "/root\",\"socket\":\"" << fx
                 << "/run/plugin.sock\",\"state\":\"" << fx << "/state\",\"view\":\"" << fx
                 << "/view\",\"projects\":\"" << fx << "/projects\",\"log_file\":\"" << fx
                 << "/audit.jsonl\",\"control\":\"" << fx
                 << "/run/control.sock\",\"project_paths\":[\"/source\"],\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":5,\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":2}\n";
        }
        {
            std::ofstream(fx + "/projects/p.json")
                << "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\"git\"}\n";
        }
        {
            std::ofstream fake(fx + "/fakebin/systemd-run");
            fake << fake_script;
            ::chmod((fx + "/fakebin/systemd-run").c_str(), 0755);
        }
        const std::string bare = fx + "/projects/p.git";
        ASSERT_EQ(run_git({"init", "-q", "--bare", bare}, fx, fx + "/.g-bare", genv).code, 0);
        const std::string work = fx + "/_work";
        ASSERT_TRUE(std::filesystem::create_directories(work));
        ASSERT_EQ(run_git({"init", "-q", work}, fx, fx + "/.g-winit", genv).code, 0);
        const auto wg = [&](const std::vector<std::string> &args, const std::string &tag) {
            GitRunResult r = run_git(args, work, fx + "/.g-" + tag, genv);
            EXPECT_EQ(r.code, 0) << r.err;
            return r.out;
        };
        const auto wfile = [&](const char *name, const char *body) {
            std::ofstream out(work + "/" + name);
            out << body;
        };
        wfile("a.txt", "A\n");
        (void)wg({"add", "a.txt"}, "add1");
        const std::string R = wg({"commit-tree", wg({"write-tree"}, "tr"), "-m", "root"}, "cr");
        wfile("b.txt", "B1\n");
        (void)wg({"add", "b.txt"}, "add2");
        const std::string B1 = wg({"commit-tree", wg({"write-tree"}, "tb"), "-p", R, "-m", "base"}, "cb");
        wfile("c.txt", "C\n");
        (void)wg({"add", "c.txt"}, "add3");
        const std::string P = wg({"commit-tree", wg({"write-tree"}, "tp"), "-p", B1, "-m", "published"}, "cp");
        ASSERT_EQ(run_git({"--git-dir=" + bare, "fetch", "-q", work, P + ":refs/heads/published"}, fx,
                          fx + "/.g-fetch", genv).code, 0);
        std::filesystem::remove_all(work);
        std::filesystem::create_directories(fx + "/root/snapshots/1/fs");
        std::filesystem::create_directories(fx + "/root/snapshots/1/work");
        if (c.view_exists) {
            std::filesystem::create_directories(fx + "/root/snapshots/3/fs");
            std::filesystem::create_directories(fx + "/root/snapshots/3/work");
        }
        {
            std::ofstream meta(fx + "/root/metadata.db");
            meta << "{\"version\": 1, \"next\": 3, \"snaps\": [{\"id\": \"1\", \"name\": \"p.1.git-" << P
                 << "\", \"parent\": \"\", \"kind\": \"committed\", \"size\": 0, \"inodes\": 0, \"created\": 0, \"updated\": 0}";
            if (c.view_exists) {
                meta << ", {\"id\": \"3\", \"name\": \"folder-leased-2\", \"parent\": \"p.1.git-" << P
                     << "\", \"kind\": \"view\", \"size\": 0, \"inodes\": 0, \"created\": 0, \"updated\": 0}";
            }
            meta << "]}\n";
        }
        if (c.plan_exists) {
            std::filesystem::create_directories(fx + "/store/rechain-plan");
            std::ofstream(fx + "/store/rechain-plan/plan.json") << "{}\n";
        }
        {
            std::ofstream report(fx + "/report.json");
            report << success_report << "\n";
        }
        const std::string lower = fx + "/root/snapshots/1/fs";
        const std::string state(c.state);
        ws::FolderRecord rec;
        rec.id = "leased";
        rec.project = "p";
        rec.owner_uid = ::geteuid();
        rec.owner_gid = ::getegid();
        rec.kind = "git";
        rec.store = fx + "/store";
        rec.created = "2026-12-16T00:00:00Z";
        rec.view = state == "finished" ? "folder-leased-2" : "folder-leased-1";
        rec.views = state == "finished" ? 2 : 1;
        if (state == "finished") {
            rec.generation = "p.1.git-" + P;
            rec.lowers = {lower};
        }
        ws::FolderGit git_part;
        git_part.base = state == "finished" ? P : B1;
        git_part.gen_commit = state == "finished" ? P : "";
        git_part.head = state == "finished" ? "headfix" : P;
        git_part.repo = fx + "/folders/leased.repo/leased.git";
        git_part.repo_parent = fx + "/folders/leased.repo";
        git_part.empty_hooks = fx + "/folders/hooks";
        git_part.canonical = fx + "/projects/p.git";
        if (state == "finished") {
            git_part.rechains = 1;
            git_part.conflicts = {"c.txt"};
            git_part.cleaned = ws::FolderCleaned{P, 1, 123};
        }
        rec.git = git_part;
        if (state == "pending") {
            rec.pending = ws::FolderPending{"rechain", {}, P, B1, {lower}};
        }
        const ws::Layout layout{fx + "/root", fx + "/state", fx + "/projects", fx + "/run/control.sock"};
        auto saved = ws::save_folder(layout, rec);
        ASSERT_TRUE(saved) << (saved ? "" : saved.error().to_string());
        {
            std::ofstream journal(fx + "/state/folders/leased.rechain");
            journal << "{\"base\":\"" << P << "\",\"old_base\":\"" << B1 << "\",\"generation\":\"p.1.git-" << P
                    << "\",\"view\":\"folder-leased-2\",\"old_view\":\"folder-leased-1\",\"lowers\":[\"" << lower
                    << "\"],\"started\":\"2026-12-16T00:00:00Z\"}\n";
        }
        ServeChild serve;
        if (c.serve) {
            ASSERT_TRUE(serve.start(config, fx + "/serve.log", fx + "/run/plugin.sock"));
        }
        const std::string out_path = fx + "/stdout", err_path = fx + "/stderr";
        const pid_t parent = ::getpid();
        const pid_t pid = ::fork();
        ASSERT_NE(pid, -1);
        if (pid == 0) {
            const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (out < 0 || err < 0 || ::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent ||
                ::dup2(out, 1) < 0 || ::dup2(err, 2) < 0) {
                ::_exit(127);
            }
            ::clearenv();
            ::setenv("PATH", (fx + "/fakebin:/usr/bin:/bin").c_str(), 1);
            ::setenv("FAKE_LOG", (fx + "/fake.log").c_str(), 1);
            ::setenv("FAKE_REPORT", (fx + "/report.json").c_str(), 1);
            std::vector<std::string> arguments = {WS_CONTROL, "folder", "-config", config, "-op", "recover"};
            std::vector<char *> argv;
            for (auto &argument : arguments) argv.push_back(argument.data());
            argv.push_back(nullptr);
            ::execv(WS_CONTROL, argv.data());
            ::_exit(127);
        }
        int status = 0;
        ASSERT_EQ(::waitpid(pid, &status, 0), pid);
        serve.stop();
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? -WTERMSIG(status) : -1;

        std::string audit_text;
        {
            std::istringstream in(ws::test::read_file(fx + "/audit.jsonl"));
            for (std::string line; std::getline(in, line);) {
                if (line.find("\"op\":\"folder\"") != std::string::npos) audit_text += line + "\n";
            }
        }
        const std::string self = WS_CONTROL;
        const std::string self_dir = std::filesystem::path(self).parent_path().string();
        const auto norm = [&](std::string text) {
            const auto replace_all = [](std::string &s, const std::string &from, const std::string &to) {
                if (from.empty()) return;
                for (std::size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) {
                    s.replace(at, from.size(), to);
                }
            };
            replace_all(text, self, "<self>");
            replace_all(text, self_dir, "<bin>");
            const std::vector<std::pair<std::string, std::string>> oids = {
                {R, "<R>"}, {B1, "<B1>"}, {P, "<P>"}};
            for (const auto &[from, to] : oids) replace_all(text, from, to);
            return normalize_no_base(std::move(text), fx);
        };
        EXPECT_EQ(std::to_string(code), want.exit) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(ws::test::read_file(out_path)), want.out) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(ws::test::read_file(err_path)), want.err) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(audit_text), want.audit) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(ws::test::read_file(fx + "/fake.log")), want.calls) << "Go golden:\n" << golden;
        EXPECT_EQ(norm(root_state_snapshot(fx)) + "\n", want.disk) << "Go golden:\n" << golden;
    }
}

// Ruling R22: a git-less folder record on rechain would panic in Go at the
// descendant check; the port refuses with exit 2 naming the missing git record.
TEST(FolderOpsGo, RechainGitNullRecordRefusesR22) {
    ws::test::TempDir dir;
    const std::string fx = dir.path();
    for (const char *sub : {"root", "state/folders", "view", "projects"}) {
        ASSERT_TRUE(std::filesystem::create_directories(fx + "/" + sub));
    }
    ASSERT_TRUE(ws::test::make_socket_dir(fx + "/run"));
    std::ofstream(fx + "/state/format_version") << "1\n";
    const std::string config = fx + "/config.json";
    {
        std::ofstream file(config);
        file << "{\"root\":\"" << fx << "/root\",\"socket\":\"" << fx
             << "/run/plugin.sock\",\"state\":\"" << fx << "/state\",\"view\":\"" << fx
             << "/view\",\"projects\":\"" << fx << "/projects\",\"log_file\":\"" << fx
             << "/audit.jsonl\",\"control\":\"" << fx
             << "/run/control.sock\",\"project_paths\":[\"/source\"],\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":5,\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":2}\n";
    }
    {
        std::ofstream(fx + "/projects/p.json")
            << "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\"git\"}\n";
    }
    {
        std::ofstream meta(fx + "/root/metadata.db");
        meta << "{\"version\": 1, \"next\": 1, \"snaps\": []}\n";
    }
    const std::vector<std::pair<std::string, std::string>> genv = {
        {"GIT_CONFIG_NOSYSTEM", "1"}, {"GIT_CONFIG_GLOBAL", "/dev/null"},
        {"GIT_AUTHOR_NAME", "agent"}, {"GIT_AUTHOR_EMAIL", "agent@x"},
        {"GIT_COMMITTER_NAME", "agent"}, {"GIT_COMMITTER_EMAIL", "agent@x"},
        {"GIT_AUTHOR_DATE", "2020-01-01T00:00:00Z"}, {"GIT_COMMITTER_DATE", "2020-01-01T00:00:00Z"}};
    const std::string bare = fx + "/projects/p.git";
    ASSERT_EQ(run_git({"init", "-q", "--bare", bare}, fx, fx + "/.g-bare", genv).code, 0);
    const std::string work = fx + "/_work";
    ASSERT_TRUE(std::filesystem::create_directories(work));
    ASSERT_EQ(run_git({"init", "-q", work}, fx, fx + "/.g-winit", genv).code, 0);
    const auto wg = [&](const std::vector<std::string> &args, const std::string &tag) {
        GitRunResult r = run_git(args, work, fx + "/.g-" + tag, genv);
        EXPECT_EQ(r.code, 0) << r.err;
        return r.out;
    };
    std::ofstream(work + "/a.txt") << "A\n";
    (void)wg({"add", "a.txt"}, "add1");
    const std::string P = wg({"commit-tree", wg({"write-tree"}, "tr"), "-m", "root"}, "cr");
    ASSERT_EQ(run_git({"--git-dir=" + bare, "fetch", "-q", work, P + ":refs/heads/published"}, fx,
                      fx + "/.g-fetch", genv).code, 0);
    std::filesystem::remove_all(work);
    ws::FolderRecord rec;
    rec.id = "leased";
    rec.project = "p";
    rec.owner_uid = ::geteuid();
    rec.owner_gid = ::getegid();
    rec.kind = "overlay";
    rec.store = fx + "/store";
    rec.view = "folder-leased-1";
    rec.views = 1;
    rec.created = "2026-12-16T00:00:00Z";
    const ws::Layout layout{fx + "/root", fx + "/state", fx + "/projects", fx + "/run/control.sock"};
    auto saved = ws::save_folder(layout, rec);
    ASSERT_TRUE(saved) << (saved ? "" : saved.error().to_string());
    ServeChild serve;
    ASSERT_TRUE(serve.start(config, fx + "/serve.log", fx + "/run/plugin.sock"));
    const std::string out_path = fx + "/stdout", err_path = fx + "/stderr";
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    ASSERT_NE(pid, -1);
    if (pid == 0) {
        const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (out < 0 || err < 0 || ::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent ||
            ::dup2(out, 1) < 0 || ::dup2(err, 2) < 0) {
            ::_exit(127);
        }
        ::clearenv();
        ::setenv("PATH", "/usr/bin:/bin", 1);
        std::vector<std::string> arguments = {WS_CONTROL, "folder", "-config", config,
                                              "-op", "rechain", "-id", "leased", "-base", P};
        std::vector<char *> argv;
        for (auto &argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        ::execv(WS_CONTROL, argv.data());
        ::_exit(127);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    serve.stop();
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 2);
    const std::string err = ws::test::read_file(err_path);
    EXPECT_NE(err.find("msg=\"folder rechain: folder leased has no git record\""), std::string::npos) << err;
    EXPECT_FALSE(std::filesystem::exists(fx + "/state/folders/leased.rechain"));
}

TEST(FolderOpsGo, RefusalsMatchRecordedGo) {
    const std::vector<std::pair<std::string, std::vector<std::string>>> cases{
        {"lease-no-pid", {"-op", "lease", "-id", "missing"}},
        {"lease-acquire", {"-op", "lease", "-id", "leased", "-pid", std::to_string(::getpid()), "-label", "go-holder"}},
        {"lease-missing-holder", {"-op", "lease", "-id", "leased", "-pid", "999999999"}},
        {"unlease-missing", {"-op", "unlease", "-id", "missing"}},
        {"unlease-live", {"-op", "unlease", "-id", "leased", "-pid", std::to_string(::getpid())}},
        {"create-bad-id", {"-op", "create", "-project", "p", "-id", "Bad_Name"}},
        {"create-exists", {"-op", "create", "-project", "p", "-id", "leased"}},
        {"release-missing", {"-op", "release", "-id", "missing"}},
        {"release-wrong-owner", {"-op", "release", "-id", "foreign"}},
        {"release-live-lease", {"-op", "release", "-id", "leased"}},
        {"recover-empty", {"-op", "recover"}},
        {"recover-peer-refused", {"-op", "recover", "-id", "peer"}},
        {"undelete-missing-id", {"-op", "undelete"}},
        {"undelete-bad-path", {"-op", "undelete", "-id", "missing", "/absolute"}},
        {"undelete-missing", {"-op", "undelete", "-id", "missing"}},
        {"undelete-wrong-owner", {"-op", "undelete", "-id", "foreign"}},
        {"rechain-missing", {"-op", "rechain", "-id", "missing", "-base", std::string(40, 'a')}},
        {"rechain-wrong-owner", {"-op", "rechain", "-id", "foreign", "-base", std::string(40, 'a')}},
    };
    const std::string create_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-create-refusals.golden");
    const std::string release_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-release-refusals.golden");
    const std::string release_live_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-release-live-refusal.golden");
    const std::string unlease_live_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-unlease-live.golden");
    const std::string recover_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-recover-refusals.golden");
    const std::string undelete_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-undelete-refusals.golden");
    const std::string rechain_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-rechain-refusals.golden");
    for (const auto &[name, command] : cases) {
        const std::string &want = name == "release-live-lease" ? release_live_want : name == "unlease-live" ? unlease_live_want : name.starts_with("release-") ? release_want : name.starts_with("recover-") ? recover_want : name.starts_with("undelete-") ? undelete_want : name.starts_with("rechain-") ? rechain_want : create_want;
        ws::test::TempDir dir;
        const Result run = folder_refusal(dir, command);
        const std::string actual = "exit=" + std::to_string(run.code) + "\nstdout=" + std::string(run.out.empty() ? "''" : run.out) +
                                   "\nstderr=" + fold(run.err) + "\n";
        if (name == "lease-acquire") {
            EXPECT_EQ(actual.find("exit=0\n"), 0u) << name << " Go golden:\n" << want << "C++ result:\n" << actual;
            EXPECT_NE(run.out.find("leased leased by pid " + std::to_string(::getpid())), std::string::npos)
                << name << " Go golden:\n" << want << "C++ result:\n" << actual;
        } else if (name == "unlease-live") {
            EXPECT_EQ(actual.find("exit=0\nstdout=unleased leased\n"), 0u) << name << " Go golden:\n" << want << "C++ result:\n" << actual;
        } else {
            EXPECT_EQ(actual.find(name == "recover-empty" ? "exit=0\n" : "exit=2\n"), 0u) << name << " Go golden:\n" << want << "C++ result:\n" << actual;
            EXPECT_TRUE(run.out.empty()) << name << " Go golden:\n" << want << "C++ result:\n" << actual;
        }
        const std::string marker = name == "lease-no-pid" ? "folder lease missing needs -pid" :
                                   name == "lease-acquire" ? "folder leased" :
                                   name == "lease-missing-holder" ? "folder lease leased refused: holder pid 999999999 does not exist" :
                                   name == "unlease-live" ? "folder unleased" :
                                   name == "create-bad-id" ? "folder id \\\"Bad_Name\\\" must match ^[a-z0-9][a-z0-9-]{0,47}$" :
                                   name == "create-exists" ? "folder leased exists" :
                                   name == "release-wrong-owner" ? "folder foreign belongs to uid " + std::to_string(::geteuid() + 1) + ", not to the caller (uid " + std::to_string(::geteuid() + 2) + ")" :
                                   name == "release-live-lease" ? "folder release leased refused: it is leased by pid " + std::to_string(::getpid()) :
                                   name == "recover-peer-refused" ? "folder -op create|release|ls|rechain|status|undelete|recover|shadow|tick" :
                                   name == "undelete-missing-id" ? "folder -op undelete needs -id" :
                                   name == "undelete-bad-path" ? "folder undelete: path \\\"/absolute\\\" must be relative and must not start with '-'" :
                                   name == "undelete-wrong-owner" ? "folder foreign belongs to uid " + std::to_string(::geteuid() + 1) + ", not to the caller (uid " + std::to_string(::geteuid() + 2) + ")" :
                                   name == "rechain-wrong-owner" ? "folder foreign belongs to uid " + std::to_string(::geteuid() + 1) + ", not to the caller (uid " + std::to_string(::geteuid() + 2) + ")" :
                                   "folder missing does not exist";
        EXPECT_NE(want.find("[" + name + "]"), std::string::npos) << name;
        if (name != "recover-empty") {
            const std::string observed = name == "unlease-live" ? fold(run.err) + run.out : fold(run.err);
            EXPECT_NE(observed.find(marker), std::string::npos) << name << " Go golden:\n" << want << "C++ result:\n" << actual;
        }
    }
}

} // namespace
