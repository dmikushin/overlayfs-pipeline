// SPDX-License-Identifier: GPL-2.0-or-later
//
// See control_server.hpp. libc that ovl::sys does not wrap (socket, recvmsg,
// SO_PEERCRED, fork, execve) is called in this file, the same boundary lock.cpp
// uses for flock. The fork is not edited (R9).

#include "core/commands.hpp"
#include "core/control_server.hpp"
#include "core/folder_pass.hpp"

#include "core/audit.hpp"
#include "core/cancel_context.hpp"
#include "core/request_updown.hpp"

#include "core/child_env.hpp"
#include "core/control_protocol.hpp"
#include "core/control_sweep.hpp"
#include "core/folder_lifecycle.hpp"
#include "core/folder_repo.hpp"
#include "core/folder_restore_state.hpp"
#include "core/fsread.hpp"
#include "core/handover.hpp"
#include "core/identity.hpp"
#include "core/journal.hpp"
#include "core/json_go.hpp"
#include "core/lock.hpp"
#include "core/overlay_folder.hpp"
#include "core/path_util.hpp"
#include "core/project_claim.hpp"
#include "core/reaper.hpp"
#include "core/runtime_state.hpp"
#include "core/store_loss.hpp"
#include "core/snapclient.hpp"
#include "core/snapserve.hpp"
#include "core/store_maintenance.hpp"
#include "core/supervisor.hpp"
#include "core/sysx.hpp"
#include "sys/process.hpp"
#include "sys/stdfs.hpp"

#include <cstddef>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <algorithm>
#include <charconv>
#include <cctype>
#include <climits>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <filesystem>
#include <functional>
#include <algorithm>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <vector>

namespace ws::control {

bool parse_supervisor_report(std::string_view report, int &code) {
    size_t begin = 0;
    size_t end_at = report.size();
    while (begin < end_at && std::isspace(static_cast<unsigned char>(report[begin]))) ++begin;
    while (end_at > begin && std::isspace(static_cast<unsigned char>(report[end_at - 1]))) --end_at;
    if (begin == end_at) return false;
    std::string text(report.substr(begin, end_at - begin));
    char *end = nullptr;
    errno = 0;
    const long parsed = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0' || errno == ERANGE || parsed < INT_MIN || parsed > INT_MAX) return false;
    code = static_cast<int>(parsed);
    return true;
}

namespace {

std::atomic<int> g_stop_pipe{-1};

// time.Duration.String for the integral-second periods accepted by EngineConfig.
std::string go_duration(std::chrono::seconds value) {
    const auto total = value.count();
    if (total < 60) {
        return std::to_string(total) + "s";
    }
    const auto hours = total / 3600;
    const auto minutes = (total % 3600) / 60;
    const auto seconds = total % 60;
    if (hours != 0) {
        return std::to_string(hours) + "h" + std::to_string(minutes) + "m" + std::to_string(seconds) + "s";
    }
    return std::to_string(minutes) + "m" + std::to_string(seconds) + "s";
}

// The handler only selects a byte and writes the self-pipe. Logging belongs to
// serve(), where stdio and the logger's formatting are safe to use.
void on_stop_signal(int sig) {
    const int saved_errno = errno;
    const int fd = g_stop_pipe.load(std::memory_order_relaxed);
    if (fd >= 0) {
        const char byte = sig == SIGUSR2 ? 'u' : (sig == SIGHUP ? 'h' : (sig == SIGINT ? 'i' : 't'));
        const ssize_t n = ::write(fd, &byte, 1);
        (void)n;
    }
    errno = saved_errno;
}

void log_ignored_hup(std::string_view invocation) {
    const std::string line = slog_daemon_text_line(Level::Warn, "SIGHUP ignored: the daemon keeps running (stop it with SIGTERM)",
                                                   invocation, sysx::get_pid());
    std::fputs(line.c_str(), stderr);
}

void log_stopping(char signal, std::string_view invocation) {
    const char *name = signal == 'i' ? "interrupt" : "terminated";
    const std::string line = slog_daemon_text_line(Level::Info, "daemon stopping", invocation, sysx::get_pid(),
                                                   " signal=" + std::string(name));
    std::fputs(line.c_str(), stderr);
}

void log_stopped(std::string_view invocation) {
    const std::string line = slog_daemon_text_line(Level::Info, "daemon stopped", invocation, sysx::get_pid());
    std::fputs(line.c_str(), stderr);
}

// syscall_linux.go anyToSockaddr: a leading NUL is an abstract or unnamed
// address, rewritten as "@" for display. A pathname stops at the first NUL.
std::string unix_display(const sockaddr_un &addr, socklen_t len) {
    constexpr socklen_t off = offsetof(sockaddr_un, sun_path);
    if (len < off) {
        return "@";
    }
    const socklen_t path_len = len - off;
    if (path_len == 0 || addr.sun_path[0] == '\0') {
        std::string name = "@";
        for (socklen_t i = 1; i < path_len && addr.sun_path[i] != '\0'; ++i) {
            name.push_back(addr.sun_path[i]);
        }
        return name;
    }
    socklen_t n = 0;
    while (n < path_len && addr.sun_path[n] != '\0') {
        ++n;
    }
    return std::string(addr.sun_path, n);
}

std::string socket_addr(int fd, bool local, const std::string &fallback) {
    sockaddr_un addr {};
    socklen_t len = sizeof addr;
    const int rc = local ? ::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len)
                         : ::getpeername(fd, reinterpret_cast<sockaddr *>(&addr), &len);
    if (rc != 0 || addr.sun_family != AF_UNIX) {
        return local ? fallback : "@";
    }
    return unix_display(addr, len);
}

// net.OpError for UnixConn.ReadMsgUnix (net/unixsock.go): op "read", net "unix",
// source the local path, addr the peer. daemon.go wraps that as "read request: %w".
// Measured with go1.27.1 on an unnamed client: "read unix <path>->@: i/o timeout".
std::string read_op_error(int fd, const std::string &fallback_path, const std::string &underlying) {
    return "read request: read unix " + socket_addr(fd, true, fallback_path) + "->" + socket_addr(fd, false, "@") +
           ": " + underlying;
}

struct Peer {
    int pid = 0;
    unsigned uid = 0;
    unsigned gid = 0;
};

std::optional<Peer> peer_cred(int fd) {
    struct ucred cred {};
    socklen_t len = sizeof cred;
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len < sizeof cred) {
        return std::nullopt;
    }
    return Peer{static_cast<int>(cred.pid), cred.uid, cred.gid};
}

void set_timeout(int fd, int which, int seconds) {
    timeval tv {};
    tv.tv_sec = seconds < 0 ? 0 : seconds;
    ::setsockopt(fd, SOL_SOCKET, which, &tv, sizeof tv);
}

struct ReadResult {
    Request request;
    std::vector<int> fds;
    std::string error;
    bool ok = false;
    /// The line parsed into request (Go readRequest returns the parsed
    /// request even when its descriptor count refuses it).
    bool parsed = false;
    ReadResult() = default;
    ReadResult(const ReadResult &) = delete;
    ReadResult &operator=(const ReadResult &) = delete;
    ReadResult(ReadResult &&) = default;
    ReadResult &operator=(ReadResult &&) = default;
};
static_assert(!std::is_copy_constructible_v<ReadResult>);
static_assert(std::is_move_constructible_v<ReadResult>);

void close_fds(std::vector<int> &fds) {
    for (int fd : fds) {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    fds.clear();
}

void take_rights(msghdr &msg, std::vector<int> &fds) {
    for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        const auto *raw = reinterpret_cast<const int *>(CMSG_DATA(cmsg));
        const std::size_t bytes = cmsg->cmsg_len - CMSG_LEN(0);
        const std::size_t count = bytes / sizeof(int);
        for (std::size_t i = 0; i < count; ++i) {
            fds.push_back(raw[i]);
        }
    }
}

// One absolute deadline for the whole request read (daemon.go SetReadDeadline
// before readRequest). SO_RCVTIMEO is a per-recvmsg timer, so each iteration
// is armed with the time still left; a byte that arrives early must not
// restart the full timeout. Zero timeval means "no timeout" (socket(7)), so a
// sub-second remainder is tv_usec, never tv_sec alone.
bool arm_read_deadline(int fd, std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        return false;
    }
    const auto remain = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
    if (remain.count() <= 0) {
        return false;
    }
    timeval tv {};
    tv.tv_sec = static_cast<time_t>(remain.count() / 1000000);
    tv.tv_usec = static_cast<suseconds_t>(remain.count() % 1000000);
    // A failed setsockopt is not an expired deadline. recvmsg then keeps the
    // previous timer; the deadline check above still ends the read.
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return true;
}

ReadResult read_request(int fd, const std::string &socket_path, int timeout_seconds) {
    ReadResult out;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    std::string data;
    alignas(cmsghdr) char control[CMSG_LEN(kMaxDescriptors * 4)];
    char buf[kMaxRequest];
    while (data.find('\n') == std::string::npos) {
        if (!arm_read_deadline(fd, deadline)) {
            out.error = read_op_error(fd, socket_path, "i/o timeout");
            return out;
        }
        iovec iov {};
        iov.iov_base = buf;
        iov.iov_len = sizeof buf;
        msghdr msg {};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        const ssize_t n = ::recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // SO_RCVTIMEO surfaces as EAGAIN. Go's SetReadDeadline is
                // os.ErrDeadlineExceeded, whose text is "i/o timeout", not
                // strerror(EAGAIN). A timer that fired early is not the deadline.
                if (std::chrono::steady_clock::now() >= deadline) {
                    out.error = read_op_error(fd, socket_path, "i/o timeout");
                    return out;
                }
                continue;
            }
            if (errno == ECONNRESET) {
                out.error = "request line closed after " + std::to_string(data.size()) +
                            " bytes without a newline (limit " + std::to_string(kMaxRequest) +
                            "): connection reset by peer";
                return out;
            }
            out.error = read_op_error(fd, socket_path, go_errno_text(errno));
            return out;
        }
        if (msg.msg_controllen > 0) {
            take_rights(msg, out.fds);
        }
        // daemon.go:1004. Truncation is a refusal, not a short accept. Any
        // descriptor the kernel did deliver is closed by the caller.
        if ((msg.msg_flags & MSG_CTRUNC) != 0) {
            out.error = "request carries more than " + std::to_string(kMaxDescriptors) +
                        " descriptors in one message (not allowed)";
            return out;
        }
        if (static_cast<int>(out.fds.size()) > kMaxDescriptors) {
            out.error = "request carries more than " + std::to_string(kMaxDescriptors) + " descriptors (not allowed)";
            return out;
        }
        if (n == 0) {
            out.error = "request line closed after " + std::to_string(data.size()) +
                        " bytes without a newline (limit " + std::to_string(kMaxRequest) + "): EOF";
            return out;
        }
        data.append(buf, static_cast<std::size_t>(n));
        if (data.size() > static_cast<std::size_t>(kMaxRequest)) {
            out.error = "request line too long: " + std::to_string(data.size()) + " bytes without a newline (limit " +
                        std::to_string(kMaxRequest) + ")";
            return out;
        }
    }
    const std::string line = data.substr(0, data.find('\n'));
    auto parsed = parse_request(line);
    if (!parsed) {
        out.error = parsed.error();
        return out;
    }
    out.request = std::move(*parsed);
    out.parsed = true;
    if (out.fds.size() < 3) {
        out.error = "request carries " + std::to_string(out.fds.size()) +
                    " descriptors; stdin, stdout and stderr are required";
        return out;
    }
    out.ok = true;
    return out;
}

std::expected<void, int> write_all(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const ssize_t n = ::write(fd, bytes.data(), bytes.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(errno);
        }
        if (n == 0) {
            return std::unexpected(EIO);
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    return {};
}

std::expected<void, int> write_reply(int fd, const Reply &reply, int timeout_seconds) {
    set_timeout(fd, SO_SNDTIMEO, timeout_seconds);
    return write_all(fd, marshal_reply(reply) + "\n");
}

// daemon.go's startGate: the listener stays reachable before the first start
// succeeds, but every request is answered with exit 75 and the current cause.
class StartGate {
public:
    void arm(std::string reason) {
        std::lock_guard lock(mu_);
        reason_ = std::move(reason);
    }

    void open() {
        std::lock_guard lock(mu_);
        reason_.clear();
    }

    std::string reason() const {
        std::lock_guard lock(mu_);
        return reason_;
    }

private:
    mutable std::mutex mu_;
    std::string reason_;
};

class Admission {
public:
    Admission(int general, int read_only, int per_uid)
        : max_general_(general), max_ro_(read_only), per_uid_(per_uid) {}

    struct Hold {
        std::function<void()> release;
        std::string why;
        Hold() = default;
        Hold(std::function<void()> rel, std::string reason) : release(std::move(rel)), why(std::move(reason)) {}
        Hold(Hold &&other) noexcept : release(std::move(other.release)), why(std::move(other.why)) { other.release = nullptr; }
        Hold &operator=(Hold &&other) noexcept {
            if (this != &other) {
                if (release) {
                    release();
                }
                release = std::move(other.release);
                why = std::move(other.why);
                other.release = nullptr;
            }
            return *this;
        }
        Hold(const Hold &) = delete;
        Hold &operator=(const Hold &) = delete;
        ~Hold() {
            if (release) {
                release();
            }
        }
    };

    Hold connect(unsigned uid) {
        std::lock_guard lock(mu_);
        const int held = unread_by_[uid];
        if (held >= per_uid_) {
            return Hold({}, busy_unread_uid(uid, held, per_uid_));
        }
        if (unread_ >= max_general_ + max_ro_) {
            return Hold({}, busy_unread_total(unread_));
        }
        ++unread_;
        ++unread_by_[uid];
        return Hold(once([this, uid] {
                         std::lock_guard inner(mu_);
                         --unread_;
                         if (--unread_by_[uid] == 0) {
                             unread_by_.erase(uid);
                         }
                     }),
                     {});
    }

    Hold admit(unsigned uid, bool read_only) {
        std::lock_guard lock(mu_);
        if (read_only && read_only_ < max_ro_) {
            ++read_only_;
            return Hold(once([this] {
                             std::lock_guard inner(mu_);
                             --read_only_;
                         }),
                         {});
        }
        const int held = general_by_[uid];
        if (held >= per_uid_) {
            return Hold({}, busy_running_uid(uid, held, per_uid_));
        }
        if (general_ >= max_general_) {
            return Hold({}, busy_running_total(general_));
        }
        ++general_;
        ++general_by_[uid];
        return Hold(once([this, uid] {
                         std::lock_guard inner(mu_);
                         --general_;
                         if (--general_by_[uid] == 0) {
                             general_by_.erase(uid);
                         }
                     }),
                     {});
    }

private:
    template <class Fn>
    std::function<void()> once(Fn fn) {
        auto flag = std::make_shared<std::atomic<bool>>(false);
        return [flag, fn] {
            if (!flag->exchange(true)) {
                fn();
            }
        };
    }

    std::mutex mu_;
    int max_general_;
    int max_ro_;
    int per_uid_;
    int general_ = 0;
    int read_only_ = 0;
    int unread_ = 0;
    std::map<unsigned, int> general_by_;
    std::map<unsigned, int> unread_by_;
};

std::vector<std::string> current_env() {
    std::vector<std::string> out;
    for (char **env = environ; env != nullptr && *env != nullptr; ++env) {
        out.emplace_back(*env);
    }
    return out;
}

std::string peer_cmdline(int pid) {
    const std::string path = "/proc/" + std::to_string(pid) + "/cmdline";
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return "unreadable: open " + path + ": " + go_errno_text(errno);
    }
    std::string data;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            return "unreadable: read " + path + ": " + go_errno_text(errno);
        }
        if (n == 0) {
            break;
        }
        data.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    for (char &c : data) {
        if (c == '\0') {
            c = ' ';
        }
    }
    while (!data.empty() && (data.front() == ' ' || data.front() == '\t' || data.front() == '\n')) {
        data.erase(data.begin());
    }
    while (!data.empty() && (data.back() == ' ' || data.back() == '\t' || data.back() == '\n')) {
        data.pop_back();
    }
    return data;
}

// The record sink of the request being handled, as daemon.go handle builds it
// with logger.With: EVERY request takes a slot from here, including the one
// whose line could not be read, so the slot is per server and not per handler.
// The pointer is only replaced at start and after the worker threads are
// joined, and a handler lives between.
std::mutex g_request_audit_mu;
RequestAudit *g_request_audit = nullptr;

// strings.Fields: the words of a command line at its whitespace runs.
std::vector<std::string> fields_of_text(std::string_view text) {
    static constexpr std::string_view kSpace = " \t\n\v\f\r";
    std::vector<std::string> words;
    std::size_t at = text.find_first_not_of(kSpace);
    while (at != std::string_view::npos) {
        const std::size_t end = text.find_first_of(kSpace, at);
        words.emplace_back(text.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at));
        at = end == std::string_view::npos ? std::string_view::npos : text.find_first_not_of(kSpace, end);
    }
    return words;
}

// Go's slog TextHandler writes a group value as dotted keys, one leaf per
// attribute (slog text_handler.go appendAttr): the peer_cmdline and argv
// groups the request logger carries reach stderr as peer_cmdline.command=...
// peer_cmdline.args=1 peer_cmdline.ref=.... The group is already the encoded
// JSON object RequestLog and AuditSession hold; this flattens it into the
// pairs slog_text_line writes, in the object's order.
void append_group_fields(const std::string &prefix, const json::Value &value,
                         std::vector<std::pair<std::string, std::string>> &fields) {
    switch (value.kind()) {
    case json::Value::Kind::Object:
        for (const auto &[key, child] : value.object()) {
            append_group_fields(prefix + "." + key, child, fields);
        }
        break;
    case json::Value::Kind::String:
        fields.emplace_back(prefix, value.str());
        break;
    case json::Value::Kind::Int:
        fields.emplace_back(prefix, std::to_string(value.integer()));
        break;
    case json::Value::Kind::Bool:
        fields.emplace_back(prefix, value.boolean() ? "true" : "false");
        break;
    case json::Value::Kind::Array: {
        // Go's TextHandler appends a []string through fmt.Sprintf("%+v"):
        // [word word].
        std::string text = "[";
        for (std::size_t i = 0; i < value.array().size(); ++i) {
            if (i != 0) {
                text.push_back(' ');
            }
            const json::Value &item = value.array()[i];
            text += item.kind() == json::Value::Kind::String ? item.str() : item.dump();
        }
        text.push_back(']');
        fields.emplace_back(prefix, std::move(text));
        break;
    }
    case json::Value::Kind::Null:
        fields.emplace_back(prefix, "<nil>");
        break;
    }
}

// handle's log := logger.With(carrier): the attributes every record about
// this request carries, in this order (daemon.go:1073). One of them,
// peer_cmdline, is a command line: the audit log holds its redacted group
// under a ref, and the argv file its full words (argv.go redactingHandler).
// Go's With rewrites the carrier once, so its argv file gets ONE peer_cmdline
// line per request (measured: three requests, three lines); this class does
// the same here by writing that line and the ref down before any record.
// The sink's record() renders the encoded group as it stands, so the file
// keeps that one line (a second rendering of the group would make a second
// line under a second ref, which Go never writes).
class RequestLog {
public:
    // The carrier's command line (peer_cmdline) is rewritten once, here: its
    // full words go to the argv file under one ref, and every record carries
    // the redacted group, as Go's With does (measured: one argv line per
    // request, not one per record). INVOCATION is the id the file names on
    // every line (argv.go argvSink.write: requestID).
    RequestLog(std::vector<Attr> carrier, RequestAudit *sink, std::string_view invocation) : sink_(sink) {
        for (Attr &attr : carrier) {
            if (attr.kind == Attr::Kind::String && (attr.key == "peer_cmdline" || attr.key == "caller_cmdline")) {
                const std::vector<std::string> words = fields_of_text(attr.text);
                const std::string ref = new_short_id();
                if (sink_ != nullptr) {
                    // The argv file names requestID, the id the environment
                    // gave this process (argv.go argvSink.write): for the
                    // daemon that is its own invocation id (ops.go
                    // setupLogging), not the id of the request it serves.
                    sink_->request_command_line(attr.key, words, ref, invocation);
                }
                attr = Attr::json(attr.key, redacted_argv_json(words, ref, true));
            }
        }
        carrier_ = std::move(carrier);
    }

    void info(std::string_view msg, std::vector<Attr> attrs) const { write(Level::Info, msg, std::move(attrs)); }
    void warn(std::string_view msg, std::vector<Attr> attrs) const { write(Level::Warn, msg, std::move(attrs)); }
    void error(std::string_view msg, std::vector<Attr> attrs) const { write(Level::Error, msg, std::move(attrs)); }

private:
    void write(Level level, std::string_view msg, std::vector<Attr> attrs) const {
        std::vector<Attr> all = carrier_;
        all.insert(all.end(), attrs.begin(), attrs.end());
        if (sink_ != nullptr) {
            sink_->request_record(level, msg, all);
        }
        std::vector<std::pair<std::string, std::string>> fields{
            {"component", std::string(kProgramName)}, {"op", "daemon"},
            {"invocation", daemon_log_invocation()}, {"pid", std::to_string(sysx::get_pid())}};
        for (const Attr &attr : all) {
            switch (attr.kind) {
            case Attr::Kind::String:
                fields.emplace_back(attr.key, attr.text);
                break;
            case Attr::Kind::Int:
            case Attr::Kind::Duration:
                fields.emplace_back(attr.key, std::to_string(attr.i));
                break;
            case Attr::Kind::Uint:
                fields.emplace_back(attr.key, std::to_string(attr.u));
                break;
            case Attr::Kind::Float:
                fields.emplace_back(attr.key, json_float_text(attr.f));
                break;
            case Attr::Kind::Bool:
                fields.emplace_back(attr.key, attr.b ? "true" : "false");
                break;
            case Attr::Kind::Time:
                // Go's TextHandler time.Time value: RFC3339Milli in the
                // value's zone (text_handler.go appendTime).
                fields.emplace_back(attr.key, rfc3339_millis_at(attr.i, attr.nanos, attr.offset));
                break;
            case Attr::Kind::List: {
                if (attr.key == "argv" || attr.key == "args") {
                    // redactingHandler.rewrite replaces a command line with
                    // its redacted group before either handler sees it.
                    const std::string group = redacted_argv_json(attr.list, new_short_id(), attr.key != "args");
                    const auto parsed = json::parse(group);
                    if (parsed && parsed->is_object()) {
                        append_group_fields(attr.key, *parsed, fields);
                        break;
                    }
                }
                std::string text = "[";
                for (std::size_t i = 0; i < attr.list.size(); ++i) {
                    if (i != 0) {
                        text.push_back(' ');
                    }
                    text += attr.list[i];
                }
                text.push_back(']');
                fields.emplace_back(attr.key, std::move(text));
                break;
            }
            case Attr::Kind::Json: {
                const auto parsed = json::parse(attr.text);
                if (parsed && parsed->is_object()) {
                    append_group_fields(attr.key, *parsed, fields);
                } else {
                    fields.emplace_back(attr.key, attr.text);
                }
                break;
            }
            }
        }
        std::fputs(ws::slog_text_line(msg, fields,
                                      level == Level::Warn ? "WARN" : level == Level::Error ? "ERROR" : "INFO").c_str(), stderr);
        std::fflush(stderr);
    }

    std::vector<Attr> carrier_;
    RequestAudit *sink_;
};

// The test hook (ServerOptions::request_audit_record): every request record,
// as one line "<level> <msg> key=value ...", appended in order under a mutex.
// It wraps the real sink and leaves what that sink writes untouched.
class RecordingAudit : public RequestAudit {
public:
    RecordingAudit(RequestAudit *inner, std::string path) : inner_(inner), fd_(::open(path.c_str(), O_CREAT | O_APPEND | O_WRONLY | O_CLOEXEC, 0600)) {}
    ~RecordingAudit() override {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    void request_record(Level level, std::string_view msg, const std::vector<Attr> &attrs) override {
        // "<LEVEL> <msg>\tkey=value key=value ...": the message ends at the
        // tab, and every value is a JSON string (slog_json_string), so a value
        // with spaces (the peer's command line) or a '=' (a flag of it) is one
        // token to a reader that skips a JSON string as one unit.
        static constexpr const char *kLevels[] = {"DEBUG", "INFO", "WARN", "ERROR"};
        std::string line = kLevels[static_cast<int>(level)];
        line.push_back(' ');
        line.append(msg);
        line.push_back('\t');
        for (const Attr &attr : attrs) {
            line.push_back(' ');
            line += attr.key;
            line.push_back('=');
            switch (attr.kind) {
            case Attr::Kind::Int:
            case Attr::Kind::Duration:
                line += std::to_string(attr.i);
                break;
            case Attr::Kind::Uint:
                line += std::to_string(attr.u);
                break;
            case Attr::Kind::Bool:
                line += attr.b ? "true" : "false";
                break;
            case Attr::Kind::Float:
                // No request record carries a float; the text is Go's.
                line += attr.text;
                break;
            case Attr::Kind::Time:
                line += slog_json_string(rfc3339_millis_at(attr.i, attr.nanos, attr.offset));
                break;
            case Attr::Kind::List: {
                line.push_back('[');
                for (std::size_t i = 0; i < attr.list.size(); ++i) {
                    if (i != 0) {
                        line.push_back(',');
                    }
                    line += slog_json_string(attr.list[i]);
                }
                line.push_back(']');
                break;
            }
            case Attr::Kind::String:
            case Attr::Kind::Json:
                line += slog_json_string(attr.text);
                break;
            }
        }
        line.push_back('\n');
        std::lock_guard lock(mu_);
        if (fd_ >= 0) {
            (void)write_all(fd_, line);
        }
        if (inner_ != nullptr) {
            inner_->request_record(level, msg, attrs);
        }
    }
    void request_command_line(std::string_view key, const std::vector<std::string> &words,
                              std::string_view ref, std::string_view request, bool no_words = false) override {
        if (inner_ != nullptr) {
            inner_->request_command_line(key, words, ref, request, no_words);
        }
    }
    void request_flush() override {
        if (inner_ != nullptr) {
            inner_->request_flush();
        }
    }
    std::string request_argv_id() const override {
        return inner_ != nullptr ? inner_->request_argv_id() : std::string();
    }

private:
    RequestAudit *inner_;
    std::mutex mu_;
    int fd_ = -1;
};

struct Children {
    std::mutex mu;
    std::map<int, int> pgid_by_pid;
};

Children g_children;

void track_child(int pid) {
    std::lock_guard lock(g_children.mu);
    g_children.pgid_by_pid[pid] = pid;
}

void untrack_child(int pid) {
    std::lock_guard lock(g_children.mu);
    g_children.pgid_by_pid.erase(pid);
}

void kill_children() {
    std::map<int, int> copy;
    {
        std::lock_guard lock(g_children.mu);
        copy = g_children.pgid_by_pid;
    }
    for (const auto &item : copy) {
        ::kill(-item.second, SIGKILL);
        ::kill(item.first, SIGKILL);
    }
}

struct Spawned {
    int pid = -1;
    int report_fd = -1;
    std::string error;
    Spawned() = default;
    Spawned(int process, int report, std::string failure)
        : pid(process), report_fd(report), error(std::move(failure)) {}
    Spawned(const Spawned &) = delete;
    Spawned &operator=(const Spawned &) = delete;
    Spawned(Spawned &&other) noexcept
        : pid(other.pid), report_fd(other.report_fd), error(std::move(other.error)) {
        other.pid = -1;
        other.report_fd = -1;
    }
    Spawned &operator=(Spawned &&other) noexcept {
        if (this != &other) {
            close_report();
            pid = other.pid;
            report_fd = other.report_fd;
            error = std::move(other.error);
            other.pid = -1;
            other.report_fd = -1;
        }
        return *this;
    }
    ~Spawned() { close_report(); }
    int release_report_fd() noexcept {
        const int fd = report_fd;
        report_fd = -1;
        return fd;
    }
    void close_report() noexcept {
        if (report_fd >= 0) {
            ::close(report_fd);
            report_fd = -1;
        }
    }
};
static_assert(!std::is_copy_constructible_v<Spawned>);
static_assert(std::is_move_constructible_v<Spawned>);

// folder_lease.go folderHostProcs: a request child runs in its own PID
// namespace, so the daemon reads the processes a folder request may name (the
// -pid arguments and every recorded lease's holder) and passes "pid:start:uid".
std::optional<std::pair<std::uint64_t, uid_t>> host_proc_identity(pid_t pid) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::ifstream status("/proc/" + std::to_string(pid) + "/status");
    if (!stat || !status) {
        return std::nullopt;
    }
    const std::string data((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const auto paren = data.rfind(')');
    if (paren == std::string::npos) {
        return std::nullopt;
    }
    std::istringstream fields(data.substr(paren + 1));
    std::string field;
    for (int index = 0; index < 20; ++index) {
        if (!(fields >> field)) return std::nullopt;
    }
    std::uint64_t start = 0;
    try {
        start = std::stoull(field);
    } catch (const std::exception &) {
        return std::nullopt;
    }
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("Uid:", 0) == 0) {
            std::istringstream uid_fields(line.substr(4));
            uid_t uid = 0;
            if (uid_fields >> uid) return std::pair{start, uid};
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::string folder_host_procs(const std::string &state_dir, const std::vector<std::string> &argv) {
    std::vector<pid_t> pids;
    for (std::size_t i = 0; i + 1 < argv.size(); ++i) {
        if (argv[i] != "-pid") continue;
        pid_t value = 0;
        const auto parsed = std::from_chars(argv[i + 1].data(), argv[i + 1].data() + argv[i + 1].size(), value);
        if (parsed.ec == std::errc{} && parsed.ptr == argv[i + 1].data() + argv[i + 1].size()) {
            pids.push_back(value);
        }
    }
    if (!state_dir.empty()) {
        const std::string dir = join_path(state_dir, "folders");
        std::vector<std::string> files;
        std::error_code ec;
        for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
            const std::string name = entry.path().filename().string();
            if (name.ends_with(".json")) files.push_back(entry.path().string());
        }
        std::sort(files.begin(), files.end());
        for (const std::string &file : files) {
            std::ifstream stream(file);
            if (!stream) continue;
            const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
            const auto parsed = json::parse(text);
            if (!parsed || !parsed->is_object()) continue;
            const json::Value *lease = parsed->field("lease");
            if (lease == nullptr || !lease->is_object()) continue;
            const json::Value *pid = lease->field("pid");
            if (pid != nullptr && pid->kind() == json::Value::Kind::Int) {
                pids.push_back(static_cast<pid_t>(pid->integer()));
            }
        }
    }
    std::string out;
    for (const pid_t pid : pids) {
        const auto identity = host_proc_identity(pid);
        if (!identity) continue;
        if (!out.empty()) out.push_back(',');
        out += std::to_string(pid) + ":" + std::to_string(identity->first) + ":" + std::to_string(identity->second);
    }
    return out;
}

Spawned spawn_request(const ServerOptions &options, const Peer &peer, const std::string &request_id,
                      const Request &request, const std::vector<int> &fds, int stub_exit) {
    std::vector<std::string> argv;
    const std::string &config_path = options.config_path;
    const bool domain = !request.argv.empty() &&
                        (commands::domain_command(request.argv[0]) || request.argv[0] == "project" ||
                         request.argv[0] == "folder" || ws::request::handles(request.argv[0]));
    const bool sweep = !request.argv.empty() && request.argv[0] == "sweep";
    // daemon.go runRequest: this outer child is one request supervisor.  Its
    // inner PID-namespace init receives the previous request-child argv.
    argv.push_back(options.stub_path);
    argv.push_back("request-supervisor");
    argv.push_back(std::to_string(options.cleanup_timeout_seconds));
    argv.push_back(std::to_string(static_cast<int>(fds.size()) - 3));
    argv.push_back(options.stub_path);
    if (options.stub_hold) {
        argv.push_back("--request-stub-hold");
    } else if (domain || sweep) {
        argv.push_back(request.argv.front());
        argv.push_back("-config");
        argv.push_back(config_path);
    } else {
        argv.push_back("--request-stub");
    }
    if (!options.stub_hold && (domain || sweep)) {
        argv.insert(argv.end(), request.argv.begin() + 1, request.argv.end());
    } else {
        argv.insert(argv.end(), request.argv.begin(), request.argv.end());
    }
    // The code the stub exits with belongs to the stub mode, which reads the
    // flag after its own two words (stub_main). The command child never reads
    // it, and it would become the command name of the direct Go-shaped child
    // invocation ("--stub-exit=0 is not a domain command of this slice").
    if (!domain && !sweep && !options.stub_hold) {
        argv.push_back("--stub-exit=" + std::to_string(stub_exit));
    }
    std::vector<std::string> env = scrub_env(current_env());
    // The server's values replace any inherited entry of the same name: an
    // appended duplicate is shadowed by the first one getenv finds (W7A review:
    // a stale BUILD_SNAPSHOTTER_CONFIG made the child read a deleted config).
    const auto set = [&env](std::string_view name, const std::string &value) {
        const std::string prefix = std::string(name) + "=";
        std::erase_if(env, [&prefix](const std::string &item) { return item.starts_with(prefix); });
        env.push_back(prefix + value);
    };
    set(kPeerUidEnv, std::to_string(peer.uid));
    set(kPeerPidEnv, std::to_string(peer.pid));
    set(kPeerCmdlineEnv, peer_cmdline(peer.pid));
    set(kDaemonPidEnv, std::to_string(sysx::get_pid()));
    set(kRequestEnv, request_id);
    if (request.quiet) {
        set(kRequestQuietEnv, "1");
    }
    set("BUILD_SNAPSHOTTER_CONFIG", options.config_path);
    if (!request.argv.empty() && request.argv[0] == "folder") {
        std::string state_dir = options.state_dir;
        if (state_dir.empty() && !options.config_path.empty()) {
            if (const auto cfg = commands::load_config(options.config_path)) {
                state_dir = cfg->state;
            }
        }
        set("BUILD_SNAPSHOTTER_HOST_PROCS", folder_host_procs(state_dir, request.argv));
    }
    // The child is the request's first process, so setupLogging's topOfRequest
    // must see no inherited marker. A test binary can itself inherit either
    // marker; retaining it suppresses this request's Go banner and error log.
    std::erase_if(env, [](const std::string &item) {
        return item.starts_with(std::string(control::kRequestNestedEnv) + "=") ||
               item.starts_with("BUILD_SNAPSHOTTER_REQUEST_TOP=");
    });
    std::vector<char *> argv_p;
    argv_p.reserve(argv.size() + 1);
    for (std::string &arg : argv) {
        argv_p.push_back(arg.data());
    }
    argv_p.push_back(nullptr);
    int report[2] = {-1, -1};
    int exec_error[2] = {-1, -1};
    if (::pipe2(report, O_CLOEXEC) != 0 || ::pipe2(exec_error, O_CLOEXEC) != 0) {
        if (report[0] >= 0) ::close(report[0]);
        if (report[1] >= 0) ::close(report[1]);
        if (exec_error[0] >= 0) ::close(exec_error[0]);
        if (exec_error[1] >= 0) ::close(exec_error[1]);
        return {-1, -1, "fork/exec " + options.stub_path + ": " + go_errno_text(errno)};
    }
    set("BUILD_SNAPSHOTTER_SUPERVISOR_REPORT_FD", std::to_string(static_cast<int>(fds.size())));
    std::vector<char *> env_p;
    env_p.reserve(env.size() + 1);
    for (std::string &item : env) {
        env_p.push_back(item.data());
    }
    env_p.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int err = errno;
        ::close(report[0]);
        ::close(report[1]);
        ::close(exec_error[0]);
        ::close(exec_error[1]);
        return {-1, -1, "fork/exec " + options.stub_path + ": " + go_errno_text(err)};
    }
    if (pid == 0) {
        ::close(exec_error[0]);
        ::setsid();
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() == 1) {
            ::_exit(127);
        }
        int dst = 0;
        for (int src : fds) {
            if (src != dst) {
                ::dup2(src, dst);
            }
            ::fcntl(dst, F_SETFD, 0);
            ++dst;
        }
        const int report_dst = dst;
        if (report[1] != report_dst) {
            ::dup2(report[1], report_dst);
        }
        ::fcntl(report_dst, F_SETFD, 0);
        ::close_range(static_cast<unsigned>(report_dst + 1), ~0U, 0);
        ::execve(argv_p[0], argv_p.data(), env_p.data());
        const int err = errno;
        const ssize_t n = ::write(exec_error[1], &err, sizeof err);
        (void)n;
        ::_exit(127);
    }
    ::close(report[1]);
    ::close(exec_error[1]);
    int err = 0;
    const ssize_t n = ::read(exec_error[0], &err, sizeof err);
    ::close(exec_error[0]);
    if (n == static_cast<ssize_t>(sizeof err)) {
        ::close(report[0]);
        int status = 0;
        ::waitpid(pid, &status, 0);
        return {-1, -1, "fork/exec " + options.stub_path + ": " + go_errno_text(err)};
    }
    track_child(pid);
    return {pid, report[0], {}};
}

int wait_status(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return kExitFailure;
}

std::string proc_link(int pid, const char *leaf) {
    const std::string path = "/proc/" + std::to_string(pid) + "/" + leaf;
    char value[256]{};
    const ssize_t n = ::readlink(path.c_str(), value, sizeof value - 1);
    return n < 0 ? std::string() : std::string(value, static_cast<size_t>(n));
}

char proc_state(int pid, const char *task = nullptr) {
    const std::string path = task == nullptr ? "/proc/" + std::to_string(pid) + "/stat"
                                             : "/proc/" + std::to_string(pid) + "/task/" + task + "/stat";
    std::ifstream in(path);
    std::string stat;
    std::getline(in, stat);
    const size_t close = stat.rfind(')');
    return close == std::string::npos || close + 2 >= stat.size() ? 0 : stat[close + 2];
}

int proc_parent(int pid) {
    const std::string path = "/proc/" + std::to_string(pid) + "/stat";
    std::ifstream in(path);
    std::string stat;
    std::getline(in, stat);
    const size_t close = stat.rfind(')');
    if (close == std::string::npos) return 0;
    char state = 0;
    int parent = 0;
    std::sscanf(stat.c_str() + close + 1, " %c %d", &state, &parent);
    return parent;
}

// daemon.go requestStuck: every process but the PID namespace init is D, Z or
// X. A failed /proc read is deliberately not evidence that a request is stuck.
bool request_stuck(int outer) {
    DIR *proc = ::opendir("/proc");
    if (proc == nullptr) return false;
    std::vector<int> pids;
    int inner = 0;
    while (dirent *entry = ::readdir(proc)) {
        char *end = nullptr;
        const long value = std::strtol(entry->d_name, &end, 10);
        if (*entry->d_name == '\0' || *end != '\0' || value <= 0) continue;
        const int pid = static_cast<int>(value);
        pids.push_back(pid);
        if (inner == 0 && proc_parent(pid) == outer) inner = pid;
    }
    ::closedir(proc);
    if (inner == 0) return false;
    const std::string ns = proc_link(inner, "ns/pid");
    if (ns.empty()) return false;
    int left = 0;
    for (const int pid : pids) {
        if (pid == outer || pid == inner || proc_link(pid, "ns/pid") != ns) continue;
        const std::string tasks_path = "/proc/" + std::to_string(pid) + "/task";
        DIR *tasks = ::opendir(tasks_path.c_str());
        if (tasks == nullptr) continue;
        bool stuck = true;
        while (dirent *task = ::readdir(tasks)) {
            if (task->d_name[0] == '.') continue;
            switch (proc_state(pid, task->d_name)) {
            case 'D': case 'Z': case 'X': case 0: break;
            default: stuck = false; break;
            }
            if (!stuck) break;
        }
        ::closedir(tasks);
        if (!stuck) return false;
        ++left;
    }
    return left > 0;
}

bool await_supervisor(const ServerOptions &options, int pid, int &status) {
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(options.cleanup_timeout_seconds + options.request_timeout_seconds);
    int stuck_polls = 0;
    for (;;) {
        const pid_t got = ::waitpid(pid, &status, WNOHANG);
        if (got == pid || (got < 0 && errno == ECHILD)) return true;
        if (std::chrono::steady_clock::now() >= limit) return false;
        pollfd unused{};
        unused.fd = -1;
        ::poll(&unused, 0, 100);
        stuck_polls = request_stuck(pid) ? stuck_polls + 1 : 0;
        if (stuck_polls >= 2) return false;
    }
}

void reap_supervisor_later(int pid) {
    std::thread([pid] {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        untrack_child(pid);
    }).detach();
}

void signal_group(int pid, int sig) {
    ::kill(-pid, sig);
    ::kill(pid, sig);
}

// SIGTERM, then SIGKILL after cleanup_timeout_seconds. Zero skips the wait:
// the test that ignores SIGTERM must still die in this turn, not after a sleep.
void terminate_group(int pid, int cleanup_timeout_seconds) {
    signal_group(pid, SIGTERM);
    if (cleanup_timeout_seconds > 0) {
        pollfd unused {};
        unused.fd = -1;
        ::poll(&unused, 0, cleanup_timeout_seconds * 1000);
    }
    signal_group(pid, SIGKILL);
}

std::string request_option_value(const std::vector<std::string> &argv, std::string_view name) {
    for (std::size_t i = 1; i < argv.size(); ++i) {
        const std::string &arg = argv[i];
        if (arg == "--") {
            break;
        }
        if (arg.size() < 2 || arg[0] != '-') {
            continue;
        }
        std::string bare = arg;
        while (!bare.empty() && bare.front() == '-') {
            bare.erase(bare.begin());
        }
        if (bare == name && i + 1 < argv.size()) {
            return argv[i + 1];
        }
        if (bare.starts_with(std::string(name) + "=")) {
            return bare.substr(name.size() + 1);
        }
    }
    return {};
}

void handle_connection(const ServerOptions &options, int fd, Peer peer, Admission &admission, Admission::Hold unread,
                       const StartGate &start_gate, SnapshotReaper *reaper, FolderPass *folder_pass,
                       SpaceLoopRunner *space_loop, std::atomic<bool> *daemon_stopping,
                       AuditRecordSink *daemon_audit, const commands::EngineConfig *serving,
                       const std::function<void()> &sync_agent_channels) {
    RequestAudit *sink = nullptr;
    {
        std::lock_guard lock(g_request_audit_mu);
        sink = g_request_audit;
    }
    // daemon.go:1073-1075. The request's id is chosen before its line is read,
    // and it is in every record about the request and (through
    // $BUILD_SNAPSHOTTER_REQUEST) in the records of every process it starts.
    // peer_cmdline is the peer's command line as it was at this moment (a
    // peer that has already exited reads as unreadable: it is named so).
    const std::string cmdline = peer_cmdline(peer.pid);
    const std::string request_id = options.request_id.empty() ? new_request_id() : options.request_id;
    // The id the argv file names (argv.go argvSink.write: requestID): the
    // daemon's own invocation id, the same on every line.
    const std::string argv_id = sink != nullptr ? sink->request_argv_id() : std::string();
    RequestLog log({Attr::integer("peer_uid", peer.uid), Attr::integer("peer_pid", peer.pid),
                    Attr::str("peer_cmdline", cmdline), Attr::str("request", request_id),
                    Attr::integer("daemon_pid", sysx::get_pid())},
                   sink, argv_id);
    ReadResult read = read_request(fd, options.socket_path, options.request_timeout_seconds);
    // The watcher below reads this fd with no deadline. Clear the read timer
    // read_request armed, or a later byte from the client looks like a timeout.
    set_timeout(fd, SO_RCVTIMEO, 0);
    // The read attempt is over, whatever its outcome. On main this hold lived
    // until the function returned, after the reply was already in the socket,
    // so the next connection was refused "not read yet" against a server that
    // had finished the read. 28/300 of
    // ControlCorpus.RefusalsMatchGoldensAndAllowedRequestsAreFramed.
    unread.release();
    struct FdCloser {
        std::vector<int> *fds;
        explicit FdCloser(std::vector<int> *closing) : fds(closing) {}
        FdCloser(const FdCloser &) = delete;
        FdCloser &operator=(const FdCloser &) = delete;
        FdCloser(FdCloser &&other) noexcept : fds(other.fds) { other.fds = nullptr; }
        FdCloser &operator=(FdCloser &&other) noexcept {
            if (this != &other) {
                if (fds != nullptr) {
                    close_fds(*fds);
                }
                fds = other.fds;
                other.fds = nullptr;
            }
            return *this;
        }
        ~FdCloser() {
            if (fds != nullptr) {
                close_fds(*fds);
            }
        }
    };
    static_assert(!std::is_copy_constructible_v<FdCloser>);
    static_assert(std::is_move_constructible_v<FdCloser>);
    FdCloser fds{&read.fds};
    auto reply = [&](Reply body) {
        body.request = request_id;
        (void)write_reply(fd, body, options.request_timeout_seconds);
    };
    // Every error reply is a "client request refused" record in the audit log
    // once, under the request's id, flushed to it before the client gets the
    // reply (daemon.go:1113-1122: reply() records after setting r.Err, so a
    // request whose line could not be read and one its schema refuses are
    // recorded like any other; the argv file gets a null word list for the
    // former, as Go's nil slice marshals). The flush is bounded by the sink,
    // so a hung log does not hold a slot past one bound.
    auto reply_refused = [&](int code, std::string error, std::vector<Attr> extra) {
        // A line that could not be read leaves req.Argv a nil slice in Go,
        // whose redaction still fills the argv file; AuditSession (which knows
        // this server's invocation) takes that line, as {"argv":null,...}.
        if (!read.ok && !read.parsed && sink != nullptr) {
            sink->request_command_line("argv", {}, new_short_id(), argv_id, true);
        }
        std::vector<Attr> attrs{Attr::argv("argv", read.request.argv), Attr::integer("exit", code)};
        attrs.insert(attrs.end(), extra.begin(), extra.end());
        attrs.push_back(Attr::str("error", error));
        log.warn("client request refused", std::move(attrs));
        if (sink != nullptr) {
            sink->request_flush();
        }
        reply(Reply{code, std::move(error), {}, {}});
    };
    // daemon.go:1142-1153 checks the start gate before parse/schema refusal.
    // Consequently a gated daemon returns 75 even for garbage or no descriptors.
    if (const std::string reason = start_gate.reason(); !reason.empty()) {
        // daemon.go handle writes both records through the daemon's logger,
        // whose handler is the MultiHandler of stderr and the audit log
        // (ops.go setupLogging). RequestLog::write is that one writer.
        log.warn("client request refused: the daemon is not serving",
                 {Attr::argv("argv", read.request.argv), Attr::str("reason", reason)});
        reply_refused(kExitTempfail, reason, {});
        return;
    }
    if (!read.ok) {
        reply_refused(kExitUsage, read.error, {});
        return;
    }
    if (const std::string why = check_request(read.request.argv, static_cast<int>(read.fds.size()) - 3); !why.empty()) {
        reply_refused(kExitUsage, why, {});
        return;
    }
    // The document this daemon was given does not load (Go's config loader
    // refuses it in every request). The request still runs, as it does in Go:
    // the child reads the document, finds it refused, writes the loader's
    // record on the request's stderr and exits 1 (commands::request_main), and
    // the reply is that child's exit code. The outcome does not depend on the
    // refusal, and answering before the dispatch loses the record: this
    // handler's descriptors are closed when it returns, and the child never
    // held them.
    const bool read_only = !read.request.argv.empty() && read_only_command(read.request.argv[0]);
    Admission::Hold slot = admission.admit(peer.uid, read_only);
    if (!slot.why.empty()) {
        // daemon.go:1136-1138: refused before its slot, with the cap named.
        reply_refused(kExitTempfail, slot.why, {Attr::str("reason", slot.why)});
        return;
    }
    // daemon.go:1139 defers this release until runRequest returns. The client
    // reads the reply and opens the next connection before this function
    // returns (watcher.join is still ahead), so the per-uid runs slot is freed
    // before the reply bytes are written. once() makes the destructor a no-op.
    auto reply_admitted = [&](Reply body) {
        slot.release();
        reply(std::move(body));
    };
    // daemon.go runRequest: the client sends nothing after its request, so it
    // is watched from here on; its hang-up also ends a request still in its
    // runtime gate. One watcher and one killer serve the whole request.
    int hangup[2] = {-1, -1};
    if (::pipe2(hangup, O_CLOEXEC) != 0) {
        reply_admitted(Reply{kExitFailure, "pipe: " + go_errno_text(errno), {}, {}});
        return;
    }
    std::atomic<bool> replied{false};
    std::atomic<bool> client_hung{false};
    std::atomic<int> child_pid{-1};
    struct GateNotify {
        std::mutex mu;
        std::condition_variable cv;
    };
    auto gate_notify = std::make_shared<GateNotify>();
    std::thread killer([&] {
        char byte = 0;
        const ssize_t n = ::read(hangup[0], &byte, 1);
        // 'h' is the client's hang-up. 'd' is the handler, after waitpid, so a
        // child that already exited is not signalled.
        if (n > 0 && byte == 'h') {
            client_hung.store(true);
            gate_notify->cv.notify_all();
            const int pid = child_pid.load();
            if (pid > 0) {
                terminate_group(pid, options.cleanup_timeout_seconds);
            }
        }
    });
    // The watcher stops only when the reply closes the connection, so joining
    // it is the sign that the client has had the whole reply.
    std::thread watcher([&] {
        char byte = 0;
        for (;;) {
            const ssize_t n = ::read(fd, &byte, 1);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                if (!replied.load()) {
                    const char hang = 'h';
                    const ssize_t w = ::write(hangup[1], &hang, 1);
                    (void)w;
                }
                return;
            }
        }
    });
    struct IoJoin {
        int *hangup;
        std::atomic<bool> *replied;
        std::thread *watcher;
        std::thread *killer;
        int fd;
        IoJoin(int *h, std::atomic<bool> *r, std::thread *w, std::thread *k, int c)
            : hangup(h), replied(r), watcher(w), killer(k), fd(c) {}
        IoJoin(const IoJoin &) = delete;
        IoJoin &operator=(const IoJoin &) = delete;
        IoJoin(IoJoin &&other) noexcept
            : hangup(other.hangup), replied(other.replied), watcher(other.watcher), killer(other.killer), fd(other.fd) {
            other.hangup = nullptr;
            other.replied = nullptr;
            other.watcher = nullptr;
            other.killer = nullptr;
            other.fd = -1;
        }
        IoJoin &operator=(IoJoin &&other) noexcept {
            if (this != &other) {
                release();
                hangup = other.hangup;
                replied = other.replied;
                watcher = other.watcher;
                killer = other.killer;
                fd = other.fd;
                other.hangup = nullptr;
                other.replied = nullptr;
                other.watcher = nullptr;
                other.killer = nullptr;
                other.fd = -1;
            }
            return *this;
        }
        ~IoJoin() { release(); }
        void release() {
            if (hangup == nullptr) {
                return;
            }
            const char done = 'd';
            const ssize_t woke = ::write(hangup[1], &done, 1);
            (void)woke;
            if (watcher->joinable()) {
                replied->store(true);
                ::shutdown(fd, SHUT_RDWR);
                watcher->join();
            }
            if (killer->joinable()) {
                killer->join();
            }
            ::close(hangup[0]);
            ::close(hangup[1]);
            hangup = nullptr;
            replied = nullptr;
            watcher = nullptr;
            killer = nullptr;
            fd = -1;
        }
    };
    static_assert(!std::is_copy_constructible_v<IoJoin>);
    static_assert(std::is_move_constructible_v<IoJoin>);
    IoJoin io_join{hangup, &replied, &watcher, &killer, fd};
    // Go's daemon serves from the document it loaded at its start
    // (daemon.go's cfg); the request child reloads the path itself.
    const commands::EngineConfig *loaded_config = serving;
    // R7: while a project's lost store is being re-seeded (or its re-seed
    // failed), every gated request to it (generation, folder -op create) is
    // refused here, before anything of it runs (daemon.go runRequest).
    if (loaded_config && !read.request.argv.empty()) {
        const std::string gated_name = commands::gated_project(read.request.argv);
        if (!gated_name.empty()) {
            struct GateState {
                std::mutex mu;
                std::condition_variable cv;
                bool done = false;
                std::string reason;
            };
            auto gate = std::make_shared<GateState>();
            commands::EngineConfig gate_cfg = *loaded_config;
            const std::string gate_name = gated_name;
            const std::vector<std::string> gate_argv = read.request.argv;
            // Go's gateCtx: a context.WithTimeout bounded by
            // request_timeout_seconds, cancelled when the client hangs up or
            // the select ends. runtime_gate and missingRuntime see it.
            const auto gate_deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(options.request_timeout_seconds);
            // Shared so a detached gate thread keeps the flag alive after the
            // handler returns (Go's cancel func belongs to the context).
            auto gate_cancelled = std::make_shared<std::atomic<bool>>(false);
            const ws::CancelContext gate_ctx{gate_cancelled.get(), gate_deadline, true};
            std::thread gate_thread([gate, gate_cfg = std::move(gate_cfg), gate_name, daemon_audit,
                                     gate_ctx, gate_cancelled]() mutable {
                std::string reason = commands::runtime_gate(gate_cfg, gate_name, daemon_audit, &gate_ctx);
                {
                    std::lock_guard lock(gate->mu);
                    gate->reason = std::move(reason);
                    gate->done = true;
                }
                gate->cv.notify_all();
            });
            std::string reason;
            bool hung_during_gate = false;
            bool abandoned = false;
            {
                std::unique_lock lock(gate->mu);
                const auto deadline = gate_deadline;
                for (;;) {
                    if (gate->done) {
                        reason = gate->reason;
                        break;
                    }
                    if (client_hung.load()) {
                        hung_during_gate = true;
                        break;
                    }
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline) {
                        gate->cv.wait_for(lock, std::chrono::milliseconds(500), [&] { return gate->done; });
                        if (gate->done) {
                            reason = gate->reason;
                        } else {
                            reason = "runtime gate of project " + gate_name + " did not finish within " +
                                     std::to_string(options.request_timeout_seconds) +
                                     "s (request_timeout_seconds); nothing was built";
                            abandoned = true;
                        }
                        break;
                    }
                    gate->cv.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(50)));
                }
            }
            // Go's cancel() after the select: the gate's own context ends
            // with the request, including on the client's hang-up.
            gate_cancelled->store(true);
            if (hung_during_gate) {
                log.warn("client hung up during its runtime gate",
                         {Attr::argv("argv", gate_argv), Attr::str("project", gate_name)});
                gate_thread.detach();
                return;
            }
            if (abandoned) {
                log.warn("runtime gate abandoned at its deadline",
                         {Attr::argv("argv", gate_argv), Attr::str("project", gate_name)});
                gate_thread.detach();
            } else {
                gate_thread.join();
            }
            if (!reason.empty()) {
                log.warn("client request refused: store lost",
                         {Attr::argv("argv", gate_argv), Attr::str("project", gate_name)});
                // The client may send its next request as soon as it reads
                // this reply; free the admission slot before the reply bytes
                // (reply_admitted's rule).
                slot.release();
                reply_refused(kExitTempfail, reason, {});
                return;
            }
        }
    }
    std::optional<commands::EngineConfig> takeover_cfg;
    std::string takeover_name;
    struct TakeOverRelease {
        std::optional<commands::EngineConfig> *cfg;
        std::string *name;
        ~TakeOverRelease() {
            if (cfg != nullptr && cfg->has_value() && name != nullptr && !name->empty()) {
                commands::release_take_over(**cfg, *name);
            }
        }
    } takeover_release{&takeover_cfg, &takeover_name};
    // daemon.go:1228-1249: the daemon owns an up's first project-file read,
    // so oversize, idle and I/O refusals are reply errors and the child has no
    // client stderr. It replaces fd 3 with a seekable identical copy; YAML
    // errors deliberately remain for the child to report.
    if (loaded_config) {
        const request::UpPrecheck precheck = request::precheck_up(*loaded_config, read.request.argv, read.fds);
        if (!precheck.error.empty()) {
            // Go reports this daemon-side refusal through the request's
            // client logger before its reply, so reproduce the banner and
            // final slog record rather than returning silently.
            const std::string invocation = control::new_request_id();
            if (!read.request.quiet) {
                const std::string banner = std::string(kProgramName) + ": request " + request_id +
                                           " (explain: " + std::string(kProgramName) + " explain " + request_id + ")\n";
                (void)::write(read.fds[2], banner.data(), banner.size());
            }
            const std::string record = "time=" + ws::utc_rfc3339(ws::sysx::realtime_clock().sec) +
                                       " level=ERROR msg=" + ws::go_quote(precheck.error) +
                                       " component=" + std::string(kProgramName) + " op=up request=" + request_id +
                                       " invocation=" + invocation + " pid=" + std::to_string(ws::sysx::get_pid()) +
                                       " exit=" + std::to_string(precheck.exit) + "\n";
            (void)::write(read.fds[2], record.data(), record.size());
            // The client may send its next request as soon as it reads this
            // reply; release the admission slot first (reply_admitted's rule).
            slot.release();
            reply_refused(precheck.exit, precheck.error, {});
            return;
        }
        // R7: an operator's up takes over the project's restore. daemon.go
        // strictMountOwners returns the project name parsed from the request's
        // project file (precheck_up's parsed project); takeOverRestore and
        // releaseTakeOver are keyed on that name, not on a request flag.
        const std::string takeover_project = precheck.project;
        if (!read.request.argv.empty() && read.request.argv[0] == "up" && read.fds.size() > 3 &&
            !takeover_project.empty()) {
            commands::take_over_restore(*loaded_config, takeover_project, daemon_audit);
            takeover_cfg = *loaded_config;
            takeover_name = takeover_project;
        }
    }
    // daemon.go:1252-1267: a folder create is admitted against the space
    // ledger and stays booked until the request ends.
    const auto request_flags = commands::parse_request_flags(
        read.request.argv.size() > 1
            ? std::vector<std::string>(read.request.argv.begin() + 1, read.request.argv.end())
            : std::vector<std::string>{});
    const std::string admission_job_kind = ws::admission_kind(read.request.argv);
    std::optional<SpaceJob> space_job;
    if (!admission_job_kind.empty() && space_loop != nullptr) {
        const auto project = request_flags.find("project");
        const auto id = request_flags.find("id");
        ws::CancelContext admission_ctx;
        admission_ctx.cancelled = daemon_stopping;
        auto admitted = space_loop->admit(&admission_ctx, admission_job_kind,
                                          project == request_flags.end() ? std::string() : project->second,
                                          id == request_flags.end() ? std::string() : id->second);
        if (!admitted) {
            log.warn("client request refused: space",
                     {Attr::argv("argv", read.request.argv), Attr::str("error", admitted.error())});
            // The client may send its next request as soon as it reads this
            // reply; free the admission slot before the reply bytes.
            slot.release();
            reply_refused(kExitTempfail, admitted.error(), {});
            return;
        }
        space_job = *admitted;
    }
    struct SpaceJobEnd {
        SpaceLoopRunner *ledger = nullptr;
        std::optional<SpaceJob> job;
        ~SpaceJobEnd() {
            if (ledger != nullptr && job.has_value()) {
                ledger->folder_created(*job, false);
            }
        }
        void finish(bool ok) {
            if (ledger != nullptr && job.has_value()) {
                ledger->folder_created(*job, ok);
                job.reset();
            }
        }
    } space_job_end{space_loop, std::move(space_job)};
    Spawned child = spawn_request(options, peer, request_id, read.request, read.fds, kStubExit);
    close_fds(read.fds);
    if (child.pid < 0) {
        // The child never started, so no "client request started" record.
        reply_admitted(Reply{kExitFailure, child.error, {}, {}});
        return;
    }
    child_pid.store(child.pid);
    if (client_hung.load()) {
        terminate_group(child.pid, options.cleanup_timeout_seconds);
    }
    // daemon.go:1279. The message is: one process now serves the request.
    log.info("client request started",
             {Attr::argv("argv", read.request.argv), Attr::integer("child", child.pid)});
    // daemon.go reads one 16-byte report, rather than to EOF: this command
    // status is the request completion boundary even while PID 1 reaps its
    // namespace's remaining descendants.
    char report[16]{};
    ssize_t report_size = -1;
    if (const int report_fd = child.release_report_fd(); report_fd >= 0) {
        do {
            report_size = ::read(report_fd, report, sizeof report);
        } while (report_size < 0 && errno == EINTR);
        ::close(report_fd);
    }
    int code = kExitFailure;
    if (report_size > 0) {
        (void)parse_supervisor_report(std::string_view(report, static_cast<size_t>(report_size)), code);
    }
    int status = 0;
    const bool exited = await_supervisor(options, child.pid, status);
    std::string supervisor_signal;
    if (exited) {
        untrack_child(child.pid);
        code = wait_status(status);
        if (WIFSIGNALED(status)) supervisor_signal = ::strsignal(WTERMSIG(status));
    } else {
        // daemon.go awaitSupervisor: keep a reaper for an uninterruptible
        // supervisor, but release the client and its admission slot now.
        log.warn("request supervisor has not exited; answering the client without it (a leftover stuck in the kernel?)",
                 {Attr::argv("argv", read.request.argv), Attr::integer("child", child.pid),
                  Attr::integer("exit", code), Attr::integer("bound_s", options.request_timeout_seconds)});
        reap_supervisor_later(child.pid);
    }
    if (loaded_config && !read.request.argv.empty() && read.request.argv[0] == "up" && code == 0) {
        // Go's jobEnded(code == 0) precedes recheckAfterUp (daemon.go:1364-1370).
        space_job_end.finish(code == 0);
        // An operator's up may have re-seeded a project whose automatic
        // re-seed failed: its gate goes once its generation exists (R7).
        commands::recheck_after_up(*loaded_config, daemon_audit);
    } else {
        space_job_end.finish(code == 0);
    }
    log.info("client request finished",
             {Attr::argv("argv", read.request.argv), Attr::integer("exit", code),
              Attr::str("supervisor_signal", supervisor_signal)});
    reply_admitted(Reply{code, {}, {}, {}});
    // The records this request produced (started/finished, the argv ref) are
    // on disk before a reader can observe the reply's effect (daemon.go:1338).
    if (sink != nullptr) {
        sink->request_flush();
    }
    // daemon.go:1379-1383: after flushAudit, a successful folder release drops
    // the folder's ledger booking (dropFolder writes the view).
    if (!read.request.argv.empty() && read.request.argv[0] == "folder" && code == 0 && space_loop != nullptr) {
        const auto op = request_flags.find("op");
        if (op != request_flags.end() && op->second == "release") {
            const auto id = request_flags.find("id");
            space_loop->drop_folder(id == request_flags.end() ? std::string() : id->second);
        }
    }
    // daemon.go:1388-1390: the folder's agent channel opens with a create and
    // closes with a release, in this request's post-reply phase.
    if (!read.request.argv.empty() && read.request.argv[0] == "folder" && code == 0) {
        const std::string op = request_option_value(read.request.argv, "op");
        if ((op == "create" || op == "release") && sync_agent_channels) {
            sync_agent_channels();
        }
    }
    // daemon.go triggers the shared reaper after the request process ends.
    if (reaper != nullptr) {
        reaper->trigger();
    }
    if (folder_pass != nullptr && code == 0 && !read.request.argv.empty() && read.request.argv[0] == "folder") {
        const auto flags = commands::parse_request_flags(
            std::vector<std::string>(read.request.argv.begin() + 1, read.request.argv.end()));
        const auto op = flags.find("op");
        if ((op == flags.end() ? std::string() : op->second) != "ls") folder_pass->kick();
    }
    replied.store(true);
}

std::string agent_socket_path(const FolderRecord &record) {
    return join_path(record.parent, "agent.sock");
}

std::string agent_refusal_text(const std::string &id, const std::string &why) {
    return "agent channel of folder " + id + " (proxy in daemon pid " + std::to_string(sysx::get_pid()) + "): " + why;
}

bool agent_oid(std::string_view text) {
    if (text.size() != 40 && text.size() != 64) {
        return false;
    }
    for (const char c : text) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

bool agent_needs_pack(const std::vector<std::string> &argv) {
    return !argv.empty() && (argv[0] == "explain" || argv[0] == "sync");
}

bool agent_path_exists(const std::string &path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

std::vector<std::string> folder_head_of(const FolderRecord &record) {
    const std::string repo = ws::shadow_repo(record);
    if (repo.empty()) {
        return {};
    }
    auto bytes = ovl::sys::stdfs::read(join_path(repo, "overlayfs-pipeline-folder-head"));
    if (!bytes) {
        return {};
    }
    const std::vector<std::string> words =
        fields_of_text(std::string_view(reinterpret_cast<const char *>(bytes->data()), bytes->size()));
    if (words.empty()) {
        return {};
    }
    std::string input;
    for (const std::string &word : words) {
        input += word + "\n";
    }
    std::vector<std::string> env = ws::folder_git_env(repo);
    env.push_back("GIT_NO_LAZY_FETCH=1");
    env.push_back("GIT_NO_REPLACE_OBJECTS=1");
    const ws::GitRan ran =
        ws::service_git_run(ws::shadow_git_argv({"cat-file", "--batch-check=%(objectname) %(objecttype)"}), env, input);
    if (ran.code != 0) {
        return {};
    }
    std::vector<std::string> held;
    std::size_t begin = 0;
    while (begin <= ran.out.size()) {
        const std::size_t end = ran.out.find('\n', begin);
        const std::string_view line =
            std::string_view(ran.out).substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        const std::vector<std::string> fields = fields_of_text(line);
        if (fields.size() == 2 && fields[1] == "commit" && agent_oid(fields[0])) {
            held.push_back(fields[0]);
        }
        if (end == std::string::npos) {
            break;
        }
        begin = end + 1;
    }
    return held;
}

struct AgentListenResult {
    int fd = -1;
    std::string error;
    AgentListenResult() = default;
    AgentListenResult(int raw, std::string why) : fd(raw), error(std::move(why)) {}
    AgentListenResult(const AgentListenResult &) = delete;
    AgentListenResult &operator=(const AgentListenResult &) = delete;
    AgentListenResult(AgentListenResult &&other) noexcept : fd(other.fd), error(std::move(other.error)) {
        other.fd = -1;
    }
    AgentListenResult &operator=(AgentListenResult &&other) noexcept {
        if (this != &other) {
            if (fd >= 0) {
                ::close(fd);
            }
            fd = other.fd;
            error = std::move(other.error);
            other.fd = -1;
        }
        return *this;
    }
};
static_assert(!std::is_copy_constructible_v<AgentListenResult>);
static_assert(!std::is_copy_assignable_v<AgentListenResult>);
static_assert(std::is_move_constructible_v<AgentListenResult>);

AgentListenResult listen_agent_socket(const FolderRecord &record, const std::string &path) {
    struct stat parent {};
    if (::stat(record.parent.c_str(), &parent) != 0) {
        return {-1, go_path_error("stat", record.parent, errno)};
    }
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
        return {-1, go_path_error("remove", path, errno)};
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return {-1, "listen unix " + path + ": socket: " + go_errno_text(errno)};
    }
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) {
        ::close(fd);
        return {-1, "listen unix " + path + ": bind: invalid argument"};
    }
    std::memcpy(addr.sun_path, path.data(), path.size());
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        const int err = errno;
        ::close(fd);
        return {-1, "listen unix " + path + ": bind: " + go_errno_text(err)};
    }
    if (::listen(fd, 128) != 0) {
        const int err = errno;
        ::close(fd);
        return {-1, "listen unix " + path + ": listen: " + go_errno_text(err)};
    }
    if (::chmod(path.c_str(), 0600) != 0) {
        const int err = errno;
        ::close(fd);
        return {-1, go_path_error("chmod", path, err)};
    }
    const std::string spec = "u:" + std::to_string(record.owner_uid) + ":rw";
    auto spawned = sysx::spawn_piped_session("setfacl", {"-m", spec, path}, {}, "", true);
    if (!spawned) {
        const int err = spawned.error();
        ::close(fd);
        const std::string why = err == ENOENT ? "exec: \"setfacl\": executable file not found in $PATH"
                                              : "fork/exec setfacl: " + go_errno_text(err);
        return {-1, "setfacl on " + path + ": " + why + ": "};
    }
    spawned->stdin_write.reset();
    std::string out;
    if (auto bytes = ovl::sys::stdfs::read_to_end(spawned->stdout_read.as_raw_fd()); bytes) {
        out.assign(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    }
    spawned->stdout_read.reset();
    spawned->stderr_read.reset();
    int status = 0;
    while (::waitpid(static_cast<pid_t>(spawned->pid), &status, 0) < 0 && errno == EINTR) {
    }
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code != 0) {
        ::close(fd);
        return {-1, "setfacl on " + path + ": exit status " + std::to_string(code) + ": " + out};
    }
    return {fd, {}};
}

constexpr std::string_view kDeliveryKeep = "overlayfs-pipeline: the client's newest delivery\n";
constexpr std::string_view kDeliveredMarker = "overlayfs-pipeline-delivered";
constexpr std::string_view kFolderHeadFile = "overlayfs-pipeline-folder-head";

std::string agent_exit_text(int code) {
    if (code >= 0) {
        return "exit status " + std::to_string(code);
    }
    const char *raw = ::strsignal(-code);
    std::string name = raw != nullptr ? raw : std::to_string(-code);
    for (char &c : name) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return "signal: " + name;
}

void env_put(std::vector<std::string> &env, std::string_view key, std::string_view value) {
    const std::string prefix = std::string(key) + "=";
    for (std::string &entry : env) {
        if (entry.rfind(prefix, 0) == 0) {
            entry = prefix + std::string(value);
            return;
        }
    }
    env.push_back(prefix + std::string(value));
}

// Go's serviceGit: git with GIT_DIR=GITDIR, the folder's alternates, our empty
// hooks and no lazy fetch. OVERRIDES replace environment entries for the one
// run that needs different object directories (pack-objects of new objects).
ws::GitRan service_git_capture(const FolderRecord &folder, const std::string &gitdir,
                               const std::vector<std::string> &args, const std::string &input,
                               const std::vector<std::pair<std::string, std::string>> &overrides = {}) {
    auto env = ws::folder_git_env(gitdir, ws::folder_alternates(folder));
    env.push_back("GIT_NO_LAZY_FETCH=1");
    env.push_back("GIT_NO_REPLACE_OBJECTS=1");
    for (const auto &[key, value] : overrides) {
        env_put(env, key, value);
    }
    return ws::service_git_run(ws::service_git_argv(folder, args), env, input);
}

std::uint64_t agent_dir_bytes(const std::string &root) {
    std::uint64_t total = 0;
    std::set<std::uint64_t> seen;
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) {
        return 0;
    }
    const auto note = [&](const std::string &path) {
        struct stat st {};
        if (::lstat(path.c_str(), &st) != 0) {
            return;
        }
        if (!seen.insert(st.st_ino).second) {
            return;
        }
        total += static_cast<std::uint64_t>(st.st_blocks) * 512;
    };
    note(root);
    for (const auto &entry : std::filesystem::recursive_directory_iterator(root, ec)) {
        note(entry.path().string());
    }
    return total;
}

bool agent_file_exists(const std::string &path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

bool agent_read_file(const std::string &path, std::string &out, std::string &error) {
    auto bytes = ovl::sys::stdfs::read(path);
    if (!bytes) {
        error = go_path_error("open", path, bytes.error());
        return false;
    }
    out.assign(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    return true;
}

bool agent_write_file(const std::string &path, std::string_view data, mode_t mode, std::string &error) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) {
        error = go_path_error("open", path, errno);
        return false;
    }
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            error = go_path_error("write", path, errno);
            ::close(fd);
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    if (::close(fd) != 0) {
        error = go_path_error("close", path, errno);
        return false;
    }
    return true;
}

// emptyPackFile (folder_agent.go:1067): whether PATH is a PACK header with
// zero objects.
bool empty_pack_file(const std::string &path, bool &empty, std::string &error) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error = go_path_error("open", path, errno);
        return false;
    }
    unsigned char hdr[12] = {};
    std::size_t got = 0;
    while (got < sizeof hdr) {
        const ssize_t n = ::read(fd, hdr + got, sizeof hdr - got);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            error = "the pack " + path + " has no header: " + go_path_error("read", path, errno);
            ::close(fd);
            return false;
        }
        if (n == 0) {
            break;
        }
        got += static_cast<std::size_t>(n);
    }
    ::close(fd);
    if (got < sizeof hdr) {
        error = "the pack " + path + " has no header: " + (got == 0 ? "EOF" : "unexpected EOF");
        return false;
    }
    empty = hdr[0] == 'P' && hdr[1] == 'A' && hdr[2] == 'C' && hdr[3] == 'K' &&
            hdr[8] == 0 && hdr[9] == 0 && hdr[10] == 0 && hdr[11] == 0;
    return true;
}

// shadowMissingObjects (folder_agent.go:1181): the objects IN IDX the shadow
// repository REPO does not hold, and the index's object count.
bool shadow_missing_objects(const FolderRecord &folder, const std::string &repo, const std::string &idx,
                            std::vector<std::string> &missing, std::size_t &total, std::string &error) {
    std::string index_bytes;
    if (!agent_read_file(idx, index_bytes, error)) {
        return false;
    }
    ws::GitRan listing = service_git_capture(folder, repo, {"show-index"}, index_bytes);
    if (listing.code != 0) {
        error = "git show-index " + idx + ": " + agent_exit_text(listing.code);
        return false;
    }
    std::vector<std::string> oids;
    std::size_t begin = 0;
    while (begin <= listing.out.size()) {
        const std::size_t end = listing.out.find('\n', begin);
        const std::string_view line =
            std::string_view(listing.out).substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        const std::vector<std::string> fields = fields_of_text(line);
        if (fields.size() >= 2) {
            oids.push_back(fields[1]);
        }
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    total = oids.size();
    if (oids.empty()) {
        return true;
    }
    std::string input;
    for (const std::string &oid : oids) input += oid + "\n";
    ws::GitRan checked = service_git_capture(folder, repo, {"cat-file", "--batch-check=%(objectname)"}, input);
    if (checked.code != 0) {
        error = "git cat-file --batch-check in " + repo + ": " + agent_exit_text(checked.code) + ": " +
                trim_space(checked.err);
        return false;
    }
    begin = 0;
    while (begin <= checked.out.size()) {
        const std::size_t end = checked.out.find('\n', begin);
        const std::string_view line =
            std::string_view(checked.out).substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        const std::vector<std::string> fields = fields_of_text(line);
        if (fields.size() == 2 && fields[1] == "missing") {
            missing.push_back(fields[0]);
        }
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return true;
}

std::vector<std::string> held_commits_service(const FolderRecord &folder, const std::string &gitdir,
                                              const std::vector<std::string> &oids) {
    if (oids.empty()) {
        return {};
    }
    std::string input;
    for (const std::string &oid : oids) input += oid + "\n";
    ws::GitRan ran = service_git_capture(folder, gitdir, {"cat-file", "--batch-check=%(objectname) %(objecttype)"}, input);
    if (ran.code != 0) {
        return {};
    }
    std::vector<std::string> held;
    std::size_t begin = 0;
    while (begin <= ran.out.size()) {
        const std::size_t end = ran.out.find('\n', begin);
        const std::string_view line =
            std::string_view(ran.out).substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        const std::vector<std::string> fields = fields_of_text(line);
        if (fields.size() == 2 && fields[1] == "commit" && agent_oid(fields[0])) {
            held.push_back(fields[0]);
        }
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return held;
}

std::string agent_io_text(const IoError &error) {
    return error.text.empty() ? error.to_string() : error.text;
}

/// The daemon's folder agent channels (folder_agent.go): a listener per git
/// folder in <state>/folders/<id>.json, accepting the folder owner's requests
/// and forwarding them through the request supervisor.
class AgentChannels {
    struct AgentListener {
        std::string id;
        std::string path;
        int fd = -1;
        int stop_read = -1;
        int stop_write = -1;
        std::thread thread;
        std::atomic<bool> closed{false};
    };

public:
    AgentChannels(const ServerOptions &options, const commands::EngineConfig &config, Admission &admission,
                  RequestAudit *sink, SnapshotReaper *reaper, FolderPass *folder_pass = nullptr)
        : options_(options), config_(config), layout_{config.root, config.state, config.projects, config.control},
          admission_(admission), sink_(sink), reaper_(reaper), folder_pass_(folder_pass) {}

    AgentChannels(const AgentChannels &) = delete;
    AgentChannels &operator=(const AgentChannels &) = delete;

    ~AgentChannels() { close_all(); }

    void start_periodic() {
        sync_thread_ = std::thread([this] {
            std::unique_lock lock(sync_wait_mu_);
            const auto period = std::chrono::seconds(std::max(1, config_.reap_interval_seconds));
            while (!sync_stop_) {
                if (sync_cv_.wait_for(lock, period, [this] { return sync_stop_; })) {
                    break;
                }
                lock.unlock();
                sync();
                lock.lock();
            }
        });
    }

    void sync() {
        std::lock_guard sync_lock(sync_mu_);
        {
            std::lock_guard lock(mu_);
            if (closing_) {
                return;
            }
        }
        std::vector<std::string> ids;
        if (auto entries = ovl::sys::stdfs::read_dir(folder_state_dir(layout_)); entries) {
            std::sort(entries->begin(), entries->end(),
                      [](const ovl::sys::stdfs::DirEntry &a, const ovl::sys::stdfs::DirEntry &b) {
                          return a.name < b.name;
                      });
            for (const auto &entry : *entries) {
                if (entry.name.size() > 5 && entry.name.ends_with(".json")) {
                    ids.push_back(entry.name.substr(0, entry.name.size() - 5));
                }
            }
        }
        std::set<std::string> live;
        for (const std::string &id : ids) {
            auto record = ws::load_folder(layout_, id);
            if (!record || !record->git || record->git->repo.empty()) {
                continue;
            }
            if (agent_path_exists(folder_create_path(layout_, id))) {
                continue;
            }
            live.insert(id);
            const std::string path = agent_socket_path(*record);
            std::shared_ptr<AgentListener> existing;
            {
                std::lock_guard lock(mu_);
                const auto it = open_.find(id);
                if (it != open_.end() && it->second) {
                    if (agent_path_exists(path)) {
                        continue;
                    }
                    existing = it->second;
                    open_.erase(it);
                }
            }
            if (existing) {
                close_listener(existing);
            }
            AgentListenResult listened = listen_agent_socket(*record, path);
            if (listened.fd < 0) {
                daemon_record(Level::Warn, "agent channel not opened; retried at the next sync",
                              {Attr::str("folder", id), Attr::str("error", listened.error)});
                continue;
            }
            int stop_pipe[2] = {-1, -1};
            if (::pipe2(stop_pipe, O_CLOEXEC) != 0) {
                const int err = errno;
                daemon_record(Level::Warn, "agent channel not opened; retried at the next sync",
                              {Attr::str("folder", id), Attr::str("error", "pipe: " + go_errno_text(err))});
                ::close(listened.fd);
                continue;
            }
            auto listener = std::make_shared<AgentListener>();
            listener->id = id;
            listener->path = path;
            listener->fd = listened.fd;
            listener->stop_read = stop_pipe[0];
            listener->stop_write = stop_pipe[1];
            {
                std::lock_guard lock(mu_);
                if (closing_) {
                    listener->closed.store(true);
                } else {
                    open_[id] = listener;
                    all_listeners_.push_back(listener);
                }
            }
            if (listener->closed.load()) {
                ::close(listener->fd);
                ::close(listener->stop_read);
                ::close(listener->stop_write);
                continue;
            }
            daemon_record(Level::Info, "agent channel open",
                          {Attr::str("folder", id), Attr::str("socket", path),
                           Attr::integer("owner_uid", record->owner_uid)});
            listener->thread = std::thread([this, listener] { serve_listener(listener); });
        }
        std::vector<std::shared_ptr<AgentListener>> gone;
        {
            std::lock_guard lock(mu_);
            for (auto it = open_.begin(); it != open_.end();) {
                if (!live.contains(it->first)) {
                    gone.push_back(it->second);
                    it = open_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const auto &listener : gone) {
            close_listener(listener);
            daemon_record(Level::Info, "agent channel closed: the folder is gone",
                          {Attr::str("folder", listener->id)});
        }
    }

    void close_all() {
        {
            std::lock_guard lock(sync_wait_mu_);
            sync_stop_ = true;
        }
        sync_cv_.notify_all();
        if (sync_thread_.joinable()) {
            sync_thread_.join();
        }
        std::lock_guard sync_lock(sync_mu_);
        std::vector<std::shared_ptr<AgentListener>> listeners;
        {
            std::lock_guard lock(mu_);
            closing_ = true;
            listeners = all_listeners_;
            open_.clear();
        }
        for (const auto &listener : listeners) {
            close_listener(listener);
        }
        // Owner-exchange per connection (the listener_owner pattern): a
        // worker's slot is the fd's only owner and the worker closes it, so
        // close_all trades the fd out of the slot instead of shutting down
        // fd numbers copied from the set. A worker that loses the exchange
        // leaves the close to close_all once every worker has returned; the
        // fd therefore cannot be closed and reused under another request.
        std::set<std::shared_ptr<std::atomic<int>>> owners;
        std::vector<int> owned_fds;
        for (;;) {
            {
                std::lock_guard lock(mu_);
                if (active_workers_ == 0) {
                    break;
                }
                owners = active_fds_;
            }
            for (const auto &owner : owners) {
                const int fd = owner->exchange(-1);
                if (fd >= 0) {
                    ::shutdown(fd, SHUT_RDWR);
                    owned_fds.push_back(fd);
                }
            }
            std::unique_lock lock(mu_);
            workers_cv_.wait_for(lock, std::chrono::milliseconds(20), [&] { return active_workers_ == 0; });
        }
        for (const int fd : owned_fds) {
            ::close(fd);
        }
    }

private:
    void daemon_record(Level level, std::string_view msg, const std::vector<Attr> &attrs) {
        std::vector<std::pair<std::string, std::string>> fields{
            {"component", std::string(kProgramName)}, {"op", "daemon"},
            {"invocation", daemon_log_invocation()}, {"pid", std::to_string(sysx::get_pid())}};
        for (const Attr &attr : attrs) {
            switch (attr.kind) {
            case Attr::Kind::String:
                fields.emplace_back(attr.key, attr.text);
                break;
            case Attr::Kind::Int:
            case Attr::Kind::Duration:
                fields.emplace_back(attr.key, std::to_string(attr.i));
                break;
            case Attr::Kind::Uint:
                fields.emplace_back(attr.key, std::to_string(attr.u));
                break;
            case Attr::Kind::Bool:
                fields.emplace_back(attr.key, attr.b ? "true" : "false");
                break;
            default:
                break;
            }
        }
        const std::string line =
            ws::slog_text_line(msg, fields, level == Level::Warn ? "WARN" : level == Level::Error ? "ERROR" : "INFO");
        std::fputs(line.c_str(), stderr);
        std::fflush(stderr);
        if (sink_ != nullptr) {
            sink_->request_record(level, msg, attrs);
        }
    }

    void close_listener(const std::shared_ptr<AgentListener> &listener) {
        if (!listener) {
            return;
        }
        if (!listener->closed.exchange(true)) {
            if (listener->stop_write >= 0) {
                const char byte = 1;
                const ssize_t wrote = ::write(listener->stop_write, &byte, 1);
                (void)wrote;
            }
        }
        if (listener->thread.joinable() && listener->thread.get_id() != std::this_thread::get_id()) {
            listener->thread.join();
        }
        if (listener->fd >= 0) {
            ::close(listener->fd);
            listener->fd = -1;
        }
        if (listener->stop_read >= 0) {
            ::close(listener->stop_read);
            listener->stop_read = -1;
        }
        if (listener->stop_write >= 0) {
            ::close(listener->stop_write);
            listener->stop_write = -1;
        }
    }

    void serve_listener(const std::shared_ptr<AgentListener> &listener) {
        for (;;) {
            pollfd waits[2] = {{listener->fd, POLLIN, 0}, {listener->stop_read, POLLIN, 0}};
            const int ready = ::poll(waits, 2, -1);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if ((waits[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                break;
            }
            if ((waits[0].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                continue;
            }
            const int conn = ::accept4(listener->fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (conn < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (listener->closed.load()) {
                    break;
                }
                const std::string error =
                    "accept unix " + listener->path + ": accept4: " + go_errno_text(errno);
                daemon_record(Level::Warn, "agent channel accept failed; the channel is reopened at the next sync",
                              {Attr::str("folder", listener->id), Attr::str("error", error)});
                {
                    std::lock_guard lock(mu_);
                    const auto it = open_.find(listener->id);
                    if (it != open_.end() && it->second == listener) {
                        open_.erase(it);
                    }
                }
                listener->closed.store(true);
                if (listener->fd >= 0) {
                    ::close(listener->fd);
                    listener->fd = -1;
                }
                return;
            }
            bool starting = true;
            auto fd_owner = std::make_shared<std::atomic<int>>(conn);
            try {
                {
                    std::lock_guard lock(mu_);
                    active_fds_.insert(fd_owner);
                    ++active_workers_;
                }
                std::thread([this, id = listener->id, conn, fd_owner] {
                    try {
                        agent_handle(id, conn);
                    } catch (...) {
                    }
                    if (const int fd = fd_owner->exchange(-1); fd >= 0) {
                        ::close(fd);
                    }
                    {
                        std::lock_guard lock(mu_);
                        active_fds_.erase(fd_owner);
                        --active_workers_;
                    }
                    workers_cv_.notify_all();
                }).detach();
                starting = false;
            } catch (...) {
                if (starting) {
                    if (const int fd = fd_owner->exchange(-1); fd >= 0) {
                        ::close(fd);
                    }
                    std::lock_guard lock(mu_);
                    active_fds_.erase(fd_owner);
                    --active_workers_;
                }
            }
        }
    }

    bool sweep_dead_request_views(const FolderRecord &folder, std::string &error) {
        const std::string view = ws::git_view_path(folder);
        if (view.empty()) {
            return true;
        }
        const std::string dir = std::filesystem::path(view).parent_path().string();
        const std::string prefix = folder.id + ".request-";
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) {
            return true;
        }
        for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) {
                error = ec.message();
                return false;
            }
            const std::string name = entry.path().filename().string();
            if (!name.starts_with(prefix) || !name.ends_with(".git")) {
                continue;
            }
            const std::string rest = name.substr(prefix.size());
            const std::size_t dash = rest.find('-');
            const std::string pid_text = rest.substr(0, dash);
            int pid = 0;
            const auto parsed = std::from_chars(pid_text.data(), pid_text.data() + pid_text.size(), pid);
            // Go processAlive (handover.go:385): kill returns nil; EPERM
            // (another uid's process) is not alive.
            const bool live = parsed.ec == std::errc{} && parsed.ptr == pid_text.data() + pid_text.size() &&
                              pid > 0 && ::kill(pid, 0) == 0;
            if (live) {
                continue;
            }
            std::error_code remove_ec;
            std::filesystem::remove_all(entry.path(), remove_ec);
            if (remove_ec) {
                error = remove_ec.message();
                return false;
            }
        }
        return true;
    }

    bool agent_request_known(const FolderRecord &folder, const std::string &request) {
        const std::string path = join_path(folder_state_dir(layout_), folder.id + ".requests");
        auto bytes = ovl::sys::stdfs::read(path);
        if (!bytes) {
            return false;
        }
        const std::string data(reinterpret_cast<const char *>(bytes->data()), bytes->size());
        std::size_t begin = 0;
        while (begin <= data.size()) {
            const std::size_t end = data.find('\n', begin);
            if (data.substr(begin, end == std::string::npos ? std::string::npos : end - begin) == request) {
                return true;
            }
            if (end == std::string::npos) break;
            begin = end + 1;
        }
        return false;
    }

    // sweepDeliveryLeftovers (folder_agent.go:1246), under the objects lock
    // deliverClientPack holds.
    bool sweep_delivery_leftovers(const std::string &repo, std::string &error) {
        std::error_code ec;
        if (std::filesystem::is_directory(repo, ec)) {
            for (const auto &entry : std::filesystem::directory_iterator(repo, ec)) {
                if (entry.path().filename().string().starts_with("incoming-")) {
                    std::error_code remove_ec;
                    std::filesystem::remove_all(entry.path(), remove_ec);
                    if (remove_ec) {
                        error = remove_ec.message();
                        return false;
                    }
                }
            }
        }
        const std::string pack = join_path(join_path(repo, "objects"), "pack");
        if (std::filesystem::is_directory(pack, ec)) {
            for (const auto &entry : std::filesystem::directory_iterator(pack, ec)) {
                const std::string name = entry.path().filename().string();
                if (!name.starts_with("pack-") || !name.ends_with(".keep")) {
                    continue;
                }
                const std::string base = entry.path().string().substr(0, entry.path().string().size() - 5);
                std::string body;
                std::string read_error;
                if (agent_file_exists(base + ".idx") || !agent_read_file(entry.path().string(), body, read_error) ||
                    body != kDeliveryKeep) {
                    continue;
                }
                for (const char *ext : {".pack", ".rev", ".keep"}) {
                    if (::unlink((base + ext).c_str()) != 0 && errno != ENOENT) {
                        error = go_path_error("remove", base + ext, errno);
                        return false;
                    }
                }
            }
        }
        const std::string objects = join_path(repo, "objects");
        if (std::filesystem::is_directory(objects, ec)) {
            for (const auto &sub : std::filesystem::directory_iterator(objects, ec)) {
                if (!sub.is_directory(ec)) {
                    continue;
                }
                for (const auto &entry : std::filesystem::directory_iterator(sub.path(), ec)) {
                    const std::string name = entry.path().filename().string();
                    if (!name.starts_with('.') || !ws::atomic_temp_name(name)) {
                        continue;
                    }
                    if (::unlink(entry.path().c_str()) != 0 && errno != ENOENT) {
                        error = go_path_error("remove", entry.path().string(), errno);
                        return false;
                    }
                }
            }
        }
        return true;
    }

    bool deliver_client_pack(const FolderRecord &folder, const std::string &view, const std::string &request,
                             int pack_fd, const std::vector<std::string> &tips, std::string &error) {
        const std::string repo = ws::shadow_repo(folder);
        if (auto ensured = ws::ensure_shadow_repo(folder); !ensured) {
            error = agent_io_text(ensured.error());
            return false;
        }
        auto lock = ws::lock_objects(repo);
        if (!lock) {
            error = agent_io_text(lock.error());
            return false;
        }
        if (!sweep_delivery_leftovers(repo, error)) {
            return false;
        }
        if (::lseek(pack_fd, 0, SEEK_SET) < 0 && errno != ESPIPE) {
            error = go_path_error("seek", "client-fd-3", errno);
            return false;
        }
        const std::uint64_t limit = static_cast<std::uint64_t>(std::max<int64_t>(folder.max_upper_bytes, 1));
        const std::uint64_t held = agent_dir_bytes(repo);
        const std::string tmp_obj = join_path(repo, "incoming-" + request);
        struct Cleanup {
            std::string path;
            Cleanup() = default;
            explicit Cleanup(std::string p) : path(std::move(p)) {}
            Cleanup(const Cleanup &) = delete;
            Cleanup &operator=(const Cleanup &) = delete;
            Cleanup(Cleanup &&other) noexcept : path(std::move(other.path)) { other.path.clear(); }
            Cleanup &operator=(Cleanup &&other) noexcept {
                if (this != &other) {
                    remove();
                    path = std::move(other.path);
                    other.path.clear();
                }
                return *this;
            }
            void remove() {
                if (!path.empty()) {
                    std::error_code ec;
                    std::filesystem::remove_all(path, ec);
                }
            }
            ~Cleanup() { remove(); }
        };
        static_assert(!std::is_copy_constructible_v<Cleanup>);
        static_assert(!std::is_copy_assignable_v<Cleanup>);
        Cleanup cleanup{tmp_obj};
        const std::string pack_dir = join_path(tmp_obj, "pack");
        {
            std::error_code ec;
            std::filesystem::create_directories(pack_dir, ec);
            if (ec) {
                error = "mkdir " + pack_dir + ": " + ec.message();
                return false;
            }
            ::chmod(tmp_obj.c_str(), 0700);
            ::chmod(pack_dir.c_str(), 0700);
        }
        const std::string tmp = join_path(pack_dir, "incoming.pack");
        const std::string tmp_base = tmp.substr(0, tmp.size() - 5);
        const int file = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (file < 0) {
            error = go_path_error("open", tmp, errno);
            return false;
        }
        const std::uint64_t want = limit == UINT64_MAX ? limit : limit + 1;
        std::uint64_t received = 0;
        std::string receive_error;
        char buf[65536];
        while (received < want) {
            const std::size_t ask = static_cast<std::size_t>(std::min<std::uint64_t>(sizeof buf, want - received));
            const ssize_t got = ::read(pack_fd, buf, ask);
            if (got < 0) {
                if (errno == EINTR) continue;
                receive_error = go_path_error("read", "client-fd-3", errno);
                break;
            }
            if (got == 0) break;
            std::size_t off = 0;
            while (off < static_cast<std::size_t>(got)) {
                const ssize_t wrote = ::write(file, buf + off, static_cast<std::size_t>(got) - off);
                if (wrote < 0) {
                    if (errno == EINTR) continue;
                    receive_error = go_path_error("write", tmp, errno);
                    break;
                }
                off += static_cast<std::size_t>(wrote);
            }
            if (!receive_error.empty()) break;
            received += static_cast<std::uint64_t>(got);
        }
        if (::close(file) != 0 && receive_error.empty()) {
            receive_error = go_path_error("close", tmp, errno);
        }
        if (!receive_error.empty()) {
            error = "receive the pack into " + tmp + ": " + receive_error;
            return false;
        }
        const auto refuse = [&](std::uint64_t added, bool whole) {
            const std::string got = whole
                                        ? std::to_string(added) + " bytes the shadow does not have yet (of a " +
                                              std::to_string(received) + "-byte pack)"
                                        : "a pack of more than " + std::to_string(received - 1) +
                                              " bytes, larger than the whole cap (the rest was not read)";
            error = "refused by the shadow repository's cap: " + repo + " holds " + std::to_string(held) +
                    " bytes, this delivery brings " + got + ", the cap is " + std::to_string(limit) +
                    " bytes (the folder's max_upper_bytes); nothing of it was kept";
            daemon_record(Level::Warn, "agent channel: delivered pack refused by the shadow repository's cap",
                          {Attr::str("folder", folder.id), Attr::str("request", request),
                           Attr::integer("owner_uid", folder.owner_uid), Attr::str("repo", repo),
                           Attr::uinteger("held_bytes", held), Attr::uinteger("new_bytes", added),
                           Attr::integer("received_bytes", static_cast<int64_t>(received)),
                           Attr::boolean("whole", whole), Attr::uinteger("cap", limit)});
            return false;
        };
        if (received > limit) {
            return refuse(received, false);
        }
        bool empty = false;
        if (!empty_pack_file(tmp, empty, error)) {
            return false;
        }
        std::uint64_t added = 0;
        if (!empty) {
            ws::GitRan indexed = service_git_capture(folder, view,
                                                     {"index-pack", "--strict", "-o", tmp_base + ".idx", tmp}, "");
            if (indexed.code != 0) {
                error = "git index-pack --strict: " + agent_exit_text(indexed.code) + ": " + trim_space(indexed.err);
                return false;
            }
            const std::vector<std::string> fields = fields_of_text(indexed.out);
            if (fields.empty() || !agent_oid(fields.back())) {
                error = "git index-pack --strict printed no pack name: " + go_quote(indexed.out);
                return false;
            }
            std::vector<std::string> fresh;
            std::size_t total = 0;
            if (!shadow_missing_objects(folder, repo, tmp_base + ".idx", fresh, total, error)) {
                return false;
            }
            if (!fresh.empty()) {
                std::string name = fields.back();
                std::string src = tmp_base;
                added = agent_dir_bytes(pack_dir);
                if (fresh.size() < total) {
                    if (::rename(tmp.c_str(), join_path(pack_dir, "pack-in.pack").c_str()) != 0) {
                        error = "rename " + tmp + " " + join_path(pack_dir, "pack-in.pack") + ": " + go_errno_text(errno);
                        return false;
                    }
                    for (const char *ext : {".idx", ".rev"}) {
                        if (agent_file_exists(tmp_base + ext)) {
                            const std::string to = join_path(pack_dir, "pack-in" + std::string(ext));
                            if (::rename((tmp_base + ext).c_str(), to.c_str()) != 0) {
                                error = "rename " + tmp_base + ext + " " + to + ": " + go_errno_text(errno);
                                return false;
                            }
                        }
                    }
                    const std::string out = join_path(tmp_obj, "out");
                    std::error_code ec;
                    std::filesystem::create_directories(out, ec);
                    ::chmod(out.c_str(), 0700);
                    if (ec) {
                        error = "mkdir " + out + ": " + ec.message();
                        return false;
                    }
                    std::string input;
                    for (const std::string &oid : fresh) input += oid + "\n";
                    ws::GitRan packed = service_git_capture(
                        folder, repo, {"pack-objects", "-q", join_path(out, "pack")}, input,
                        {{"GIT_OBJECT_DIRECTORY", tmp_obj}, {"GIT_ALTERNATE_OBJECT_DIRECTORIES", ""}});
                    if (packed.code != 0) {
                        error = "git pack-objects of " + std::to_string(fresh.size()) + " new objects: " +
                                agent_exit_text(packed.code) + ": " + trim_space(packed.err);
                        return false;
                    }
                    name = trim_space(packed.out);
                    if (!agent_oid(name)) {
                        error = "git pack-objects printed no pack name: " + go_quote(packed.out);
                        return false;
                    }
                    added = agent_dir_bytes(out);
                    src = join_path(out, "pack-" + name);
                }
                if (held + added > limit) {
                    return refuse(added, true);
                }
                const std::string dst = join_path(join_path(repo, "objects"), "pack");
                {
                    std::error_code ec;
                    std::filesystem::create_directories(dst, ec);
                    ::chmod(dst.c_str(), 0700);
                    if (ec) {
                        error = "mkdir " + dst + ": " + ec.message();
                        return false;
                    }
                }
                const std::string base = join_path(dst, "pack-" + name);
                if (!agent_file_exists(base + ".idx")) {
                    if (!agent_write_file(base + ".keep", kDeliveryKeep, 0600, error)) {
                        return false;
                    }
                    for (const char *ext : {".pack", ".rev", ".idx"}) {
                        if (agent_file_exists(src + ext)) {
                            if (::rename((src + ext).c_str(), (base + ext).c_str()) != 0) {
                                error = "rename " + src + ext + " " + base + ext + ": " + go_errno_text(errno);
                                return false;
                            }
                        }
                    }
                }
            }
            const ws::sysx::Realtime now = ws::sysx::realtime_clock();
            if (!agent_write_file(join_path(repo, kDeliveredMarker),
                                  ws::rfc3339_nano(now.sec, now.nsec) + "\n", 0600, error)) {
                return false;
            }
        }
        daemon_record(Level::Info, "agent channel: pack delivered",
                      {Attr::str("folder", folder.id), Attr::str("request", request),
                       Attr::integer("bytes", static_cast<int64_t>(received)), Attr::uinteger("new_bytes", added),
                       Attr::boolean("empty", empty), Attr::uinteger("shadow_bytes", agent_dir_bytes(repo)),
                       Attr::uinteger("cap", limit)});
        const std::vector<std::string> held2 = held_commits_service(folder, view, tips);
        if (auto wrote = ws::write_folder_head(folder, held2); !wrote) {
            error = agent_io_text(wrote.error());
            return false;
        }
        return true;
    }

    void delivered_to_waiting(const FolderRecord &folder) {
        if (folder.git && folder.git->waiting_rechain) {
            const std::string base = folder.git->waiting_rechain->base;
            std::string self;
            {
                char buf[4096];
                const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
                if (n > 0) self.assign(buf, static_cast<std::size_t>(n));
            }
            if (!self.empty()) {
                auto spawned = sysx::spawn_piped_session(
                    self, {"folder", "-config", config_.path, "-op", "rechain", "-id", folder.id, "-base", base}, {},
                    "", true);
                std::string out;
                std::string failed;
                if (!spawned) {
                    failed = "fork/exec " + self + ": " + go_errno_text(spawned.error());
                } else {
                    spawned->stdin_write.reset();
                    if (auto bytes = ovl::sys::stdfs::read_to_end(spawned->stdout_read.as_raw_fd()); bytes) {
                        out.assign(reinterpret_cast<const char *>(bytes->data()), bytes->size());
                    }
                    spawned->stdout_read.reset();
                    spawned->stderr_read.reset();
                    int status = 0;
                    while (::waitpid(static_cast<pid_t>(spawned->pid), &status, 0) < 0 && errno == EINTR) {
                    }
                    failed = wait_status(status) == 0 ? std::string() : agent_exit_text(wait_status(status));
                }
                if (!failed.empty()) {
                    const std::string trimmed = trim_space(out);
                    const std::string clipped =
                        trimmed.size() > 2000 ? trimmed.substr(trimmed.size() - 2000) : trimmed;
                    daemon_record(Level::Warn,
                                  "folder: the deferred rechain failed inside the request; it stays deferred",
                                  {Attr::str("folder", folder.id), Attr::str("base", base),
                                   Attr::str("error", failed), Attr::str("output", clipped)});
                } else {
                    daemon_record(Level::Info, "folder: the deferred rechain was performed inside the request",
                                  {Attr::str("folder", folder.id), Attr::str("base", base)});
                }
            }
        }
        // Go deliveredToWaiting (folder_agent.go:1150-1152): the delivered
        // marker moved the folder's stamp, so the pass retries the shadow.
        if (folder.git && folder.git->waiting && folder_pass_ != nullptr) {
            folder_pass_->kick();
        }
    }

    bool translate(const std::string &id, const FolderRecord &folder, const std::string &request_id,
                   const Request &request, int client_pack_fd, std::vector<std::string> &translated,
                   bool &delivery_only, std::string &error) {
        const auto refuse = [&](const std::string &why) {
            error = agent_refusal_text(id, why);
            return false;
        };
        if (request.argv.empty()) {
            return refuse("empty request");
        }
        const std::string op = request.argv[0];
        const std::vector<std::string> args(request.argv.begin() + 1, request.argv.end());
        static const std::vector<std::string> kAllowed{"status", "ls", "explain", "undelete", "sync"};
        if (std::find(kAllowed.begin(), kAllowed.end(), op) == kAllowed.end()) {
            return refuse(go_quote(clip_client(op)) +
                          " is not allowed (allowed: status ls explain undelete sync); the control socket is not "
                          "reachable from a folder");
        }
        auto kind = ws::overlay_agent_git_request(folder, op);
        if (!kind) {
            error = kind.error().text.empty() ? kind.error().to_string() : kind.error().text;
            return false;
        }
        const bool agent_git = folder.kind.empty() || folder.kind == "git";
        if (agent_git && (!folder.git || folder.git->repo.empty())) {
            return refuse("the folder has no repository of its own");
        }
        if (request.tips.size() > 1024) {
            return refuse(op + ": " + std::to_string(request.tips.size()) + " tips, at most 1024");
        }
        for (const std::string &tip : request.tips) {
            if (!agent_oid(tip)) {
                return refuse(op + ": tip " + go_quote(clip_client(tip)) + " is not a full commit id");
            }
        }
        if (!agent_needs_pack(request.argv)) {
            if (client_pack_fd >= 0 || !request.tips.empty()) {
                return refuse(op + " carries no pack and no tips");
            }
            if (op == "status") {
                if (!args.empty()) {
                    return refuse("status takes no arguments");
                }
                translated = {"folder", "-op", "status", "-id", folder.id};
                return true;
            }
            if (op == "ls") {
                if (args.size() > 1 || (args.size() == 1 && args[0] != "-json")) {
                    return refuse("ls takes only -json");
                }
                translated = {"folder", "-op", "ls", "-id", folder.id};
                translated.insert(translated.end(), args.begin(), args.end());
                return true;
            }
            if (op == "undelete") {
                const std::string why = folder_paths(args);
                if (!why.empty()) {
                    return refuse("undelete: " + why);
                }
                translated = {"folder", "-op", "undelete", "-id", folder.id};
                translated.insert(translated.end(), args.begin(), args.end());
                return true;
            }
            return refuse(op + " is not ported to the C++ daemon yet");
        }
        // Pack-bearing requests (explain, sync): a git view of the folder's
        // repository of its own (service-owned, outside every sandbox), the
        // client's pack imported into the shadow repository, then the request.
        std::string ignored;
        if (!sweep_dead_request_views(folder, ignored)) {
            return refuse(op + ": sweep the git views of killed requests: " + ignored);
        }
        const std::string view_root = std::filesystem::path(ws::git_view_path(folder)).parent_path().string();
        const std::string view = join_path(
            view_root, folder.id + ".request-" + std::to_string(sysx::get_pid()) + "-" + new_request_id() + ".git");
        struct ViewCleanup {
            std::string path;
            ViewCleanup() = default;
            explicit ViewCleanup(std::string p) : path(std::move(p)) {}
            ViewCleanup(const ViewCleanup &) = delete;
            ViewCleanup &operator=(const ViewCleanup &) = delete;
            ViewCleanup(ViewCleanup &&other) noexcept : path(std::move(other.path)) { other.path.clear(); }
            ViewCleanup &operator=(ViewCleanup &&other) noexcept {
                if (this != &other) {
                    remove();
                    path = std::move(other.path);
                    other.path.clear();
                }
                return *this;
            }
            void remove() {
                if (!path.empty()) {
                    std::error_code ec;
                    std::filesystem::remove_all(path, ec);
                }
            }
            ~ViewCleanup() { remove(); }
        };
        static_assert(!std::is_copy_constructible_v<ViewCleanup>);
        static_assert(!std::is_copy_assignable_v<ViewCleanup>);
        ViewCleanup view_cleanup{view};
        if (auto built = ws::build_folder_git_view_at(folder, view); !built) {
            return refuse(op + ": build the request's git view: " + agent_io_text(built.error()));
        }
        if (client_pack_fd < 0) {
            return refuse(op + ": no pack on descriptor 3 (`agent " + op + "` makes it inside the sandbox)");
        }
        std::string pack_error;
        if (!deliver_client_pack(folder, view, request_id, client_pack_fd, request.tips, pack_error)) {
            return refuse(op + ": the client's pack: " + pack_error);
        }
        delivered_to_waiting(folder);
        const auto in_repo = [&](const std::string &oid) {
            if (!agent_oid(oid)) {
                return refuse(op + ": " + go_quote(clip_client(oid)) + " is not a full commit id");
            }
            ws::GitRan check = service_git_capture(folder, view, {"cat-file", "-e", oid + "^{commit}"}, "");
            if (check.code != 0) {
                return refuse(op + ": commit " + oid + " is not in this folder's repository");
            }
            return true;
        };
        if (op == "sync") {
            if (!args.empty()) {
                return refuse("sync takes no arguments");
            }
            delivery_only = true;
            translated.clear();
            return true;
        }
        if (op == "explain") {
            if (args.size() != 1) {
                return refuse("explain takes one key");
            }
            const std::string &key = args[0];
            const bool is_request_id = [&] {
                if (key.size() != 12) return false;
                for (const char c : key) {
                    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
                }
                return true;
            }();
            if (agent_oid(key)) {
                if (!in_repo(key)) {
                    return false;
                }
            } else if (is_request_id) {
                if (!agent_request_known(folder, key)) {
                    return refuse("explain: request " + key + " did not come through this folder's channel");
                }
            } else {
                return refuse("explain: a commit of this folder's repository or a request of this channel, not " +
                              go_quote(clip_client(key)));
            }
            translated = {"explain", key};
            return true;
        }
        return refuse(go_quote(op) + " is not allowed");
    }

    bool record_request(const std::string &id, const std::string &request, std::string &error) {
        const std::string path = join_path(folder_state_dir(layout_), id + ".requests");
        const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0) {
            error = go_path_error("open", path, errno);
            return false;
        }
        const std::string line = request + "\n";
        std::size_t off = 0;
        while (off < line.size()) {
            const ssize_t n = ::write(fd, line.data() + off, line.size() - off);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                error = go_path_error("write", path, errno);
                ::close(fd);
                return false;
            }
            off += static_cast<std::size_t>(n);
        }
        ::close(fd);
        return true;
    }

    void run_forwarded(const std::string &id, const Peer &peer, const std::string &request_id, const RequestLog &log,
                       const std::vector<std::string> &argv, bool quiet, std::vector<int> files,
                       Admission::Hold unread, int conn, const std::function<void(Reply)> &reply) {
        // Go's runRequest releases the unread hold here, after agentTranslate
        // held it through the whole translation and pack delivery (defer
        // unread in folder_agent.go:229).
        unread.release();
        Admission::Hold slot = admission_.admit(peer.uid, argv.empty() ? false : read_only_command(argv[0]));
        if (!slot.why.empty()) {
            log.warn("client request refused", {Attr::argv("argv", argv), Attr::str("reason", slot.why)});
            close_fds(files);
            reply(Reply{kExitTempfail, slot.why, {}, {}});
            return;
        }
        Request forwarded;
        forwarded.argv = argv;
        forwarded.quiet = quiet;
        Spawned child = spawn_request(options_, peer, request_id, forwarded, files, kStubExit);
        close_fds(files);
        if (child.pid < 0) {
            log.error("client request failed to start", {Attr::argv("argv", argv), Attr::str("error", child.error)});
            slot.release();
            reply(Reply{kExitFailure, child.error, {}, {}});
            return;
        }
        log.info("client request started",
                 {Attr::argv("argv", argv), Attr::integer("child", child.pid)});
        std::atomic<bool> replied{false};
        std::atomic<bool> client_hung{false};
        std::thread watcher([&] {
            char byte = 0;
            ssize_t n = 0;
            // daemon.go:1180-1189 (conn.Read in a loop until error): the
            // client sends nothing after its request, so any byte is discarded
            // and the loop goes on until the read fails. Stopping at the first
            // byte would miss a hang-up that follows a trailing byte.
            do {
                do {
                    n = ::read(conn, &byte, 1);
                } while (n < 0 && errno == EINTR);
            } while (n > 0);
            if (n <= 0 && !replied.load()) {
                log.warn("client hung up; terminating its command",
                         {Attr::str("event", "client_gone"), Attr::argv("argv", argv),
                          Attr::integer("child", child.pid)});
                client_hung.store(true);
                // Go's terminate (daemon.go:1517-1533): SIGTERM to the
                // supervisor, then wait for it to exit; only one that does
                // not finish within cleanup_timeout_seconds + 5s is killed.
                // SIGKILLing a supervisor that is exiting on its own turns
                // its record into supervisor_signal "Killed" where Go
                // records "".
                signal_group(child.pid, SIGTERM);
                const auto terminate_limit = std::chrono::steady_clock::now() +
                                             std::chrono::seconds(options_.cleanup_timeout_seconds + 5);
                const auto running = [&] {
                    const char state = proc_state(child.pid);
                    return state != 0 && state != 'Z' && state != 'X';
                };
                while (running() && std::chrono::steady_clock::now() < terminate_limit) {
                    pollfd unused{};
                    unused.fd = -1;
                    ::poll(&unused, 0, 50);
                }
                if (running()) {
                    log.error("request supervisor did not finish; killing it",
                              {Attr::integer("supervisor", child.pid)});
                    signal_group(child.pid, SIGKILL);
                }
            }
        });
        char report[16]{};
        ssize_t report_size = -1;
        if (const int report_fd = child.release_report_fd(); report_fd >= 0) {
            do {
                report_size = ::read(report_fd, report, sizeof report);
            } while (report_size < 0 && errno == EINTR);
            ::close(report_fd);
        }
        int code = kExitFailure;
        if (report_size > 0) {
            (void)parse_supervisor_report(std::string_view(report, static_cast<size_t>(report_size)), code);
        }
        int status = 0;
        const bool exited = await_supervisor(options_, child.pid, status);
        std::string supervisor_signal;
        if (exited) {
            untrack_child(child.pid);
            code = wait_status(status);
            if (WIFSIGNALED(status)) {
                supervisor_signal = ::strsignal(WTERMSIG(status));
            }
        } else {
            // Go's daemon.go:1345 sets code = 128 + SIGKILL on a client
            // hangup; an exited supervisor's own status is what replaces it
            // (daemon.go:1353-1361), so an abandoned one keeps 137.
            if (client_hung.load()) {
                code = 128 + SIGKILL;
            }
            log.warn("request supervisor has not exited; answering the client without it (a leftover stuck in the kernel?)",
                     {Attr::argv("argv", argv), Attr::integer("child", child.pid), Attr::integer("exit", code),
                      Attr::integer("bound_s", options_.request_timeout_seconds)});
            reap_supervisor_later(child.pid);
        }
        log.info("client request finished",
                 {Attr::argv("argv", argv), Attr::integer("exit", code),
                  Attr::str("supervisor_signal", supervisor_signal)});
        replied.store(true);
        slot.release();
        reply(Reply{code, {}, {}, {}});
        if (sink_ != nullptr) {
            sink_->request_flush();
        }
        if (reaper_ != nullptr) {
            reaper_->trigger();
        }
        ::shutdown(conn, SHUT_RDWR);
        if (watcher.joinable()) {
            watcher.join();
        }
        (void)id;
    }

    void agent_handle(const std::string &id, int conn) {
        const std::string request_id = new_request_id();
        const std::string argv_id = sink_ != nullptr ? sink_->request_argv_id() : std::string();
        const std::optional<Peer> cred = peer_cred(conn);
        std::vector<Attr> carrier;
        carrier.emplace_back(Attr::str("agent_channel", id));
        carrier.emplace_back(Attr::str("request", request_id));
        carrier.emplace_back(Attr::integer("daemon_pid", sysx::get_pid()));
        std::string cmdline;
        if (cred) {
            cmdline = peer_cmdline(cred->pid);
            carrier.emplace_back(Attr::integer("peer_uid", static_cast<int64_t>(cred->uid)));
            carrier.emplace_back(Attr::integer("peer_pid", cred->pid));
            carrier.emplace_back(Attr::str("peer_cmdline", cmdline));
        }
        RequestLog log(std::move(carrier), sink_, argv_id);
        Request req;
        bool request_parsed = false;
        std::optional<FolderRecord> folder;
        auto reply = [&](Reply r) {
            r.request = request_id;
            if (folder) {
                r.folder_head = folder_head_of(*folder);
            }
            if (!r.error.empty()) {
                if (!request_parsed && sink_ != nullptr) {
                    sink_->request_command_line("argv", {}, new_short_id(), argv_id, true);
                }
                log.warn("agent request refused",
                         {Attr::argv("argv", req.argv), Attr::integer("exit", r.exit_code),
                          Attr::str("error", r.error)});
            }
            (void)write_reply(conn, r, options_.request_timeout_seconds);
        };
        if (!cred) {
            reply(Reply{kExitUsage, agent_refusal_text(id, "no peer credentials"), {}, {}});
            return;
        }
        auto record = ws::load_folder(layout_, id);
        if (!record) {
            const std::string why = record.error().text.empty() ? record.error().to_string() : record.error().text;
            reply(Reply{kExitUsage, agent_refusal_text(id, why), {}, {}});
            return;
        }
        if (static_cast<int64_t>(cred->uid) != record->owner_uid) {
            reply(Reply{kExitUsage,
                        agent_refusal_text(id, "peer uid " + std::to_string(cred->uid) +
                                                   " is not the folder's owner (uid " +
                                                   std::to_string(record->owner_uid) + ")"),
                        {}, {}});
            return;
        }
        folder = *record;
        Admission::Hold unread = admission_.connect(cred->uid);
        if (!unread.why.empty()) {
            reply(Reply{kExitTempfail, agent_refusal_text(id, unread.why), {}, {}});
            return;
        }
        set_timeout(conn, SO_RCVTIMEO, options_.request_timeout_seconds);
        ReadResult read = read_request(conn, agent_socket_path(*folder), options_.request_timeout_seconds);
        set_timeout(conn, SO_RCVTIMEO, 0);
        req = read.request;
        request_parsed = read.parsed;
        std::vector<int> files = std::move(read.fds);
        if (!read.ok) {
            close_fds(files);
            reply(Reply{kExitUsage, agent_refusal_text(id, read.error), {}, {}});
            return;
        }
        const int want_files = agent_needs_pack(req.argv) ? 4 : 3;
        if (static_cast<int>(files.size()) != want_files) {
            std::string what = "stdin, stdout and stderr";
            if (want_files == 4) {
                what += " and the commit's pack";
            }
            // close_fds empties the vector; the refusal names what arrived.
            const std::size_t got = files.size();
            close_fds(files);
            reply(Reply{kExitUsage,
                        agent_refusal_text(id, "this request takes " + std::to_string(want_files) +
                                                   " descriptors (" + what + "), got " +
                                                   std::to_string(got)),
                        {}, {}});
            return;
        }
        const int client_pack = want_files == 4 ? files[3] : -1;
        std::vector<std::string> translated;
        bool delivery_only = false;
        std::string translate_error;
        if (!translate(id, *folder, request_id, req, client_pack, translated, delivery_only, translate_error)) {
            close_fds(files);
            reply(Reply{kExitUsage, translate_error, {}, {}});
            return;
        }
        if (delivery_only) {
            log.info("agent request forwarded",
                     {Attr::argv("argv", req.argv), Attr::json("forwarded", "null"),
                      Attr::boolean("pack", client_pack >= 0)});
            close_fds(files);
            reply(Reply{0, {}, {}, {}});
            return;
        }
        if (client_pack >= 0) {
            if (files.size() > 3) {
                ::close(files[3]);
                files.resize(3);
            }
        }
        if (const std::string why = check_request(translated, static_cast<int>(files.size()) - 3); !why.empty()) {
            close_fds(files);
            reply(Reply{kExitUsage, agent_refusal_text(id, "the translated request is invalid: " + why), {}, {}});
            return;
        }
        std::string record_error;
        if (!record_request(id, request_id, record_error)) {
            close_fds(files);
            reply(Reply{kExitFailure, agent_refusal_text(id, "record the request: " + record_error), {}, {}});
            return;
        }
        log.info("agent request forwarded",
                 {Attr::argv("argv", req.argv), Attr::argv("forwarded", translated),
                  Attr::boolean("pack", client_pack >= 0)});
        run_forwarded(id, *cred, request_id, log, translated, req.quiet, std::move(files), std::move(unread), conn,
                      reply);
    }

    const ServerOptions &options_;
    const commands::EngineConfig config_;
    const Layout layout_;
    Admission &admission_;
    RequestAudit *sink_;
    SnapshotReaper *reaper_;
    FolderPass *folder_pass_;
    std::mutex mu_;
    bool closing_ = false;
    std::mutex sync_mu_;
    std::mutex sync_wait_mu_;
    std::condition_variable sync_cv_;
    bool sync_stop_ = false;
    std::thread sync_thread_;
    std::map<std::string, std::shared_ptr<AgentListener>> open_;
    std::vector<std::shared_ptr<AgentListener>> all_listeners_;
    int active_workers_ = 0;
    std::set<std::shared_ptr<std::atomic<int>>> active_fds_;
    std::condition_variable workers_cv_;
};

int listen_socket(const std::string &path, std::string &error) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        error = "control: socket: " + go_errno_text(errno);
        return -1;
    }
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) {
        error = "control: socket path is longer than sockaddr_un.sun_path";
        ::close(fd);
        return -1;
    }
    std::memcpy(addr.sun_path, path.data(), path.size());
    ::unlink(path.c_str());
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        error = "control: bind " + path + ": " + go_errno_text(errno);
        ::close(fd);
        return -1;
    }
    if (::fchmod(fd, 0660) != 0 || ::chmod(path.c_str(), 0660) != 0) {
        error = "control: chmod " + path + ": " + go_errno_text(errno);
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }
    if (::listen(fd, 128) != 0) {
        error = "control: listen " + path + ": " + go_errno_text(errno);
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }
    return fd;
}

} // namespace

int stub_main(int argc, char **argv) {
    if (argc < 2) {
        return 2;
    }
    const std::string mode = argv[1];
    if (mode == "--request-stub-hold") {
        ::signal(SIGTERM, SIG_IGN);
        const char ready[] = "ready\n";
        const ssize_t n = ::write(STDERR_FILENO, ready, sizeof ready - 1);
        (void)n;
        for (;;) {
            ::pause();
        }
    }
    if (mode != "--request-stub") {
        return 2;
    }
    if (argc >= 3 && std::string(argv[2]) == "sweep") {
        return commands::dispatch_main(argc - 1, argv + 1);
    }
    int extras = 0;
    for (int fd = 3;; ++fd) {
        if (::fcntl(fd, F_GETFD) < 0) {
            break;
        }
        ++extras;
    }
    // --stub-exit=N: the code the request's child exits with once its command
    // has run. The server always passes kStubExit (0, what a command that
    // succeeded exits with); a test build accepts another value so the record
    // of a failed request ("client request finished" with its exit) can be
    // compared with a daemon whose command fails.
    int stub_exit = 0;
    std::vector<std::string> args;
    const int first = argc > 1 && std::string_view(argv[1]).rfind("--stub-exit=", 0) == 0 ? 1 : 2;
    for (int i = first; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg.rfind("--stub-exit=", 0) == 0) {
#ifdef WS_TESTHOOKS
            stub_exit = std::atoi(std::string(arg.substr(std::strlen("--stub-exit="))).c_str());
#endif
            continue;
        }
        args.emplace_back(arg);
    }
    const bool quiet = sysx::get_env(kRequestQuietEnv) == "1";
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("uid", json::Value::string(sysx::get_env(kPeerUidEnv)));
    fields.emplace_back("pid", json::Value::string(sysx::get_env(kPeerPidEnv)));
    fields.emplace_back("quiet", json::Value::boolean(quiet));
    fields.emplace_back("request", json::Value::string(sysx::get_env(kRequestEnv)));
    fields.emplace_back("daemon", json::Value::string(sysx::get_env(kDaemonPidEnv)));
    fields.emplace_back("extras", json::Value::integer(extras));
    fields.emplace_back("argv", json::Value::strings(args));
    const std::string line = json::Value::object(std::move(fields)).dump() + "\n";
    const ssize_t n = ::write(STDOUT_FILENO, line.data(), line.size());
    (void)n;
    return stub_exit;
}

int serve(const ServerOptions &options) {
    if (options.socket_path.empty() || options.socket_path.front() != '/') {
        std::fprintf(stderr, "control: refusing a socket path that is not absolute: %s\n", options.socket_path.c_str());
        return 2;
    }
    ovl::sys::ignore_sigpipe();
    int pipes[2] = {-1, -1};
    int starter_stop[2] = {-1, -1};
    if (::pipe2(pipes, O_CLOEXEC | O_NONBLOCK) != 0 ||
        ::pipe2(starter_stop, O_CLOEXEC | O_NONBLOCK) != 0) {
        const int err = errno;
        if (pipes[0] >= 0) ::close(pipes[0]);
        if (pipes[1] >= 0) ::close(pipes[1]);
        if (starter_stop[0] >= 0) ::close(starter_stop[0]);
        if (starter_stop[1] >= 0) ::close(starter_stop[1]);
        std::fprintf(stderr, "control: pipe: %s\n", go_errno_text(err).c_str());
        return 1;
    }
    g_stop_pipe.store(pipes[1], std::memory_order_release);
    const std::string daemon_invocation = new_short_id();
    set_daemon_log_identity(daemon_invocation, sysx::get_pid());
    {
        // Go's os.Executable: the executable restores are started under
        // (restorer.self, set by daemon.go startAttempt).
        char self_buf[4096];
        const ssize_t n = ::readlink("/proc/self/exe", self_buf, sizeof self_buf - 1);
        if (n > 0) {
            commands::set_restore_self(std::string_view(self_buf, static_cast<std::size_t>(n)));
        }
    }
    struct ClearDaemonLogIdentity {
        ~ClearDaemonLogIdentity() { clear_daemon_log_identity(); }
    } clear_daemon_log_identity;
    struct sigaction action {};
    action.sa_handler = on_stop_signal;
    ::sigaction(SIGTERM, &action, nullptr);
    ::sigaction(SIGINT, &action, nullptr);
    ::sigaction(SIGHUP, &action, nullptr);
    ::sigaction(SIGUSR2, &action, nullptr);
    sigset_t start_signals {};
    sigemptyset(&start_signals);
    sigaddset(&start_signals, SIGTERM);
    sigaddset(&start_signals, SIGINT);
    ::sigprocmask(SIG_UNBLOCK, &start_signals, nullptr);

    // A successor gets the predecessor's descriptors before any open or bind.
    // take_inherited also removes the marker, so request children cannot inherit
    // a false handover state (daemon.go:281-295, handover.go:70-108).
    auto inherited = handover::take_inherited();
    if (!inherited) {
        std::fprintf(stderr, "%s\n", inherited.error().c_str());
        return 1;
    }
    const bool successor = inherited->has_value();
    // daemon.go:290-296. The lock is taken before listen_socket unlinks a stale
    // path, so a second process cannot remove the live socket and then fail.
    // Held until this function returns (Go defers lock.Close); O_CLOEXEC so a
    // request child does not keep the lock after exec.
    const std::string lock_path = options.socket_path + ".lock";
    struct LockHold {
        int fd = -1;
        LockHold() = default;
        explicit LockHold(int raw) : fd(raw) {}
        LockHold(const LockHold &) = delete;
        LockHold &operator=(const LockHold &) = delete;
        LockHold(LockHold &&other) noexcept : fd(other.fd) { other.fd = -1; }
        LockHold &operator=(LockHold &&other) noexcept {
            if (this != &other) {
                if (fd >= 0) {
                    ::close(fd);
                }
                fd = other.fd;
                other.fd = -1;
            }
            return *this;
        }
        ~LockHold() {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    };
    static_assert(!std::is_copy_constructible_v<LockHold>);
    static_assert(std::is_move_constructible_v<LockHold>);
    LockHold instance_lock;
    std::optional<ws::SnapListener> inherited_plugin;
    ovl::sys::UniqueFd inherited_ready;
    int inherited_listen = -1;
    if (successor) {
        handover::Inherited adopted = std::move(**inherited);
        inherited_listen = adopted.control;
        instance_lock.fd = adopted.control_lock;
        inherited_plugin.emplace();
        inherited_plugin->socket.reset(adopted.plugin);
        inherited_plugin->lock.reset(adopted.plugin_lock);
        const int inherited_ready_fd = adopted.ready;
        adopted.control = adopted.control_lock = adopted.plugin = adopted.plugin_lock = adopted.ready = -1;
        // fd 7 is below the ordinary client range and accept4 may reuse it
        // before startup reports readiness. Move this owner before the control
        // loop can admit a client, then close the inherited number exactly once.
        const int ready_copy = ::fcntl(inherited_ready_fd, F_DUPFD_CLOEXEC, handover::kReadyFd + 1);
        if (ready_copy < 0) {
            const int saved = errno;
            ::close(inherited_ready_fd);
            std::fprintf(stderr, "daemon: handover: duplicate readiness descriptor: %s\n", go_errno_text(saved).c_str());
            return 1;
        }
        ::close(inherited_ready_fd);
        inherited_ready.reset(ready_copy);
    } else {
        instance_lock.fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (instance_lock.fd < 0) {
            // os.OpenFile's PathError: "open <path>: <errno>".
            std::fprintf(stderr, "daemon: open control lock: open %s: %s\n", lock_path.c_str(), go_errno_text(errno).c_str());
            return 1;
        }
    }
    if (::flock(instance_lock.fd, LOCK_EX | LOCK_NB) != 0) {
        const ws::Holders held = ws::lock_holders(instance_lock.fd);
        const std::string pids = !held.why.empty() ? held.why : (held.pids.empty() ? "none-visible" : held.pids);
        std::fprintf(stderr, "daemon: another daemon holds %s (pids %s): %s\n", lock_path.c_str(), pids.c_str(),
                     go_errno_text(errno).c_str());
        return 1;
    }

    // Go's daemon loads the document before it creates its control listener.
    // Any loader refusal is one stderr slog record and exit 1, so no socket is
    // ever bound for a configuration validate rejects. A document rewritten
    // after this successful start is still loaded by each request child.
    std::optional<ws::commands::EngineConfig> serving_config;
    if (!options.config_path.empty()) {
        auto cfg = commands::load_serving_config(options.config_path);
        if (!cfg || !cfg->error.empty()) {
            std::fputs(commands::config_refusal_text(cfg ? cfg->error : cfg.error()).c_str(), stderr);
            return 1;
        }
        serving_config = std::move(*cfg);
    }

    // daemon.go calls setupJobCgroups only after the Config is available; a
    // configuration refusal therefore never moves the process.
    supervisor::killable_by_oom();
    const commands::JobCgroups cgroups = commands::setup_job_cgroups();
    if (serving_config) {
        if (cgroups.error.empty()) {
            if (auto capped = commands::limit_daemon_leaf(cgroups.service, serving_config->service_memory_max_bytes); !capped) {
                const std::string line = ws::slog_text_line("daemon memory limit not applied",
                                                            {{"component", std::string(kProgramName)}, {"op", "daemon"},
                                                             {"invocation", daemon_invocation}, {"pid", std::to_string(sysx::get_pid())},
                                                             {"error", capped.error()}});
                std::fputs(line.c_str(), stderr);
            }
        } else {
            const std::string line = ws::slog_text_line(
                "cgroup delegation missing: the daemon's own memory limit is not applied until the unit has Delegate=yes",
                {{"component", std::string(kProgramName)}, {"op", "daemon"}, {"invocation", daemon_invocation},
                 {"pid", std::to_string(sysx::get_pid())}, {"error", cgroups.error}});
            std::fputs(line.c_str(), stderr);
        }
    }

    // daemon.go writes daemon.json and its reserve after state-format migration
    // but before binding the control listener. Neither is retried by runStart.
    if (serving_config) {
        ws::Layout format_layout;
        format_layout.state = serving_config->state;
        // daemon.go:318 first reads through boundedFS. At format 1 the
        // migration ladder is empty: only an absent record is written. Never
        // reread here, because a FIFO that the helper bounded could block a
        // second direct read forever and Go's daemon must instead listen.
        std::expected<void, std::string> migrated;
        auto bounded_format = fsread::read_format_bounded(options.config_path, serving_config->state,
                                                          serving_config->request_timeout_seconds);
        if (!bounded_format) {
            std::string error = bounded_format.error();
            const std::string helper = "filesystem unresponsive: fs-read format (" + serving_config->state + ")";
            if (error.starts_with(helper)) {
                error.replace(0, helper.size(), "filesystem unresponsive: read the state format " +
                                                join_path(serving_config->state, "format_version"));
                if (const std::size_t helper_pid = error.find("; its helper pid "); helper_pid != std::string::npos) {
                    error.erase(helper_pid);
                }
            }
            migrated = std::unexpected("state format: " + error);
        } else if (!bounded_format->error.empty()) {
            migrated = std::unexpected(bounded_format->error);
        } else if (bounded_format->value > kStateFormatVersion) {
            migrated = std::unexpected("state format " + std::to_string(bounded_format->value) +
                                       " is not supported by this release (" + release_id(WS_RELEASE_COMMIT, WS_RELEASE_DIRTY != 0) +
                                       " reads format " + std::to_string(kStateFormatVersion) +
                                       " and migrates older ones at the daemon's start): activate a release that supports format " +
                                       std::to_string(bounded_format->value));
        } else if (!bounded_format->recorded) {
            if (auto wrote = write_format_version(format_layout, kStateFormatVersion); !wrote) {
                migrated = std::unexpected(wrote.error().to_string());
            }
        }
        if (!migrated) {
            std::string error;
            const int listen_fd = listen_socket(options.socket_path, error);
            if (listen_fd < 0) {
                std::fprintf(stderr, "%s\n", error.c_str());
                return 1;
            }
            const std::string reason = migrated.error();
            LogConfig refusal_log_config;
            refusal_log_config.config_path = options.config_path;
            refusal_log_config.config_json = serving_config->config_json;
            refusal_log_config.log_file = serving_config->log_file;
            refusal_log_config.state_dir = serving_config->state;
            refusal_log_config.helper_bound = std::chrono::seconds(options.request_timeout_seconds);
            refusal_log_config.append_bound = refusal_log_config.helper_bound + std::chrono::seconds(2);
            // One invocation for every line, as Go's single daemon logger.
            auto refusal_audit = AuditSession::open(
                refusal_log_config, "daemon",
                LogIdentity{std::string(kProgramName), "daemon", daemon_invocation, daemon_invocation, sysx::get_pid(), false});
            if (!refusal_audit) {
                std::fprintf(stderr, "daemon: setup logging: %s\n", refusal_audit.error().to_string().c_str());
                ::close(listen_fd);
                return 1;
            }
            const auto refusal_sink = std::shared_ptr<AuditSession>(std::move(*refusal_audit));
            const auto refusal_log = [refusal_sink](Level level, std::string_view message, std::vector<Attr> attrs = {}) {
                const auto &identity = refusal_sink->identity();
                std::vector<std::pair<std::string, std::string>> fields{{"component", identity.component}, {"op", identity.op},
                                                                         {"invocation", identity.invocation}, {"pid", std::to_string(identity.pid)}};
                for (const Attr &attr : attrs) {
                    if (attr.kind == Attr::Kind::String) fields.emplace_back(attr.key, attr.text);
                    if (attr.kind == Attr::Kind::Int) fields.emplace_back(attr.key, std::to_string(attr.i));
                    if (attr.kind == Attr::Kind::Time) fields.emplace_back(attr.key, rfc3339_millis_at(attr.i, attr.nanos, attr.offset));
                    if (attr.kind == Attr::Kind::Json) {
                        if (const auto group = json::parse(attr.text); group && group->is_object()) {
                            for (const auto &[key, value] : group->object()) {
                                fields.emplace_back(attr.key + "." + key, value.kind() == json::Value::Kind::String ? value.str() : value.dump());
                            }
                        }
                    }
                }
                std::fputs(slog_text_line(message, fields, level == Level::Warn ? "WARN" : level == Level::Error ? "ERROR" : "INFO").c_str(), stderr);
                refusal_sink->record(level, message, std::move(attrs));
                refusal_sink->flush();
            };
            // Go's setupLogging opened the audit log before setupJobCgroups,
            // so its cgroup record (already on stderr above) is in the audit.
            if (!cgroups.error.empty()) {
                refusal_sink->record(Level::Error,
                                     "cgroup delegation missing: the daemon's own memory limit is not applied until the unit has Delegate=yes",
                                     {Attr::str("error", cgroups.error)});
            }
            refusal_log(Level::Error, "daemon: state not usable by this release; every request is refused", {Attr::str("error", reason)});
            refusal_log(Level::Info, "daemon listening (refusing every request)", {Attr::str("control", options.socket_path), Attr::str("reason", reason), Attr::integer("max_clients", serving_config->max_clients)});
            struct RefuseState {
                std::atomic<int> count = 0;
            };
            const auto refusing = std::make_shared<RefuseState>();
            // daemon.go's reserved descriptor: freed to accept, answer and
            // close one connection while the process is out of descriptors,
            // so the refusing daemon keeps answering.
            int spare_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            auto last_descriptor_log = std::chrono::steady_clock::time_point{};
            for (;;) {
                pollfd waits[2]{{listen_fd, POLLIN, 0}, {pipes[0], POLLIN, 0}};
                if (::poll(waits, 2, -1) < 0 && errno == EINTR) {
                    continue;
                }
                if ((waits[1].revents & POLLIN) != 0) {
                    char bytes[64];
                    const ssize_t count = ::read(pipes[0], bytes, sizeof bytes);
                    bool stop = false;
                    for (ssize_t i = 0; i < count; ++i) {
                        if (bytes[i] == 'h') {
                            log_ignored_hup(daemon_invocation);
                            refusal_sink->record(Level::Warn, "SIGHUP ignored: the daemon keeps running (stop it with SIGTERM)", {});
                        } else if (bytes[i] == 'i' || bytes[i] == 't') {
                            log_stopping(bytes[i], daemon_invocation);
                            refusal_sink->record(Level::Info, "daemon stopping",
                                                 {Attr::str("signal", bytes[i] == 'i' ? "interrupt" : "terminated")});
                            stop = true;
                        }
                    }
                    if (stop) {
                        break;
                    }
                }
                if ((waits[0].revents & POLLIN) == 0) {
                    continue;
                }
                const int fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
                if (fd < 0) {
                    const int accept_errno = errno;
                    if (accept_errno == EMFILE || accept_errno == ENFILE) {
                        const auto now = std::chrono::steady_clock::now();
                        if (now - last_descriptor_log >= std::chrono::seconds(1)) {
                            // Go's OpError around Accept4's syscall error.
                            const std::string error =
                                "accept unix " + options.socket_path + ": accept4: " + go_errno_text(accept_errno);
                            refusal_log(Level::Warn, "out of descriptors; answering with the reserved one",
                                        {Attr::str("error", error)});
                            last_descriptor_log = now;
                        }
                        if (spare_fd >= 0) {
                            ::close(spare_fd);
                            spare_fd = -1;
                            if (const int reserved = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
                                reserved >= 0) {
                                (void)write_reply(reserved, Reply{kExitTempfail, reason, {}, {}}, 1);
                                ::close(reserved);
                            }
                            spare_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
                            continue;
                        }
                    }
                    // Go sleeps 10 ms on any other accept failure before retrying.
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    continue;
                }
                // refuseAll writes before reading, but Go runs this work
                // per accepted connection. An idle peer therefore holds
                // only its own worker, never the accept loop.
                int held = refusing->count.load();
                while (held < serving_config->max_clients &&
                       !refusing->count.compare_exchange_weak(held, held + 1)) {
                }
                if (held >= serving_config->max_clients) {
                    (void)write_reply(fd, Reply{kExitTempfail, reason, {}, {}}, 1);
                    ::close(fd);
                    continue;
                }
                const ServerOptions refusal_options = options;
                std::thread([refusing, reason, refusal_options, fd, refusal_log, refusal_sink] {
                    const int flags = ::fcntl(fd, F_GETFL);
                    if (flags >= 0) {
                        ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
                    }
                    (void)write_reply(fd, Reply{kExitTempfail, reason, {}, {}}, 1);
                    ReadResult read = read_request(fd, refusal_options.socket_path, refusal_options.request_timeout_seconds);
                    close_fds(read.fds);
                    const std::string ref = new_short_id();
                    refusal_sink->request_command_line("argv", read.request.argv, ref, refusal_sink->identity().invocation);
                    refusal_log(Level::Warn, "client request refused: state format",
                                {Attr::json("argv", redacted_argv_json(read.request.argv, ref, true))});
                    // daemon.go:640-647 closes the connection and frees its
                    // slot at once once the request was read and logged.
                    ::close(fd);
                    --refusing->count;
                }).detach();
            }
            ::close(spare_fd);
            ::close(listen_fd);
            ::close(pipes[0]);
            ::close(pipes[1]);
            ::close(starter_stop[0]);
            ::close(starter_stop[1]);
            g_stop_pipe.exchange(-1, std::memory_order_acq_rel);
            log_stopped(daemon_invocation);
            refusal_sink->record(Level::Info, "daemon stopped", {});
            refusal_sink->flush();
            return 0;
        }
    }
    if (serving_config) {
        if (auto prepared = commands::prepare_daemon_record(*serving_config); !prepared) {
            std::fprintf(stderr, "daemon: %s\n", prepared.error().c_str());
            return 1;
        }
    }
    std::string error;
    const int listen_fd = successor ? inherited_listen : listen_socket(options.socket_path, error);
    if (listen_fd < 0) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    if (successor) {
        const int flags = ::fcntl(listen_fd, F_GETFL);
        if (flags >= 0) {
            ::fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);
        }
    }
    // Go logs the listener before its asynchronous start attempt, while every
    // request remains behind the gate until that attempt completes.
    if (serving_config) {
        const std::string line = ws::slog_text_line(
            "control socket open; refusing requests until the start completes",
            {{"component", std::string(kProgramName)}, {"op", "daemon"}, {"invocation", daemon_invocation},
             {"pid", std::to_string(sysx::get_pid())}, {"control", options.socket_path}, {"pid", std::to_string(sysx::get_pid())}}, "INFO");
        std::fputs(line.c_str(), stderr);
    }
    // A daemon without a config has no start attempt; it starts serving as
    // soon as its listener is ready. Configured daemons publish readiness only
    // after their successful start attempt below.
    if (!serving_config && !options.ready_path.empty()) {
        const int ready = ::open(options.ready_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
        if (ready >= 0) {
            const char text[] = "serving\n";
            const ssize_t n = ::write(ready, text, sizeof text - 1);
            (void)n;
            ::close(ready);
        }
    }
    // daemon.go startMaintenance starts this only after the first successful
    // attempt, and its owner joins the ticker during daemon shutdown.
    std::unique_ptr<SpaceLoopRunner> space_loop;
    std::atomic<SpaceLoopRunner *> space_loop_live{nullptr};
    // The daemon's audit log: opened once, before the first request is
    // handled, and closed after the last worker has returned (daemon.go
    // setupLogging's audit.Close in the command's defer). A server given no
    // log file and no sink keeps no audit session, as Go's logCfg nil does.
    std::unique_ptr<AuditSession> session;
    if (!options.log_file.empty()) {
        LogConfig log_config;
        log_config.config_path = options.config_path;
        log_config.config_json = serving_config->config_json;
        log_config.log_file = options.log_file;
        log_config.state_dir = options.state_dir;
        // auditbound.go gives audit-append cfg.fsTimeout(), exactly
        // RequestTimeoutSeconds, while flush/Close retain its +2s outer wait.
        log_config.helper_bound = std::chrono::seconds(options.request_timeout_seconds);
        log_config.append_bound = log_config.helper_bound + std::chrono::seconds(2);
        auto opened = AuditSession::open(log_config, "daemon");
        if (!opened) {
            std::fprintf(stderr, "control: audit log %s: %s\n", options.log_file.c_str(),
                         opened.error().to_string().c_str());
            return 1;
        }
        session = std::move(*opened);
    }
    // The recovery pass writes its lines (finishUps' roll-back and roll-
    // forward, journal.go:230, 266) to the same audit log. Go's daemon has
    // no audit session without a log file and its auditLogger is then the
    // discard handler (ops.go setupLogging): the pass gets null and writes
    // its stderr warnings only.
    // The pass needs the document it recovers for: a refused one is not the
    // one Go would recover against, so the start without a loadable config
    // (no --config, or one validate refuses) keeps finish_ups' journals.
    std::unique_ptr<RecordingAudit> recorder;
    if (!options.request_audit_record.empty()) {
        recorder = std::make_unique<RecordingAudit>(session.get(), options.request_audit_record);
    }
    RequestAudit *const sink = recorder != nullptr ? static_cast<RequestAudit *>(recorder.get())
                                                   : static_cast<RequestAudit *>(session.get());
    {
        std::lock_guard lock(g_request_audit_mu);
        g_request_audit = sink;
    }
    struct SlotClear {
        ~SlotClear() {
            std::lock_guard lock(g_request_audit_mu);
            g_request_audit = nullptr;
        }
    } slot_clear;
    Admission admission(options.max_clients, options.read_only_clients, options.max_clients_per_uid);
    StartGate start_gate;
    // daemon.go startMaintenance starts the recovery pass before clearing the
    // gate. Keep its owner in serve() so shutdown joins it before the audit
    // session it records into is destroyed.
    std::unique_ptr<commands::RecoveryRunner> recovery;
    std::unique_ptr<SnapshotReaper> reaper;
    // daemon.go agentChannelsPtr: opened once after the first successful
    // start attempt (startMaintenance), closed before the daemon returns.
    std::shared_ptr<AgentChannels> agent_channels;
    std::mutex agent_channels_mu;
    bool agent_channels_started = false;
    std::unique_ptr<FolderPass> folder_pass;
    // One PluginRun owns one server thread. Its stop bit is monotonic and the
    // mutex serializes assignment and its sole join between the starter and an
    // attempt's readiness-failure path.
    struct PluginRun {
        std::atomic<bool> stop{false};
        std::atomic<bool> stopped{false};
        std::thread thread;
        ovl::sys::UniqueFd listener;
        ovl::sys::UniqueFd lock;
    };
    std::mutex plugin_run_mu;
    std::shared_ptr<PluginRun> plugin_run;
    std::mutex plugin_failure_mu;
    std::string plugin_failure;
    std::atomic<bool> start_stop{false};
    // A start attempt may be uninterruptibly asleep in a filesystem syscall.
    // Go returns from daemon in that case; serve() records this handoff and
    // takes the process-exit path after the starter has detached it.
    std::atomic<bool> start_abandoned{false};
    std::mutex start_wait_mu;
    std::condition_variable start_wait;
    std::thread starter;
    if (serving_config) {
        start_gate.arm(std::string(kProgramName) + " daemon: starting since " +
                       ws::utc_rfc3339(ws::sysx::realtime_clock().sec) + "; retry when it is done");
        starter = std::thread([&] {
            const auto period = std::chrono::seconds{serving_config->reap_interval_seconds};
            const auto deadline = std::chrono::seconds{30};
            std::string since = ws::utc_rfc3339(ws::sysx::realtime_clock().sec);
            struct AttemptState {
                AttemptState(int done_read, int done_write) : done_read(done_read), done_write(done_write) {}
                ~AttemptState() {
                    ::close(done_read);
                    ::close(done_write);
                }
                std::mutex mu;
                std::string failure;
                int done_read = -1;
                int done_write = -1;
            };
            bool attempt_inflight = false;
            std::shared_ptr<AttemptState> attempt;
            std::thread attempt_thread;
            // The starter exclusively owns the attempt it spawned. On the
            // normal path it joins that attempt and its plugin thread before
            // they are destroyed; only the abandoned path detaches them, and
            // serve() _exit()s right after this starter returns.
            const auto stop_plugin = [&](bool detach) {
                std::shared_ptr<PluginRun> run;
                {
                    std::lock_guard run_lock(plugin_run_mu);
                    run = std::move(plugin_run);
                    if (run != nullptr) {
                        run->stop.store(true);
                    }
                }
                // Never hold plugin_run_mu while joining: serve_plugin_on may
                // need this state to report its stop and wake the starter.
                if (run != nullptr && run->thread.joinable()) {
                    if (detach) {
                        run->thread.detach();
                    } else {
                        run->thread.join();
                    }
                }
            };
            const auto stop_and_join_plugin = [&] { stop_plugin(false); };
            const auto cancel_and_join_attempt = [&] {
                // A completed attempt is owned and joined by this starter.
                stop_and_join_plugin();
                if (attempt_thread.joinable()) {
                    attempt_thread.join();
                }
                // The attempt may have published its plugin after the first
                // look; stop and join that one too, exactly once.
                stop_and_join_plugin();
                attempt_inflight = false;
                attempt.reset();
            };
            const auto abandon_attempt = [&] {
                // Go's daemon returns after cancellation even if its attempt
                // goroutine is blocked in the kernel. serve() _exit()s right
                // after this starter returns, so no state is destroyed while
                // the detached threads still execute.
                stop_plugin(true);
                if (attempt_thread.joinable()) {
                    attempt_thread.detach();
                }
                attempt_inflight = false;
                attempt.reset();
                start_abandoned.store(true);
            };
            while (!start_stop.load()) {
                if (!attempt_inflight) {
                    int done_pipe[2] = {-1, -1};
                    if (::pipe2(done_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
                        return;
                    }
                    attempt = std::make_shared<AttemptState>(done_pipe[0], done_pipe[1]);
                    const commands::EngineConfig config = *serving_config;
                    attempt_thread = std::thread([config, attempt, &plugin_run_mu, &plugin_run, &plugin_failure_mu,
                                                  &plugin_failure, &start_wait, &daemon_invocation, &inherited_plugin] {
                        ws::Layout store_layout;
                        store_layout.root = config.root;
                        store_layout.state = config.state;
                        store_layout.projects = config.projects;
                        store_layout.control = config.socket;
                        std::string failure;
                        if (auto recovered = ws::recover_store(store_layout); !recovered) {
                            failure = "store recovery: " + recovered.error().to_string();
                        } else {
                            ws::Layout restore_layout;
                            restore_layout.state = config.state;
                            (void)ws::load_restores(restore_layout);
                            {
                                std::expected<ws::SnapListener, std::string> listener = std::unexpected("");
                                if (inherited_plugin.has_value()) {
                                    listener.emplace(std::move(*inherited_plugin));
                                    inherited_plugin.reset();
                                } else {
                                    listener = ws::plugin_listen(config.socket);
                                }
                                if (!listener) {
                                    failure = "plugin server: " + listener.error();
                                } else {
                                    auto run = std::make_shared<PluginRun>();
                                    {
                                        std::lock_guard lock(plugin_run_mu);
                                        if (plugin_run != nullptr) {
                                            failure = "plugin server: previous server still running";
                                        } else {
                                            // PluginRun becomes the sole owner of both descriptors.
                                            // The serving thread gets a temporary duplicate below;
                                            // it can never close a number PluginRun still owns.
                                            run->listener = std::move(listener->socket);
                                            run->lock = std::move(listener->lock);
                                            plugin_run = run;
                                        }
                                    }
                                    if (!failure.empty()) {
                                        // The previous run owns the listener until it has ended.
                                    } else {
                                    run->thread = std::thread([config, run, &plugin_failure_mu, &plugin_failure,
                                                                 &start_wait, &daemon_invocation] () mutable {
                                        const auto log = [&daemon_invocation](ws::Level level, std::string_view message,
                                                                              const std::vector<std::pair<std::string, std::string>> &attrs) {
                                            std::vector<std::pair<std::string, std::string>> fields{
                                                {"component", std::string(kProgramName)}, {"op", "daemon"},
                                                {"invocation", std::string(daemon_invocation)}, {"pid", std::to_string(sysx::get_pid())}};
                                            fields.insert(fields.end(), attrs.begin(), attrs.end());
                                            std::fputs(ws::slog_text_line(message, fields,
                                                level == ws::Level::Warn ? "WARN" : level == ws::Level::Error ? "ERROR" : "INFO").c_str(), stderr);
                                            std::fflush(stderr);
                                        };
                                        auto maintenance = [&config, run, log](ws::SnapshotStore &) {
                                            commands::fill_reserve(config);
                                            auto runner = std::make_shared<ws::StoreMaintenance>(config, log);
                                            runner->start([run] { return run->stop.load(); });
                                            return [runner] { runner->stop(); };
                                        };
                                        // The daemon owns the listener before this attempt can pass its Stat gate.
                                        // The standalone `serve` path keeps using the same serve_plugin composition.
                                        const int socket = ::fcntl(run->listener.as_raw_fd(), F_DUPFD_CLOEXEC, 0);
                                        const int lock = ::fcntl(run->lock.as_raw_fd(), F_DUPFD_CLOEXEC, 0);
                                        if (socket < 0 || lock < 0) {
                                            if (socket >= 0) ::close(socket);
                                            if (lock >= 0) ::close(lock);
                                            std::lock_guard guard(plugin_failure_mu);
                                            plugin_failure = "plugin server: duplicate listener: " + go_errno_text(errno);
                                            run->stopped.store(true);
                                            start_wait.notify_all();
                                            return;
                                        }
                                        ws::SnapListener listener{ovl::sys::UniqueFd(lock), ovl::sys::UniqueFd(socket)};
                                        auto served = ws::serve_plugin_on(config.root, config.socket, config.path, std::move(listener),
                                                                          [run] { return run->stop.load(); }, maintenance, log, false);
                                        if (!run->stop.load()) {
                                            std::lock_guard lock(plugin_failure_mu);
                                            plugin_failure = served ? std::string("<nil>") : served.error();
                                            run->stopped.store(true);
                                            start_wait.notify_all();
                                        }
                                    });
                                    auto ready = ws::dial_snapshot_plugin(config.socket, config.request_timeout_seconds);
                                    if (!ready) {
                                        bool owns_thread = false;
                                        {
                                            std::lock_guard lock(plugin_run_mu);
                                            run->stop.store(true);
                                            // The mutex serializes the sole join:
                                            // if the starter already took the
                                            // run, it joins or detaches it.
                                            if (plugin_run == run) {
                                                plugin_run.reset();
                                                owns_thread = true;
                                            }
                                        }
                                        if (owns_thread && run->thread.joinable()) {
                                            run->thread.join();
                                        }
                                        if (run->stopped.load()) {
                                            std::lock_guard lock(plugin_failure_mu);
                                            failure = "plugin server: daemon: plugin server did not start: " + plugin_failure;
                                        } else if (ready.error().starts_with("plugin unresponsive: Stat timed out after ")) {
                                            failure = "plugin server: daemon: plugin server " + config.socket +
                                                      " did not answer a Stat within request_timeout_seconds=" +
                                                      std::to_string(config.request_timeout_seconds) +
                                                      " (it accepts but its store is not serving)";
                                        } else {
                                            failure = "plugin server: daemon: plugin server " + config.socket +
                                                      ": readiness Stat failed: " + ready.error();
                                        }
                                    }
                                    }
                                }
                            }
                        }
                        {
                            std::lock_guard lock(attempt->mu);
                            attempt->failure = std::move(failure);
                        }
                        const char done = 1;
                        const ssize_t wrote = ::write(attempt->done_write, &done, 1);
                        (void)wrote;
                    });
                    attempt_inflight = true;
                }
                std::string failure;
                pollfd waits[2]{{attempt->done_read, POLLIN, 0}, {starter_stop[0], POLLIN, 0}};
                const int waited = ::poll(waits, 2, static_cast<int>(deadline.count() * 1000));
                if (waited > 0 && (waits[1].revents & POLLIN) != 0) {
                    abandon_attempt();
                    return;
                }
                if (waited > 0 && (waits[0].revents & POLLIN) != 0) {
                    char done = 0;
                    (void)::read(attempt->done_read, &done, 1);
                    {
                        std::lock_guard lock(attempt->mu);
                        failure = attempt->failure;
                    }
                    if (attempt_thread.joinable()) {
                        attempt_thread.join();
                    }
                    attempt_inflight = false;
                    attempt.reset();
                } else if (waited == 0) {
                    failure = "the start attempt timed out after 30s and still runs (a hung filesystem or probe); the next attempt waits for it";
                } else if (errno == EINTR) {
                    continue;
                } else {
                    cancel_and_join_attempt();
                    return;
                }
                if (failure.empty()) {
                    // daemon.go starts the reaper after a successful start and
                    // before recoveryPass opens the request gate.
                    Layout reaper_layout;
                    reaper_layout.root = serving_config->root;
                    reaper_layout.state = serving_config->state;
                    reaper = std::make_unique<SnapshotReaper>(
                        std::move(reaper_layout), period,
                        [&daemon_invocation](Level level, std::string_view message, std::vector<Attr> attrs) {
                            std::vector<std::pair<std::string, std::string>> fields;
                            fields.emplace_back("component", kProgramName);
                            fields.emplace_back("op", "daemon");
                            fields.emplace_back("invocation", daemon_invocation);
                            fields.emplace_back("pid", std::to_string(sysx::get_pid()));
                            for (const Attr &attr : attrs) {
                                switch (attr.kind) {
                                case Attr::Kind::String:
                                case Attr::Kind::Json:
                                    fields.emplace_back(attr.key, attr.text);
                                    break;
                                case Attr::Kind::Int:
                                case Attr::Kind::Duration:
                                    fields.emplace_back(attr.key, std::to_string(attr.i));
                                    break;
                                case Attr::Kind::Uint:
                                    fields.emplace_back(attr.key, std::to_string(attr.u));
                                    break;
                                case Attr::Kind::Float: {
                                    char value[64];
                                    const auto [end, error] = std::to_chars(value, value + sizeof value, attr.f,
                                                                             std::chars_format::general);
                                    fields.emplace_back(attr.key, error == std::errc{} ? std::string(value, end)
                                                                                       : std::to_string(attr.f));
                                    break;
                                }
                                case Attr::Kind::Bool:
                                    fields.emplace_back(attr.key, attr.b ? "true" : "false");
                                    break;
                                case Attr::Kind::Time:
                                    fields.emplace_back(attr.key, rfc3339_millis_at(attr.i, attr.nanos, attr.offset));
                                    break;
                                case Attr::Kind::List:
                                    break;
                                }
                            }
                            std::fputs(slog_text_line(message, fields,
                                                      level == Level::Info ? "INFO" : level == Level::Warn ? "WARN" : "ERROR")
                                           .c_str(),
                                       stderr);
                            std::fflush(stderr);
                        });
                    reaper->start();
                    // The plugin server emitted "serving" only after it opened
                    // its store; its Stat above is the start gate, not a socket-file poll.
                    // Go starts every maintenance loop only after the first
                    // successful attempt, before it opens the gate.
                    recovery = std::make_unique<commands::RecoveryRunner>(*serving_config, session.get(), true);
                    recovery->start([] { return false; }, period);
                    space_loop = commands::start_space_loop(*serving_config, cgroups);
                    space_loop_live.store(space_loop.get());
                    folder_pass =std::make_unique<FolderPass>(options.stub_path, options.config_path, serving_config->state,
                        [&daemon_invocation](const std::string &message, const std::string &error, const std::string &output) {
                            std::vector<std::pair<std::string, std::string>> fields{
                                {"component", std::string(kProgramName)}, {"op", "daemon"},
                                {"invocation", daemon_invocation}, {"pid", std::to_string(sysx::get_pid())},
                                {"error", error}, {"output", output}};
                            std::fputs(slog_text_line(message, fields, "WARN").c_str(), stderr);
                        },
                        [&space_loop] { space_loop->sync_folders(); });
                    if (serving_config && !agent_channels_started) {
                        agent_channels_started = true;
                        auto channels = std::make_shared<AgentChannels>(options, *serving_config, admission, sink,
                                                                        reaper.get(), folder_pass.get());
                        channels->sync();
                        channels->start_periodic();
                        std::lock_guard lock(agent_channels_mu);
                        agent_channels = std::move(channels);
                    }
                    folder_pass->start();
                    start_gate.open();
                    const std::string listening_line = ws::slog_text_line(
                        "daemon listening", {{"component", std::string(kProgramName)}, {"op", "daemon"}, {"invocation", daemon_invocation},
                                            {"pid", std::to_string(sysx::get_pid())}, {"control", options.socket_path},
                                            {"socket", serving_config->socket}, {"max_clients", std::to_string(serving_config->max_clients)},
                                            {"pid", std::to_string(sysx::get_pid())}}, "INFO");
                    std::fputs(listening_line.c_str(), stderr);
                    const std::string pid_path = options.socket_path + ".pid";
                    if (auto wrote = atomic_write(pid_path, std::to_string(sysx::get_pid()) + "\n"); !wrote) {
                        const std::string line = ws::slog_text_line(
                            "daemon: pid file not written: a handover cannot find this daemon",
                            {{"component", std::string(kProgramName)}, {"op", "daemon"}, {"invocation", daemon_invocation},
                             {"pid", std::to_string(sysx::get_pid())}, {"path", pid_path}, {"error", wrote.error().to_string()}}, "ERROR");
                        std::fputs(line.c_str(), stderr);
                    }
                    const std::string ready_state = successor
                                                        ? "MAINPID=" + std::to_string(sysx::get_pid()) + "\nREADY=1"
                                                        : "READY=1";
                    if (auto notified = handover::sd_notify(ready_state); !notified) {
                        const std::string line = ws::slog_text_line(
                            "systemd notification failed",
                            {{"component", std::string(kProgramName)}, {"op", "daemon"}, {"invocation", daemon_invocation},
                             {"pid", std::to_string(sysx::get_pid())}, {"state", ready_state}, {"error", notified.error()}}, "WARN");
                        std::fputs(line.c_str(), stderr);
                    }
                    if (successor) {
                        const char ready[] = "ready\n";
                        if (::write(inherited_ready.as_raw_fd(), ready, sizeof ready - 1) != sizeof ready - 1) {
                            const std::string line = ws::slog_text_line(
                                "daemon: handover: readiness not reported; the predecessor keeps serving and stops this daemon",
                                {{"component", std::string(kProgramName)}, {"op", "daemon"}, {"invocation", daemon_invocation},
                                 {"pid", std::to_string(sysx::get_pid())}, {"error", go_errno_text(errno)}}, "ERROR");
                            std::fputs(line.c_str(), stderr);
                        }
                        inherited_ready.reset();
                    }
                    if (!options.ready_path.empty()) {
                        const int ready = ::open(options.ready_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
                        if (ready >= 0) {
                            const char text[] = "serving\n";
                            const ssize_t n = ::write(ready, text, sizeof text - 1);
                            (void)n;
                            ::close(ready);
                        }
                    }
                    // A later plugin exit closes Go's gate and resumes start
                    // attempts. Its thread owns the error because it owns serveOn.
                    std::unique_lock lock(start_wait_mu);
                    start_wait.wait(lock, [&] {
                        std::lock_guard run_lock(plugin_run_mu);
                        return start_stop.load() || (plugin_run != nullptr && plugin_run->stopped.load());
                    });
                    if (start_stop.load()) {
                        lock.unlock();
                        stop_and_join_plugin();
                        return;
                    }
                    lock.unlock();
                    stop_and_join_plugin();
                    {
                        std::lock_guard failure_lock(plugin_failure_mu);
                        failure = plugin_failure;
                    }
                    since = ws::utc_rfc3339(ws::sysx::realtime_clock().sec);
                }
                const std::string refusal = std::string(kProgramName) + " daemon: not serving since " + since + ": " + failure +
                                            "; every request is refused until a start attempt succeeds (retried every " +
                                            go_duration(period) + ")";
                start_gate.arm(refusal);
                std::fputs(ws::slog_text_line(
                    "daemon listening (refusing: start failed; retried every reap interval)",
                    {{"component", std::string(kProgramName)}, {"op", "daemon"}, {"invocation", daemon_invocation},
                     {"pid", std::to_string(sysx::get_pid())}, {"control", options.socket_path}, {"error", failure}}, "ERROR").c_str(), stderr);
                std::fflush(stderr);
                std::unique_lock lock(start_wait_mu);
                start_wait.wait_for(lock, period, [&] { return start_stop.load(); });
            }
            // The loop condition only sees a stop after poll returned; its
            // outstanding attempt can still be blocked in a filesystem.
            if (start_stop.load() && attempt_inflight) {
                abandon_attempt();
            } else {
                cancel_and_join_attempt();
            }
        });
    }
    std::mutex threads_mu;
    std::vector<std::thread> threads;
    // R18: each accepted descriptor has one owning worker. A predecessor that
    // hands over closes only its listener and waits for this count to reach
    // zero before it stops plugin or background work.
    std::mutex live_mu;
    std::condition_variable live_done;
    int live = 0;
    std::atomic<int64_t> in_flight {0};
    std::mutex conns_mu;
    // release_unread is a copy of the admission once() held by the worker.
    // The accept loop calls it when the peer has already hung up, so the next
    // connect is not refused "not read yet" while the worker is still inside
    // recvmsg. once() makes the worker's later call a no-op.
    struct Conn {
        int fd = -1;
        std::function<void()> release_unread;
    };
    std::vector<Conn> conns;
    // A serial client closes the connection it was holding unread and connects
    // again before that handler has returned from recvmsg (refuse-busy, then
    // refuse-timeout: 8/300 once the reply no longer outlived the slot). poll
    // reports POLLHUP|POLLIN (revents 0x11) while that recvmsg is still blocked,
    // measured 2000/2000 on an accepted unix socket. Release here, in the thread
    // that is about to admit, so the count drops before connect(). once() makes
    // the handler's later call a no-op.
    auto release_closed_unread = [&] {
        std::lock_guard lock(conns_mu);
        for (Conn &c : conns) {
            if (c.fd < 0 || !c.release_unread) {
                continue;
            }
            pollfd one {};
            one.fd = c.fd;
            one.events = POLLIN;
            const int pr = ::poll(&one, 1, 0);
            if (pr > 0 && (one.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
                c.release_unread();
                c.release_unread = nullptr;
            }
        }
    };
    std::atomic<bool> stopping{false};
    std::atomic<bool> handed_over{false};
    std::atomic<bool> stopped{false};
    std::atomic<bool> handover_drain{false};
    // The predecessor's Close is performed by the handover worker, immediately
    // after successor readiness.  The atomic owner ensures later normal-stop
    // cleanup cannot close a descriptor number that a worker has reused.
    std::atomic<int> listener_owner{listen_fd};
    auto close_listener = [&] {
        const int fd = listener_owner.exchange(-1);
        if (fd >= 0) {
            ::close(fd);
        }
    };
    auto stop = [&] {
        if (stopped.exchange(true)) {
            return;
        }
        stopping.store(true);
        // Closing is sufficient for this daemon's listener. shutdown() acts on
        // the shared open socket, so a predecessor would disable the successor
        // listener inherited through start_successor; Go's listener.Close only
        // releases the predecessor descriptor (daemon.go:349-354).
        close_listener();
        if (handover_drain.load()) {
            return;
        }
        std::lock_guard lock(conns_mu);
        for (Conn &c : conns) {
            if (c.fd >= 0) {
                ::shutdown(c.fd, SHUT_RDWR);
            }
        }
        kill_children();
    };
    // Every exit path runs this: SIGTERM and SIGINT, a poll or accept error, and
    // a thread that fails to start (std::bad_alloc). A worker left unjoined
    // would destroy a joinable std::thread, which calls std::terminate and
    // leaves the listening socket and the children behind.
    struct OnExit {
        std::function<void()> stop;
        std::mutex *mu;
        std::vector<std::thread> *threads;
        ~OnExit() {
            stop();
            std::lock_guard lock(*mu);
            for (std::thread &worker : *threads) {
                if (worker.joinable()) {
                    worker.join();
                }
            }
        }
    } on_exit{stop, &threads_mu, &threads};
    // SIGUSR2 is buffered by the self-pipe. Like daemon.go's one-slot
    // handoverRequests channel, one worker performs the potentially slow
    // release validation and successor readiness while this loop keeps
    // accepting requests. Its completion wakes this loop with 'x'.
    std::optional<std::thread> handover_worker;
    bool handover_running = false;
    // daemon.go:258, 263-269: Go's SIGUSR2 goroutine deposits into a channel
    // of capacity one, so a request arriving while startSuccessor runs is kept
    // (one, not a count) and taken as soon as that attempt's record is
    // written. Dropping it left a failed handover (a bad release, then the
    // repaired one) with no retry: Handover.BadReleaseKeepsServing.
    bool handover_pending = false;
    auto start_handover = [&] {
        if (handed_over.load()) {
            return;
        }
        if (handover_running) {
            handover_pending = true;
            return;
        }
        handover_running = true;
        handover_worker.emplace([&, path = options.argv.empty() ? std::string() : options.argv.front()] {
            std::fprintf(stderr, "handover requested: starting the daemon of the release os.Args[0] names now: %s\n", path.c_str());
            handover::Record record;
            record.old_pid = sysx::get_pid();
            record.time = rfc3339_nano(sysx::realtime_clock().sec, sysx::realtime_clock().nsec);
            std::expected<handover::Successor, handover::StartFailure> successor = std::unexpected(
                handover::StartFailure{"this daemon's plugin server is not running (its start has not succeeded); nothing to hand over", 0, {}});
            {
                std::lock_guard lock(plugin_run_mu);
                if (plugin_run != nullptr && !plugin_run->stopped.load()) {
                    handover::StartRequest request;
                    request.path = path;
                    for (std::size_t i = 1; i < options.argv.size(); ++i) {
                        request.args.push_back(options.argv[i]);
                    }
                    request.control_fd = listen_fd;
                    request.control_lock_fd = instance_lock.fd;
                    request.plugin_fd = plugin_run->listener.as_raw_fd();
                    request.plugin_lock_fd = plugin_run->lock.as_raw_fd();
                    successor = handover::start_successor(request);
                }
            }
            record.in_flight = in_flight.load();
            if (!successor) {
                record.new_pid = successor.error().pid;
                record.new_exe = successor.error().exe;
                record.outcome = "failed: " + successor.error().error;
                std::fprintf(stderr, "handover failed; this daemon keeps serving: %s\n", successor.error().error.c_str());
                const std::string pid_body = std::to_string(sysx::get_pid()) + "\n";
                (void)atomic_write(options.socket_path + ".pid", pid_body);
            } else {
                record.new_pid = successor->pid;
                record.new_exe = successor->exe;
                record.outcome = "handed over";
            }
            if (auto wrote = handover::write_record(options.socket_path, record); !wrote) {
                std::fprintf(stderr, "handover: write record: %s\n", wrote.error().to_string().c_str());
            }
            if (successor) {
                std::fprintf(stderr, "handed over: no longer accepting; finishing the requests in flight, then exiting\n");
                // Go closes the predecessor listener in this SIGUSR2 owner
                // immediately after startSuccessor returns ready, before its
                // handover notification reaches the accept loop (daemon.go:443-448).
                // This prevents the old daemon from accepting a queued client
                // after the successor is ready and then exiting before replying.
                handed_over.store(true);
                close_listener();
            }
            const char completed = 'x';
            const ssize_t wrote = ::write(pipes[1], &completed, 1);
            (void)wrote;
        });
    };
    // startMaintenance's recoveryPass: one pass now (this server's start,
    // after the audit session opened, before the first request) and one per
    // reap interval while the server serves (daemon.go 850-866). The pass
    // reads the serving_config duplicate, so it outlives this function's
    // view of it; it is stopped and joined before the session closes.
    // The ticker is reap_interval_seconds, the config's value: one second in
    // a test's document, a minute in the service's. A document validate
    // refuses (including one whose reap_interval_seconds is missing or below
    // 1) never reaches Go's startMaintenance: Go's start loads it through
    // loadConfig, and validate's "reap_interval_seconds must be at least 1"
    // stops the daemon before it serves (measured: the Go daemon exits 1
    // with the unclipped logger record; see
    // LoaderRefusalsExitBeforeListeningAndRunNoRecoveryPass in
    // daemon_recovery_test.cpp). serve() has already exited on such a
    // document (R19), so the runner only starts on a loaded config.
    // The guard stops and joins the runner before this function's scopes end,
    // which is before stop() closes the pipes the panic callback writes to and
    // before the session the pass records into is destroyed.
    int rc = 0;
    const auto sync_agent_channels = [&]() {
        std::shared_ptr<AgentChannels> channels;
        {
            std::lock_guard lock(agent_channels_mu);
            channels = agent_channels;
        }
        if (channels) {
            channels->sync();
        }
    };
    for (;;) {
        pollfd pfds[2] {};
        pfds[0].fd = listen_fd;
        pfds[0].events = POLLIN;
        pfds[1].fd = pipes[0];
        pfds[1].events = POLLIN;
        const int pr = ::poll(pfds, 2, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::fprintf(stderr, "control: stopping: poll: %s\n", go_errno_text(errno).c_str());
            rc = 1;
            break;
        }
        // The signal handler only writes this pipe. SIGHUP is observed and
        // ignored, matching daemon.go; SIGTERM and SIGINT stop the server.
        if ((pfds[1].revents & POLLIN) != 0) {
            char bytes[64];
            const ssize_t count = ::read(pipes[0], bytes, sizeof bytes);
            if (count > 0) {
                for (ssize_t i = 0; i < count; ++i) {
                    if (bytes[i] == 'h') {
                        log_ignored_hup(daemon_invocation);
                        continue;
                    }
                    if (bytes[i] == 'u') {
                        start_handover();
                        continue;
                    }
                    if (bytes[i] == 'x') {
                        if (handover_worker) {
                            handover_worker->join();
                            handover_worker.reset();
                        }
                        handover_running = false;
                        if (handed_over.load()) {
                            handover_pending = false;
                            handover_drain.store(true);
                            stopping.store(true);
                        } else if (handover_pending) {
                            handover_pending = false;
                            start_handover();
                        }
                        continue;
                    }
                    if (bytes[i] == 'i' || bytes[i] == 't') {
                        if (!stopping.exchange(true)) {
                            log_stopping(bytes[i], daemon_invocation);
                            const char stop = 1;
                            const ssize_t wrote = ::write(starter_stop[1], &stop, 1);
                            (void)wrote;
                        }
                    }
                }
            }
        }
        if (stopping.load()) {
            break;
        }
        if ((pfds[0].revents & POLLIN) == 0) {
            continue;
        }
        const int fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            if (stopping.load()) {
                break;
            }
            continue;
        }
        const int flags = ::fcntl(fd, F_GETFL);
        if (flags >= 0) {
            ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        }
        const std::optional<Peer> cred = peer_cred(fd);
        if (!cred) {
            std::fprintf(stderr, "control: client refused: no peer credentials\n");
            ::close(fd);
            continue;
        }
        release_closed_unread();
        Admission::Hold unread = admission.connect(cred->uid);
        if (!unread.why.empty()) {
            if (auto wrote = write_reply(fd, Reply{kExitTempfail, unread.why, {}, {}}, 1); !wrote) {
                std::fprintf(stderr, "control: admission refusal reply: %s\n", go_errno_text(wrote.error()).c_str());
            }
            ::close(fd);
            continue;
        }
        std::function<void()> release_unread = unread.release;
        {
            std::lock_guard lock(conns_mu);
            conns.push_back(Conn{fd, std::move(release_unread)});
        }
        // Stored under the lock the exit path joins under, so a worker created
        // as the loop is stopping is joined and not left joinable. A thread
        // that cannot start leaves no child behind: the server stops, and the
        // exit path kills this connection's child with the rest.
        try {
            {
                std::lock_guard lock(live_mu);
                ++live;
            }
            in_flight.fetch_add(1);
            try {
                std::lock_guard lock(threads_mu);
                threads.emplace_back([&, fd, cred, hold = std::move(unread)]() mutable {
                    handle_connection(options, fd, *cred, admission, std::move(hold), start_gate, reaper.get(),
                                      folder_pass.get(), space_loop_live.load(), &stopping, session.get(),
                                      serving_config ? &*serving_config : nullptr, sync_agent_channels);
                    // Removed from the stop list before close, so stop() cannot
                    // shut down an fd number a new connection already holds.
                    {
                        std::lock_guard lock(conns_mu);
                        for (auto it = conns.begin(); it != conns.end(); ++it) {
                            if (it->fd == fd) {
                                conns.erase(it);
                                break;
                            }
                        }
                    }
                    ::close(fd);
                    in_flight.fetch_sub(1);
                    {
                        std::lock_guard lock(live_mu);
                        --live;
                    }
                    live_done.notify_all();
                });
            } catch (...) {
                in_flight.fetch_sub(1);
                {
                    std::lock_guard lock(live_mu);
                    --live;
                }
                live_done.notify_all();
                throw;
            }
        } catch (const std::exception &error) {
            std::fprintf(stderr, "control: stopping: worker thread: %s\n", error.what());
            {
                std::lock_guard lock(conns_mu);
                for (auto it = conns.begin(); it != conns.end(); ++it) {
                    if (it->fd == fd) {
                        conns.erase(it);
                        break;
                    }
                }
            }
            ::close(fd);
            rc = 1;
            break;
        }
    }
    if (handover_worker) {
        handover_worker->join();
    }
    if (handed_over.load()) {
        std::unique_lock lock(live_mu);
        live_done.wait(lock, [&] { return live == 0; });
    }
    // daemon.go:349-352 SetUnlinkOnClose(false). The socket file may be shared
    // with a handover successor; closing must not remove it. A later start
    // replaces a stale file itself, after it holds control+".lock".
    // g_stop_pipe is cleared before on_exit joins, so a signal during the join
    // does not write a pipe this return is about to close. on_exit itself runs
    // as this function returns and covers every break above.
    // The recovery pass stops with the server, before the pipes it watches
    // and the audit session it writes to are gone (Go's background context
    // ends with the daemon's).
    start_stop.store(true);
    // The starter owns its active attempt and PluginRun and joins both on the
    // normal path. Wake its poll even when serve() reached shutdown through an
    // error rather than SIGTERM.
    const char starter_cancel = 1;
    const ssize_t starter_woke = ::write(starter_stop[1], &starter_cancel, 1);
    (void)starter_woke;
    start_wait.notify_all();
    if (starter.joinable()) {
        starter.join();
    }
    {
        std::shared_ptr<AgentChannels> channels;
        {
            std::lock_guard lock(agent_channels_mu);
            channels = agent_channels;
        }
        if (channels) {
            channels->close_all();
        }
    }
    // Go cancels its background context then returns from daemon without
    // joining startReaper's goroutine. Keep the object alive until process exit
    // while its detached pass observes cancellation; waiting here would permit
    // another slow Remove before shutdown completes.
    if (reaper != nullptr) {
        reaper->abandon();
        (void)reaper.release();
    }
    recovery.reset();
    if (folder_pass != nullptr) {
        folder_pass->abandon();
        (void)folder_pass.release();
    }
    // Go's daemon context ends the restore goroutines before its audit session
    // closes; cancel and wait for every restore worker here.
    commands::stop_restore_workers();
    if (rc == 0) {
        log_stopped(daemon_invocation);
    } else {
        const std::string line = slog_daemon_text_line(Level::Error, "daemon stopped by an error", daemon_invocation,
                                                       sysx::get_pid(), " error=\"control server failed\"");
        std::fputs(line.c_str(), stderr);
    }
    if (start_abandoned.load()) {
        // The stop above has closed the listener and all accepted connections;
        // OnExit joins their workers before their audit records are flushed.
        // AuditSession::flush is bounded as Go's flushAudit is. Do not return:
        // destructing serve() locals while the abandoned filesystem attempt
        // still executes would race those references and std::thread cannot be
        // left joinable. Go's main returning ends every goroutine here.
        on_exit.stop();
        {
            std::lock_guard lock(threads_mu);
            for (std::thread &worker : threads) {
                if (worker.joinable()) {
                    worker.join();
                }
            }
        }
        if (session != nullptr) {
            session->flush();
        }
        std::fflush(stderr);
        ::_exit(rc);
    }
    g_stop_pipe.exchange(-1, std::memory_order_acq_rel);
    ::close(pipes[0]);
    ::close(pipes[1]);
    ::close(starter_stop[0]);
    ::close(starter_stop[1]);
    // On return, every worker has been joined (on_exit): slot_clear goes first
    // (declared after the session, so destroyed before it), and the session's
    // destructor appends what it still holds, as daemon.go's audit.Close does.
    return rc;
}

} // namespace ws::control
