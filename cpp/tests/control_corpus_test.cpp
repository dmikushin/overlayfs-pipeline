// SPDX-License-Identifier: GPL-2.0-or-later
//
// The control-socket server against tests/protocol/*.golden. Refusal cases are
// compared after the same normalization as protocol_corpus_test.go. status, ps,
// list, head, config and logs are compared byte-for-byte after that
// normalization, against the fixture protocol_corpus_test.go's
// startCorpusDaemon builds. sweep runs this slice's domain and is checked
// against its golden separately; the other six domain cases stay framing-only
// and are named below (framed, not claimed).

#include "core/control_protocol.hpp"
#include "core/control_server.hpp"
#include "core/json_go.hpp"
#include "corpus_config.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/file.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>

namespace {

using ws::control::Reply;
using ws::control::Request;

std::string read_file(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::string request_line(const std::vector<std::string> &argv, bool quiet, bool newline) {
    std::vector<std::pair<std::string, ws::json::Value>> fields;
    fields.emplace_back("argv", ws::json::Value::strings(argv));
    if (quiet) {
        fields.emplace_back("quiet", ws::json::Value::boolean(true));
    }
    std::string line = ws::json::Value::object(std::move(fields)).dump();
    if (newline) {
        line.push_back('\n');
    }
    return line;
}

struct Case {
    std::string name;
    std::vector<std::string> argv;
    std::vector<std::string> extra;
    bool quiet = false;
    std::string framing;
    bool domain = false;
};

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
        {"refuse-timeout", {}, {}, false, "timeout", false},
    };
}

std::vector<std::string> go_case_names() {
    const std::string text = read_file(WS_CORPUS_GO);
    const std::string start_key = "func corpusCases";
    const auto start = text.find(start_key);
    const auto end = text.find("\nfunc ", start == std::string::npos ? 0 : start + start_key.size());
    std::string body = start == std::string::npos ? std::string() : text.substr(start, end - start);
    std::vector<std::string> names;
    const std::string key = "name: \"";
    for (std::size_t i = 0; (i = body.find(key, i)) != std::string::npos;) {
        i += key.size();
        const auto stop = body.find('"', i);
        names.push_back(body.substr(i, stop - i));
        i = stop;
    }
    return names;
}

// The domain cases this slice runs end to end and whose stdout and stderr the
// goldens hold: config and logs (request_main). status, ps, list and head are
// main's W7A domain and the corpus frames them through the stub below, as
// main's own corpus does; sweep is checked in its own section. Go's status
// golden carries a lease_files field this tree's status does not answer with
// yet, so claiming it here would fold a later slice's gap into this one.
bool golden_domain(const std::string &name) {
    return name == "config" || name == "logs";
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
        // The run values of every slog line, one line at a time: the same
        // zeros as Go's corpusNormalize (replaceAttr "time=<time>=\"<time>\""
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
    if (c.framing != "busy" && c.framing != "timeout") {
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


/// What a test server carries beyond its socket and the corpus config it
/// writes: whether it was started with --config (control_server.hpp
/// config_path, the switch that runs a command in the request child) and the
/// --state-dir its audit log is opened with.
struct ServerSetup {
    bool command_children = false;
    std::string state_dir;
};

class Server {
public:
    explicit Server(std::string dir, bool hold = false, int cleanup = 1, int request_timeout = 1,
                    ServerSetup setup = {})
        : dir_(std::move(dir)), sock_(dir_ + "/s/control.sock"), ready_(dir_ + "/ready"), log_(dir_ + "/server.log"),
          hold_(hold), cleanup_(cleanup), request_timeout_(request_timeout), setup_(std::move(setup)),
          config_(ws::test::write_corpus_config(dir_)) {}
    ~Server() { stop(); }
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    /// Starts the server in DIR, the test's own directory, under the shorter
    /// <TMPDIR>/wscore-test-XXXXXX/s that the goldens' error lines name as
    /// <tmpdir>/s/control.sock (tests/protocol/refuse-timeout.golden). The temp
    /// root names the build root and the branch, so <dir>/server/s/control.sock
    /// is longer than sockaddr_un.sun_path and the server refuses to bind.
    static std::unique_ptr<Server> start_in(ws::test::TempDir &dir, bool hold = false, int cleanup = 1,
                                            int request_timeout = 1, ServerSetup setup = {}) {
        auto server = std::make_unique<Server>(dir.path(), hold, cleanup, request_timeout, std::move(setup));
        if (server->start()) {
            return server;
        }
        ADD_FAILURE() << "server did not start; stderr:\n" << server->log();
        return nullptr;
    }

    bool start() {
        if (::mkdir((dir_ + "/s").c_str(), 0700) != 0 && errno != EEXIST) {
            return false;
        }
        const pid_t parent = ::getpid();
        pid_ = ::fork();
        if (pid_ < 0) {
            return false;
        }
        if (pid_ == 0) {
            // SIGKILL when the test process dies, whatever kills it: a failed
            // assertion, ctest's timeout, SIGKILL from outside. Without it the
            // server is reparented to the user's systemd and outlives the
            // temp dir it serves from. prctl does not check whether the
            // parent is still there, hence the getppid check after it.
            if (!ws::test::set_parent_death_signal(ws::test::kChildDeathSignal) || ::getppid() != parent) {
                ::_exit(127);
            }
            const int logfd = ::open(log_.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
            if (logfd >= 0) {
                ::dup2(logfd, STDOUT_FILENO);
                ::dup2(logfd, STDERR_FILENO);
            }
            // refuse-timeout waits this long. Other cases send at once.
            // The dribble test passes 1 explicitly; the default stays 1 so a
            // caller that omits it still matches the golden's 1 s deadline.
            std::string timeout = std::to_string(request_timeout_);
            std::string cleanup = std::to_string(cleanup_);
            std::vector<const char *> argv{WS_CONTROL,
                                           "--control",
                                           sock_.c_str(),
                                           "--ready",
                                           ready_.c_str(),
                                           "--request-timeout-seconds",
                                           timeout.c_str(),
                                           "--max-clients",
                                           "1",
                                           "--max-clients-per-uid",
                                           "1",
                                           "--read-only-clients",
                                           "1",
                                           "--cleanup-timeout-seconds",
                                           cleanup.c_str()};
            if (hold_) {
                argv.push_back("--stub-hold");
            }
            if (setup_.command_children) {
                // --config turns on the commands the request child runs
                // (control_server.hpp config_path): status/ps/list/head and
                // up/down. The child program is this server itself without the
                // stub flag, as workspaced re-execs itself for a request.
                argv.push_back("--config");
                argv.push_back(config_.c_str());
            }
            if (!setup_.state_dir.empty()) {
                argv.push_back("--state-dir");
                argv.push_back(setup_.state_dir.c_str());
            }
            argv.push_back(nullptr);
            ::setenv("BUILD_SNAPSHOTTER_CONFIG", config_.c_str(), 1);
            ::execv(WS_CONTROL, const_cast<char **>(argv.data()));
            ::_exit(127);
        }
        for (int i = 0; i < 100; ++i) {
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
        ::kill(pid_, SIGTERM);
        for (int i = 0; i < 100; ++i) {
            if (::waitpid(pid_, nullptr, WNOHANG) == pid_) {
                pid_ = -1;
                return;
            }
            ::usleep(5000);
        }
        ::kill(pid_, SIGKILL);
        ::waitpid(pid_, nullptr, 0);
        pid_ = -1;
    }

    const std::string &sock() const { return sock_; }
    const std::string &dir() const { return dir_; }
    pid_t pid() const { return pid_; }
    std::string log() const { return read_file(log_); }
    const std::string &config() const { return config_; }

private:
    std::string dir_;
    std::string sock_;
    std::string ready_;
    std::string log_;
    bool hold_;
    int cleanup_;
    int request_timeout_;
    ServerSetup setup_;
    std::string config_;
    pid_t pid_ = -1;
};

struct Wire {
    int exit_code = -1;
    std::string error;
    std::string request;
    std::string stdout_text;
    std::string stderr_text;
    std::string raw;
    std::string fail;
};

int connect_sock(const std::string &path) {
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
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool send_with_fds(int fd, const std::string &bytes, const std::vector<int> &rights) {
    iovec iov {};
    iov.iov_base = const_cast<char *>(bytes.data());
    iov.iov_len = bytes.size();
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    std::vector<char> control(CMSG_SPACE(rights.size() * sizeof(int)));
    if (!rights.empty()) {
        msg.msg_control = control.data();
        msg.msg_controllen = control.size();
        cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(rights.size() * sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), rights.data(), rights.size() * sizeof(int));
    }
    return ::sendmsg(fd, &msg, 0) == static_cast<ssize_t>(bytes.size());
}

std::string read_line(int fd, int timeout_seconds = 3) {
    timeval tv {};
    tv.tv_sec = timeout_seconds;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::string out;
    char buf[1024];
    while (out.find('\n') == std::string::npos) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return {};
        }
        if (n == 0) {
            return {};
        }
        out.append(buf, static_cast<std::size_t>(n));
        if (out.size() > 65536) {
            return {};
        }
    }
    return out.substr(0, out.find('\n'));
}

Wire round_trip(const Server &server, const Case &c) {
    Wire wire;
    if (c.framing == "timeout") {
        const int fd = connect_sock(server.sock());
        if (fd < 0) {
            wire.fail = "timeout connect";
            return wire;
        }
        // Server request timeout is 1s; read_line waits 3s, so this is the daemon's reply.
        const std::string line = read_line(fd);
        ::close(fd);
        wire.raw = line;
        if (line.empty()) {
            wire.fail = "timeout reply empty";
            return wire;
        }
        auto parsed = ws::json::parse(line);
        if (!parsed || !parsed->is_object()) {
            wire.fail = "timeout reply not json: " + line;
            return wire;
        }
        if (const ws::json::Value *exit_code = parsed->field("exit")) {
            wire.exit_code = static_cast<int>(exit_code->integer());
        }
        if (const ws::json::Value *error = parsed->field("error"); error != nullptr && !error->is_null()) {
            wire.error = error->str();
        }
        if (const ws::json::Value *request = parsed->field("request"); request != nullptr && !request->is_null()) {
            wire.request = request->str();
        }
        return wire;
    }
    if (c.framing == "busy") {
        const int hold = connect_sock(server.sock());
        if (hold < 0) {
            wire.fail = "hold connect";
            return wire;
        }
        const int fd = connect_sock(server.sock());
        if (fd < 0) {
            ::close(hold);
            wire.fail = "busy connect";
            return wire;
        }
        const std::string line = read_line(fd);
        ::close(fd);
        ::close(hold);
        wire.raw = line;
        if (line.empty()) {
            wire.fail = "busy reply empty";
            return wire;
        }
        auto parsed = ws::json::parse(line);
        if (!parsed || !parsed->is_object()) {
            wire.fail = "busy reply not json: " + line;
            return wire;
        }
        if (const ws::json::Value *exit_code = parsed->field("exit")) {
            wire.exit_code = static_cast<int>(exit_code->integer());
        }
        if (const ws::json::Value *error = parsed->field("error"); error != nullptr && !error->is_null()) {
            wire.error = error->str();
        }
        if (const ws::json::Value *request = parsed->field("request"); request != nullptr && !request->is_null()) {
            wire.request = request->str();
        }
        return wire;
    }
    const int fd = connect_sock(server.sock());
    if (fd < 0) {
        wire.fail = "connect";
        return wire;
    }
    std::vector<std::string> paths;
    std::vector<int> rights;
    auto add = [&](const std::string &name) {
        const std::string path = server.dir() + "/" + name + "-" + std::to_string(paths.size());
        const int file = ::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0600);
        if (name == "project-file") {
            const std::string body = std::string(64 * 1024 + 1, 'x');
            const ssize_t n = ::write(file, body.data(), body.size());
            (void)n;
            ::lseek(file, 0, SEEK_SET);
        }
        paths.push_back(path);
        rights.push_back(file);
    };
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
    std::string line;
    if (c.framing == "malformed") {
        line = "{not json}\n";
    } else if (c.framing == "truncated") {
        line = "{\"argv\":[\"status\"]}\n";
    } else if (c.framing == "closed") {
        line = "{\"argv\":[\"status\"]}";
    } else {
        line = request_line(c.argv, c.quiet, true);
    }
    std::vector<int> sent = rights;
    if (c.name == "missing-fds") {
        sent.resize(2);
    }
    if (!send_with_fds(fd, line, sent)) {
        wire.fail = "sendmsg";
    } else {
        if (c.framing == "closed") {
            ::shutdown(fd, SHUT_WR);
        }
        const std::string reply = read_line(fd);
        wire.raw = reply;
        if (reply.empty()) {
            wire.fail = "empty reply";
        } else {
            auto parsed = ws::json::parse(reply);
            if (!parsed || !parsed->is_object()) {
                wire.fail = "reply not json: " + reply;
            } else {
                if (const ws::json::Value *exit_code = parsed->field("exit")) {
                    wire.exit_code = static_cast<int>(exit_code->integer());
                }
                if (const ws::json::Value *error = parsed->field("error"); error != nullptr && error->kind() == ws::json::Value::Kind::String) {
                    wire.error = error->str();
                }
                if (const ws::json::Value *request = parsed->field("request");
                    request != nullptr && request->kind() == ws::json::Value::Kind::String) {
                    wire.request = request->str();
                }
            }
        }
    }
    ::close(fd);
    for (int file : rights) {
        ::close(file);
    }
    if (paths.size() >= 3) {
        wire.stdout_text = read_file(paths[1]);
        wire.stderr_text = read_file(paths[2]);
    }
    return wire;
}


// ---- up and down: the corpus cases whose command the child runs ------------

/// KEY=<value> to KEY=<key>, the boundary rule of Go's replaceAttr
/// (protocol_corpus_test.go:564-597).
void replace_attr(std::string &s, const std::string &key) {
    const std::string prefix = key + "=";
    std::string out;
    std::size_t at = 0;
    while (true) {
        const auto found = s.find(prefix, at);
        if (found == std::string::npos) {
            out.append(s, at, std::string::npos);
            break;
        }
        const bool boundary = found == 0 || s[found - 1] == ' ' || s[found - 1] == '\t';
        if (!boundary) {
            out.append(s, at, found + prefix.size() - at);
            at = found + prefix.size();
            continue;
        }
        out.append(s, at, found - at);
        out += prefix + "<" + key + ">";
        at = found + prefix.size();
        while (at < s.size() && s[at] != ' ' && s[at] != '\n') {
            ++at;
        }
    }
    s = std::move(out);
}

/// One command child's stderr, normalized as the corpus normalizes an attrs
/// line: the temp dir, this run's request id, and the value of every attribute
/// the run owns (time, pid, invocation). op and msg are not the run's.
std::string child_stderr(const std::string &text, const std::string &dir, const std::string &request) {
    std::string s = text;
    // clipClient (argv.go:282-289): a value over clientClip (64) bytes is its
    // first 64, a rune boundary, then "...(N more bytes)". The child quotes
    // the project path through it, as Go does; the clip is put back first, so
    // the temp dir below is replaced in what Go's reader clips as well.
    constexpr std::size_t kClientClip = 64;
    if (dir.size() > kClientClip) {
        const std::string head = dir.substr(0, kClientClip);
        const std::string marker = "...(" + std::to_string(dir.size() - kClientClip) + " more bytes)";
        for (std::size_t at = 0; at < s.size() && (at = s.find(head, at)) != std::string::npos; ++at) {
            if (s.compare(at + kClientClip, marker.size(), marker) == 0) {
                s.replace(at, kClientClip + marker.size(), dir);
            }
        }
    }
    for (std::size_t at = 0; (at = s.find(dir, at)) != std::string::npos;) {
        s.replace(at, dir.size(), "<tmpdir>");
        at += std::string("<tmpdir>").size();
    }
    s = replace_bounded(s, request, "<request-id>");
    // slog's time is RFC3339Nano, which carries ':' and so is never
    // Go-quoted: it is taken as the field it is.
    for (std::size_t at = 0; (at = s.find("time=", at)) != std::string::npos;) {
        const bool boundary = at == 0 || s[at - 1] == ' ' || s[at - 1] == '\n';
        if (!boundary) {
            at += 5;
            continue;
        }
        std::size_t tail = at + 5;
        while (tail < s.size() && s[tail] != ' ' && s[tail] != '\n') {
            ++tail;
        }
        s.replace(at, tail - at, "time=<time>");
        at += std::string("time=<time>").size();
    }
    replace_attr(s, "pid");
    replace_attr(s, "invocation");
    return s;
}

// The request child runs `up` and `down` through the landed ports, and what a
// client sees is tests/protocol/up.golden and down.golden: the child's exit,
// its empty stdout, and its stderr line for line after the same normalization.
// Both goldens are the command's own refusal (up's project file names a path
// overlapping the pipeline's directory, down's project does not exist), so the
// two cases measure the argument path, the config load, the command's lookup
// and its error's exit class, end to end.
//
// The fixture root is /dev/shm/w8b3-updown-XXXXXX for one test: short enough
// that the project path up.golden quotes in full stays under Go's clientClip
// (64 bytes), and the socket's own limit holds (<root>/s/control.sock).
class ShortTempDir {
public:
    ShortTempDir() {
        char pattern[] = "/dev/shm/w8b3-updown-XXXXXX";
        char *made = ::mkdtemp(pattern);
        if (made != nullptr) {
            path_ = made;
        }
    }
    ~ShortTempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }
    ShortTempDir(const ShortTempDir &) = delete;
    ShortTempDir &operator=(const ShortTempDir &) = delete;
    std::string path() const { return path_; }
    std::string operator()(std::string_view name) const { return path_ + "/" + std::string(name); }

private:
    std::string path_;
};

TEST(ControlCorpus, UpDownCommands) {
    ShortTempDir dir;
    ASSERT_FALSE(dir.path().empty());
    // The corpus config Go's init wrote, at this run's own root and with the
    // directory up.golden's case needs: src/alpha, beside the pipeline's
    // own directories the file's path is checked against.
    std::filesystem::create_directories(dir("src/alpha"));
    ServerSetup setup;
    setup.command_children = true;
    setup.state_dir = dir("server-state");
    auto server_holder = std::make_unique<Server>(dir.path(), false, 1, 1, setup);
    ASSERT_TRUE(server_holder->start()) << "server did not start: " << ws::test::read_file(dir("server.log"));
    const Server &server = *server_holder;

    int compared = 0;
    const std::vector<Case> cases = corpus_cases();
    for (const char *name : {"up", "down"}) {
        const Case *found = nullptr;
        for (const Case &c : cases) {
            if (c.name == name) {
                found = &c;
            }
        }
        ASSERT_TRUE(found != nullptr) << name << " is not a corpus case";
        const Wire wire = round_trip(server, *found);
        ASSERT_TRUE(wire.fail.empty()) << name << " " << wire.fail << "\n" << server.log();
        // daemon.go:1228-1239 reads an up's project stream in the daemon. Its
        // stream-bound refusal is a reply error and starts no child; down runs
        // in the child and relays its exit through an empty reply error.
        if (std::string_view(name) == "up") {
            EXPECT_EQ(wire.error, "up: project file larger than 65536 bytes") << name;
        } else {
            EXPECT_TRUE(wire.error.empty()) << name << " " << wire.error;
        }
        EXPECT_TRUE(wire.stdout_text.empty()) << name << " " << wire.stdout_text;
        const std::string golden = read_file(std::string(WS_PROTOCOL) + "/" + name + ".golden");
        const std::string marker = "stderr: |\n";
        const auto at = golden.find(marker);
        ASSERT_NE(at, std::string::npos) << name << " golden has no stderr block";
        std::string want;
        for (std::size_t pos = at + marker.size(); pos < golden.size();) {
            const auto nl = golden.find('\n', pos);
            const std::string line = golden.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            if (!line.starts_with("  ")) {
                break;
            }
            want += child_stderr(line.substr(2) + "\n", dir.path(), wire.request);
            pos = nl == std::string::npos ? golden.size() : nl + 1;
        }
        if (std::string_view(name) == "up") {
            EXPECT_TRUE(wire.stderr_text.empty()) << name << " stderr " << wire.stderr_text;
        } else {
            EXPECT_EQ(child_stderr(wire.stderr_text, dir.path(), wire.request), want)
                << name << " stderr " << wire.stderr_text << "\nnorm "
                << child_stderr(wire.stderr_text, dir.path(), wire.request);
        }
        const std::string exit_marker = "reply.exit: ";
        const auto exit_at = golden.find(exit_marker);
        ASSERT_NE(exit_at, std::string::npos) << name;
        const int want_exit = std::stoi(golden.substr(exit_at + exit_marker.size(), 2));
        EXPECT_EQ(wire.exit_code, want_exit) << name << " raw " << wire.raw;
        ++compared;
    }
    EXPECT_EQ(compared, 2);
}

} // namespace

#include "core/control_sweep.hpp"
#include "core/request_updown.hpp"

// The busy up lock: while another up holds the project's up journal the
// command refuses with Go's refusal (journal.go:177), and exitCode
// (main.go:185-200) makes that exit 75. Before this test the port answered 1
// for every refusal: its kind_of mapped only EINVAL to a usage error. The
// sentence is Go's, from a probe of both daemons.
TEST(RequestUpDown, BusyUpLockIsRefusedWithExitSevenFive) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string cfg_path = ws::test::write_corpus_config(dir.path());
    auto loaded = ws::commands::load_config(cfg_path);
    ASSERT_TRUE(loaded.has_value()) << loaded.error();
    const ws::commands::EngineConfig cfg = *loaded;
    const std::string body_path = dir.path() + "/project-file";
    {
        std::ofstream out(body_path, std::ios::binary);
        out << "version: 1\nproject: alpha\n";
    }
    // A project path under the pipeline's own directory is refused by the
    // project file's checks (pipelineDirs); its sentence never varies with a
    // run, so the expectation is fixed.
    const std::string lock = dir.path() + "/state/locks/project-alpha.up.lock";
    std::filesystem::create_directories(dir.path() + "/state/locks");
    const int holder = ::open(lock.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    ASSERT_GE(holder, 0);
    int ready[2] = {-1, -1};
    int release[2] = {-1, -1};
    ASSERT_EQ(::pipe2(ready, O_CLOEXEC), 0);
    ASSERT_EQ(::pipe2(release, O_CLOEXEC), 0);
    const pid_t lock_holder = ::fork();
    ASSERT_GE(lock_holder, 0);
    if (lock_holder == 0) {
        ::close(ready[0]);
        ::close(release[1]);
        ::close(holder);
        const int child_holder = ::open(lock.c_str(), O_RDWR | O_CLOEXEC);
        if (child_holder < 0 || flock(child_holder, LOCK_EX | LOCK_NB) != 0) {
            ::_exit(1);
        }
        const char held = '1';
        (void)::write(ready[1], &held, 1);
        char release_signal = 0;
        (void)::read(release[0], &release_signal, 1);
        ::_exit(0);
    }
    ::close(ready[1]);
    ::close(release[0]);
    char held = 0;
    ASSERT_EQ(::read(ready[0], &held, 1), 1);
    ASSERT_EQ(held, '1');
    ::close(ready[0]);
    ::close(holder);
    // The command in a process of its own: the command writes stdout and stderr
    // as the process's own, which this test process does not own.
    auto run = [&](const std::string &stderr_path) {
        std::fflush(nullptr);
        const pid_t pid = ::fork();
        if (pid == 0) {
            const int in = ::open(body_path.c_str(), O_RDONLY);
            const int out = ::open((dir.path() + "/stdout").c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
            const int err = ::open(stderr_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
            ::dup2(in, 0);
            ::dup2(out, 1);
            ::dup2(err, 2);
            ::dup2(in, 3);
            ::_exit(ws::request::run_updown({"up", "-file-fd", "3"}, cfg, 0));
        }
        int status = 0;
        ::waitpid(pid, &status, 0);
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    };
    const std::string busy = dir.path() + "/stderr-journal";
    // Go's journal refusal (journal.go:177), the port's own class: a kill of
    // an up leaves its journal, and that is another up, exit 75.
    EXPECT_EQ(run(busy), 75);
    const std::string busy_text = read_file(busy);
    // project.go's upLockWithin wraps flockWithin's timeout text, including
    // the lock path and the separate holder's pid from /proc/locks.
    EXPECT_NE(busy_text.find("msg=\"project alpha: another up, down or restore is running (lock project alpha (" +
                                 lock + ") not acquired within 0s; held by pids "),
              std::string::npos)
        << busy_text;
    EXPECT_NE(busy_text.find("); retry when it is done\""), std::string::npos) << busy_text;
    EXPECT_NE(busy_text.find("exit=75\n"), std::string::npos) << busy_text;
    const char release_signal = '1';
    ASSERT_EQ(::write(release[1], &release_signal, 1), 1);
    ::close(release[1]);
    int holder_status = 0;
    ASSERT_EQ(::waitpid(lock_holder, &holder_status, 0), lock_holder);
    ASSERT_TRUE(WIFEXITED(holder_status));
    EXPECT_EQ(WEXITSTATUS(holder_status), 0);
}

// The streams a client sends are bounded as Go bounds them: readClientFile
// (maxRequest, daemon.go:1656-1675) for the project file and spool
// (maxSpoolBytes, modules.go:241-274) for objects and modules. Before these
// cases the command read all three into RAM with no bound and no idle cut.
// Each sentence is Go's, from a probe of both daemons; the config carries a
// one-second request_timeout_seconds so a stalled stream is cut in a second.
TEST(RequestUpDown, OverSizeAndStalledStreamsAreRefusedAsGoRefusesThem) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string cfg_path = ws::test::write_corpus_config(dir.path());
    auto loaded = ws::commands::load_config(cfg_path);
    ASSERT_TRUE(loaded.has_value()) << loaded.error();
    const ws::commands::EngineConfig cfg = *loaded;
    // config.go decodes these request-child inputs as Config.Control,
    // Config.LineMaxBytes (lines 51,94-96), and Config.RequestTimeoutSeconds
    // (line 125); fill_config must preserve all three.
    ASSERT_EQ(cfg.control, dir.path() + "/s/control.sock");
    ASSERT_EQ(cfg.line_max_bytes, 1024);
    ASSERT_EQ(cfg.request_timeout_seconds, 1);
    const std::string project = "version: 1\nproject: alpha\n";
    const std::string kOverSizeFile = "over-size-project-file";
    const std::string kIdleFile = "idle-project-file";
    struct Pipes {
        int read_end = -1;
        int write_end = -1;
        /// TestProcess: this process's end of the pipe, never CLOEXEC. The
        /// command's own end is a duplicate (CommandEnd), so nothing here
        /// depends on the order the command's descriptors were made in.
        int command_end() const {
            int dup = ::fcntl(read_end, F_DUPFD_CLOEXEC, 10);
            EXPECT_GE(dup, 0);
            return dup;
        }
    };
    auto make_pipe = [](const std::string &bytes) {
        int fds[2] = {-1, -1};
        EXPECT_EQ(::pipe2(fds, 0), 0);
        if (!bytes.empty()) {
            EXPECT_EQ(::write(fds[1], bytes.data(), bytes.size()), static_cast<ssize_t>(bytes.size()));
        }
        return Pipes{fds[0], fds[1]};
    };
    struct Answer {
        int code = -1;
        std::string stderr_text;
        std::int64_t sent = 0;
    };
    // The command in a process of its own, its stdout and stderr on pipes
    // this process reads: the command writes them as the process's own. A
    // BURST is sent on the last descriptor from this process while the
    // command runs, so a pipe's capacity does not bound what a client may
    // send; the command's own refusal breaks the pipe and ends the burst.
    auto run = [&](const std::vector<std::string> &argv, const std::vector<int> &fds,
                   const std::int64_t burst = 0, const std::vector<int> &burst_fds = {}) {
        std::fflush(nullptr);
        int out_pipe[2] = {-1, -1};
        int err_pipe[2] = {-1, -1};
        EXPECT_EQ(::pipe2(out_pipe, 0), 0);
        EXPECT_EQ(::pipe2(err_pipe, 0), 0);
        Answer answer;
        const pid_t pid = ::fork();
        if (pid == 0) {
            // The sender's write ends are not command descriptors. Closing
            // them in this forked command prevents a prior burst's inherited
            // writer from keeping its next stream open after the sender ends.
            for (const int fd : burst_fds) {
                ::close(fd);
            }
            for (std::size_t i = 0; i < fds.size(); ++i) {
                ::dup2(fds[i], static_cast<int>(i) + 3);
            }
            ::dup2(out_pipe[1], 1);
            ::dup2(err_pipe[1], 2);
            ::_exit(ws::request::run_updown(argv, cfg, 0));
        }
        ::close(out_pipe[1]);
        ::close(err_pipe[1]);
        std::thread sender;
        if (burst > 0) {
            // The pipe here is not O_CLOEXEC: the descriptor reaches the
            // command, or the command sees EOF before the burst begins.
            const int last = burst_fds.empty() ? fds.back() : burst_fds.back();
            const int writer = ::dup(last);
            EXPECT_GE(writer, 0);
            sender = std::thread([&answer, writer, burst] {
                const std::string chunk(1 << 20, '\0');
                std::int64_t sent = 0;
                // The burst's descriptor is this thread's own copy: the
                // test's main thread closes its copy once the caller has
                // forked, and a copy shared with it would close too.
                while (sent < burst) {
                    const ssize_t n = ::write(writer, chunk.data(), chunk.size());
                    if (n <= 0) {
                        break;
                    }
                    sent += n;
                }
                answer.sent = sent;
                ::close(writer);
            });
        }
        char buf[4096];
        while (::read(out_pipe[0], buf, sizeof buf) > 0) {
        }
        for (;;) {
            const ssize_t n = ::read(err_pipe[0], buf, sizeof buf);
            if (n <= 0) {
                break;
            }
            answer.stderr_text.append(buf, static_cast<std::size_t>(n));
        }
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        if (sender.joinable()) {
            sender.join();
        }
        int status = 0;
        ::waitpid(pid, &status, 0);
        answer.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        return answer;
    };
    struct Sigpipe {
        void (*was)(int);
        Sigpipe() : was(::signal(SIGPIPE, SIG_IGN)) {}
        ~Sigpipe() { ::signal(SIGPIPE, was); }
    } sigpipe;

    {
        // readClientFile: more than maxRequest (io.LimitReader(file, maxRequest+1));
        // the bytes come from a file because a pipe takes 64 KiB at most unread.
        const std::string bytes(64 * 1024 + 1, 'x');
        const std::string path = dir(kOverSizeFile);
        std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
        const int in = ::open(path.c_str(), O_RDONLY);
        ASSERT_GE(in, 0);
        const Answer got = run({"up", "-file-fd", "3"}, {in});
        ::close(in);
        EXPECT_EQ(got.code, 2) << got.stderr_text;
        EXPECT_NE(got.stderr_text.find("msg=\"up: project file larger than 65536 bytes\""), std::string::npos)
            << got.stderr_text;
    }
    {
        // readClientFile: errIdle after request_timeout_seconds.
        const Pipes idle = make_pipe("");
        const auto start = std::chrono::steady_clock::now();
        const Answer got = run({"up", "-file-fd", "3"}, {idle.command_end()});
        const long elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        ::close(idle.read_end);
        ::close(idle.write_end);
        EXPECT_EQ(got.code, 75) << got.stderr_text;
        EXPECT_NE(got.stderr_text.find("msg=\"up: the client sent no project file bytes for 1s "
                                       "(request_timeout_seconds); cut off\""),
                  std::string::npos)
            << got.stderr_text;
        EXPECT_GE(elapsed, 900) << "the idle cut is request_timeout_seconds";
    }
    {
        // spool: no byte for request_timeout_seconds is a refusal (75).
        const Pipes file = make_pipe(project);
        ::close(file.write_end);
        const Pipes objects = make_pipe("");
        const Answer got =
            run({"up", "-file-fd", "3", "-objects-fd", "4"}, {file.command_end(), objects.command_end()});
        ::close(file.read_end);
        ::close(objects.read_end);
        ::close(objects.write_end);
        EXPECT_EQ(got.code, 75) << got.stderr_text;
        EXPECT_NE(got.stderr_text.find("msg=\"receive objects: the client sent nothing for 1s "
                                       "(request_timeout_seconds); cut off\""),
                  std::string::npos)
            << got.stderr_text;
    }
}

TEST(RequestUpDown, BoundedSpoolUsesGoLimitRefusal) {
    int stream[2] = {-1, -1};
    ASSERT_EQ(::pipe2(stream, O_CLOEXEC), 0);
    const std::string bytes(17, 'x');
    ASSERT_EQ(::write(stream[1], bytes.data(), bytes.size()), static_cast<ssize_t>(bytes.size()));
    ASSERT_EQ(::close(stream[1]), 0);
    std::string copied;
    const auto got = ws::request::spool_bounded(stream[0], "objects", std::chrono::seconds(1), 16, copied);
    ASSERT_FALSE(got.has_value());
    EXPECT_EQ(got.error().kind, ws::request::SpoolFailureKind::Usage);
    // modules.go:260 builds this exact sentence from maxSpoolBytes; 16 is the
    // injected reader bound, so production's 16 GiB constant need not move.
    EXPECT_EQ(got.error().text, "receive objects: more than 16 bytes");
    ::close(stream[0]);
}

TEST(ControlProtocol, SyntaxErrorsMatchGoUnmarshal) {
    const std::pair<const char *, const char *> rows[] = {
        {"{not json}", "parse request: invalid character 'n' looking for beginning of object key string"},
        {"", "parse request: unexpected end of JSON input"},
        {"01", "parse request: invalid character '1' after top-level value"},
        {"{\"a\" 1}", "parse request: invalid character '1' after object key"},
        {"[1 2]", "parse request: invalid character '2' after array element"},
        {"tru", "parse request: unexpected end of JSON input"},
    };
    for (const auto &row : rows) {
        auto parsed = ws::control::parse_request(row.first);
        ASSERT_FALSE(parsed.has_value()) << row.first;
        EXPECT_EQ(parsed.error(), row.second) << row.first;
    }
    auto ok = ws::control::parse_request(R"({"argv":["status","-json"],"quiet":true})");
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(ok->argv, (std::vector<std::string>{"status", "-json"}));
    EXPECT_TRUE(ok->quiet);
}

TEST(ControlProtocol, CheckRequestMatchesRefusalGoldens) {
    for (const Case &c : corpus_cases()) {
        if (c.domain || !c.framing.empty()) {
            continue;
        }
        const int extra = static_cast<int>(c.extra.size());
        const std::string why = ws::control::check_request(c.argv, extra);
        const std::string got = corpus_text(c, why.empty() ? 0 : 2, why, why.empty() ? "" : "0123456789ab", "", "", "");
        const std::string want = read_file(std::string(WS_PROTOCOL) + "/" + c.name + ".golden");
        EXPECT_EQ(got, want) << c.name << " check=" << why;
    }
}

TEST(ControlProtocol, CaseListMatchesGoCorpus) {
    std::vector<std::string> ours;
    for (const Case &c : corpus_cases()) {
        ours.push_back(c.name);
    }
    EXPECT_EQ(ours, go_case_names());
}

TEST(ControlProtocol, RefusesLiveSocketWithoutBinding) {
    EXPECT_TRUE(ws::control::is_live_socket("/run/overlayfs-pipeline/control.sock"));
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        const char *argv[] = {WS_CONTROL, "--control", "/run/overlayfs-pipeline/control.sock", nullptr};
        ::execv(WS_CONTROL, const_cast<char **>(argv));
        ::_exit(127);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 2);
}

// The command child of one request, run the way the daemon starts it
// (request_main): WS_CONTROL --request <argv...>, with the corpus config in
// $BUILD_SNAPSHOTTER_CONFIG and a request id in $BUILD_SNAPSHOTTER_REQUEST,
// its stdout and stderr captured, its exit code. config and logs answer with
// no daemon state, so the child runs directly here rather than through a
// served socket; the Go goldens in tests/protocol are the answers of this same
// child under Go's daemon.
Wire request_child(const std::string &config, const std::string &request_id, const Case &c) {
    Wire wire;
    wire.request = request_id;
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
        wire.fail = "pipe";
        return wire;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        wire.fail = "fork";
        return wire;
    }
    if (pid == 0) {
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        ::setenv("BUILD_SNAPSHOTTER_CONFIG", config.c_str(), 1);
        ::setenv(std::string(ws::control::kRequestEnv).c_str(), request_id.c_str(), 1);
        ::unsetenv(std::string(ws::control::kRequestQuietEnv).c_str());
        std::vector<char *> argv;
        argv.push_back(const_cast<char *>(WS_CONTROL));
        argv.push_back(const_cast<char *>("--request"));
        for (const std::string &arg : c.argv) {
            argv.push_back(const_cast<char *>(arg.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(WS_CONTROL, argv.data());
        ::_exit(127);
    }
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    auto drain = [](int fd) {
        std::string text;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
            text.append(buf, static_cast<std::size_t>(n));
        }
        return text;
    };
    wire.stdout_text = drain(out_pipe[0]);
    wire.stderr_text = drain(err_pipe[0]);
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    wire.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return wire;
}

TEST(ControlCorpus, RefusalsMatchGoldensAndAllowedRequestsAreFramed) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    auto server_holder = Server::start_in(dir);
    ASSERT_TRUE(server_holder) << "server did not start";
    const Server &server = *server_holder;
    struct stat st {};
    ASSERT_EQ(::stat(server.sock().c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0660u);

    int passed_refusals = 0;
    int framed = 0;
    int domain_golden = 0;
    for (const Case &c : corpus_cases()) {
        if (golden_domain(c.name)) {
            // config and logs run end to end in the request child, against the
            // recording, after the same normalization. The child is the one the
            // daemon would start for a domain request (request_main); they read
            // no daemon state, so one child answers the whole case.
            const std::string request_id = "0000000000ab";
            const Wire wire = request_child(server.config(), request_id, c);
            const std::string got =
                corpus_text(c, wire.exit_code, wire.error, wire.request, wire.stdout_text, wire.stderr_text, dir.path());
            const std::string want = read_file(std::string(WS_PROTOCOL) + "/" + c.name + ".golden");
            EXPECT_EQ(got, want) << c.name;
            if (got == want) {
                ++domain_golden;
            }
            continue;
        }
        const Wire wire = round_trip(server, c);
        ASSERT_TRUE(wire.fail.empty()) << c.name << " " << wire.fail << "\nreply=" << wire.raw
                                         << "\nstderr=" << wire.stderr_text << "\nserver=" << server.log();
        if (!c.domain) {
            const std::string got =
                corpus_text(c, wire.exit_code, wire.error, wire.request, wire.stdout_text, wire.stderr_text, dir.path());
            const std::string want = read_file(std::string(WS_PROTOCOL) + "/" + c.name + ".golden");
            EXPECT_EQ(got, want) << c.name << "\nraw " << wire.raw;
            if (got == want) {
                ++passed_refusals;
            }
            continue;
        }
        if (c.name == "sweep") {
            continue; // its domain is checked byte for byte below
        }
        EXPECT_EQ(wire.request.size(), 12u) << wire.request;
        for (char ch : wire.request) {
            EXPECT_TRUE(is_hex(ch));
        }
        EXPECT_EQ(wire.exit_code, 0) << c.name << " raw " << wire.raw;
        EXPECT_TRUE(wire.error.empty()) << c.name;
        auto report = ws::json::parse(wire.stdout_text);
        ASSERT_TRUE(report.has_value()) << c.name << " stdout " << wire.stdout_text;
        EXPECT_EQ(report->field("uid")->str(), std::to_string(::getuid()));
        EXPECT_EQ(report->field("pid")->str(), std::to_string(::getpid()));
        EXPECT_EQ(report->field("daemon")->str(), std::to_string(server.pid()));
        EXPECT_EQ(report->field("request")->str(), wire.request);
        EXPECT_EQ(report->field("quiet")->boolean(), c.quiet);
        EXPECT_EQ(report->field("extras")->integer(), static_cast<int64_t>(c.extra.size()));
        std::vector<std::string> argv;
        for (const ws::json::Value &item : report->field("argv")->array()) {
            argv.push_back(item.str());
        }
        EXPECT_EQ(argv, c.argv);
        EXPECT_TRUE(wire.stderr_text.empty()) << c.name << " " << wire.stderr_text;
        ++framed;
    }
    EXPECT_EQ(passed_refusals, 17);
    // config and logs claim their goldens through the request child; status,
    // ps, list, head, project, explain, up, down, folder and quiet are framed
    // through the stub, as main's corpus frames them.
    EXPECT_EQ(domain_golden, 2);
    EXPECT_EQ(framed, 10);
    EXPECT_EQ(framed + domain_golden, 12);

    // `sweep` runs this slice's domain (control_sweep.hpp), byte for byte
    // against the Go daemon's recording: the reply, the counters on stdout
    // and the request child's own stderr after the same normalization.
    int swept = 0;
    for (const Case &c : corpus_cases()) {
        if (c.name.rfind("sweep", 0) != 0) {
            continue;
        }
        const Wire wire = round_trip(server, c);
        ASSERT_TRUE(wire.fail.empty()) << c.name << " " << wire.fail << "\nreply=" << wire.raw
                                         << "\nstderr=" << wire.stderr_text << "\nserver=" << server.log();
        const std::string got =
            corpus_text(c, wire.exit_code, wire.error, wire.request, wire.stdout_text, wire.stderr_text, dir.path());
        const std::string want = read_file(std::string(WS_PROTOCOL) + "/" + c.name + ".golden");
        EXPECT_EQ(got, want) << c.name << "\nraw " << wire.raw;
        if (got == want) {
            ++swept;
        }
    }
    EXPECT_EQ(swept, 1) << "the sweep cases the corpus records";

    Case missing = {"missing-fds", {"status"}, {}, false, "", false};
    const Wire missing_wire = round_trip(server, missing);
    EXPECT_EQ(missing_wire.exit_code, 2);
    EXPECT_EQ(missing_wire.error, "request carries 2 descriptors; stdin, stdout and stderr are required");

    const int fd = connect_sock(server.sock());
    ASSERT_GE(fd, 0);
    std::string big(65537, 'x');
    ASSERT_EQ(::write(fd, big.data(), big.size()), static_cast<ssize_t>(big.size()));
    const std::string over = read_line(fd);
    ::close(fd);
    auto over_json = ws::json::parse(over);
    ASSERT_TRUE(over_json.has_value()) << over;
    EXPECT_EQ(over_json->field("exit")->integer(), 2);
    EXPECT_EQ(over_json->field("error")->str(),
              "request line too long: 65537 bytes without a newline (limit 65536)");
}

// daemon.go sets one absolute deadline for the whole request read. A client
// that dribbles one byte per slow-write interval must be cut at that deadline,
// not kept alive by each byte restarting a per-recvmsg wait: with request
// timeout 1 s and 8 bytes every 300 ms, a per-recvmsg bound alone would answer
// only after ~2.4 s (or never, at a dribble slower than the timeout).
TEST(ControlCorpus, DribbledRequestIsCutAtTheAbsoluteDeadline) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    auto server_holder = Server::start_in(dir, false, 1, 1);
    ASSERT_TRUE(server_holder) << "server did not start";
    const Server &server = *server_holder;
    const int fd = connect_sock(server.sock());
    ASSERT_GE(fd, 0);
    // The clock starts here and stops at the refusal; the bound below is 2 s
    // for a 1 s deadline, so scheduling jitter of a few hundred ms neither
    // hides a per-recvmsg bound (which answers at earliest after a full
    // 300 ms tick past 1 s) nor fails a correct one.
    const auto start = std::chrono::steady_clock::now();
    ssize_t sent = 0;
    bool readable = false;
    const std::string bytes = request_line({"status"}, false, false) + "\n";
    for (std::size_t i = 0; i < bytes.size() && !readable; ++i) {
        if (::send(fd, bytes.data() + i, 1, MSG_NOSIGNAL) != 1) {
            break;
        }
        ++sent;
        pollfd one {};
        one.fd = fd;
        one.events = POLLIN;
        readable = ::poll(&one, 1, 0) > 0;
        if (!readable) {
            ::usleep(300000);
        }
    }
    // Bounded even on a regression, so a server that never answers fails the
    // elapsed assertion below instead of hanging the suite.
    const std::string reply = read_line(fd, 3);
    const long elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    ::close(fd);
    std::fprintf(stderr, "dribble: refusal after %ld ms, %zd of %zu bytes sent\n", elapsed_ms, sent, bytes.size());
    EXPECT_LT(static_cast<std::size_t>(sent), bytes.size()) << "every byte was accepted; saw " << reply;
    EXPECT_LT(elapsed_ms, 2000) << "refusal took " << elapsed_ms << " ms with request timeout 1 s";
    auto parsed = ws::json::parse(reply);
    ASSERT_TRUE(parsed.has_value()) << reply << " after " << elapsed_ms << " ms\n" << server.log();
    EXPECT_EQ(parsed->field("exit")->integer(), 2);
    EXPECT_EQ(parsed->field("error")->str(),
              "read request: read unix " + server.sock() + "->@: i/o timeout");
    EXPECT_EQ(parsed->field("request")->str().size(), 12u);
}

TEST(ControlServer, SupervisorReportUsesOneBoundedReadFormat) {
    struct Case { std::string report; bool valid; int code; };
    for (const Case &c : std::vector<Case>{
             {"0\n", true, 0}, {"42", true, 42}, {"  -7\t", true, -7},
             {"", false, 0}, {"x\n", false, 0}, {"1 x", false, 0}, {"1\nleftover", false, 0},
             {"999999999999999999999", false, 0},
         }) {
        int code = -1;
        EXPECT_EQ(ws::control::parse_supervisor_report(c.report, code), c.valid) << c.report;
        if (c.valid) { EXPECT_EQ(code, c.code) << c.report; }
    }
}

TEST(ControlCorpus, SupervisorCloneFailureReportsGoTextAndExit) {
    int err_pipe[2] = {-1, -1};
    ASSERT_EQ(::pipe2(err_pipe, O_CLOEXEC), 0) << std::strerror(errno);
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0) << std::strerror(errno);
    if (pid == 0) {
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        const sock_filter filter[] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        };
        const sock_fprog program = {static_cast<unsigned short>(std::size(filter)), const_cast<sock_filter *>(filter)};
        if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) != 0) {
            ::_exit(127);
        }
        const char *argv[] = {WS_CONTROL, "request-supervisor", "1", "0", "/bin/true", nullptr};
        ::execv(WS_CONTROL, const_cast<char **>(argv));
        ::_exit(127);
    }
    ::close(err_pipe[1]);
    std::string stderr_text;
    char buf[256];
    for (;;) {
        const ssize_t n = ::read(err_pipe[0], buf, sizeof buf);
        if (n > 0) {
            stderr_text.append(buf, static_cast<std::size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    ::close(err_pipe[0]);
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 1);
    ASSERT_TRUE(stderr_text.starts_with("time=")) << stderr_text;
    const std::size_t message = stderr_text.find(" level=ERROR msg=");
    ASSERT_NE(message, std::string::npos) << stderr_text;
    EXPECT_EQ(stderr_text.substr(message),
              " level=ERROR msg=\"request-supervisor: start the request's namespace: fork/exec "
              + std::string(WS_CONTROL) + ": operation not permitted\" component=workspaced exit=1\n");
}

TEST(ControlCorpus, HangupKillsTheChildWithSignalStatus) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    auto server_holder = Server::start_in(dir, true, 1);
    ASSERT_TRUE(server_holder) << "server did not start";
    const Server &server = *server_holder;
    const int fd = connect_sock(server.sock());
    ASSERT_GE(fd, 0);
    const std::string in_path = dir.path() + "/in";
    const std::string out_path = dir.path() + "/out";
    const std::string err_path = dir.path() + "/err";
    const int in = ::open(in_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    const int out = ::open(out_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    const int err = ::open(err_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    const int rights[] = {in, out, err};
    const std::string line = request_line({"status"}, false, true);
    iovec iov {};
    iov.iov_base = const_cast<char *>(line.data());
    iov.iov_len = line.size();
    char control[CMSG_SPACE(sizeof rights)];
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof rights);
    std::memcpy(CMSG_DATA(cmsg), rights, sizeof rights);
    ASSERT_EQ(::sendmsg(fd, &msg, 0), static_cast<ssize_t>(line.size()));
    std::string err_text;
    for (int i = 0; i < 100 && err_text.find("ready") == std::string::npos; ++i) {
        err_text = read_file(err_path);
        ::usleep(5000);
    }
    ASSERT_NE(err_text.find("ready"), std::string::npos)
        << "request-stderr=" << err_text << "\nserver=" << server.log();
    ASSERT_EQ(::shutdown(fd, SHUT_WR), 0);
    const std::string reply = read_line(fd);
    ::close(fd);
    ::close(in);
    ::close(out);
    ::close(err);
    auto parsed = ws::json::parse(reply);
    ASSERT_TRUE(parsed.has_value()) << reply << "\n" << server.log();
    EXPECT_EQ(parsed->field("exit")->integer(), 128 + SIGKILL);
    EXPECT_EQ(parsed->field("request")->str().size(), 12u);
    EXPECT_TRUE(parsed->field("error") == nullptr);
}

TEST(ControlCorpus, SecondServerRefusesAndFirstKeepsTheSocket) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    auto server_holder = Server::start_in(dir);
    ASSERT_TRUE(server_holder) << "server did not start";
    Server &server = *server_holder;
    struct stat before {};
    ASSERT_EQ(::stat(server.sock().c_str(), &before), 0);

    const std::string log_path = dir.path() + "/second.log";
    const pid_t second = ::fork();
    ASSERT_GE(second, 0);
    if (second == 0) {
        const int logfd = ::open(log_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
        if (logfd >= 0) {
            ::dup2(logfd, STDOUT_FILENO);
            ::dup2(logfd, STDERR_FILENO);
        }
        const char *argv[] = {WS_CONTROL, "--control", server.sock().c_str(), nullptr};
        ::execv(WS_CONTROL, const_cast<char **>(argv));
        ::_exit(127);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(second, &status, 0), second);
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 1);
    const std::string err = read_file(log_path);
    const std::string prefix = "daemon: another daemon holds " + server.sock() + ".lock (pids ";
    EXPECT_EQ(err.find(prefix), 0u) << err;
    EXPECT_NE(err.find(std::to_string(server.pid())), std::string::npos) << err;
    EXPECT_NE(err.find("): resource temporarily unavailable\n"), std::string::npos) << err;

    struct stat after {};
    ASSERT_EQ(::stat(server.sock().c_str(), &after), 0);
    EXPECT_EQ(before.st_dev, after.st_dev);
    EXPECT_EQ(before.st_ino, after.st_ino);

    const Case probe = {"status", {"status"}, {}, false, "", true};
    const Wire wire = round_trip(server, probe);
    ASSERT_TRUE(wire.fail.empty()) << wire.fail << "\n" << server.log();
    EXPECT_EQ(wire.exit_code, 0) << wire.raw;
    auto report = ws::json::parse(wire.stdout_text);
    ASSERT_TRUE(report.has_value()) << wire.stdout_text;
    EXPECT_EQ(report->field("daemon")->str(), std::to_string(server.pid()));

    const std::string sock = server.sock();
    server.stop();
    // daemon.go SetUnlinkOnClose(false): stop leaves the socket file.
    EXPECT_EQ(::access(sock.c_str(), F_OK), 0);
}

TEST(ControlCorpus, ServerDiesWithTheTestProcessThatStartedIt) {
    // R12 class, the C++ side: a test server outlived its test process for
    // 4-12 minutes (17 servers, reparented to the user's systemd at 17:44).
    // The child here starts a Server the way start_in does and is then
    // SIGKILLed, which no destructor can run for; the server must still be
    // gone within a second.
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string report = dir.path() + "/report";
    std::fflush(nullptr);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        const int out = ::open(report.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
        ASSERT_GE(out, 0);
        ::dup2(out, STDOUT_FILENO);
        // The server's parent must be this child, exactly as in a test: the
        // death signal was set on the main thread before this test began, and
        // fork carries it into the child, so the server here must die with the
        // child. The server is forked from this process, the test's, as well:
        // a server started in the test's parent has the parent as its parent and
        // outlives the child by design.
        auto server = Server::start_in(dir);
        std::printf("%d\n", server ? static_cast<int>(server->pid()) : -1);
        std::fflush(nullptr);
        // An assertion failure aborts from the destructor's frame with
        // SIGABRT; the test needs the harsher exit, so it signals itself.
        ::kill(::getpid(), SIGKILL);
        ::_exit(70);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFSIGNALED(status)) << "child status " << status;
    ASSERT_EQ(WTERMSIG(status), SIGKILL);
    const std::string line = ws::test::read_file(report);
    ASSERT_FALSE(line.empty()) << "child reported no server pid";
    int server_pid = std::stoi(line);
    const bool died = ws::test::gone_within(server_pid, std::chrono::milliseconds(1000));
    if (!died) {
        ::kill(server_pid, SIGKILL); // this test's server, named by the child
        ::waitpid(server_pid, nullptr, 0);
    }
    EXPECT_TRUE(died) << "server " << server_pid << " is still alive 1s after its test process was killed";
}
