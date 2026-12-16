// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/fsread.hpp"

#include <unistd.h>

#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <thread>

#include "core/control_config.hpp"
#include "core/handover.hpp"
#include "core/identity.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"

namespace ws::fsread {
namespace {

void write_all(int fd, const std::string &text) {
    const char *at = text.data();
    std::size_t left = text.size();
    while (left != 0) {
        const ssize_t n = ::write(fd, at, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        at += n;
        left -= static_cast<std::size_t>(n);
    }
}

std::string stdin_text() {
    std::string in;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return in;
        in.append(buf, static_cast<std::size_t>(n));
    }
}

std::string go_errno(int err) {
    std::string text = std::strerror(err);
    if (!text.empty() && text[0] >= 'A' && text[0] <= 'Z') text[0] = static_cast<char>(text[0] - 'A' + 'a');
    return text;
}

std::string go_duration(int milliseconds) {
    if (milliseconds % 1000 == 0) return std::to_string(milliseconds / 1000) + "s";
    return std::to_string(milliseconds) + "ms";
}

std::string elapsed_duration(std::chrono::steady_clock::time_point started) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    // time.Since(start).Round(100*time.Millisecond): round the measured
    // duration, not the requested deadline.
    return go_duration(static_cast<int>((elapsed + 50) / 100) * 100);
}

std::string self_path() {
    std::array<char, 4096> buf{};
    const ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
    return n > 0 ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string();
}

std::string fs_read_name(const std::string &group, const std::string &path) {
    return "@overlayfs-pipeline-fs-read/" + std::to_string(::getuid()) + "/" +
           handover::sha256_hex(path).substr(0, 16) + "/" + group;
}

bool unix_addr(const std::string &name, sockaddr_un &addr, socklen_t &len) {
    if (name.empty() || name.size() >= sizeof addr.sun_path) return false;
    std::memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    std::memcpy(addr.sun_path + 1, name.data() + 1, name.size() - 1);
    len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + name.size());
    return true;
}

void close_fd(int &fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

std::string read_ready(int fd, bool &closed) {
    std::string text;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n > 0) { text.append(buf, static_cast<std::size_t>(n)); continue; }
        if (n == 0) { closed = true; return text; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return text;
        closed = true;
        return text;
    }
}

} // namespace

std::expected<HelperResult, std::string> run_helper(const std::string &op, const std::string &name,
                                                     const std::vector<std::string> &argv,
                                                     const std::map<std::string, std::string> &env,
                                                     const std::string &stdin_bytes, int bound_ms) {
    const auto started = std::chrono::steady_clock::now();
    const std::string abandoned = name + "/abandoned";
    auto listening = [](const std::string &socket_name) {
        sockaddr_un addr{};
        socklen_t len = 0;
        if (!unix_addr(socket_name, addr, len)) return false;
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        const bool yes = ::connect(fd, reinterpret_cast<sockaddr *>(&addr), len) == 0;
        ::close(fd);
        return yes;
    };
    if (listening(abandoned)) {
        return std::unexpected("filesystem unresponsive: " + op +
                               ": the helper of an earlier command has not returned yet (abandoned past its bound; one in flight per group)");
    }
    const int mark = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const int abandon = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (mark < 0 || abandon < 0) {
        const int err = errno;
        if (mark >= 0) ::close(mark);
        if (abandon >= 0) ::close(abandon);
        return std::unexpected(op + ": socket for the in-flight mark: " + go_errno(err));
    }
    sockaddr_un mark_addr{};
    socklen_t mark_len = 0;
    if (!unix_addr(name, mark_addr, mark_len)) {
        ::close(mark); ::close(abandon);
        return std::unexpected(op + ": bind the in-flight mark: invalid argument");
    }
    while (::bind(mark, reinterpret_cast<sockaddr *>(&mark_addr), mark_len) != 0) {
        if (errno != EADDRINUSE) {
            const std::string error = go_errno(errno);
            ::close(mark); ::close(abandon);
            return std::unexpected(op + ": bind the in-flight mark: " + error);
        }
        if (listening(abandoned)) {
            ::close(mark); ::close(abandon);
            return std::unexpected("filesystem unresponsive: " + op +
                                   ": the helper of an earlier command has not returned yet (abandoned past its bound; one in flight per group)");
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        if (elapsed >= bound_ms) {
            ::close(mark); ::close(abandon);
            return std::unexpected("filesystem unresponsive: " + op +
                                   ": the helper of an earlier command has not returned for " + elapsed_duration(started) +
                                   " (bound " + go_duration(bound_ms) + "; one in flight per group)");
        }
        ::poll(nullptr, 0, 20);
    }
    int in[2] = {-1, -1}, out[2] = {-1, -1}, err[2] = {-1, -1}, exec[2] = {-1, -1};
    if (::pipe2(in, O_CLOEXEC) != 0 || ::pipe2(out, O_CLOEXEC) != 0 || ::pipe2(err, O_CLOEXEC) != 0 || ::pipe2(exec, O_CLOEXEC) != 0) {
        const std::string error = go_errno(errno);
        for (int *fd : {&in[0], &in[1], &out[0], &out[1], &err[0], &err[1], &exec[0], &exec[1]}) close_fd(*fd);
        ::close(mark); ::close(abandon);
        return std::unexpected(op + ": start the helper: " + error);
    }
    const std::string self = self_path();
    std::vector<std::string> env_text;
    auto set_env = [&](const std::string &key, const std::string &value) {
        const std::string prefix = key + "=";
        env_text.erase(std::remove_if(env_text.begin(), env_text.end(), [&](const std::string &entry) {
            return entry.starts_with(prefix);
        }), env_text.end());
        env_text.push_back(prefix + value);
    };
    for (char **entry = environ; *entry != nullptr; ++entry) env_text.emplace_back(*entry);
    for (const auto &[key, value] : env) set_env(key, value);
    set_env(kHelperEnv, "1");
    std::vector<char *> envp;
    for (auto &entry : env_text) envp.push_back(entry.data());
    envp.push_back(nullptr);
    std::vector<std::string> argv_text{self};
    argv_text.insert(argv_text.end(), argv.begin(), argv.end());
    std::vector<char *> argvp;
    for (auto &entry : argv_text) argvp.push_back(entry.data());
    argvp.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() == 1) ::_exit(127);
        ::dup2(in[0], STDIN_FILENO); ::dup2(out[1], STDOUT_FILENO); ::dup2(err[1], STDERR_FILENO);
        ::fcntl(mark, F_SETFD, 0); ::fcntl(abandon, F_SETFD, 0);
        for (int fd : {in[0], in[1], out[0], out[1], err[0], err[1], exec[0]}) if (fd > STDERR_FILENO) ::close(fd);
        ::execve(argvp[0], argvp.data(), envp.data());
        const int why = errno;
        (void)::write(exec[1], &why, sizeof why);
        ::_exit(127);
    }
    if (pid < 0) {
        const std::string error = go_errno(errno);
        for (int *fd : {&in[0], &in[1], &out[0], &out[1], &err[0], &err[1], &exec[0], &exec[1]}) close_fd(*fd);
        ::close(mark); ::close(abandon);
        return std::unexpected(op + ": start the helper: " + error);
    }
    close_fd(in[0]); close_fd(out[1]); close_fd(err[1]); close_fd(exec[1]);
    int child_pidfd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
    std::thread writer([fd = in[1], input = stdin_bytes] {
        sigset_t set{};
        ::sigemptyset(&set);
        ::sigaddset(&set, SIGPIPE);
        ::pthread_sigmask(SIG_BLOCK, &set, nullptr);
        write_all(fd, input);
        ::close(fd);
    });
    writer.detach();
    ::fcntl(out[0], F_SETFL, ::fcntl(out[0], F_GETFL) | O_NONBLOCK);
    ::fcntl(err[0], F_SETFL, ::fcntl(err[0], F_GETFL) | O_NONBLOCK);
    bool out_closed = false, err_closed = false, exited = false;
    std::string stdout_text, stderr_text;
    int status = 0;
    while (!out_closed || !err_closed || !exited) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        const int left = std::max(0, bound_ms - static_cast<int>(elapsed));
        if (out_closed && err_closed && !exited && child_pidfd >= 0) {
            // Both readers saw EOF. Go's select now waits only for cmd.Wait;
            // polling two closed fds would return immediately and spin.
            pollfd child{child_pidfd, POLLIN | POLLHUP, 0};
            (void)::poll(&child, 1, left);
        } else {
            pollfd fds[] = {{out[0], POLLIN | POLLHUP, 0}, {err[0], POLLIN | POLLHUP, 0}};
            (void)::poll(fds, 2, left);
        }
        if (!out_closed) stdout_text += read_ready(out[0], out_closed);
        if (!err_closed) stderr_text += read_ready(err[0], err_closed);
        if (!exited && ::waitpid(pid, &status, WNOHANG) == pid) exited = true;
        if (std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(bound_ms) && (!out_closed || !err_closed || !exited)) {
            ::kill(-pid, SIGKILL);
            sockaddr_un abandon_addr{};
            socklen_t abandon_len = 0;
            if (unix_addr(abandoned, abandon_addr, abandon_len) && ::bind(abandon, reinterpret_cast<sockaddr *>(&abandon_addr), abandon_len) == 0) {
                (void)::listen(abandon, 1);
            }
            close_fd(out[0]); close_fd(err[0]); close_fd(exec[0]); close_fd(child_pidfd); ::close(mark); ::close(abandon);
            return std::unexpected("filesystem unresponsive: " + op +
                                   " has not returned for " + elapsed_duration(started) +
                                   " (bound " + go_duration(bound_ms) + "); its helper pid " + std::to_string(pid) +
                                   " is killed and left to die when its I/O returns");
        }
    }
    close_fd(out[0]); close_fd(err[0]);
    int exec_error = 0;
    const ssize_t exec_n = ::read(exec[0], &exec_error, sizeof exec_error);
    close_fd(exec[0]); close_fd(child_pidfd); ::close(mark); ::close(abandon);
    if (exec_n == static_cast<ssize_t>(sizeof exec_error)) {
        return std::unexpected(op + ": start the helper: " + go_errno(exec_error));
    }
    return HelperResult{std::move(stdout_text), std::move(stderr_text),
                        WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status)};
}

std::expected<std::string, std::string> read_bounded(const std::string &group, const std::string &path,
                                                      const std::string &config, const std::string &key, int bound_ms,
                                                      bool whole_reply = false) {
    std::string request = "{\"group\":" + json::Value::string(group).dump() + ",\"config_path\":" +
                          json::Value::string(path).dump();
    if (!config.empty()) request += ",\"config\":" + config;
    request += "}";
    const std::string op = "fs-read " + group + " (" + path + ")";
    auto ran = run_helper(op, fs_read_name(group, key), {"fs-read"}, {}, request, bound_ms);
    if (!ran) return std::unexpected(ran.error());
    const auto reply = json::parse(ran->stdout_text);
    if (!reply || !reply->is_object() || (!whole_reply && reply->field("value") == nullptr)) {
        return std::unexpected(op + ": the helper gave no reply (" + (reply ? "missing value" : reply.error()) +
                               "; exit " + std::to_string(ran->exit_status) + "): " + trim_space(ran->stderr_text));
    }
    if (whole_reply) return ran->stdout_text;
    if (const json::Value *error = reply->field("error"); error != nullptr && error->kind() == json::Value::Kind::String) {
        return std::unexpected(error->str());
    }
    return reply->field("value")->dump();
}

std::expected<std::string, std::string> read_config_bounded(const std::string &path) {
    auto reply = read_bounded("config", path, "", path, 10000);
    if (!reply) return std::unexpected(reply.error());
    auto value = json::parse(*reply);
    if (!value || value->kind() != json::Value::Kind::String) {
        return std::unexpected("fs-read config (" + path + "): decode the helper's value: invalid character");
    }
    return value->str();
}

std::expected<FormatReply, std::string> read_format_bounded(const std::string &config_path, const std::string &state,
                                                            int64_t request_timeout_seconds) {
    (void)config_path;
    auto reply = read_bounded("format", state, "{\"state\":" + json::Value::string(state).dump() + "}", state,
                              static_cast<int>(request_timeout_seconds * 1000), true);
    if (!reply) return std::unexpected(reply.error());
    auto value = json::parse(*reply);
    if (!value || !value->is_object() || value->field("value") == nullptr ||
        value->field("value")->kind() != json::Value::Kind::Int) {
        return std::unexpected("fs-read format (" + state + "): decode the helper's value: invalid character");
    }
    FormatReply out;
    out.value = value->field("value")->integer();
    if (const auto *error = value->field("error"); error != nullptr && error->kind() == json::Value::Kind::String) {
        out.error = error->str();
    }
    if (const auto *refusal = value->field("refusal"); refusal != nullptr && refusal->kind() == json::Value::Kind::Bool) {
        out.refusal = refusal->boolean();
    }
    return out;
}

std::string go_quote(std::string_view text) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (const unsigned char byte : text) {
        switch (byte) {
        case '\\': out += "\\\\"; continue;
        case '"': out += "\\\""; continue;
        case '\a': out += "\\a"; continue;
        case '\b': out += "\\b"; continue;
        case '\f': out += "\\f"; continue;
        case '\n': out += "\\n"; continue;
        case '\r': out += "\\r"; continue;
        case '\t': out += "\\t"; continue;
        case '\v': out += "\\v"; continue;
        default: break;
        }
        if (byte < 0x20 || byte == 0x7f) {
            out += "\\x";
            out += hex[byte >> 4];
            out += hex[byte & 15];
        } else {
            out.push_back(static_cast<char>(byte));
        }
    }
    out.push_back('"');
    return out;
}

bool go_fold_equal(std::string_view key, std::string_view field) {
    std::size_t at = 0;
    std::size_t want = 0;
    while (at < key.size() && want < field.size()) {
        unsigned char byte = static_cast<unsigned char>(key[at]);
        char folded = '\0';
        if (byte < 0x80) {
            folded = static_cast<char>(std::tolower(byte));
            ++at;
        } else if (key.substr(at).starts_with("\xC5\xBF")) {
            folded = 's';
            at += 2;
        } else if (key.substr(at).starts_with("\xE2\x84\xAA")) {
            folded = 'k';
            at += 3;
        } else {
            return false;
        }
        if (folded != field[want++]) return false;
    }
    return at == key.size() && want == field.size();
}

int main() {
    const std::string input = stdin_text();
    const std::size_t first = input.find_first_not_of(" \t\n\r");
    if (first == std::string::npos) {
        write_all(STDERR_FILENO, "fs-read: read the request on stdin: EOF\n");
        return 2;
    }
    std::vector<std::pair<std::string, JsonMember>> members;
    std::string decode_error;
    if (!go_json_decode_members(input, "engine.fsReadRequest", members, decode_error)) {
        write_all(STDERR_FILENO, "fs-read: read the request on stdin: " + decode_error + "\n");
        return 2;
    }
    std::string group;
    std::string path;
    std::string member_error;
    for (const auto &[key, value] : members) {
        if (go_fold_equal(key, "group")) {
            if (value.kind != "string" && value.kind != "null") {
                if (member_error.empty()) member_error = go_json_field_type_error(value.kind, "fsReadRequest", key, "string");
            } else if (value.kind == "string") {
                group = value.text;
            }
        } else if (go_fold_equal(key, "config_path")) {
            if (value.kind != "string" && value.kind != "null") {
                if (member_error.empty()) member_error = go_json_field_type_error(value.kind, "fsReadRequest", key, "string");
            } else if (value.kind == "string") {
                path = value.text;
            }
        }
    }
    if (!member_error.empty()) {
        write_all(STDERR_FILENO, "fs-read: read the request on stdin: " + member_error + "\n");
        return 2;
    }
    if (group != "config" && group != "format") {
        write_all(STDERR_FILENO, "fs-read: unknown group " + go_quote(group) + "\n");
        return 2;
    }
    // json_go retains object values for the helper's config payload. Decode's
    // scanner above decides request syntax and the typed fsReadRequest fields.
    std::expected<json::Value, std::string> request = std::unexpected("no request");
    for (std::size_t end = first + 1; end <= input.size(); ++end) {
        request = json::parse(std::string_view(input).substr(0, end));
        if (request) break;
    }
    const json::Value *config = nullptr;
    if (request && request->is_object()) {
        for (const auto &[key, value] : request->object()) {
            if (go_fold_equal(key, "config")) config = &value;
        }
    }
    std::string state;
    if (config != nullptr) {
        // fsReadMain unmarshals RawMessage into the real Config type.  That
        // decoder permits unknown fields and does not invoke Config.validate.
        const auto decoded = decode_control_config(config->dump());
        if (!decoded) {
            write_all(STDERR_FILENO, "fs-read: parse the config on stdin: " + decoded.error() + "\n");
            return 2;
        }
        state = decoded->state;
    }

    json::Value value = json::Value::null();
    std::string error;
    bool refusal = false;
    if (group == "config") {
        FILE *file = nullptr;
        if (path.find('\0') != std::string::npos) {
            errno = EINVAL; // os.Open rejects a NUL path before the OS sees it.
        } else {
            file = std::fopen(path.c_str(), "rb");
        }
        std::string bytes;
        if (file == nullptr) {
            error = "config loader: read " + path + ": open " + path + ": " + go_errno(errno);
        } else {
            char buf[4096];
            for (;;) {
                const std::size_t n = std::fread(buf, 1, sizeof buf, file);
                bytes.append(buf, n);
                if (n < sizeof buf) {
                    if (std::ferror(file)) error = "config loader: read " + path + ": read " + path + ": " + go_errno(errno);
                    break;
                }
            }
            std::fclose(file);
        }
        value = json::Value::string(bytes);
    } else if (group == "format") {
        const std::string format_path = state.empty() ? "format_version" : state + "/format_version";
        FILE *file = std::fopen(format_path.c_str(), "rb");
        if (file == nullptr) {
            if (errno == ENOENT) {
                value = json::Value::integer(1);
            } else {
                error = "state format: read " + format_path + ": open " + format_path + ": " + go_errno(errno);
                value = json::Value::integer(0);
            }
        } else {
            std::string text;
            char buf[128];
            while (const std::size_t n = std::fread(buf, 1, sizeof buf, file)) text.append(buf, n);
            if (std::ferror(file)) {
                error = "state format: read " + format_path + ": read " + format_path + ": " + go_errno(errno);
                value = json::Value::integer(0);
            } else {
                text = trim_space(text);
                char *end = nullptr;
                errno = 0;
                const long long parsed = std::strtoll(text.c_str(), &end, 10);
                const bool numeric = end != text.c_str() && *end == '\0' && errno != ERANGE && parsed >= 1;
                if (!numeric || parsed != kStateFormatVersion) {
                    const std::string shown = numeric ? std::to_string(parsed) : json::Value::string(text).dump();
                    error = "state format " + shown + " is not supported by this release (" + release_id(WS_RELEASE_COMMIT) +
                            " reads format " + std::to_string(kStateFormatVersion) +
                            " and migrates older ones at the daemon's start): activate a release that supports format " + shown;
                    value = json::Value::integer(numeric ? parsed : 0);
                    refusal = true;
                } else {
                    value = json::Value::integer(parsed);
                }
            }
            std::fclose(file);
        }
    }
    std::string reply = "{\"value\":" + value.dump();
    if (!error.empty()) {
        reply += ",\"error\":" + json::Value::string(error).dump();
        if (refusal) reply += ",\"refusal\":true";
    }
    reply += "}\n";
    write_all(STDOUT_FILENO, reply);
    return 0;
}

} // namespace ws::fsread
