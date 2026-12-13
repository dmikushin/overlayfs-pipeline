// SPDX-License-Identifier: GPL-2.0-or-later
//
// The control-socket server against tests/protocol/*.golden. Refusal cases are
// compared after the same normalization as protocol_corpus_test.go. status, ps,
// list, head, config and logs are compared byte-for-byte after that
// normalization, against the fixture protocol_corpus_test.go's
// startCorpusDaemon builds. The other seven domain cases stay framing-only and
// are named in framing_only_domain_cases.

#include "core/control_protocol.hpp"
#include "core/json_go.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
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

bool is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// protocol_corpus_test.go corpusVolatileKeys. The placeholder is the key.
const char *kVolatileKeys[] = {
    "time", "pid", "daemon_pid", "peer_pid", "child", "seconds", "boot_id",
    "invocation", "daemon_started", "daemon_uptime_seconds", "started",
    "used_bytes", "used_inodes", "free_bytes", "free_inodes",
    "release", "daemon_release", "fs_avail_bytes", "memory_current_bytes",
    "memory_limit_bytes", "space", "space_breakdown", "quota",
};

bool volatile_key(const std::string &key) {
    for (const char *name : kVolatileKeys) {
        if (key == name) {
            return true;
        }
    }
    return false;
}

// encoding/json with SetEscapeHTML(false): quotes, backslash and controls are
// escaped; '<' and '>' stay raw, which is what the goldens record.
void append_corpus_string(std::string &out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c == '\n') {
            out.append("\\n");
        } else if (c == '\r') {
            out.append("\\r");
        } else if (c == '\t') {
            out.append("\\t");
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out.append(buf);
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
}

void dump_corpus(std::string &out, const ws::json::Value &v) {
    switch (v.kind()) {
    case ws::json::Value::Kind::Null:
        out.append("null");
        return;
    case ws::json::Value::Kind::Bool:
        out.append(v.boolean() ? "true" : "false");
        return;
    case ws::json::Value::Kind::Int:
        out.append(v.number_text());
        return;
    case ws::json::Value::Kind::String:
        append_corpus_string(out, v.str());
        return;
    case ws::json::Value::Kind::Array:
        out.push_back('[');
        for (std::size_t i = 0; i < v.array().size(); ++i) {
            if (i != 0) {
                out.push_back(',');
            }
            dump_corpus(out, v.array()[i]);
        }
        out.push_back(']');
        return;
    case ws::json::Value::Kind::Object: {
        auto fields = v.object();
        std::sort(fields.begin(), fields.end(),
                  [](const auto &a, const auto &b) { return a.first < b.first; });
        out.push_back('{');
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (i != 0) {
                out.push_back(',');
            }
            append_corpus_string(out, fields[i].first);
            out.push_back(':');
            dump_corpus(out, fields[i].second);
        }
        out.push_back('}');
        return;
    }
    }
}

ws::json::Value blank_volatile(ws::json::Value v) {
    if (v.kind() == ws::json::Value::Kind::Array) {
        std::vector<ws::json::Value> items;
        items.reserve(v.array().size());
        for (const ws::json::Value &child : v.array()) {
            items.push_back(blank_volatile(child));
        }
        return ws::json::Value::array(std::move(items));
    }
    if (v.kind() != ws::json::Value::Kind::Object) {
        return v;
    }
    std::vector<std::pair<std::string, ws::json::Value>> fields;
    for (const auto &field : v.object()) {
        if (volatile_key(field.first)) {
            fields.emplace_back(field.first, ws::json::Value::string("<" + field.first + ">"));
        } else {
            fields.emplace_back(field.first, blank_volatile(field.second));
        }
    }
    return ws::json::Value::object(std::move(fields));
}

// normalizeJSONValues: a line whose trim starts with '{' or '[' is re-marshaled
// after volatile values are replaced. A line that is not JSON is left as it is.
std::string normalize_json_values(std::string s) {
    std::string out;
    std::size_t begin = 0;
    while (begin <= s.size()) {
        const auto nl = s.find('\n', begin);
        const std::string line = s.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
        std::size_t a = 0;
        while (a < line.size() && (line[a] == ' ' || line[a] == '\t')) {
            ++a;
        }
        std::size_t b = line.size();
        while (b > a && (line[b - 1] == ' ' || line[b - 1] == '\t')) {
            --b;
        }
        const std::string trim = line.substr(a, b - a);
        std::string replaced = line;
        if (!trim.empty() && (trim[0] == '{' || trim[0] == '[')) {
            auto parsed = ws::json::parse(trim);
            if (parsed) {
                std::string dumped;
                dump_corpus(dumped, blank_volatile(*parsed));
                const auto at = line.find(trim);
                if (at != std::string::npos) {
                    replaced = line.substr(0, at) + dumped + line.substr(at + trim.size());
                }
            }
        }
        out += replaced;
        if (nl == std::string::npos) {
            break;
        }
        out.push_back('\n');
        begin = nl + 1;
        if (begin == s.size()) {
            break;
        }
    }
    return out;
}

// replaceAttr: key=value where the character before key is start, space or newline.
std::string replace_attr(std::string s, const std::string &key, const std::string &with) {
    const std::string prefix = key + "=";
    std::string out;
    while (true) {
        const auto i = s.find(prefix);
        if (i == std::string::npos) {
            out += s;
            return out;
        }
        if (i > 0 && s[i - 1] != ' ' && s[i - 1] != '\n') {
            out.append(s, 0, i + 1);
            s.erase(0, i + 1);
            continue;
        }
        out.append(s, 0, i);
        out += prefix + with;
        std::string rest = s.substr(i + prefix.size());
        std::size_t j = 0;
        if (!rest.empty() && rest[0] == '"') {
            j = 1;
            while (j < rest.size() && rest[j] != '"') {
                ++j;
            }
            if (j < rest.size()) {
                ++j;
            }
        } else {
            while (j < rest.size() && rest[j] != ' ' && rest[j] != '\n') {
                ++j;
            }
        }
        s = rest.substr(j);
    }
}

std::string normalize_attrs(std::string s) {
    for (const char *key : kVolatileKeys) {
        s = replace_attr(std::move(s), key, "<" + std::string(key) + ">");
    }
    return s;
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
        if (!dir.empty()) {
            for (std::size_t at = 0; (at = s.find(dir, at)) != std::string::npos;) {
                s.replace(at, dir.size(), "<tmpdir>");
                at += std::string("<tmpdir>").size();
            }
        }
        s = replace_bounded(s, request, "<request-id>");
        s = normalize_json_values(std::move(s));
        s = normalize_attrs(std::move(s));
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

class Server {
public:
    explicit Server(std::string dir, bool hold = false, int cleanup = 1, int request_timeout = 1)
        : dir_(std::move(dir)), sock_(dir_ + "/s/control.sock"), ready_(dir_ + "/ready"), log_(dir_ + "/server.log"),
          hold_(hold), cleanup_(cleanup), request_timeout_(request_timeout) {}
    ~Server() { stop(); }
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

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
            std::vector<std::string> args = {WS_CONTROL,
                                             "--control",
                                             sock_,
                                             "--ready",
                                             ready_,
                                             "--request-timeout-seconds",
                                             timeout,
                                             "--max-clients",
                                             "1",
                                             "--max-clients-per-uid",
                                             "1",
                                             "--read-only-clients",
                                             "1",
                                             "--cleanup-timeout-seconds",
                                             cleanup};
            if (hold_) {
                args.emplace_back("--stub-hold");
            }
            if (!config_.empty()) {
                args.emplace_back("--config");
                args.emplace_back(config_);
            }
            std::vector<char *> argv;
            argv.reserve(args.size() + 1);
            for (std::string &arg : args) {
                argv.push_back(arg.data());
            }
            argv.push_back(nullptr);
            ::execv(argv[0], argv.data());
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

    void use_config(std::string path) { config_ = std::move(path); }
    const std::string &sock() const { return sock_; }
    const std::string &dir() const { return dir_; }
    pid_t pid() const { return pid_; }
    std::string log() const { return read_file(log_); }

private:
    std::string dir_;
    std::string sock_;
    std::string ready_;
    std::string log_;
    bool hold_;
    int cleanup_;
    int request_timeout_;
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
            const std::string body = "version: 1\nproject: alpha\npath: " + server.dir() + "/src/alpha\n";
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

} // namespace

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

// The seven domain cases whose stdout is not claimed against a golden. quiet is
// status -json with the quiet flag, so the real status handler runs it; the
// other six still reach the stub child.
std::vector<std::string> framing_only_domain_cases() {
    return {"project", "explain", "sweep", "up", "down", "folder", "quiet"};
}

bool golden_domain(const std::string &name) {
    return name == "status" || name == "ps" || name == "list" || name == "head" || name == "config" ||
           name == "logs";
}

// startCorpusDaemon's directories and the flags it passes to initPipeline.
// The daemon's own writes (daemon.json, reserve, space.json, the empty store)
// happen in prepare_serving after the server has the config.
std::string corpus_fixture(const std::string &dir) {
    auto make = [](const std::string &path, mode_t mode) {
        return ::mkdir(path.c_str(), mode) == 0 || errno == EEXIST;
    };
    if (!make(dir + "/root", 0700) || !make(dir + "/s", 0700) || !make(dir + "/state", 0700) ||
        !make(dir + "/state/leases", 0700) || !make(dir + "/state/locks", 0700) || !make(dir + "/state/mnt", 0700) ||
        !make(dir + "/view", 0755) || !make(dir + "/projects", 0750) || !make(dir + "/src", 0700) ||
        !make(dir + "/src/alpha", 0700)) {
        return {};
    }
    const std::string config = dir + "/config.json";
    std::ofstream out(config);
    out << "{\"root\":\"" << dir << "/root\",\"socket\":\"" << dir << "/s/plugin.sock\",\"state\":\"" << dir
        << "/state\",\"view\":\"" << dir << "/view\",\"projects\":\"" << dir << "/projects\",\"log_file\":\"" << dir
        << "/audit.jsonl\",\"user_quota\":\"off\",\"min_free_bytes\":0,\"max_backend_bytes\":0}\n";
    out.close();
    return out ? config : std::string{};
}

TEST(ControlCorpus, RefusalsMatchGoldensAndAllowedRequestsAreFramed) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string config = corpus_fixture(dir.path());
    ASSERT_FALSE(config.empty());
    Server server(dir.path());
    server.use_config(config);
    ASSERT_TRUE(server.start()) << server.log();
    struct stat st {};
    ASSERT_EQ(::stat(server.sock().c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0660u);

    const std::vector<std::string> framing_only = framing_only_domain_cases();
    int domain_total = 0;
    for (const Case &c : corpus_cases()) {
        if (!c.domain) {
            continue;
        }
        ++domain_total;
        const bool golden = golden_domain(c.name);
        const bool listed = std::find(framing_only.begin(), framing_only.end(), c.name) != framing_only.end();
        EXPECT_NE(golden, listed) << c.name << " must be exactly one of golden or framing-only";
    }
    EXPECT_EQ(domain_total, 13);
    EXPECT_EQ(framing_only.size(), 7u);

    int passed_refusals = 0;
    int framed = 0;
    int domain_golden = 0;
    for (const Case &c : corpus_cases()) {
        const Wire wire = round_trip(server, c);
        ASSERT_TRUE(wire.fail.empty()) << c.name << " " << wire.fail << "\n" << server.log();
        if (!c.domain || golden_domain(c.name)) {
            const std::string got =
                corpus_text(c, wire.exit_code, wire.error, wire.request, wire.stdout_text, wire.stderr_text, dir.path());
            const std::string want = read_file(std::string(WS_PROTOCOL) + "/" + c.name + ".golden");
            EXPECT_EQ(got, want) << c.name << "\nraw " << wire.raw << "\nstdout " << wire.stdout_text << "\nstderr "
                                 << wire.stderr_text;
            if (got == want) {
                if (c.domain) {
                    ++domain_golden;
                } else {
                    ++passed_refusals;
                }
            }
            continue;
        }
        EXPECT_EQ(wire.exit_code, 0) << c.name << " raw " << wire.raw;
        EXPECT_TRUE(wire.error.empty()) << c.name;
        EXPECT_EQ(wire.request.size(), 12u) << wire.request;
        for (char ch : wire.request) {
            EXPECT_TRUE(is_hex(ch));
        }
        // quiet is status, so its stdout is the command's, not the stub report.
        // The golden is not claimed; the framing above is the check.
        if (c.name == "quiet") {
            ++framed;
            continue;
        }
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
    EXPECT_EQ(domain_golden, 6);
    EXPECT_EQ(framed, 7);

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
    Server server(dir.path(), false, 1, 1);
    ASSERT_TRUE(server.start()) << server.log();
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

TEST(ControlCorpus, HangupKillsTheChildWithSignalStatus) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    Server server(dir.path(), true, 0);
    ASSERT_TRUE(server.start()) << server.log();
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
    ASSERT_NE(err_text.find("ready"), std::string::npos) << server.log();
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
    Server server(dir.path());
    ASSERT_TRUE(server.start()) << server.log();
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
    // The child here is a test process that starts a Server the same way
    // every ControlCorpus case does and is then SIGKILLed, which no destructor
    // can run for; the server must still be gone within a second.
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string report = dir.path() + "/report";
    const int out = ::open(report.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    ASSERT_GE(out, 0);
    std::fflush(nullptr);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::dup2(out, STDOUT_FILENO);
        const std::string server_dir = dir.path() + "/server";
        std::error_code ec;
        std::filesystem::create_directories(server_dir, ec);
        Server server(server_dir);
        const pid_t server_pid = server.start() ? server.pid() : -1;
        std::printf("%d\n", static_cast<int>(server_pid));
        std::fflush(nullptr);
        // An assertion failure aborts from the destructor's frame with
        // SIGABRT; the test needs the harsher exit, so it signals itself.
        ::kill(::getpid(), SIGKILL);
        ::_exit(70);
    }
    ::close(out);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFSIGNALED(status)) << "child status " << status;
    ASSERT_EQ(WTERMSIG(status), SIGKILL);
    const std::string line = ws::test::read_file(report);
    ASSERT_FALSE(line.empty()) << "child reported no server pid";
    const int server_pid = std::stoi(line);
    ASSERT_GT(server_pid, 0) << "child's server did not start";
    EXPECT_TRUE(ws::test::gone_within(server_pid, std::chrono::milliseconds(1000)))
        << "server " << server_pid << " is still alive 1s after its test process was killed";
}
