// SPDX-License-Identifier: GPL-2.0-or-later
//
// See control_client.hpp. libc that ovl::sys does not wrap (socket, sendmsg,
// SCM_RIGHTS, poll) is called here, the same boundary control_server.cpp uses.
// The fork is not edited (R9).

#include "core/control_client.hpp"
#include "core/path_util.hpp"

#include "core/control_config.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string_view>

namespace ws::control {
namespace {

const char *program_name(Program program) {
    return program == Program::Workspace ? "workspace" : "workspaced";
}

std::string marshal_request(const Call &request) {
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("argv", json::Value::strings(request.argv));
    if (request.quiet) {
        fields.emplace_back("quiet", json::Value::boolean(true));
    }
    if (!request.tips.empty()) {
        fields.emplace_back("tips", json::Value::strings(request.tips));
    }
    return json::Value::object(std::move(fields)).dump();
}

std::string wire_line(const Call &request, bool &newline) {
    newline = true;
    switch (request.framing) {
    case Framing::Closed:
        newline = false;
        return "{\"argv\":[\"status\"]}";
    case Framing::Malformed:
        return "{not json}";
    case Framing::Truncated:
        return "{\"argv\":[\"status\"]}";
    case Framing::Request:
    case Framing::Busy:
        break;
    }
    return marshal_request(request);
}

struct Socket {
    int fd = -1;
    Socket() = default;
    ~Socket() { close_now(); }
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
    void close_now() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
};

int connect_unix(const std::string &path, std::string &error) {
    if (path.size() >= sizeof(sockaddr_un::sun_path)) {
        error = "client: connect to the pipeline daemon at " + path + " (set $" + std::string(kControlEnv) +
                ", or pass -config to run locally): path longer than sockaddr_un.sun_path";
        return -1;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = "client: connect to the pipeline daemon at " + path + " (set $" + std::string(kControlEnv) +
                ", or pass -config to run locally): socket: " + go_errno_text(errno);
        return -1;
    }
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.data(), path.size());
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        error = "client: connect to the pipeline daemon at " + path + " (set $" + std::string(kControlEnv) +
                ", or pass -config to run locally): dial unix " + path + ": connect: " + go_errno_text(errno);
        ::close(fd);
        return -1;
    }
    return fd;
}

bool send_line(int fd, const std::string &bytes, const std::vector<int> &rights, std::string &error) {
    iovec iov {};
    iov.iov_base = const_cast<char *>(bytes.data());
    iov.iov_len = bytes.size();
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    std::vector<char> control(rights.empty() ? 0 : CMSG_SPACE(rights.size() * sizeof(int)));
    if (!rights.empty()) {
        msg.msg_control = control.data();
        msg.msg_controllen = control.size();
        cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(rights.size() * sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), rights.data(), rights.size() * sizeof(int));
    }
    const ssize_t n = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
    if (n < 0) {
        if (errno == EPIPE || errno == ECONNRESET) {
            // daemon.go:1555-1560: a daemon at its cap answers and closes before
            // reading; the answer is still read below.
            return true;
        }
        error = go_errno_text(errno);
        return false;
    }
    if (static_cast<std::size_t>(n) != bytes.size()) {
        error = "short write of " + std::to_string(n) + " bytes";
        return false;
    }
    return true;
}

std::string parse_failure(std::string_view raw, const std::string &why) {
    return "client: parse reply " + go_quote(raw) + ": " + why;
}

bool parse_reply(std::string_view raw, Reply &reply, std::string &error) {
    std::vector<std::pair<std::string, JsonMember>> fields;
    std::string decode_error;
    if (!go_json_members(raw, "engine.controlReply", fields, decode_error)) {
        error = parse_failure(raw, decode_error);
        return false;
    }
    for (const auto &[key, value] : fields) {
        if (key == "exit") {
            if (value.kind != "number" || !go_json_int64_takes(value.text)) {
                const std::string what = value.kind == "number" ? "number " + value.text : value.kind;
                error = parse_failure(raw, go_json_field_type_error(what, "controlReply", "exit", "int"));
                return false;
            }
            reply.exit_code = static_cast<int>(go_json_int64(value.text));
        } else if (key == "error") {
            if (value.kind == "null") continue;
            if (value.kind != "string") {
                error = parse_failure(raw, go_json_field_type_error(value.kind, "controlReply", "error", "string"));
                return false;
            }
            reply.error = value.text;
        } else if (key == "request") {
            if (value.kind == "null") continue;
            if (value.kind != "string") {
                error = parse_failure(raw, go_json_field_type_error(value.kind, "controlReply", "request", "string"));
                return false;
            }
            reply.request = value.text;
        }
    }
    for (const auto &[key, value] : fields) {
        if (key != "folder_head" || value.kind == "null") continue;
        if (value.kind != "array") {
            error = parse_failure(raw, go_json_field_type_error(value.kind, "controlReply", "folder_head", "[]string"));
            return false;
        }
        for (std::size_t i = 0; i < value.items.size(); ++i) {
            const JsonMember &item = value.items[i];
            if (item.kind == "null") {
                reply.folder_head.emplace_back();
            } else if (item.kind == "string") {
                reply.folder_head.push_back(item.text);
            } else {
                error = parse_failure(raw, "json: cannot unmarshal " + item.kind + " into controlReply.folder_head." +
                                               std::to_string(i) + " of type string");
                return false;
            }
        }
    }
    return true;
}

void print_refusal(const Call &request, const Reply &reply) {
    // daemon.go:1574 indexes argv[0]. An empty argv is a corpus framing case,
    // not a workspace request; indexing it would panic in Go, so this client
    // prints only when a command name exists.
    if (request.refusal_fd < 0 || request.argv.empty() || reply.error.empty()) {
        return;
    }
    const std::string line = std::string(program_name(request.program)) + ": daemon refused " + request.argv[0] +
                             " (request " + reply.request + "): " + reply.error + "\n";
    const ssize_t n = ::write(request.refusal_fd, line.data(), line.size());
    (void)n;
}

std::string read_reply(Socket &sock, const std::string &path, std::chrono::milliseconds deadline, bool &timed_out,
                       bool (*cancelled)(), bool &canceled) {
    timed_out = false;
    canceled = false;
    const auto start = std::chrono::steady_clock::now();
    std::string buf;
    while (buf.find('\n') == std::string::npos) {
        if (cancelled != nullptr && cancelled()) {
            canceled = true;
            sock.close_now();
            return {};
        }
        int wait = -1;
        if (deadline.count() > 0) {
            const auto left = deadline - std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
            if (left.count() <= 0) {
                timed_out = true;
                sock.close_now();
                return {};
            }
            wait = static_cast<int>(left.count());
        }
        pollfd pfd {};
        pfd.fd = sock.fd;
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, wait);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (cancelled != nullptr && cancelled()) {
                canceled = true;
                sock.close_now();
                return {};
            }
            return "client: the daemon at " + path + " closed the connection without an exit status: " + go_errno_text(errno);
        }
        if (pr == 0) {
            timed_out = true;
            sock.close_now();
            return {};
        }
        char tmp[4096];
        const ssize_t n = ::read(sock.fd, tmp, sizeof tmp);
        // Go checks ctx.Err() right after ReadBytes returns, before testing the
        // read error (daemon.go:1600-1603): a reply that arrived while the stop
        // signal was being delivered is discarded as cancelled, not parsed.
        if (cancelled != nullptr && cancelled()) {
            canceled = true;
            sock.close_now();
            return {};
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return "client: the daemon at " + path + " closed the connection without an exit status: read unix @->" +
                   path + ": read: " + go_errno_text(errno);
        }
        if (n == 0) {
            return "client: the daemon at " + path + " closed the connection without an exit status: EOF";
        }
        buf.append(tmp, static_cast<std::size_t>(n));
        if (buf.size() > (1u << 20)) {
            return "client: the daemon at " + path + " sent a reply longer than 1048576 bytes without a newline";
        }
    }
    if (cancelled != nullptr && cancelled()) {
        canceled = true;
        sock.close_now();
        return {};
    }
    Reply reply;
    std::string error;
    const auto nl = buf.find('\n');
    if (!parse_reply(buf.substr(0, nl + 1), reply, error)) {
        return error;
    }
    // Stash the parsed reply in the buffer's place by returning a sentinel the
    // caller does not use: the parsed reply is written through an out parameter.
    return buf.substr(0, nl + 1);
}

} // namespace

std::string dial_control(Program program, std::string &path) {
    const std::string env = sysx::get_env(kControlEnv);
    if (!env.empty()) {
        path = env;
        return {};
    }
#ifdef WS_TESTHOOKS
    if (program == Program::Workspace) {
        path.clear();
        return "a test build refuses the live service's default control socket " + std::string(kLiveSocket) + ": set $" +
               std::string(kControlEnv) + " to the instance you mean";
    }
#else
    (void)program;
#endif
    path = std::string(kLiveSocket);
    return {};
}

Outcome call(const Call &request) {
    Outcome out;
    std::string path;
    const std::string usage = dial_control(request.program, path);
    if (!usage.empty()) {
        out.usage = true;
        out.error = usage;
        return out;
    }
    if (request.framing == Framing::Busy) {
        // protocol_corpus_test.go busy: the first connection holds the unread
        // slot; the second is answered with exit 75 before it sends. The 50 ms
        // is the pause that test measured so the daemon accepts the hold first.
        Socket hold;
        if (hold.fd = connect_unix(path, out.error); hold.fd < 0) {
            return out;
        }
        pollfd pause {};
        pause.fd = -1;
        ::poll(&pause, 0, 50);
        Socket sock;
        if (sock.fd = connect_unix(path, out.error); sock.fd < 0) {
            return out;
        }
        bool timed_out = false;
        bool canceled = false;
        const std::string raw = read_reply(sock, path, request.deadline, timed_out, request.cancelled, canceled);
        if (canceled) {
            out.error = "context canceled";
            return out;
        }
        if (timed_out) {
            out.error = "client: request deadline exceeded reading the reply from " + path +
                        " (connection closed; the daemon treats that as a hangup)";
            return out;
        }
        if (raw.rfind("client:", 0) == 0) {
            out.error = raw;
            return out;
        }
        if (!parse_reply(raw, out.reply, out.error)) {
            return out;
        }
        out.replied = true;
        out.exit_code = out.reply.exit_code;
        print_refusal(request, out.reply);
        return out;
    }
    Socket sock;
    if (sock.fd = connect_unix(path, out.error); sock.fd < 0) {
        return out;
    }
    bool newline = true;
    const std::string line = wire_line(request, newline);
    std::string bytes = line;
    if (newline) {
        bytes.push_back('\n');
    }
    std::vector<int> rights;
    rights.push_back(request.stdin_fd);
    rights.push_back(request.stdout_fd);
    rights.push_back(request.stderr_fd);
    rights.insert(rights.end(), request.extra_fds.begin(), request.extra_fds.end());
    std::string send_error;
    if (!send_line(sock.fd, bytes, rights, send_error)) {
        out.error = "client: send request to " + path + ": " + send_error;
        return out;
    }
    if (request.framing == Framing::Closed) {
        ::shutdown(sock.fd, SHUT_WR);
    }
    bool timed_out = false;
    bool canceled = false;
    const std::string raw = read_reply(sock, path, request.deadline, timed_out, request.cancelled, canceled);
    if (canceled) {
        out.error = "context canceled";
        return out;
    }
    if (timed_out) {
        out.error = "client: request deadline exceeded reading the reply from " + path +
                    " (connection closed; the daemon treats that as a hangup)";
        return out;
    }
    if (raw.rfind("client:", 0) == 0) {
        out.error = raw;
        return out;
    }
    if (!parse_reply(raw, out.reply, out.error)) {
        return out;
    }
    out.replied = true;
    out.exit_code = out.reply.exit_code;
    print_refusal(request, out.reply);
    return out;
}

} // namespace ws::control
