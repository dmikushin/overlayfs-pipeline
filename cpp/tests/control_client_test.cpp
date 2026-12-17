// SPDX-License-Identifier: GPL-2.0-or-later
//
// The workspace client's request path against the recorded corpus, the C++
// server, and a testhooks workspaced. dial_control is tested without a
// connection to /run/overlayfs-pipeline/control.sock (commit 6e530a1).

#include "core/control_client.hpp"
#include "core/control_protocol.hpp"
#include "core/json_go.hpp"
#include "corpus_config.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <thread>
#include <utility>
#include <string_view>

namespace {

using ws::control::Call;
using ws::control::Framing;
using ws::control::Outcome;
using ws::control::Program;

struct EnvGuard {
    std::string name;
    std::string old;
    bool had = false;
    EnvGuard(std::string n, const std::string &value) : name(std::move(n)) {
        if (const char *cur = std::getenv(name.c_str())) {
            had = true;
            old = cur;
        }
        ::setenv(name.c_str(), value.c_str(), 1);
    }
    ~EnvGuard() {
        if (had) {
            ::setenv(name.c_str(), old.c_str(), 1);
        } else {
            ::unsetenv(name.c_str());
        }
    }
};

struct UnsetEnv {
    std::string name;
    std::string old;
    bool had = false;
    explicit UnsetEnv(std::string n) : name(std::move(n)) {
        if (const char *cur = std::getenv(name.c_str())) {
            had = true;
            old = cur;
        }
        ::unsetenv(name.c_str());
    }
    ~UnsetEnv() {
        if (had) {
            ::setenv(name.c_str(), old.c_str(), 1);
        }
    }
};

struct Case {
    std::string name;
    std::vector<std::string> argv;
    std::vector<std::string> extra;
    bool quiet = false;
    std::string framing;
    bool domain = false;
};

std::atomic<int> cancel_predicate_calls{0};

bool cancel_after_first_call() {
    return cancel_predicate_calls.fetch_add(1) != 0;
}

std::vector<Case> corpus_cases() {
    const std::string id = "000000000000";
    return {
        {"status", {"status", "-json"}, {}, false, "", true},
        {"ps", {"ps"}, {}, false, "", true},
        {"list", {"list"}, {}, false, "", true},
        {"head", {"head"}, {}, false, "", true},
        {"project", {"project"}, {}, false, "", true},
        {"config", {"config"}, {}, false, "", true},
        {"logs", {"logs", id}, {}, false, "", true},
        {"explain", {"explain", id}, {}, false, "", true},
        {"sweep", {"sweep"}, {}, false, "", true},
        {"up", {"up", "-file-fd", "3"}, {"project-file"}, false, "", true},
        {"down", {"down", "-project", "alpha"}, {}, false, "", true},
        {"folder", {"folder", "-op", "ls"}, {}, false, "", true},
        {"quiet", {"status", "-json"}, {}, true, "", true},
        {"refuse-empty", {}, {}, false, "", false},
        {"refuse-unknown", {"frobnicate"}, {}, false, "", false},
        {"refuse-operator-run", {"run"}, {}, false, "", false},
        {"refuse-operator-sweep-apply", {"sweep", "-apply"}, {}, false, "", false},
        {"refuse-fd-count", {"status"}, {"extra"}, false, "", false},
        {"refuse-double-dash", {"down", "--", "-project"}, {}, false, "", false},
        {"refuse-flag", {"ps", "-verbose"}, {}, false, "", false},
        {"refuse-value", {"down", "-project", "Bad_Name"}, {}, false, "", false},
        {"refuse-twice", {"down", "-project", "a", "-project", "b"}, {}, false, "", false},
        {"refuse-requires", {"down"}, {}, false, "", false},
        {"refuse-fd-flags", {"folder", "-op", "create", "-project", "alpha", "-objects-fd", "3"}, {}, false, "", false},
        {"refuse-positional", {"ps", "extra"}, {}, false, "", false},
        {"refuse-closed", {}, {}, false, "closed", false},
        {"refuse-malformed", {}, {}, false, "malformed", false},
        {"refuse-truncated", {}, {}, false, "truncated", false},
        {"refuse-busy", {}, {}, false, "busy", false},
    };
}

bool is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

std::string replace_bounded(std::string s, const std::string &token, const std::string &with) {
    if (token.empty()) {
        return s;
    }
    std::string out;
    while (true) {
        const auto i = s.find(token);
        if (i == std::string::npos) {
            out += s;
            return out;
        }
        const bool left = i == 0 || !is_hex(s[i - 1]);
        const bool right = i + token.size() == s.size() || !is_hex(s[i + token.size()]);
        if (left && right) {
            out.append(s, 0, i);
            out += with;
        } else {
            out.append(s, 0, i + token.size());
        }
        s.erase(0, i + token.size());
    }
}

std::string corpus_text(const Case &c, int exit_code, const std::string &error, const std::string &request,
                        const std::string &stdout_text, const std::string &stderr_text, const std::string &dir) {
    auto norm = [&](std::string s) {
        // The run values of every slog line, one line at a time (the same
        // zeros as Go's corpusNormalize: replaceAttr "time=<time>=\"<time>\""
        // and normalizeAttrs over corpusVolatileKeys). `time` starts the line;
        // `pid` and `invocation` follow a space.
        std::string out;
        std::size_t begin = 0;
        while (begin <= s.size()) {
            const std::size_t nl = s.find('\n', begin);
            std::string line = s.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
            if (const std::size_t space = line.find(' '); line.starts_with("time=") && space != std::string::npos) {
                line.replace(0, space, "time=<time>");
            }
            for (const char *key : {"pid", "invocation"}) {
                const std::string prefix = std::string(" ") + key + "=";
                const std::string replacement = prefix + "<" + key + ">";
                for (std::size_t at = 0; (at = line.find(prefix, at)) != std::string::npos;) {
                    const std::size_t value_begin = at + prefix.size();
                    const std::size_t stop = line.find(' ', value_begin);
                    line.replace(at, (stop == std::string::npos ? line.size() : stop) - at, replacement);
                    at += replacement.size();
                }
            }
            out += line;
            if (nl == std::string::npos) {
                break;
            }
            out += '\n';
            begin = nl + 1;
        }
        s = std::move(out);
        if (!dir.empty()) {
            for (std::size_t at = 0; (at = s.find(dir, at)) != std::string::npos;) {
                s.replace(at, dir.size(), "<tmpdir>");
                at += std::string("<tmpdir>").size();
            }
        }
        s = replace_bounded(s, request, "<request-id>");
        s = ws::test::normalize_corpus_json(std::move(s));
        if (s.find("max_clients_per_uid") != std::string::npos) {
            const std::string uid = "uid " + std::to_string(::getuid());
            for (std::size_t at = 0; (at = s.find(uid, at)) != std::string::npos;) {
                s.replace(at, uid.size(), "uid <uid>");
            }
        }
        return s;
    };
    auto field = [&](std::string &b, const std::string &key, std::string value) {
        value = norm(value);
        if (!value.empty() && value.back() == '\n') {
            value.pop_back();
        }
        if (value.find('\n') == std::string::npos) {
            b += key + ": " + value + "\n";
            return;
        }
        b += key + ": |\n";
        std::size_t begin = 0;
        while (begin <= value.size()) {
            const auto nl = value.find('\n', begin);
            b += "  " + value.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin) + "\n";
            if (nl == std::string::npos) {
                break;
            }
            begin = nl + 1;
        }
    };
    std::string b;
    std::string argv;
    for (std::size_t i = 0; i < c.argv.size(); ++i) {
        if (i != 0) {
            argv.push_back(' ');
        }
        argv += c.argv[i];
    }
    field(b, "argv", argv);
    std::string fds;
    if (c.framing != "busy") {
        fds = "stdin stdout stderr";
        for (const std::string &name : c.extra) {
            fds += " " + name;
        }
        if (c.framing == "truncated") {
            fds += " extra extra extra extra";
        }
    }
    field(b, "fds", fds);
    field(b, "quiet", c.quiet ? "true" : "false");
    field(b, "framing", c.framing);
    field(b, "reply.request", request.empty() ? "" : "<request-id>");
    field(b, "reply.exit", std::to_string(exit_code));
    field(b, "reply.error", error);
    field(b, "stdout", stdout_text);
    field(b, "stderr", stderr_text);
    return b;
}

class CppServer {
public:
    explicit CppServer(std::string dir) : dir_(std::move(dir)), sock_(dir_ + "/s/control.sock"), ready_(dir_ + "/ready") {}
    ~CppServer() { stop(); }
    bool start() {
        if (::mkdir((dir_ + "/s").c_str(), 0700) != 0 && errno != EEXIST) {
            return false;
        }
        const std::string config = ws::test::write_corpus_config(dir_);
        if (config.empty()) {
            return false;
        }
        pid_ = ::fork();
        if (pid_ < 0) {
            return false;
        }
        if (pid_ == 0) {
            ::prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (::getppid() == 1) {
                ::_exit(1);
            }
            const char *argv[] = {WS_CONTROL, "--control", sock_.c_str(), "--ready", ready_.c_str(), "--config", config.c_str(),
                                  "--request-timeout-seconds", "5", "--max-clients", "1", "--max-clients-per-uid", "1",
                                  "--read-only-clients", "1", "--cleanup-timeout-seconds", "1", nullptr};
            ::execv(WS_CONTROL, const_cast<char **>(argv));
            ::_exit(127);
        }
        for (int i = 0; i < 200; ++i) {
            if (access(ready_.c_str(), R_OK) == 0) {
                return true;
            }
            if (waitpid(pid_, nullptr, WNOHANG) == pid_) {
                pid_ = -1;
                return false;
            }
            ::usleep(5000);
        }
        return false;
    }
    void stop() {
        if (pid_ <= 0) {
            return;
        }
        const pid_t was = pid_;
        ::kill(was, SIGTERM);
        for (int i = 0; i < 100; ++i) {
            if (::waitpid(was, nullptr, WNOHANG) == was) {
                pid_ = -1;
                return;
            }
            ::usleep(5000);
        }
        ::kill(was, SIGKILL);
        ::waitpid(was, nullptr, 0);
        pid_ = -1;
    }
    const std::string &sock() const { return sock_; }
    const std::string &dir() const { return dir_; }
    pid_t pid() const { return pid_; }

private:
    std::string dir_;
    std::string sock_;
    std::string ready_;
    pid_t pid_ = -1;
};

Framing framing_of(const std::string &name) {
    if (name == "closed") {
        return Framing::Closed;
    }
    if (name == "malformed") {
        return Framing::Malformed;
    }
    if (name == "truncated") {
        return Framing::Truncated;
    }
    if (name == "busy") {
        return Framing::Busy;
    }
    return Framing::Request;
}

struct Observed {
    Outcome outcome;
    std::string stdout_text;
    std::string stderr_text;
    std::string fail;
};

Observed client_case(const std::string &dir, const Case &c) {
    Observed obs;
    std::vector<std::string> paths;
    std::vector<int> fds;
    auto add = [&](const std::string &name) {
        const std::string path = dir + "/" + name + "-" + std::to_string(paths.size());
        const int file = ::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0600);
        if (file < 0) {
            obs.fail = "open " + path;
            return;
        }
        if (name == "project-file") {
            std::string body(65537, 'x');
            const ssize_t n = ::write(file, body.data(), body.size());
            (void)n;
            ::lseek(file, 0, SEEK_SET);
        }
        paths.push_back(path);
        fds.push_back(file);
    };
    if (c.framing != "busy") {
        add("stdin");
        add("stdout");
        add("stderr");
        int extras = static_cast<int>(c.extra.size());
        if (c.framing == "truncated") {
            extras = 4;
        }
        for (int i = 0; i < extras; ++i) {
            add(i < static_cast<int>(c.extra.size()) ? c.extra[static_cast<std::size_t>(i)] : "extra");
        }
    }
    if (!obs.fail.empty()) {
        for (int fd : fds) {
            ::close(fd);
        }
        return obs;
    }
    Call request;
    request.program = Program::Workspace;
    request.deadline = std::chrono::milliseconds(20000);
    request.refusal_fd = -1;
    request.framing = framing_of(c.framing);
    request.argv = c.argv;
    request.quiet = c.quiet;
    if (fds.size() >= 3) {
        request.stdin_fd = fds[0];
        request.stdout_fd = fds[1];
        request.stderr_fd = fds[2];
        request.extra_fds.assign(fds.begin() + 3, fds.end());
    }
    obs.outcome = ws::control::call(request);
    for (int fd : fds) {
        ::close(fd);
    }
    if (paths.size() >= 3) {
        obs.stdout_text = ws::test::read_file(paths[1]);
        obs.stderr_text = ws::test::read_file(paths[2]);
    }
    return obs;
}

std::string golden_of(const Case &c, const Observed &obs, const std::string &dir) {
    return corpus_text(c, obs.outcome.exit_code, obs.outcome.reply.error, obs.outcome.reply.request, obs.stdout_text,
                       obs.stderr_text, dir);
}

int listen_temp(const std::string &path) {
    ::unlink(path.c_str());
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) {
        ::close(fd);
        return -1;
    }
    std::memcpy(addr.sun_path, path.data(), path.size());
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0 || ::listen(fd, 1) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

struct Captured {
    int code = -1;
    std::string out;
};

Captured run_exec(const std::string &program, const std::vector<std::string> &args, const std::vector<std::string> &env,
                  const std::string &dir) {
    int pipes[2] = {-1, -1};
    if (::pipe2(pipes, O_CLOEXEC) != 0) {
        return {127, "pipe"};
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipes[0]);
        ::close(pipes[1]);
        return {127, "fork"};
    }
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() == 1) {
            ::_exit(1);
        }
        ::dup2(pipes[1], STDOUT_FILENO);
        ::dup2(pipes[1], STDERR_FILENO);
        ::close(pipes[0]);
        ::close(pipes[1]);
        if (!dir.empty() && ::chdir(dir.c_str()) != 0) {
            ::_exit(127);
        }
        std::vector<char *> argv;
        argv.push_back(const_cast<char *>(program.c_str()));
        for (const std::string &a : args) {
            argv.push_back(const_cast<char *>(a.c_str()));
        }
        argv.push_back(nullptr);
        std::vector<char *> envp;
        for (const std::string &e : env) {
            envp.push_back(const_cast<char *>(e.c_str()));
        }
        envp.push_back(nullptr);
        ::execve(program.c_str(), argv.data(), envp.data());
        ::_exit(127);
    }
    ::close(pipes[1]);
    std::string out;
    char buf[4096];
    while (true) {
        const ssize_t n = ::read(pipes[0], buf, sizeof buf);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipes[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return {code, out};
}

struct RecordedRequest {
    bool accepted = false;
    std::vector<std::string> argv;
    std::vector<std::string> descriptors;
};

RecordedRequest record_request(int listen_fd) {
    RecordedRequest recorded;
    pollfd ready {listen_fd, POLLIN, 0};
    const int polled = ::poll(&ready, 1, 1000);
    if (polled != 1 || (ready.revents & POLLIN) == 0) {
        return recorded;
    }
    const int fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
        return recorded;
    }
    recorded.accepted = true;
    char line[8192] = {};
    alignas(cmsghdr) char control[CMSG_SPACE(8 * sizeof(int))] = {};
    iovec iov {line, sizeof line - 1};
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    const ssize_t received = ::recvmsg(fd, &msg, 0);
    if (received > 0) {
        std::string request_line(line, static_cast<std::size_t>(received));
        while (request_line.empty() || request_line.back() != '\n') {
            char byte = 0;
            const ssize_t n = ::read(fd, &byte, 1);
            if (n != 1) break;
            request_line.push_back(byte);
        }
        if (!request_line.empty() && request_line.back() == '\n') request_line.pop_back();
        const auto request = ws::json::parse(request_line);
        if (request.has_value()) {
            const ws::json::Value *field = request->field("argv");
            if (field != nullptr && field->is_array()) {
                for (const ws::json::Value &arg : field->array()) recorded.argv.push_back(arg.str());
            }
        }
    }
    const char reply[] = "{\"exit\":0}\n";
    const ssize_t sent = ::send(fd, reply, sizeof reply - 1, MSG_NOSIGNAL);
    (void)sent;
    for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) continue;
        const std::size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        auto *passed = reinterpret_cast<int *>(CMSG_DATA(cmsg));
        for (std::size_t i = 0; i < count; ++i) {
            if (i < 3) {
                recorded.descriptors.emplace_back();
            } else {
                char first[4096];
                const ssize_t n = ::read(passed[i], first, sizeof first);
                recorded.descriptors.emplace_back(n > 0 ? std::string(first, static_cast<std::size_t>(n)) : std::string{});
            }
            ::close(passed[i]);
        }
    }
    ::close(fd);
    return recorded;
}

struct RequestRun {
    Captured process;
    RecordedRequest request;
};

RequestRun record_program_request(const std::string &program, const std::vector<std::string> &args,
                                  const std::vector<std::string> &env, const std::string &dir) {
    const std::string socket = dir + "/record.sock";
    const int listen_fd = listen_temp(socket);
    if (listen_fd < 0) {
        return {{127, "listen " + socket}, {}};
    }
    RecordedRequest request;
    std::thread recorder([&] { request = record_request(listen_fd); });
    std::vector<std::string> full_env = env;
    if (const char *path = std::getenv("PATH"); path != nullptr) full_env.push_back(std::string("PATH=") + path);
    full_env.push_back(std::string(ws::control::kControlEnv) + "=" + socket);
    Captured process = run_exec(program, args, full_env, dir);
    recorder.join();
    ::close(listen_fd);
    return {std::move(process), std::move(request)};
}

std::vector<pid_t> descendants(pid_t pid) {
    std::vector<pid_t> out;
    std::vector<pid_t> stack{pid};
    while (!stack.empty()) {
        const pid_t cur = stack.back();
        stack.pop_back();
        std::ifstream in("/proc/" + std::to_string(cur) + "/task/" + std::to_string(cur) + "/children");
        pid_t child = 0;
        while (in >> child) {
            out.push_back(child);
            stack.push_back(child);
        }
    }
    return out;
}

} // namespace

TEST(ControlClient, DialControlDoesNotConnect) {
    const std::string live(ws::control::kLiveSocket);
    {
        UnsetEnv unset(std::string(ws::control::kControlEnv));
        std::string path = "not-called";
        const std::string err = ws::control::dial_control(Program::Workspaced, path);
        EXPECT_TRUE(err.empty());
        EXPECT_EQ(path, live);
#ifdef WS_TESTHOOKS
        path = "not-called";
        const std::string refused = ws::control::dial_control(Program::Workspace, path);
        EXPECT_TRUE(path.empty());
        EXPECT_NE(refused.find(live), std::string::npos) << refused;
        EXPECT_NE(refused.find(std::string(ws::control::kControlEnv)), std::string::npos) << refused;
        EXPECT_EQ(refused,
                  "a test build refuses the live service's default control socket " + live + ": set $" +
                      std::string(ws::control::kControlEnv) + " to the instance you mean");
#else
        path = "not-called";
        const std::string kept = ws::control::dial_control(Program::Workspace, path);
        EXPECT_TRUE(kept.empty());
        EXPECT_EQ(path, live);
#endif
    }
    // An explicit variable wins, even when it names the live socket. This test
    // does not call call(), so that path is never connected.
    {
        EnvGuard guard(std::string(ws::control::kControlEnv), live);
        std::string path;
        const std::string err = ws::control::dial_control(Program::Workspace, path);
        EXPECT_TRUE(err.empty());
        EXPECT_EQ(path, live);
    }
    {
        EnvGuard guard(std::string(ws::control::kControlEnv), "/tmp/instance.sock");
        std::string path;
        const std::string err = ws::control::dial_control(Program::Workspace, path);
        EXPECT_TRUE(err.empty());
        EXPECT_EQ(path, "/tmp/instance.sock");
    }
}

TEST(ControlClient, DeadlineClosesUnreadReply) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string sock = dir.path() + "/peer.sock";
    const int listen_fd = listen_temp(sock);
    ASSERT_GE(listen_fd, 0);
    std::atomic<bool> accepted{false};
    std::thread peer([&] {
        const int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd < 0) {
            return;
        }
        accepted = true;
        char buf[256];
        while (::read(fd, buf, sizeof buf) > 0) {
        }
        ::close(fd);
    });
    EnvGuard guard(std::string(ws::control::kControlEnv), sock);
    const auto start = std::chrono::steady_clock::now();
    Call request;
    request.argv = {"status"};
    request.deadline = std::chrono::milliseconds(200);
    request.refusal_fd = -1;
    request.stdin_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    request.stdout_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    request.stderr_fd = request.stdout_fd;
    const Outcome out = ws::control::call(request);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    ::close(request.stdin_fd);
    ::close(request.stdout_fd);
    ::shutdown(listen_fd, SHUT_RDWR);
    ::close(listen_fd);
    peer.join();
    EXPECT_TRUE(accepted);
    EXPECT_FALSE(out.replied) << out.exit_code;
    EXPECT_FALSE(out.usage);
    EXPECT_NE(out.error.find("deadline"), std::string::npos) << out.error;
    EXPECT_LT(elapsed.count(), 1000);
    EXPECT_GE(elapsed.count(), 150);
}

TEST(ControlClient, CancelledAfterCompleteReplyDiscardsIt) {
    // Go's callRequestReply checks ctx.Err() right after ReadBytes returns
    // (daemon.go:1600-1603), so a complete reply already in hand is discarded
    // as "context canceled" when the stop signal lands with it.
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string sock = dir.path() + "/peer.sock";
    const int listen_fd = listen_temp(sock);
    ASSERT_GE(listen_fd, 0);
    std::thread peer([&] {
        const int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd < 0) {
            return;
        }
        char buf[512];
        while (true) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0) {
                break;
            }
            if (std::memchr(buf, '\n', static_cast<std::size_t>(n)) != nullptr) {
                break;
            }
        }
        const char reply[] = "{\"exit\":0}\n";
        const ssize_t w = ::send(fd, reply, sizeof reply - 1, MSG_NOSIGNAL);
        (void)w;
        ::close(fd);
    });
    EnvGuard guard(std::string(ws::control::kControlEnv), sock);
    cancel_predicate_calls.store(0);
    Call request;
    request.argv = {"status"};
    request.deadline = std::chrono::milliseconds(2000);
    request.refusal_fd = -1;
    request.cancelled = cancel_after_first_call;
    request.stdin_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    request.stdout_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    request.stderr_fd = request.stdout_fd;
    const Outcome out = ws::control::call(request);
    ::close(request.stdin_fd);
    ::close(request.stdout_fd);
    peer.join();
    ::close(listen_fd);
    EXPECT_FALSE(out.replied);
    EXPECT_FALSE(out.usage);
    EXPECT_EQ(out.error, "context canceled");
}

TEST(ControlClient, Relays75And128PlusSignal) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string sock = dir.path() + "/peer.sock";
    const int listen_fd = listen_temp(sock);
    ASSERT_GE(listen_fd, 0);
    const std::string reply = "{\"exit\":137,\"request\":\"0123456789ab\"}\n";
    std::thread peer([&] {
        const int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd < 0) {
            return;
        }
        char buf[512];
        while (true) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0) {
                break;
            }
            if (std::memchr(buf, '\n', static_cast<std::size_t>(n)) != nullptr) {
                break;
            }
        }
        const ssize_t w = ::send(fd, reply.data(), reply.size(), MSG_NOSIGNAL);
        (void)w;
        ::close(fd);
    });
    EnvGuard guard(std::string(ws::control::kControlEnv), sock);
    int refusal[2] = {-1, -1};
    ASSERT_EQ(::pipe2(refusal, O_CLOEXEC), 0);
    Call request;
    request.argv = {"status"};
    request.deadline = std::chrono::milliseconds(2000);
    request.refusal_fd = refusal[1];
    request.stdin_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    request.stdout_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    request.stderr_fd = request.stdout_fd;
    Outcome out = ws::control::call(request);
    EXPECT_TRUE(out.replied);
    EXPECT_EQ(out.exit_code, 128 + SIGKILL);
    char printed[8] = {};
    ::close(refusal[1]);
    const ssize_t n = ::read(refusal[0], printed, sizeof printed);
    EXPECT_EQ(n, 0);
    ::close(refusal[0]);
    peer.join();
    ::close(listen_fd);

    const int listen2 = listen_temp(sock);
    ASSERT_GE(listen2, 0);
    const std::string refusal_reply = "{\"exit\":75,\"error\":\"paused\",\"request\":\"0123456789ab\"}\n";
    std::thread peer2([&] {
        const int fd = ::accept(listen2, nullptr, nullptr);
        if (fd < 0) {
            return;
        }
        char buf[512];
        while (true) {
            const ssize_t nread = ::read(fd, buf, sizeof buf);
            if (nread <= 0) {
                break;
            }
            if (std::memchr(buf, '\n', static_cast<std::size_t>(nread)) != nullptr) {
                break;
            }
        }
        const ssize_t w = ::send(fd, refusal_reply.data(), refusal_reply.size(), MSG_NOSIGNAL);
        (void)w;
        ::close(fd);
    });
    int pipefd[2] = {-1, -1};
    ASSERT_EQ(::pipe2(pipefd, O_CLOEXEC), 0);
    request.refusal_fd = pipefd[1];
    out = ws::control::call(request);
    ::close(pipefd[1]);
    std::string text;
    char buf[512];
    const ssize_t got = ::read(pipefd[0], buf, sizeof buf);
    if (got > 0) {
        text.assign(buf, static_cast<std::size_t>(got));
    }
    ::close(pipefd[0]);
    ::close(request.stdin_fd);
    ::close(request.stdout_fd);
    peer2.join();
    ::close(listen2);
    EXPECT_TRUE(out.replied);
    EXPECT_EQ(out.exit_code, 75);
    EXPECT_EQ(text, "workspace: daemon refused status (request 0123456789ab): paused\n");
    ::close(request.stdin_fd);
    ::close(request.stdout_fd);
}

#ifdef WS_TESTHOOKS
TEST(ControlClient, ProgramRefusesLiveSocketWithoutConnecting) {
    const auto start = std::chrono::steady_clock::now();
    const Captured got = run_exec(WS_CLIENT, {"--", "status"}, {}, {});
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    const std::string want = "a test build refuses the live service's default control socket " +
                             std::string(ws::control::kLiveSocket) + ": set $" + std::string(ws::control::kControlEnv) +
                             " to the instance you mean\n";
    EXPECT_EQ(got.code, 2);
    EXPECT_EQ(got.out, want);
    EXPECT_LT(elapsed.count(), 500);
}
#endif

TEST(ControlClient, ProgramRelays137) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string sock = dir.path() + "/peer.sock";
    const int listen_fd = listen_temp(sock);
    ASSERT_GE(listen_fd, 0);
    std::thread peer([&] {
        const int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd < 0) {
            return;
        }
        char buf[512];
        while (true) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0) {
                break;
            }
            if (std::memchr(buf, '\n', static_cast<std::size_t>(n)) != nullptr) {
                break;
            }
        }
        const char reply[] = "{\"exit\":137}\n";
        const ssize_t w = ::send(fd, reply, sizeof reply - 1, MSG_NOSIGNAL);
        (void)w;
        ::close(fd);
    });
    const std::string in = dir.path() + "/in";
    const std::string outp = dir.path() + "/out";
    const std::string errp = dir.path() + "/err";
    ::close(::open(in.c_str(), O_CREAT | O_RDWR, 0600));
    ::close(::open(outp.c_str(), O_CREAT | O_RDWR, 0600));
    ::close(::open(errp.c_str(), O_CREAT | O_RDWR, 0600));
    const Captured got = run_exec(WS_CLIENT,
                                  {"--stdin-file", in, "--stdout-file", outp, "--stderr-file", errp, "--deadline-ms", "2000", "--",
                                   "status"},
                                  {std::string(ws::control::kControlEnv) + "=" + sock}, {});
    peer.join();
    ::close(listen_fd);
    EXPECT_EQ(got.code, 137) << got.out;
}

TEST(ControlClient, ClientArgvMatchesGoClient) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string go_workspace = dir.path() + "/workspace";
    const std::string go_workspaced = dir.path() + "/workspaced";
    std::vector<std::string> go_env = {"GO111MODULE=on"};
    for (const char *key : {"PATH", "HOME", "GOCACHE", "GOPATH", "GOROOT", "GOPROXY", "GOSUMDB"}) {
        if (const char *value = std::getenv(key); value != nullptr && value[0] != '\0') {
            go_env.push_back(std::string(key) + "=" + value);
        }
    }
    ASSERT_EQ(run_exec("/usr/bin/go", {"build", "-o", go_workspace, "./cmd/workspace"}, go_env, WS_REPO).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/go", {"build", "-o", go_workspaced, "./cmd/workspaced"}, go_env, WS_REPO).code, 0);

    struct Case {
        const char *name;
        std::vector<std::string> argv;
        const std::string *go;
    };
    const std::vector<Case> cases = {
        {"down-positional", {"down", "alpha"}, &go_workspaced},
        {"down-flag", {"down", "-project", "alpha"}, &go_workspaced},
        {"down-multiple-positionals-refusal", {"down", "alpha", "beta"}, &go_workspaced},
        {"down-double-dash-refusal", {"down", "--", "alpha"}, &go_workspaced},
        {"config-positional", {"config", "alpha"}, &go_workspace},
        {"config-multiple-positionals-refusal", {"config", "alpha", "beta"}, &go_workspace},
        {"config-double-dash-refusal", {"config", "--", "alpha"}, &go_workspace},
        {"logs-project", {"logs", "alpha"}, &go_workspaced},
        {"logs-request", {"logs", "0123456789ab"}, &go_workspaced},
        {"logs-uppercase-project", {"logs", "0123456789AB"}, &go_workspaced},
        {"logs-multiple-projects-refusal", {"logs", "alpha", "beta"}, &go_workspaced},
        {"logs-request-and-project-refusal", {"logs", "0123456789ab", "alpha"}, &go_workspaced},
        {"status-verbatim", {"status", "-json"}, &go_workspace},
        {"up-project-file", {"up", "-f", "project.yml"}, &go_workspace},
        {"up-source", {"up", "-f", "project.yml", "-source", "source"}, &go_workspace},
    };
    const std::string project = dir.path() + "/project.yml";
    {
        std::ofstream out(project);
        out << "project: alpha\n";
    }
    ASSERT_EQ(::mkdir((dir.path() + "/source").c_str(), 0700), 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"init", "-q", "source"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "source", "config", "user.email", "test@example.invalid"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "source", "config", "user.name", "test"}, {}, dir.path()).code, 0);
    {
        std::ofstream out(dir.path() + "/source/file");
        out << "source\n";
    }
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "source", "add", "file"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "source", "commit", "-qm", "source"}, {}, dir.path()).code, 0);
    // One nested gitlink proves the modules descriptor rather than only its
    // three empty descriptors: Go and C++ must send byte-identical recursive
    // PAX tar entries and pack bodies to the recorder.
    ASSERT_EQ(run_exec("/usr/bin/git", {"init", "-q", "nested"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "nested", "config", "user.email", "test@example.invalid"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "nested", "config", "user.name", "test"}, {}, dir.path()).code, 0);
    { std::ofstream out(dir.path() + "/nested/file"); out << "nested\n"; }
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "nested", "add", "file"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "nested", "commit", "-qm", "nested"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"init", "-q", "child"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "child", "config", "user.email", "test@example.invalid"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "child", "config", "user.name", "test"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-c", "protocol.file.allow=always", "-C", "child", "submodule", "add", "../nested", "nested"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "child", "commit", "-am", "nested module", "-q"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-c", "protocol.file.allow=always", "-C", "source", "submodule", "add", "../child", "child"}, {}, dir.path()).code, 0);
    ASSERT_EQ(run_exec("/usr/bin/git", {"-C", "source", "commit", "-am", "child module", "-q"}, {}, dir.path()).code, 0);
    int equal = 0;
    for (const Case &c : cases) {
        const RequestRun go = record_program_request(*c.go, c.argv, {}, dir.path());
        ASSERT_EQ(go.process.code, 0) << c.name << " " << go.process.out;
        ASSERT_TRUE(go.request.accepted) << c.name;
        std::vector<std::string> cpp_args = c.argv[0] == "up" ? std::vector<std::string>{"--program", "workspace", "--"}
                                                            : std::vector<std::string>{"--"};
        cpp_args.insert(cpp_args.end(), c.argv.begin(), c.argv.end());
        const RequestRun cpp = record_program_request(WS_CLIENT, cpp_args, {}, dir.path());
        ASSERT_EQ(cpp.process.code, 0) << c.name << " " << cpp.process.out;
        ASSERT_TRUE(cpp.request.accepted) << c.name;
        EXPECT_EQ(cpp.request.argv, go.request.argv) << c.name;
        EXPECT_EQ(cpp.request.descriptors.size(), go.request.descriptors.size()) << c.name;
        if (std::string_view(c.name) == "up-source") {
            ASSERT_GE(go.request.descriptors.size(), 6u) << c.name;
            ASSERT_EQ(cpp.request.descriptors.size(), go.request.descriptors.size()) << c.name;
            for (std::size_t i = 3; i < go.request.descriptors.size(); ++i) {
                EXPECT_EQ(cpp.request.descriptors[i], go.request.descriptors[i]) << c.name << " descriptor " << i;
            }
        }
        if (cpp.request.argv == go.request.argv && cpp.request.descriptors.size() == go.request.descriptors.size() &&
            (c.argv[0] != "up" || cpp.request.descriptors == go.request.descriptors)) {
            ++equal;
        }
    }
    EXPECT_EQ(equal, static_cast<int>(cases.size()));
}

TEST(ControlClient, CorpusAgainstCppServer) {
    ASSERT_EQ(corpus_cases().size(), 29u);
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    // CppServer initializes the Go-equivalent corpus config; /src comes with it.
    ::mkdir((dir.path() + "/src/alpha").c_str(), 0700);
    CppServer server(dir.path());
    ASSERT_TRUE(server.start());
    EnvGuard guard(std::string(ws::control::kControlEnv), server.sock());
    int refusals = 0;
    int domain = 0;
    for (const Case &c : corpus_cases()) {
        const Observed obs = client_case(dir.path(), c);
        ASSERT_TRUE(obs.fail.empty()) << c.name << " " << obs.fail;
        ASSERT_TRUE(obs.outcome.replied) << c.name << " " << obs.outcome.error << "\nstdout=" << obs.stdout_text
                                         << "\nstderr=" << obs.stderr_text;
        if (!c.domain) {
            const std::string got = golden_of(c, obs, dir.path());
            const std::string want = ws::test::read_file(std::string(WS_PROTOCOL) + "/" + c.name + ".golden");
            EXPECT_EQ(got, want) << c.name;
            if (got == want) {
                ++refusals;
            }
            continue;
        }
        const std::string want = ws::test::read_file(std::string(WS_PROTOCOL) + "/" + c.name + ".golden");
        EXPECT_EQ(corpus_text(c, obs.outcome.exit_code, obs.outcome.reply.error, obs.outcome.reply.request,
                              obs.stdout_text, obs.stderr_text, dir.path()),
                  want)
            << c.name;
        if (corpus_text(c, obs.outcome.exit_code, obs.outcome.reply.error, obs.outcome.reply.request,
                        obs.stdout_text, obs.stderr_text, dir.path()) == want) {
            ++domain;
        }
    }
    EXPECT_EQ(refusals, 16);
    EXPECT_EQ(domain, 13);
    const pid_t was = server.pid();
    server.stop();
    EXPECT_NE(::kill(was, 0), 0);
}

TEST(ControlClient, CorpusAgainstGoDaemon) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string bin = dir.path() + "/workspaced";
    std::vector<std::string> go_env = {"GO111MODULE=on"};
    for (const char *key : {"PATH", "HOME", "GOCACHE", "GOPATH", "GOROOT", "GOPROXY", "GOSUMDB"}) {
        if (const char *value = std::getenv(key); value != nullptr && value[0] != '\0') {
            go_env.push_back(std::string(key) + "=" + value);
        }
    }
    const Captured build = run_exec("/usr/bin/go", {"build", "-tags", "testhooks", "-o", bin, "./cmd/workspaced"}, go_env, WS_REPO);
    ASSERT_EQ(build.code, 0) << build.out;
    const std::string root = dir.path();
    const Captured init = run_exec(
        bin,
        {"init", "-config", root + "/config.json", "-root", root + "/root", "-socket", root + "/s/plugin.sock", "-state",
         root + "/state", "-view", root + "/view", "-projects", root + "/projects", "-project-path", root + "/src", "-control",
         root + "/s/control.sock", "-log-file", root + "/audit.jsonl", "-user-quota", "off", "-min-free-bytes", "0",
         "-request-timeout", "5", "-cleanup-timeout", "1", "-readonly-plugin-timeout", "5", "-reap-interval", "3600",
         "-maintenance-interval", "3600", "-maintenance-min-interval", "3600", "-max-clients", "1", "-max-clients-per-uid", "1",
         "-read-only-clients", "1"},
        {"PATH=" + std::string(std::getenv("PATH") ? std::getenv("PATH") : ""),
         std::string(ws::control::kControlEnv) + "=" + root + "/s/control.sock"},
        {});
    ASSERT_EQ(init.code, 0) << init.out;
    ASSERT_TRUE(::mkdir((root + "/src").c_str(), 0700) == 0 || errno == EEXIST) << std::strerror(errno);
    ASSERT_TRUE(::mkdir((root + "/src/alpha").c_str(), 0700) == 0 || errno == EEXIST) << std::strerror(errno);
    const std::string log_path = root + "/daemon.log";
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() == 1) {
            ::_exit(1);
        }
        const int logfd = ::open(log_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
        if (logfd >= 0) {
            ::dup2(logfd, STDOUT_FILENO);
            ::dup2(logfd, STDERR_FILENO);
        }
        const std::string control = root + "/s/control.sock";
        const std::string config = root + "/config.json";
        ::setenv(std::string(ws::control::kControlEnv).c_str(), control.c_str(), 1);
        const char *argv[] = {bin.c_str(), "daemon", "-config", config.c_str(), nullptr};
        ::execv(bin.c_str(), const_cast<char **>(argv));
        ::_exit(127);
    }
    struct Stop {
        pid_t pid;
        ~Stop() {
            if (pid <= 0) {
                return;
            }
            const std::vector<pid_t> kids = descendants(pid);
            ::kill(pid, SIGTERM);
            for (int i = 0; i < 100; ++i) {
                if (::waitpid(pid, nullptr, WNOHANG) == pid) {
                    pid = -1;
                    break;
                }
                ::usleep(20000);
            }
            if (pid > 0) {
                ::kill(pid, SIGKILL);
                ::waitpid(pid, nullptr, 0);
            }
            for (pid_t kid : kids) {
                if (::kill(kid, 0) == 0) {
                    ::kill(kid, SIGKILL);
                }
            }
        }
    } stop{pid};
    EnvGuard guard(std::string(ws::control::kControlEnv), root + "/s/control.sock");
    std::string last;
    bool serving = false;
    for (int i = 0; i < 1500; ++i) {
        Case probe{"probe", {"status"}, {}, false, "", false};
        const Observed obs = client_case(root, probe);
        if (::waitpid(pid, nullptr, WNOHANG) == pid) {
            stop.pid = -1;
            last = "daemon exited\n" + ws::test::read_file(log_path);
            break;
        }
        if (!obs.outcome.replied) {
            last = obs.outcome.error;
            ::usleep(20000);
            continue;
        }
        if (obs.outcome.exit_code == 0) {
            serving = true;
            break;
        }
        last = "exit " + std::to_string(obs.outcome.exit_code) + " " + obs.outcome.reply.error;
        if (obs.outcome.reply.error.find("starting since") != std::string::npos ||
            obs.outcome.reply.error.find("not serving") != std::string::npos) {
            ::usleep(20000);
            continue;
        }
        break;
    }
    ASSERT_TRUE(serving) << "daemon pid " << pid << " did not serve: " << last << "\n" << ws::test::read_file(log_path);
    int refusals = 0;
    int domain = 0;
    for (const Case &c : corpus_cases()) {
        const Observed obs = client_case(root, c);
        ASSERT_TRUE(obs.outcome.replied) << c.name << " " << obs.outcome.error << "\n" << ws::test::read_file(log_path);
        if (!c.domain) {
            const std::string got = golden_of(c, obs, root);
            const std::string want = ws::test::read_file(std::string(WS_PROTOCOL) + "/" + c.name + ".golden");
            EXPECT_EQ(got, want) << c.name;
            if (got == want) {
                ++refusals;
            }
            continue;
        }
        ++domain;
    }
    EXPECT_EQ(refusals, 16);
    EXPECT_EQ(domain, 13);
    const pid_t was = pid;
    stop.pid = -1;
    const std::vector<pid_t> kids = descendants(was);
    ::kill(was, SIGTERM);
    for (int i = 0; i < 100; ++i) {
        if (::waitpid(was, nullptr, WNOHANG) == was) {
            break;
        }
        ::usleep(20000);
    }
    if (::kill(was, 0) == 0) {
        ::kill(was, SIGKILL);
        ::waitpid(was, nullptr, 0);
    }
    for (pid_t kid : kids) {
        if (::kill(kid, 0) == 0) {
            ::kill(kid, SIGKILL);
        }
    }
    EXPECT_NE(::kill(was, 0), 0);
    const Captured ss = run_exec("/usr/bin/ss", {"-xl"}, {"PATH=/usr/bin"}, {});
    EXPECT_EQ(ss.out.find(root + "/s/control.sock"), std::string::npos) << ss.out;
}
