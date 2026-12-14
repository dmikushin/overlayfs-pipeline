// SPDX-License-Identifier: GPL-2.0-or-later
//
// See control_server.hpp. libc that ovl::sys does not wrap (socket, recvmsg,
// SO_PEERCRED, fork, execve) is called in this file, the same boundary lock.cpp
// uses for flock. The fork is not edited (R9).

#include "core/commands.hpp"
#include "core/control_server.hpp"

#include "core/child_env.hpp"
#include "core/control_protocol.hpp"
#include "core/json_go.hpp"
#include "core/lock.hpp"
#include "core/sysx.hpp"
#include "sys/process.hpp"

#include <cstddef>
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
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

namespace ws::control {
namespace {

int g_stop_pipe = -1;

void on_stop_signal(int) {
    if (g_stop_pipe >= 0) {
        const char byte = 1;
        const ssize_t n = ::write(g_stop_pipe, &byte, 1);
        (void)n;
    }
}

std::string errno_text(int err) {
    const char *raw = std::strerror(err);
    std::string text = raw == nullptr ? "unknown error" : raw;
    if (!text.empty() && text[0] >= 'A' && text[0] <= 'Z') {
        text[0] = static_cast<char>(text[0] - 'A' + 'a');
    }
    return text;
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
};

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
            out.error = read_op_error(fd, socket_path, errno_text(errno));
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
    if (out.fds.size() < 3) {
        out.error = "request carries " + std::to_string(out.fds.size()) +
                    " descriptors; stdin, stdout and stderr are required";
        return out;
    }
    out.request = std::move(*parsed);
    out.ok = true;
    return out;
}

void write_all(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const ssize_t n = ::write(fd, bytes.data(), bytes.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (n == 0) {
            return;
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
}

void write_reply(int fd, const Reply &reply, int timeout_seconds) {
    set_timeout(fd, SO_SNDTIMEO, timeout_seconds);
    write_all(fd, marshal_reply(reply) + "\n");
}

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
        return "unreadable: open " + path + ": " + errno_text(errno);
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
            return "unreadable: read " + path + ": " + errno_text(errno);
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
    std::string error;
};

Spawned spawn_request(const ServerOptions &options, const Peer &peer, const std::string &request_id,
                      const Request &request, const std::vector<int> &fds) {
    std::vector<std::string> argv;
    const bool domain = !options.config_path.empty() && !request.argv.empty() &&
                        commands::domain_command(request.argv[0]);
    argv.push_back(options.stub_path);
    argv.push_back(options.stub_hold ? "--request-stub-hold" : (domain ? "--request" : "--request-stub"));
    argv.insert(argv.end(), request.argv.begin(), request.argv.end());
    std::vector<std::string> env = scrub_env(current_env());
    env.push_back(std::string(kPeerUidEnv) + "=" + std::to_string(peer.uid));
    env.push_back(std::string(kPeerPidEnv) + "=" + std::to_string(peer.pid));
    env.push_back(std::string(kPeerCmdlineEnv) + "=" + peer_cmdline(peer.pid));
    env.push_back(std::string(kDaemonPidEnv) + "=" + std::to_string(sysx::get_pid()));
    env.push_back(std::string(kRequestEnv) + "=" + request_id);
    if (request.quiet) {
        env.push_back(std::string(kRequestQuietEnv) + "=1");
    }
    if (!options.config_path.empty()) {
        env.push_back("BUILD_SNAPSHOTTER_CONFIG=" + options.config_path);
    }
    std::vector<char *> argv_p;
    argv_p.reserve(argv.size() + 1);
    for (std::string &arg : argv) {
        argv_p.push_back(arg.data());
    }
    argv_p.push_back(nullptr);
    std::vector<char *> env_p;
    env_p.reserve(env.size() + 1);
    for (std::string &item : env) {
        env_p.push_back(item.data());
    }
    env_p.push_back(nullptr);

    int report[2] = {-1, -1};
    if (::pipe2(report, O_CLOEXEC) != 0) {
        return {-1, "fork/exec " + options.stub_path + ": " + errno_text(errno)};
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int err = errno;
        ::close(report[0]);
        ::close(report[1]);
        return {-1, "fork/exec " + options.stub_path + ": " + errno_text(err)};
    }
    if (pid == 0) {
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
        const int keep = dst;
        if (report[1] >= keep) {
            if (report[1] > keep) {
                ::close_range(static_cast<unsigned>(keep), static_cast<unsigned>(report[1] - 1), 0);
            }
            ::close_range(static_cast<unsigned>(report[1] + 1), ~0U, 0);
        } else {
            ::close_range(static_cast<unsigned>(keep), ~0U, 0);
        }
        ::execve(argv_p[0], argv_p.data(), env_p.data());
        const int err = errno;
        const ssize_t n = ::write(report[1], &err, sizeof err);
        (void)n;
        ::_exit(127);
    }
    ::close(report[1]);
    int err = 0;
    const ssize_t n = ::read(report[0], &err, sizeof err);
    ::close(report[0]);
    if (n == static_cast<ssize_t>(sizeof err)) {
        int status = 0;
        ::waitpid(pid, &status, 0);
        return {-1, "fork/exec " + options.stub_path + ": " + errno_text(err)};
    }
    track_child(pid);
    return {pid, {}};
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

void handle_connection(const ServerOptions &options, const std::string &config_error, int fd, Peer peer,
                       Admission &admission, Admission::Hold unread) {
    const std::string request_id = new_request_id();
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
        ~FdCloser() { close_fds(*fds); }
    } fds{&read.fds};
    auto reply = [&](Reply body) {
        body.request = request_id;
        write_reply(fd, body, options.request_timeout_seconds);
    };
    if (!read.ok) {
        reply(Reply{kExitUsage, read.error, {}});
        return;
    }
    if (const std::string why = check_request(read.request.argv, static_cast<int>(read.fds.size()) - 3); !why.empty()) {
        reply(Reply{kExitUsage, why, {}});
        return;
    }
    // The document this daemon was given does not load (Go's config loader
    // refuses it in every request): nothing of it can run, and the request is
    // answered there instead of being dispatched. Go's runtime gate refuses
    // with the loader's sentence, exit 1.
    if (!config_error.empty()) {
        reply(Reply{kExitFailure, config_error, {}});
        return;
    }
    const bool read_only = !read.request.argv.empty() && read_only_command(read.request.argv[0]);
    Admission::Hold slot = admission.admit(peer.uid, read_only);
    if (!slot.why.empty()) {
        reply(Reply{kExitTempfail, slot.why, {}});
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
    Spawned child = spawn_request(options, peer, request_id, read.request, read.fds);
    close_fds(read.fds);
    if (child.pid < 0) {
        reply_admitted(Reply{kExitFailure, child.error, {}});
        return;
    }
    int hangup[2] = {-1, -1};
    if (::pipe2(hangup, O_CLOEXEC) != 0) {
        signal_group(child.pid, SIGKILL);
        int status = 0;
        ::waitpid(child.pid, &status, 0);
        untrack_child(child.pid);
        reply_admitted(Reply{kExitFailure, "pipe: " + errno_text(errno), {}});
        return;
    }
    std::thread killer([&] {
        char byte = 0;
        const ssize_t n = ::read(hangup[0], &byte, 1);
        // 'h' is the client's hang-up. 'd' is the handler, after waitpid, so a
        // child that already exited is not signalled.
        if (n > 0 && byte == 'h') {
            terminate_group(child.pid, options.cleanup_timeout_seconds);
        }
    });
    // The watcher stops only when the reply closes the connection, so joining
    // it is the sign that the client has had the whole reply.
    std::atomic<bool> replied{false};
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
    int status = 0;
    if (::waitpid(child.pid, &status, 0) < 0) {
        status = 0;
    }
    untrack_child(child.pid);
    // Wake the killer if the client is still connected, so it does not sit in read.
    const char done = 'd';
    const ssize_t woke = ::write(hangup[1], &done, 1);
    (void)woke;
    killer.join();
    const int code = wait_status(status);
    reply_admitted(Reply{code, {}, {}});
    // Unblock the watcher (daemon.go:1068 closes the connection after the reply).
    replied.store(true);
    ::shutdown(fd, SHUT_RDWR);
    watcher.join();
    ::close(hangup[0]);
    ::close(hangup[1]);
}

int listen_socket(const std::string &path, std::string &error) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        error = "control: socket: " + errno_text(errno);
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
        error = "control: bind " + path + ": " + errno_text(errno);
        ::close(fd);
        return -1;
    }
    if (::fchmod(fd, 0660) != 0 || ::chmod(path.c_str(), 0660) != 0) {
        error = "control: chmod " + path + ": " + errno_text(errno);
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }
    if (::listen(fd, 128) != 0) {
        error = "control: listen " + path + ": " + errno_text(errno);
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
    int extras = 0;
    for (int fd = 3;; ++fd) {
        if (::fcntl(fd, F_GETFD) < 0) {
            break;
        }
        ++extras;
    }
    std::vector<std::string> args;
    for (int i = 2; i < argc; ++i) {
        args.emplace_back(argv[i]);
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
    return 0;
}

int serve(const ServerOptions &options) {
    if (options.socket_path.empty() || options.socket_path.front() != '/') {
        std::fprintf(stderr, "control: refusing a socket path that is not absolute: %s\n", options.socket_path.c_str());
        return 2;
    }
    if (is_live_socket(options.socket_path)) {
        std::fprintf(stderr, "control: refusing to bind the live service socket %s\n", std::string(kLiveSocket).c_str());
        return 2;
    }
    ovl::sys::ignore_sigpipe();
    int pipes[2] = {-1, -1};
    if (::pipe2(pipes, O_CLOEXEC | O_NONBLOCK) != 0) {
        std::fprintf(stderr, "control: pipe: %s\n", errno_text(errno).c_str());
        return 1;
    }
    g_stop_pipe = pipes[1];
    struct sigaction action {};
    action.sa_handler = on_stop_signal;
    ::sigaction(SIGTERM, &action, nullptr);
    ::sigaction(SIGINT, &action, nullptr);

    // daemon.go:290-296. The lock is taken before listen_socket unlinks a stale
    // path, so a second process cannot remove the live socket and then fail.
    // Held until this function returns (Go defers lock.Close); O_CLOEXEC so a
    // request child does not keep the lock after exec.
    const std::string lock_path = options.socket_path + ".lock";
    struct LockHold {
        int fd = -1;
        ~LockHold() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    } instance_lock;
    instance_lock.fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (instance_lock.fd < 0) {
        // os.OpenFile's PathError: "open <path>: <errno>".
        std::fprintf(stderr, "daemon: open control lock: open %s: %s\n", lock_path.c_str(), errno_text(errno).c_str());
        return 1;
    }
    if (::flock(instance_lock.fd, LOCK_EX | LOCK_NB) != 0) {
        const ws::Holders held = ws::lock_holders(instance_lock.fd);
        const std::string pids = !held.why.empty() ? held.why : (held.pids.empty() ? "none-visible" : held.pids);
        std::fprintf(stderr, "daemon: another daemon holds %s (pids %s): %s\n", lock_path.c_str(), pids.c_str(),
                     errno_text(errno).c_str());
        return 1;
    }

    // The loader's refusal of the document, answered to every request below.
    std::string config_error;
    std::string error;
    const int listen_fd = listen_socket(options.socket_path, error);
    if (listen_fd < 0) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    if (!options.config_path.empty()) {
        // daemon.go start: a document the loader REFUSES (validate's sentence)
        // does not stop the daemon; Go reads it again in every request and
        // answers that request with the refusal. Measured the same way here: a
        // C++ server told user_quota=required, then rewritten to sometimes,
        // keeps serving and answers exit 1.
        auto cfg = commands::load_serving_config(options.config_path);
        if (!cfg) {
            // The file cannot be read at all, which stops Go's start too.
            std::fputs(commands::config_refusal_text(cfg.error()).c_str(), stderr);
            ::close(listen_fd);
            return 1;
        }
        config_error = cfg->error;
        if (auto prepared = commands::prepare_serving(*cfg); !prepared) {
            std::fprintf(stderr, "%s\n", prepared.error().c_str());
            ::close(listen_fd);
            return 1;
        }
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
    Admission admission(options.max_clients, options.read_only_clients, options.max_clients_per_uid);
    std::mutex threads_mu;
    std::vector<std::thread> threads;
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
    std::atomic<bool> stopped{false};
    auto stop = [&] {
        if (stopped.exchange(true)) {
            return;
        }
        stopping.store(true);
        ::shutdown(listen_fd, SHUT_RDWR);
        ::close(listen_fd);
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
    int rc = 0;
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
            std::fprintf(stderr, "control: stopping: poll: %s\n", errno_text(errno).c_str());
            rc = 1;
            break;
        }
        // The signal handler only writes this pipe. Any byte is SIGTERM or SIGINT.
        if ((pfds[1].revents & POLLIN) != 0 || stopping.load()) {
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
            write_reply(fd, Reply{kExitTempfail, unread.why, {}}, 1);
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
            std::lock_guard lock(threads_mu);
            threads.emplace_back([&, fd, cred, hold = std::move(unread), refusal = config_error]() mutable {
                handle_connection(options, refusal, fd, *cred, admission, std::move(hold));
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
            });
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
    // daemon.go:349-352 SetUnlinkOnClose(false). The socket file may be shared
    // with a handover successor; closing must not remove it. A later start
    // replaces a stale file itself, after it holds control+".lock".
    // g_stop_pipe is cleared before on_exit joins, so a signal during the join
    // does not write a pipe this return is about to close. on_exit itself runs
    // as this function returns and covers every break above.
    g_stop_pipe = -1;
    ::close(pipes[0]);
    ::close(pipes[1]);
    return rc;
}

} // namespace ws::control
