// SPDX-License-Identifier: GPL-2.0-or-later
//
// A control server the tests start from the binary under test (WS_CONTROL),
// and one client request over a fresh connection, with the three descriptors
// on files under the server's directory. Moved here from
// status_parity_test.cpp's anonymous namespace, unchanged, so more than one
// translation unit can drive a real server (the space loop's status round
// trip reads what its own publish wrote).

#pragma once

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "core/json_go.hpp"
#include "support.hpp"

namespace ws {

#ifndef WS_CONTROL
#error "WS_CONTROL: the path of the wscore_control binary of this configuration"
#endif

inline std::string slurp(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

inline std::string request_line(const std::vector<std::string> &argv) {
    std::vector<std::pair<std::string, ws::json::Value>> fields;
    fields.emplace_back("argv", ws::json::Value::strings(argv));
    return ws::json::Value::object(std::move(fields)).dump() + "\n";
}

inline int connect_sock(const std::string &path) {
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

inline std::string read_line(int fd, int seconds) {
    timeval tv {};
    tv.tv_sec = seconds;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::string out;
    char buf[4096];
    while (out.find('\n') == std::string::npos) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
        if (out.size() > 1 << 22) {
            break;
        }
    }
    return out;
}

inline bool send_with_fds(int fd, const std::string &bytes, const std::vector<int> &rights) {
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

struct Reply {
    int exit = -1;
    std::string error_text;
    std::string stdout_text;
    std::string stderr_text;
    std::string fail;
};

/// The Go test setup serves the plugin endpoint independently of the control
/// daemon. This test-only listener is its exact readiness protocol: `stat\n`
/// receives `notfound\n`, which probeSnapshotter accepts as Stat("readiness")
/// not-found. It owns and stops only the PID it created.
class PluginServer {
public:
    PluginServer() = default;
    ~PluginServer() { stop(); }
    PluginServer(const PluginServer &) = delete;
    PluginServer &operator=(const PluginServer &) = delete;

    bool start(const std::string &path) {
        const pid_t parent = ::getpid();
        pid_ = ::fork();
        if (pid_ < 0) return false;
        if (pid_ == 0) {
            if (!ws::test::set_parent_death_signal(SIGTERM) || ::getppid() != parent) ::_exit(127);
            const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            sockaddr_un address {};
            address.sun_family = AF_UNIX;
            if (fd < 0 || path.size() >= sizeof address.sun_path) ::_exit(127);
            std::memcpy(address.sun_path, path.data(), path.size());
            if (::bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address) != 0 || ::listen(fd, 8) != 0) {
                ::_exit(127);
            }
            for (;;) {
                const int client = ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
                if (client < 0) continue;
                char request[5] {};
                if (::read(client, request, sizeof request) == static_cast<ssize_t>(sizeof request) &&
                    std::string_view(request, sizeof request) == "stat\n") {
                    (void)::write(client, "notfound\n", 9);
                }
                ::close(client);
            }
        }
        for (int i = 0; i < 1000; ++i) {
            if (::access(path.c_str(), F_OK) == 0) return true;
            if (::waitpid(pid_, nullptr, WNOHANG) == pid_) {
                pid_ = -1;
                return false;
            }
            ::usleep(2000);
        }
        stop();
        return false;
    }

    void stop() {
        if (pid_ <= 0) return;
        ::kill(pid_, SIGTERM);
        ::waitpid(pid_, nullptr, 0);
        pid_ = -1;
    }

private:
    pid_t pid_ = -1;
};

class Server {
public:
    explicit Server(std::string dir) : dir_(std::move(dir)) {}
    ~Server() {
        if (pid_ > 0) {
            ::kill(pid_, SIGTERM);
            for (int i = 0; i < 100 && ::waitpid(pid_, nullptr, WNOHANG) != pid_; ++i) {
                ::usleep(5000);
            }
            ::kill(pid_, SIGKILL);
            ::waitpid(pid_, nullptr, 0);
        }
        plugin_.stop();
    }
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    bool start(const std::string &config) {
        const std::string sock = dir_ + "/s/control.sock";
        // The configured daemon owns its plugin listener and readiness server;
        // an external test plugin would hold plugin.sock.lock and keep the
        // daemon behind its Go start gate.
        const std::string ready = dir_ + "/ready";
        const std::string log = dir_ + "/server.log";
        const pid_t parent = ::getpid();
        pid_ = ::fork();
        if (pid_ < 0) {
            return false;
        }
        if (pid_ == 0) {
            // SIGTERM, not the suite's SIGKILL: this test attaches gdb to the
            // server while it runs, and the kernel does not allow ptrace of a
            // process that carries a death signal it cannot receive (EACCES,
            // "Operation not permitted"). SIGTERM is what the server handles
            // anyway (serve() stops on it), so a killed test still reaps it.
            if (!ws::test::set_parent_death_signal(SIGTERM) || ::getppid() != parent) {
                ::_exit(127);
            }
            // The ready file's inode is this test's own: a file left in the same
            // directory by an earlier test (Server::start writes one, and a
            // directory is unique per test) is never what this loop waits for.
            ::unlink(ready.c_str());
            const int logfd = ::open(log.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
            if (logfd >= 0) {
                ::dup2(logfd, STDOUT_FILENO);
                ::dup2(logfd, STDERR_FILENO);
            }
            const char *argv[] = {WS_CONTROL,     "--control",       sock.c_str(),           "--ready",
                                  ready.c_str(), "--config",        config.c_str(),         "--request-timeout-seconds",
                                  "5",           "--max-clients",   "8",                    "--max-clients-per-uid",
                                  "8",           "--read-only-clients", "8",               "--cleanup-timeout-seconds",
                                  "1",           nullptr};
            ::execv(argv[0], const_cast<char **>(argv));
            ::_exit(127);
        }
        // Ready AND the pid reaped-then-checked: waitpid() reaps an exited
        // child, so asking it first and then looking for the file reads a
        // server that has already gone as one that is starting (under a
        // sanitizer build this test then sent its request to a dead server and
        // saw "read config ...: no such file").
        bool exited = false;
        for (int i = 0; i < 4000; ++i) {
            if (::waitpid(pid_, nullptr, WNOHANG) == pid_) {
                exited = true;
                break;
            }
            if (::access(ready.c_str(), R_OK) == 0) {
                break;
            }
            ::usleep(5000);
        }
        if (exited || ::access(ready.c_str(), R_OK) != 0) {
            pid_ = -1;
            return false;
        }
        // The child writes the ready file before it listens; the connect below
        // is what makes the next request's connection succeed.
        for (int i = 0; i < 3000; ++i) {
            const int fd = connect_sock(sock);
            if (fd >= 0) {
                ::close(fd);
                break;
            }
            ::usleep(2000);
        }
        return true;
    }

    // socket: a path to the same server through another name (a symlink).
    // stdin_stdout_stderr: where the request's three descriptors land. A test
    // whose request is expected to fail writes /dev/null, so one file it reads
    // keeps no other test's output.
    Reply request(const std::vector<std::string> &argv, const std::string &socket = {},
                  const std::string &stdin_stdout_stderr = {}) {
        Reply reply;
        const int fd = connect_sock(socket.empty() ? dir_ + "/s/control.sock" : socket);
        if (fd < 0) {
            reply.fail = "connect";
            return reply;
        }
        std::vector<std::string> paths;
        std::vector<int> rights;
        ++requests_;
        for (const char *name : {"stdin", "stdout", "stderr"}) {
            if (!stdin_stdout_stderr.empty()) {
                // The file grows behind any output already in it: the read
                // below starts at its start, and a reply's lines come last.
                rights.push_back(::open(stdin_stdout_stderr.c_str(), O_RDWR | O_CLOEXEC));
                continue;
            }
            // One set of files per request, numbered: a test asks twice and
            // reads each reply's output back with those files.
            const std::string path = dir_ + "/" + std::to_string(requests_) + "-" + name;
            paths.push_back(path);
            rights.push_back(::open(path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600));
        }
        const std::string line = request_line(argv);
        if (!send_with_fds(fd, line, rights)) {
            reply.fail = "sendmsg";
        } else {
            std::string wire;
            const int seconds = 20;
            for (int tries = 0; tries < seconds * 5 && wire.find('\n') == std::string::npos; ++tries) {
                const std::string chunk = read_line(fd, 1);
                wire += chunk.find('\n') == std::string::npos ? chunk : chunk.substr(0, chunk.find('\n'));
                if (wire.empty()) {
                    // The server answers only when the start completes.
                    ::usleep(200000);
                }
            }
            auto parsed = ws::json::parse(wire);
            if (!parsed || !parsed->is_object()) {
                reply.fail = "reply not json: " + wire;
            } else if (const ws::json::Value *code = parsed->field("exit")) {
                reply.exit = static_cast<int>(code->integer());
                if (const ws::json::Value *error = parsed->field("error");
                    error != nullptr && error->kind() == ws::json::Value::Kind::String) {
                    reply.error_text = error->str();
                }
            }
        }
        ::close(fd);
        for (int file : rights) {
            ::close(file);
        }
        if (paths.size() == 3) {
            reply.stdout_text = slurp(paths[1]);
            reply.stderr_text = slurp(paths[2]);
        } else if (!stdin_stdout_stderr.empty()) {
            // One shared file: the reply is the LAST line, so what came before
            // it in the file is dropped. Read only after the connection closed,
            // which the server does after both its reply and its shutdown.
            const std::string all = slurp(stdin_stdout_stderr);
            const auto last = all.rfind('\n', all.size() >= 2 ? all.size() - 2 : 0);
            reply.stdout_text = all.substr(last == std::string::npos ? 0 : last + 1);
            reply.stderr_text = all;
        }
        return reply;
    }

    pid_t pid() const { return pid_; }

    // The stdout/stderr of request NUMBER, named as request() names them, so a
    // caller reads one request's output after later requests too.
    std::string stdout_of(int request) const { return stdio_of(request, "stdout"); }
    std::string stderr_of(int request) const { return stdio_of(request, "stderr"); }
    std::string log() const { return slurp(dir_ + "/server.log"); }

    // stop ends the server here rather than in the destructor: SIGTERM, then
    // SIGKILL if it outlives a short grace, then the wait that reaps it.
    void stop() {
        if (pid_ <= 0) {
            return;
        }
        ::kill(pid_, SIGTERM);
        for (int i = 0; i < 100 && ::waitpid(pid_, nullptr, WNOHANG) != pid_; ++i) {
            ::usleep(5000);
        }
        ::kill(pid_, SIGKILL);
        ::waitpid(pid_, nullptr, 0);
        pid_ = -1;
    }

private:
    std::string stdio_of(int request, const char *stream) const {
        return dir_ + "/" + std::to_string(request) + "-" + stream;
    }

    std::string dir_;
    PluginServer plugin_;
    pid_t pid_ = -1;
    // The number the last request() took; the first is 1.
    int requests_ = 0;
};

constexpr int kReplySeconds = 10;

// round_trip_status sends one request over a fresh connection with the three
// descriptors on FILES under DIR (1-stdin, 1-stdout, 1-stderr) and returns the
// reply's exit code, or -1 when the reply is not a JSON object with one.
inline int round_trip_status(const std::string &dir) {
    const int fd = connect_sock(dir + "/s/control.sock");
    if (fd < 0) {
        return -1;
    }
    std::vector<int> rights;
    rights.push_back(::open((dir + "/1-stdin").c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600));
    rights.push_back(::open((dir + "/1-stdout").c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600));
    rights.push_back(::open((dir + "/1-stderr").c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600));
    std::string wire;
    if (send_with_fds(fd, request_line({"status"}), rights)) {
        // The reply's line, then the server's shutdown of its end. The request
        // child has exited and closed its descriptors before either, so its
        // stderr file is complete when the reply line arrives (an HTTP-style
        // loop that stops at the newline reads before the child flushed).
        wire = read_line(fd, kReplySeconds);
        char buf[4096];
        while (::read(fd, buf, sizeof buf) > 0) {
        }
    }
    ::close(fd);
    for (int file : rights) {
        ::close(file);
    }
    auto parsed = ws::json::parse(wire.substr(0, wire.find('\n')));
    if (!parsed || !parsed->is_object() || parsed->field("exit") == nullptr) {
        return -1;
    }
    return static_cast<int>(parsed->field("exit")->integer());
}

} // namespace ws
