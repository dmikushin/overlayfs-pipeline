// SPDX-License-Identifier: GPL-2.0-or-later
//
// The runtime gate's state machine against the Go daemon on one fixture: a
// project whose generation is missing. A restore started by a gated
// `folder -op create` request blocks reading a FIFO in place of the config,
// so a second gated request meets the running state; writing invalid config
// bytes makes the restore fail, and a third gated request meets
// restoring-failed. Go's side is recorded in tests/runtime_gate/go.golden.json
// by tests/runtime_gate/record_go.py; this test also runs the live Go daemon
// on the same fixture and compares both.
//
// Reported values:
// - the three replies: exit code and refusal text;
// - the argv and environment of the request supervisor and restore-runtime
//   processes the daemon launched (env compared as a set: POSIX env order is
//   not meaningful);
// - the daemon's restore log lines (the state machine's own records), its
//   audit records from the first gated request on (the reaper and daemon
//   stop/start records are outside the state machine), and the persisted
//   restore series.
//
// Normalized values: the fixture root and daemon executable paths, times,
// pids and ids; environment PATH/HOME values and the peer uid.

#include "core/git_source.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/project.hpp"
#include "support.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

#ifndef WS_CONTROL
#error "WS_CONTROL must name wscore_control"
#endif
#ifndef WS_REPO
#error "WS_REPO must name the repository root"
#endif

namespace {

using namespace std::chrono_literals;

std::string read_bytes(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_bytes(const std::string &path, std::string_view bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void mkdirs(const std::string &path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
}

pid_t spawn_child(const std::vector<std::string> &words, const std::vector<std::string> &env,
                  const std::string &log_path, const std::string &cwd = {}) {
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid != 0) {
        return pid;
    }
    if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
        ::_exit(127);
    }
    const int log = ::open(log_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (log < 0 || ::dup2(log, STDOUT_FILENO) < 0 || ::dup2(log, STDERR_FILENO) < 0) {
        ::_exit(127);
    }
    if (log > STDERR_FILENO) {
        ::close(log);
    }
    if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
        ::_exit(127);
    }
    std::vector<char *> argv_p;
    for (const std::string &word : words) {
        argv_p.push_back(const_cast<char *>(word.c_str()));
    }
    argv_p.push_back(nullptr);
    std::vector<char *> env_p;
    for (const std::string &entry : env) {
        env_p.push_back(const_cast<char *>(entry.c_str()));
    }
    env_p.push_back(nullptr);
    ::execve(argv_p[0], argv_p.data(), env_p.data());
    ::_exit(127);
}

/// Waits for PID up to TIMEOUT; exits=true and the status when it ended.
bool wait_exit(pid_t pid, std::chrono::milliseconds timeout, int &status, bool &exited) {
    exited = false;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        const pid_t got = ::waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            exited = true;
            return true;
        }
        if (got < 0 && errno != EINTR) {
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        ::usleep(5000);
    }
}

int run_wait(pid_t pid, std::chrono::milliseconds timeout) {
    int status = 0;
    bool exited = false;
    if (!wait_exit(pid, timeout, status, exited) || !exited) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void stop_pid(pid_t &pid) {
    if (pid <= 0) {
        return;
    }
    ::kill(pid, SIGTERM);
    int status = 0;
    bool exited = false;
    if (!wait_exit(pid, 5s, status, exited) || !exited) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
    }
    pid = -1;
}

std::vector<std::string> base_env() {
    return {std::string("PATH=") + (std::getenv("PATH") ? std::getenv("PATH") : "/usr/bin:/bin"),
            std::string("HOME=") + (std::getenv("HOME") ? std::getenv("HOME") : "/root")};
}

std::string trim(const std::string &text) { return ws::trim_space(text); }

std::vector<std::string> split_nul(const std::string &data) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < data.size()) {
        std::size_t end = data.find('\0', at);
        if (end == std::string::npos) {
            end = data.size();
        }
        if (end > at) {
            out.emplace_back(data.substr(at, end - at));
        }
        at = end + 1;
    }
    return out;
}

struct ProcInfo {
    std::vector<std::string> argv;
    std::vector<std::string> env;
};

std::vector<ProcInfo> scan_fixture_restore_procs(const std::string &root) {
    std::vector<ProcInfo> out;
    DIR *proc = ::opendir("/proc");
    if (proc == nullptr) {
        return out;
    }
    while (dirent *entry = ::readdir(proc)) {
        const std::string name(entry->d_name);
        if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) { return c >= '0' && c <= '9'; })) {
            continue;
        }
        const std::string base = "/proc/" + name;
        std::vector<std::string> argv = split_nul(read_bytes(base + "/cmdline"));
        bool is_restore = false;
        bool in_fixture = false;
        for (const std::string &arg : argv) {
            if (arg == "restore-runtime") {
                is_restore = true;
            }
            if (arg.find(root) != std::string::npos) {
                in_fixture = true;
            }
        }
        if (!is_restore || !in_fixture) {
            continue;
        }
        ProcInfo info;
        info.argv = std::move(argv);
        info.env = split_nul(read_bytes(base + "/environ"));
        out.push_back(std::move(info));
    }
    ::closedir(proc);
    return out;
}

std::string regex_sub(const std::string &text, const std::string &pattern,
                      const std::function<std::string(const std::smatch &)> &make) {
    const std::regex re(pattern);
    std::string out;
    std::size_t at = 0;
    for (std::sregex_iterator it(text.begin(), text.end(), re), end; it != end; ++it) {
        const std::smatch &match = *it;
        out.append(text, at, static_cast<std::size_t>(match.position()) - at);
        out += make(match);
        at = static_cast<std::size_t>(match.position() + match.length());
    }
    out.append(text, at, std::string::npos);
    return out;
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

std::string normalize_text(std::string text, const std::string &root, const std::string &binary) {
    text = replace_all(std::move(text), binary, "<self>");
    text = replace_all(std::move(text), root, "<root>");
    text = regex_sub(text, R"re("peer_cmdline":\{[^}]*\})re",
                     [](const std::smatch &) { return std::string("\"peer_cmdline\":<peer_cmdline>"); });
    text = regex_sub(text, R"(time=[^ ]+)", [](const std::smatch &) { return std::string("time=<time>"); });
    text = regex_sub(text,
                     R"re([0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(\.[0-9]+)?(Z|[+-][0-9]{2}:[0-9]{2}))re",
                     [](const std::smatch &) { return std::string("<time>"); });
    text = regex_sub(text, R"(\b(pid|request|invocation)=[^ \n]+)", [](const std::smatch &m) {
        const std::string key = m[1].str();
        return key + "=<" + key + ">";
    });
    text = regex_sub(
        text, R"re("(pid|request|invocation|ref|child|peer_pid|daemon_pid|time|since|next|created)":("[^"]*"|[0-9]+))re",
        [](const std::smatch &m) {
            const std::string key = m[1].str();
            return "\"" + key + "\":<" + key + ">";
        });
    return text;
}

std::string normalize_env(const std::string &entry, const std::string &root, const std::string &binary) {
    const std::size_t eq = entry.find('=');
    if (eq != std::string::npos) {
        const std::string key = entry.substr(0, eq);
        if (key == "PATH" || key == "HOME") {
            return key + "=<" + key + ">";
        }
        if (key == "BUILD_SNAPSHOTTER_PEER_UID") {
            return key + "=<uid>";
        }
    }
    return normalize_text(entry, root, binary);
}

std::string join_list(const std::vector<std::string> &items, std::string_view sep = "\n") {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            out.append(sep);
        }
        out += items[i];
    }
    return out;
}

struct Reply {
    bool replied = false;
    int exit = -1;
    std::string error;
};

Reply request_reply(const std::string &sock_path, const std::vector<std::string> &argv, const std::string &dir,
                    int seq) {
    Reply reply;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return reply;
    }
    timeval tv{30, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (sock_path.size() >= sizeof addr.sun_path) {
        ::close(fd);
        return reply;
    }
    std::memcpy(addr.sun_path, sock_path.data(), sock_path.size());
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return reply;
    }
    const std::string line = ws::json::Value::object({{"argv", ws::json::Value::strings(argv)}}).dump() + "\n";
    std::vector<int> files;
    for (const char *name : {"in", "out", "err"}) {
        const std::string path = dir + "/" + name + "-" + std::to_string(seq) + "-" + std::to_string(::getpid());
        files.push_back(::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600));
    }
    if (std::any_of(files.begin(), files.end(), [](int f) { return f < 0; })) {
        for (int f : files) {
            if (f >= 0) {
                ::close(f);
            }
        }
        ::close(fd);
        return reply;
    }
    iovec iov {};
    iov.iov_base = const_cast<char *>(line.data());
    iov.iov_len = line.size();
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    std::vector<char> control(CMSG_SPACE(files.size() * sizeof(int)));
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
    cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(files.size() * sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), files.data(), files.size() * sizeof(int));
    if (::sendmsg(fd, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(line.size())) {
        std::string data;
        char bytes[8192];
        while (data.find('\n') == std::string::npos) {
            const ssize_t n = ::read(fd, bytes, sizeof bytes);
            if (n <= 0) {
                break;
            }
            data.append(bytes, static_cast<std::size_t>(n));
        }
        if (const auto parsed = ws::json::parse(data); parsed && parsed->is_object()) {
            reply.replied = true;
            if (const auto *code = parsed->field("exit"); code != nullptr && code->kind() == ws::json::Value::Kind::Int) {
                reply.exit = static_cast<int>(code->integer());
            }
            if (const auto *error = parsed->field("error");
                error != nullptr && error->kind() == ws::json::Value::Kind::String) {
                reply.error = error->str();
            }
        }
    }
    ::close(fd);
    for (int f : files) {
        ::close(f);
    }
    return reply;
}

void write_project_record(const std::string &root, bool restart_no) {
    const std::string file = "version: 1\nproject: missing\npath: " + root + "/src/missing\n" +
                             (restart_no ? "restart: no\n" : "");
    write_bytes(root + "/p/projects/missing.json", ws::project_state_bytes(file, 1, false, 0, "git"));
}

bool init_fixture(const std::string &root, const std::string &binary) {
    mkdirs(root + "/p/s");
    const std::vector<std::string> words{
        binary,    "init",              "-config",      root + "/p/config.json",
        "-root",   root + "/p/root",    "-socket",      root + "/p/s/plugin.sock",
        "-state",  root + "/p/state",   "-view",        root + "/p/view",
        "-projects", root + "/p/projects", "-project-path", root + "/src",
        "-control", root + "/p/s/control.sock", "-log-file", root + "/p/audit.jsonl",
        "-user-quota", "off",           "-min-free-bytes", "0",
        "-request-timeout", "20",       "-cleanup-timeout", "1",
        "-readonly-plugin-timeout", "20", "-reap-interval", "3600",
        "-maintenance-interval", "3600", "-maintenance-min-interval", "3600",
        "-max-clients", "4",            "-max-clients-per-uid", "4",
        "-read-only-clients", "1"};
    const pid_t pid = spawn_child(words, base_env(), root + "/init.log");
    if (pid < 0) {
        return false;
    }
    return run_wait(pid, 60s) == 0;
}

bool make_project_fixture(const std::string &root) {
    mkdirs(root + "/src/missing");
    const std::string repo = root + "/p/projects/missing.git";
    if (ws::git_capture({"init", "-q", "--bare", repo}).code != 0) {
        return false;
    }
    if (ws::git_capture({"-C", repo, "config", "core.fsync", "reference,loose-object,pack"}).code != 0) {
        return false;
    }
    const ws::GitCaptured tree = ws::git_capture({"-C", repo, "hash-object", "-t", "tree", "/dev/null"});
    if (tree.code != 0) {
        return false;
    }
    const ws::GitCaptured commit = ws::git_capture(
        {"-C", repo, "-c", "user.name=t", "-c", "user.email=t@e", "commit-tree", trim(tree.out), "-m", "seed"});
    if (commit.code != 0) {
        return false;
    }
    if (ws::git_capture({"-C", repo, "update-ref", "refs/heads/published", trim(commit.out)}).code != 0) {
        return false;
    }
    write_project_record(root, true);
    return true;
}

bool wait_for_log(const std::string &path, const std::string &needle, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        const std::string text = read_bytes(path);
        if (text.find(needle) != std::string::npos) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        ::usleep(20000);
    }
}

bool wait_for_file_contains(const std::string &path, const std::string &needle, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (read_bytes(path).find(needle) != std::string::npos) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        ::usleep(20000);
    }
}

bool wait_ready(const std::string &root, const std::string &sock) {
    if (!wait_for_log(root + "/p/daemon.log", "msg=\"daemon listening\"", 40s)) {
        return false;
    }
    for (int i = 0; i < 100; ++i) {
        const Reply rep = request_reply(sock, {"status"}, root + "/p/tag", 1000 + i);
        if (rep.replied && rep.exit == 0) {
            return true;
        }
        ::usleep(100000);
    }
    return false;
}

bool wait_for_audit_mark(const std::string &audit_path, std::size_t &mark) {
    const std::string marker = "\"msg\":\"client request finished\"";
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (;;) {
        const std::string data = read_bytes(audit_path);
        const std::size_t pos = data.rfind(marker);
        if (pos != std::string::npos) {
            const std::size_t end = data.find('\n', pos);
            if (end != std::string::npos) {
                mark = end + 1;
                return true;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        ::usleep(20000);
    }
}

bool unlock_fifo_with_invalid_config(const std::string &fifo) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (;;) {
        const int fd = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            const char bad[] = "not json\n";
            (void)::write(fd, bad, sizeof bad - 1);
            ::close(fd);
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        ::usleep(20000);
    }
}

struct StepResult {
    std::string name;
    int exit = -1;
    std::string error;
};

struct ProcView {
    bool present = false;
    std::vector<std::string> argv;
    std::vector<std::string> env;
};

struct Summary {
    std::vector<StepResult> steps;
    ProcView supervisor;
    ProcView restorer;
    std::vector<std::string> loglines;
    std::vector<std::string> audit;
    std::string restore_state;
};

Summary run_fixture(const std::string &root, const std::string &binary, ws::test::TestStarted &started,
                    std::string &failure) {
    Summary summary;
    if (!init_fixture(root, binary)) {
        failure = "init failed: " + read_bytes(root + "/init.log");
        return summary;
    }
    if (!make_project_fixture(root)) {
        failure = "project fixture failed";
        return summary;
    }
    mkdirs(root + "/p/tag");
    pid_t daemon = spawn_child({binary, "daemon", "-config", root + "/p/config.json"}, base_env(),
                               root + "/p/daemon.log");
    if (daemon < 0) {
        failure = "daemon spawn failed";
        return summary;
    }
    started.add(daemon);
    struct DaemonGuard {
        pid_t *pid;
        ~DaemonGuard() { stop_pid(*pid); }
    } guard{&daemon};
    const std::string sock = root + "/p/s/control.sock";
    if (!wait_ready(root, sock)) {
        failure = "daemon did not serve:\n" + read_bytes(root + "/p/daemon.log");
        return summary;
    }
    const std::string audit_path = root + "/p/audit.jsonl";
    std::size_t audit_mark = 0;
    if (!wait_for_audit_mark(audit_path, audit_mark)) {
        failure = "no status audit record before the requests";
        return summary;
    }
    const std::string cfg = root + "/p/config.json";
    if (::unlink(cfg.c_str()) != 0 || ::mkfifo(cfg.c_str(), 0600) != 0) {
        failure = "config FIFO: " + std::string(std::strerror(errno));
        return summary;
    }
    write_project_record(root, false);

    const std::vector<std::string> words{"folder", "-op", "create", "-project", "missing"};
    const Reply first = request_reply(sock, words, root + "/p/tag", 1);
    std::vector<ProcInfo> procs;
    const auto proc_deadline = std::chrono::steady_clock::now() + 10s;
    for (;;) {
        procs = scan_fixture_restore_procs(root);
        bool have_restorer = false;
        for (const ProcInfo &proc : procs) {
            if (proc.argv.size() > 1 && proc.argv[1] == "restore-runtime") {
                have_restorer = true;
            }
        }
        if (have_restorer || std::chrono::steady_clock::now() >= proc_deadline) {
            break;
        }
        ::usleep(20000);
    }
    // Track the restore process PIDs this fixture started for cleanup.
    {
        DIR *proc_dir = ::opendir("/proc");
        if (proc_dir != nullptr) {
            while (dirent *entry = ::readdir(proc_dir)) {
                const std::string name(entry->d_name);
                if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) { return c >= '0' && c <= '9'; })) {
                    continue;
                }
                const std::vector<std::string> argv =
                    split_nul(read_bytes("/proc/" + name + "/cmdline"));
                if (std::find(argv.begin(), argv.end(), "restore-runtime") == argv.end()) {
                    continue;
                }
                if (std::none_of(argv.begin(), argv.end(), [&root](const std::string &arg) {
                        return arg.find(root) != std::string::npos;
                    })) {
                    continue;
                }
                started.add(static_cast<pid_t>(std::stoi(name)));
            }
            ::closedir(proc_dir);
        }
    }
    const Reply second = request_reply(sock, words, root + "/p/tag", 2);
    if (!unlock_fifo_with_invalid_config(cfg)) {
        failure = "no restore process opened the config FIFO";
        return summary;
    }
    if (!wait_for_file_contains(root + "/p/state/runtime/missing.json", "\"restoring-failed\"", 15s)) {
        failure = "the restore never recorded restoring-failed:\n" + read_bytes(root + "/p/daemon.log");
        return summary;
    }
    const Reply third = request_reply(sock, words, root + "/p/tag", 3);
    summary.restore_state = normalize_text(read_bytes(root + "/p/state/restore/missing.json"), root, binary);

    stop_pid(daemon);

    auto select = [&](const char *kind) {
        ProcView view;
        for (const ProcInfo &proc : procs) {
            const bool is_inner =
                std::find(proc.env.begin(), proc.env.end(), "BUILD_SNAPSHOTTER_SUPERVISOR_INIT=1") != proc.env.end();
            if (is_inner || proc.argv.size() < 2 || proc.argv[1] != kind) {
                continue;
            }
            view.present = true;
            view.argv.reserve(proc.argv.size());
            for (const std::string &arg : proc.argv) {
                view.argv.push_back(normalize_text(arg, root, binary));
            }
            for (const std::string &entry : proc.env) {
                view.env.push_back(normalize_env(entry, root, binary));
            }
            std::sort(view.env.begin(), view.env.end());
            return view;
        }
        return view;
    };
    summary.supervisor = select("request-supervisor");
    summary.restorer = select("restore-runtime");

    for (const auto &[label, reply] : std::vector<std::pair<const char *, Reply>>{
             {"first", first}, {"second", second}, {"third", third}}) {
        summary.steps.push_back(StepResult{label, reply.exit, normalize_text(reply.error, root, binary)});
    }

    const std::string daemon_log = read_bytes(root + "/p/daemon.log");
    std::size_t at = 0;
    while (at <= daemon_log.size()) {
        const std::size_t end = daemon_log.find('\n', at);
        const std::string line =
            daemon_log.substr(at, end == std::string::npos ? std::string::npos : end - at);
        for (const char *needle : {"restoring the project's runtime", "restore output", "restore failed; retried later",
                                   "project runtime restored", "restore state resumed", "runtime state not shown",
                                   "up takes over"}) {
            if (line.find(needle) != std::string::npos) {
                summary.loglines.push_back(normalize_text(line, root, binary));
                break;
            }
        }
        if (end == std::string::npos) {
            break;
        }
        at = end + 1;
    }

    const std::string audit = read_bytes(audit_path);
    for (std::size_t pos = audit_mark; pos < audit.size();) {
        const std::size_t end = audit.find('\n', pos);
        const std::string line = audit.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end == std::string::npos ? audit.size() : end + 1;
        if (trim(line).empty()) {
            continue;
        }
        if (line.find("\"msg\":\"reaper:") != std::string::npos ||
            line.find("\"msg\":\"daemon stopping\"") != std::string::npos ||
            line.find("\"msg\":\"daemon stopped\"") != std::string::npos) {
            continue;
        }
        summary.audit.push_back(normalize_text(line, root, binary));
    }
    return summary;
}

Summary summary_from_golden(const ws::json::Value &v) {
    Summary s;
    const auto string_list = [](const ws::json::Value *arr) {
        std::vector<std::string> out;
        if (arr != nullptr && arr->is_array()) {
            for (const ws::json::Value &item : arr->array()) {
                out.push_back(item.kind() == ws::json::Value::Kind::String ? item.str() : item.dump());
            }
        }
        return out;
    };
    if (const auto *steps = v.field("steps"); steps != nullptr && steps->is_array()) {
        for (const ws::json::Value &item : steps->array()) {
            StepResult step;
            if (const auto *name = item.field("name"); name != nullptr && name->kind() == ws::json::Value::Kind::String) {
                step.name = name->str();
            }
            if (const auto *code = item.field("exit"); code != nullptr && code->kind() == ws::json::Value::Kind::Int) {
                step.exit = static_cast<int>(code->integer());
            }
            if (const auto *error = item.field("error");
                error != nullptr && error->kind() == ws::json::Value::Kind::String) {
                step.error = error->str();
            }
            s.steps.push_back(std::move(step));
        }
    }
    const auto read_proc = [&](const char *name) {
        ProcView view;
        if (const auto *obj = v.field(name); obj != nullptr && obj->is_object()) {
            view.present = true;
            view.argv = string_list(obj->field("argv"));
            view.env = string_list(obj->field("env"));
        }
        return view;
    };
    s.supervisor = read_proc("supervisor");
    s.restorer = read_proc("restorer");
    s.loglines = string_list(v.field("loglines"));
    s.audit = string_list(v.field("audit"));
    if (const auto *state = v.field("restore_state");
        state != nullptr && state->kind() == ws::json::Value::Kind::String) {
        s.restore_state = state->str();
    }
    return s;
}

struct CaseCounter {
    std::size_t total = 0;
    std::size_t equal = 0;
    void text(std::string_view name, const std::string &expected, const std::string &actual) {
        ++total;
        if (expected == actual) {
            ++equal;
        }
        EXPECT_EQ(expected, actual) << name;
    }
    void words(std::string_view name, const std::vector<std::string> &expected,
               const std::vector<std::string> &actual) {
        ++total;
        if (expected == actual) {
            ++equal;
        }
        EXPECT_EQ(join_list(expected, "\x1f"), join_list(actual, "\x1f")) << name;
    }
};

void compare_summaries(const std::string &label, const Summary &expected, const Summary &actual, CaseCounter *cases) {
    auto text = [&](std::string_view name, const std::string &a, const std::string &b) {
        if (cases != nullptr) {
            cases->text(std::string(label) + "." + std::string(name), a, b);
        } else {
            EXPECT_EQ(a, b) << label << "." << name;
        }
    };
    auto words = [&](std::string_view name, const std::vector<std::string> &a, const std::vector<std::string> &b) {
        if (cases != nullptr) {
            cases->words(std::string(label) + "." + std::string(name), a, b);
        } else {
            EXPECT_EQ(join_list(a, "\x1f"), join_list(b, "\x1f")) << label << "." << name;
        }
    };
    EXPECT_EQ(expected.steps.size(), actual.steps.size()) << label << ".steps.size";
    const std::size_t steps = std::min(expected.steps.size(), actual.steps.size());
    for (std::size_t i = 0; i < steps; ++i) {
        text(std::to_string(i) + ".name", expected.steps[i].name, actual.steps[i].name);
        text(std::to_string(i) + ".exit", std::to_string(expected.steps[i].exit),
             std::to_string(actual.steps[i].exit));
        text(std::to_string(i) + ".error", expected.steps[i].error, actual.steps[i].error);
    }
    text("supervisor.present", expected.supervisor.present ? "yes" : "no", actual.supervisor.present ? "yes" : "no");
    words("supervisor.argv", expected.supervisor.argv, actual.supervisor.argv);
    words("supervisor.env", expected.supervisor.env, actual.supervisor.env);
    text("restorer.present", expected.restorer.present ? "yes" : "no", actual.restorer.present ? "yes" : "no");
    words("restorer.argv", expected.restorer.argv, actual.restorer.argv);
    words("restorer.env", expected.restorer.env, actual.restorer.env);
    EXPECT_EQ(expected.loglines.size(), actual.loglines.size()) << label << ".loglines.size";
    const std::size_t loglines = std::min(expected.loglines.size(), actual.loglines.size());
    for (std::size_t i = 0; i < loglines; ++i) {
        text("logline." + std::to_string(i), expected.loglines[i], actual.loglines[i]);
    }
    EXPECT_EQ(expected.audit.size(), actual.audit.size()) << label << ".audit.size";
    const std::size_t audit = std::min(expected.audit.size(), actual.audit.size());
    for (std::size_t i = 0; i < audit; ++i) {
        text("audit." + std::to_string(i), expected.audit[i], actual.audit[i]);
    }
    text("restore_state", expected.restore_state, actual.restore_state);
}

bool go_build(const std::string &bin, const std::string &log) {
    std::vector<std::string> env = {"GO111MODULE=on"};
    for (const char *key : {"PATH", "HOME", "GOCACHE", "GOPATH", "GOROOT", "GOPROXY", "GOSUMDB"}) {
        if (const char *value = std::getenv(key); value != nullptr && value[0] != '\0') {
            env.push_back(std::string(key) + "=" + value);
        }
    }
    const pid_t pid = spawn_child({"/usr/bin/go", "build", "-tags", "testhooks", "-o", bin, "./cmd/workspaced"}, env, log,
                                  WS_REPO);
    if (pid < 0) {
        return false;
    }
    return run_wait(pid, 300s) == 0;
}

TEST(RuntimeGate, RestoreStateMachineMatchesGoGoldenAndLiveGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string go_bin = dir.path() + "/workspaced-go";
    ASSERT_TRUE(go_build(go_bin, dir.path() + "/go-build.log"))
        << read_bytes(dir.path() + "/go-build.log");

    ws::test::TestStarted started;
    std::string failure;
    const Summary go_summary = run_fixture(dir.path() + "/g", go_bin, started, failure);
    ASSERT_TRUE(failure.empty()) << "go: " << failure;
    failure.clear();
    const Summary cpp_summary = run_fixture(dir.path() + "/c", WS_CONTROL, started, failure);
    ASSERT_TRUE(failure.empty()) << "cpp: " << failure;

    const std::string golden_text = read_bytes(std::string(WS_REPO) + "/tests/runtime_gate/go.golden.json");
    ASSERT_FALSE(golden_text.empty());
    const auto golden_value = ws::json::parse(golden_text);
    ASSERT_TRUE(golden_value.has_value()) << golden_text;
    const Summary golden = summary_from_golden(*golden_value);
    compare_summaries("go-vs-golden", golden, go_summary, nullptr);

    CaseCounter cases;
    compare_summaries("go-vs-cpp", go_summary, cpp_summary, &cases);
    std::fprintf(stderr, "RuntimeGate: Go-vs-C++ equal=%zu/%zu\n", cases.equal, cases.total);
    EXPECT_EQ(cases.equal, cases.total);
}

} // namespace
