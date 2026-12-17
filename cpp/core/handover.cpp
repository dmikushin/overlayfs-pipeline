// SPDX-License-Identifier: GPL-2.0-or-later
//
// See handover.hpp. libc that ovl::sys does not wrap (socket, sendmsg, fork,
// execve, setsid) is called in this file, the same boundary control_server.cpp
// uses. The fork is not edited (R9).

#include "core/handover.hpp"

#include "core/audit.hpp"
#include "core/control_protocol.hpp"
#include "core/identity.hpp"
#include "core/json_go.hpp"
#include "core/lock.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"
#include "sys/process.hpp"

#include <fcntl.h>
#include <limits.h>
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
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <vector>

extern char **environ;

namespace ws::handover {
namespace {

std::string go_duration(int seconds) {
    if (seconds >= 60 && seconds % 60 == 0) {
        return std::to_string(seconds / 60) + "m0s";
    }
    return std::to_string(seconds) + "s";
}

void close_fd(int &fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

// golang.org/x/sys/unix SockaddrUnix: length is family + name + NUL, and an
// abstract name (leading '@', stored as a leading NUL) does not count that NUL.
bool fill_unix_addr(std::string_view path, sockaddr_un &addr, socklen_t &len, std::string &error) {
    std::memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) {
        error = "notify " + std::string(path) + ": path longer than sockaddr_un";
        return false;
    }
    const bool abstract = !path.empty() && path[0] == '@';
    if (abstract) {
        addr.sun_path[0] = '\0';
        std::memcpy(addr.sun_path + 1, path.data() + 1, path.size() - 1);
    } else {
        std::memcpy(addr.sun_path, path.data(), path.size());
    }
    len = static_cast<socklen_t>(2 + path.size() + 1);
    if (abstract) {
        --len;
    }
    return true;
}

bool send_unix(int fd, std::string_view payload, const int *right, const sockaddr_un &addr, socklen_t len,
               std::string &error, std::string_view what) {
    iovec iov {};
    iov.iov_base = const_cast<char *>(payload.data());
    iov.iov_len = payload.size();
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
    msghdr msg {};
    msg.msg_name = const_cast<sockaddr_un *>(&addr);
    msg.msg_namelen = len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (right != nullptr) {
        std::memset(control, 0, sizeof control);
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), right, sizeof(int));
    }
    for (;;) {
        const ssize_t n = ::sendmsg(fd, &msg, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            error = "notify " + std::string(what) + ": " + go_errno_text(errno);
            return false;
        }
        return true;
    }
}

std::string read_file(const std::string &path, std::string &error) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error = "open " + path + ": " + go_errno_text(errno);
        return {};
    }
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            error = "read " + path + ": " + go_errno_text(errno);
            ::close(fd);
            return {};
        }
        if (n == 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return out;
}

std::string hex_byte(unsigned v) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out(2, '0');
    out[0] = kDigits[(v >> 4) & 0xf];
    out[1] = kDigits[v & 0xf];
    return out;
}

// Compact SHA-256 (FIPS 180-4). One function, no library: checkRelease hashes
// the release the predecessor is about to exec, and that hash has to be the
// hash SHA256SUMS was written with.
void sha256_block(uint32_t state[8], const uint8_t block[64]) {
    static constexpr uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16) |
               (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = (w[i - 15] >> 7 | w[i - 15] << 25) ^ (w[i - 15] >> 18 | w[i - 15] << 14) ^ (w[i - 15] >> 3);
        const uint32_t s1 = (w[i - 2] >> 17 | w[i - 2] << 15) ^ (w[i - 2] >> 19 | w[i - 2] << 13) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4], f = state[5], g = state[6],
             h = state[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = (e >> 6 | e << 26) ^ (e >> 11 | e << 21) ^ (e >> 25 | e << 7);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = h + S1 + ch + k[i] + w[i];
        const uint32_t S0 = (a >> 2 | a << 30) ^ (a >> 13 | a << 19) ^ (a >> 22 | a << 10);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

std::string sha256_bytes(const uint8_t *data, std::size_t n) {
    uint32_t state[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t block[64];
    std::size_t off = 0;
    while (n - off >= 64) {
        sha256_block(state, data + off);
        off += 64;
    }
    std::memset(block, 0, sizeof block);
    const std::size_t tail = n - off;
    if (tail > 0) {
        std::memcpy(block, data + off, tail);
    }
    block[tail] = 0x80;
    if (tail >= 56) {
        sha256_block(state, block);
        std::memset(block, 0, sizeof block);
    }
    const uint64_t bits = uint64_t(n) * 8;
    for (int i = 0; i < 8; ++i) {
        block[63 - i] = static_cast<uint8_t>(bits >> (8 * i));
    }
    sha256_block(state, block);
    std::string hex;
    hex.reserve(64);
    for (uint32_t word : state) {
        for (int shift = 24; shift >= 0; shift -= 8) {
            hex += hex_byte((word >> shift) & 0xff);
        }
    }
    return hex;
}

std::expected<std::vector<std::string>, std::string> verify_manifest(const std::string &dir) {
    const std::string sums_path = dir + "/SHA256SUMS";
    std::string error;
    const std::string sums = read_file(sums_path, error);
    if (!error.empty()) {
        return std::unexpected("release " + dir + " has no SHA256SUMS (" + error + "); refusing to start it");
    }
    std::string text = sums;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    std::vector<std::string> names;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) {
            end = text.size();
        }
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        if (line.empty()) {
            continue;
        }
        const std::size_t cut = line.find("  ");
        if (cut == std::string::npos || line.find('/', cut + 2) != std::string::npos) {
            return std::unexpected("release " + dir + ": SHA256SUMS line " + ws::go_quote(line) +
                                   " is not `HASH  NAME`; refusing to start it");
        }
        const std::string want = line.substr(0, cut);
        const std::string name = line.substr(cut + 2);
        if (name.find('/') != std::string::npos) {
            return std::unexpected("release " + dir + ": SHA256SUMS line " + ws::go_quote(line) +
                                   " is not `HASH  NAME`; refusing to start it");
        }
        const std::string file = dir + "/" + name;
        const std::string body = read_file(file, error);
        if (!error.empty()) {
            return std::unexpected("release " + dir + ": " + error + "; refusing to start it");
        }
        if (sha256_hex(body) != want) {
            return std::unexpected("release " + dir + ": " + name +
                                   " does not match its SHA256SUMS; refusing to start it");
        }
        names.push_back(name);
    }
    return names;
}

std::expected<void, std::string> check_release(const std::string &path) {
    char resolved[PATH_MAX];
    if (::realpath(path.c_str(), resolved) == nullptr) {
        return std::unexpected("resolve " + path + ": " + go_errno_text(errno));
    }
    const std::string exe = resolved;
    const std::size_t slash = exe.find_last_of('/');
    const std::string dir = slash == std::string::npos ? std::string() : exe.substr(0, slash);
    const std::string base = slash == std::string::npos ? exe : exe.substr(slash + 1);
    auto names = verify_manifest(dir);
    if (!names) {
        return std::unexpected(names.error());
    }
    bool listed = false;
    for (const std::string &name : *names) {
        if (name == base) {
            listed = true;
        }
    }
    if (!listed) {
        return std::unexpected("release " + dir + ": SHA256SUMS does not list " + base + "; refusing to start it");
    }
    struct stat st {};
    const std::string bin = dir + "/bin";
    if (::lstat(bin.c_str(), &st) == 0) {
        auto bin_names = verify_manifest(bin);
        if (!bin_names) {
            return std::unexpected(bin_names.error());
        }
    } else if (errno != ENOENT) {
        return std::unexpected("release " + dir + ": " + go_errno_text(errno) + "; refusing to start it");
    }
    // The pipe is owned here for the whole of this function: each end is a
    // UniqueFd that closes it exactly once, on every path (the fork failure
    // included), so no number a local still holds can be closed twice. The
    // child gets the numbers and exits through _exit, which closes nothing.
    int raw[2] = {-1, -1};
    if (::pipe2(raw, O_CLOEXEC) != 0) {
        return std::unexpected(std::string("pipe: ") + go_errno_text(errno));
    }
    ovl::sys::UniqueFd rd(raw[0]);
    ovl::sys::UniqueFd wr(raw[1]);
    const pid_t pid = ::fork();
    if (pid < 0) {
        return std::unexpected(std::string("fork: ") + go_errno_text(errno));
    }
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, 0);
        ::setsid();
        ::dup2(wr, STDOUT_FILENO);
        ::dup2(wr, STDERR_FILENO);
        const int devnull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::close(devnull);
        }
        // Drop the handover variable so a successor probing its own release
        // does not take the inherited descriptors of this process.
        ::unsetenv(std::string(kEnv).c_str());
        char arg1[] = "handover";
        char *argv[] = {const_cast<char *>(exe.c_str()), arg1, nullptr};
        ::execv(exe.c_str(), argv);
        _exit(127);
    }
    wr.reset();
    std::string out;
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(rd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
        if (out.find("workspaced handover PREFIX") != std::string::npos) {
            break;
        }
        if (out.size() > 1 << 20) {
            break;
        }
    }
    rd.reset();
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (out.find("workspaced handover PREFIX") == std::string::npos) {
        return std::unexpected("release " + dir +
                               " has no socket handover (a release from before it); a switch to it needs a restart, "
                               "which terminates requests in flight");
    }
    return {};
}

} // namespace

std::atomic<int> g_signal_pipe[2][2] = {{std::atomic<int> {-1}, std::atomic<int> {-1}},
                                        {std::atomic<int> {-1}, std::atomic<int> {-1}}};

namespace {

void on_signal(int sig) {
    const int saved_errno = errno;
    // The slot holds -1 or a number this process never closes (SignalPipe):
    // the write cannot land on a number a later open took. The handler only
    // writes; the serve loop logs SIGHUP and stop signals.
    const int fd = g_signal_pipe[sig == SIGUSR2 ? 1 : 0][SignalPipe::WRITE].load(std::memory_order_relaxed);
    if (fd >= 0) {
        const char byte = sig == SIGUSR2 ? 2 : (sig == SIGHUP ? 3 : (sig == SIGINT ? 'i' : 't'));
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

// A completion writes a distinct byte, so the accept loop can distinguish it
// from SIGUSR2. This lets it preserve one SIGUSR2 received while a handover
// runs, exactly as Go's buffered handoverRequests channel does.
void wake_loop() {
    const int fd = g_signal_pipe[1][SignalPipe::WRITE].load(std::memory_order_relaxed);
    if (fd >= 0) {
        const char byte = 3;
        const ssize_t n = ::write(fd, &byte, 1);
        (void)n;
    }
}

int bind_listener(const std::string &path, std::string &error) {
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
    const socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), len) != 0) {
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

bool write_all(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const ssize_t n = ::write(fd, bytes.data(), bytes.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

std::string read_line(int fd) {
    std::string data;
    char buf[4096];
    while (data.find('\n') == std::string::npos && data.size() < static_cast<std::size_t>(ws::control::kMaxRequest)) {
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
        data.append(buf, static_cast<std::size_t>(n));
    }
    return data;
}

void place_fds(int fds[5]) {
    for (int i = 0; i < 5; ++i) {
        if (fds[i] >= kControlFd && fds[i] <= kReadyFd) {
            const int moved = ::fcntl(fds[i], F_DUPFD, kReadyFd + 1);
            if (moved >= 0) {
                fds[i] = moved;
            }
        }
    }
    for (int i = 0; i < 5; ++i) {
        if (fds[i] != kControlFd + i) {
            ::dup2(fds[i], kControlFd + i);
            ::close(fds[i]);
        }
        ::fcntl(kControlFd + i, F_SETFD, 0);
    }
}

std::string child_status_text(int status) {
    if (WIFEXITED(status)) {
        return "exit status " + std::to_string(WEXITSTATUS(status));
    }
    if (WIFSIGNALED(status)) {
        return std::string("signal: ") + strsignal(WTERMSIG(status));
    }
    return "unknown wait status";
}

} // namespace

Inherited::Inherited(Inherited &&other) noexcept { *this = std::move(other); }

Inherited &Inherited::operator=(Inherited &&other) noexcept {
    if (this != &other) {
        release();
        control = other.control;
        control_lock = other.control_lock;
        plugin = other.plugin;
        plugin_lock = other.plugin_lock;
        ready = other.ready;
        other.control = other.control_lock = other.plugin = other.plugin_lock = other.ready = -1;
    }
    return *this;
}

Inherited::~Inherited() { release(); }

void Inherited::release() noexcept {
    close_fd(control);
    close_fd(control_lock);
    close_fd(plugin);
    close_fd(plugin_lock);
    close_fd(ready);
}

std::string sha256_hex(std::string_view bytes) {
    return sha256_bytes(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
}

std::string usage_line() {
    return "usage: workspaced handover PREFIX (absolute; the daemons run PREFIX/current/workspaced)";
}

std::string record_body(const Record &record) {
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("old_pid", json::Value::integer(record.old_pid));
    if (record.new_pid != 0) {
        fields.emplace_back("new_pid", json::Value::integer(record.new_pid));
    }
    if (!record.new_exe.empty()) {
        fields.emplace_back("new_exe", json::Value::string(record.new_exe));
    }
    fields.emplace_back("in_flight", json::Value::integer(record.in_flight));
    fields.emplace_back("outcome", json::Value::string(record.outcome));
    fields.emplace_back("time", json::Value::string(record.time));
    return json::Value::object(std::move(fields)).dump();
}

std::expected<void, IoError> write_record(std::string_view control_path, const Record &record) {
    const std::string body = record_body(record) + "\n";
    return atomic_write(std::string(control_path) + ".handover", body);
}

std::expected<std::optional<Inherited>, std::string> take_inherited() {
    if (sysx::get_env(kEnv).empty()) {
        return std::optional<Inherited> {};
    }
    ::unsetenv(std::string(kEnv).c_str());
    auto fail = [](int fd, const char *name, const std::string &why) {
        return std::unexpected("daemon: handover: descriptor " + std::to_string(fd) + " (" + name + "): " + why);
    };
    auto listener_ok = [&](int fd, const char *name) -> std::expected<void, std::string> {
        if (::fcntl(fd, F_GETFD) < 0) {
            return fail(fd, name, go_errno_text(errno));
        }
        int type = 0;
        socklen_t len = sizeof type;
        if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_STREAM) {
            return fail(fd, name, "not a unix listener");
        }
        int accepting = 0;
        len = sizeof accepting;
        if (::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &len) != 0 || accepting == 0) {
            return fail(fd, name, "not a unix listener");
        }
        return {};
    };
    if (auto ok = listener_ok(kControlFd, "control"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = listener_ok(kPluginFd, "plugin"); !ok) {
        return std::unexpected(ok.error());
    }
    if (::fcntl(kControlLockFd, F_GETFD) < 0) {
        return fail(kControlLockFd, "control-lock", go_errno_text(errno));
    }
    if (::fcntl(kPluginLockFd, F_GETFD) < 0) {
        return fail(kPluginLockFd, "plugin-lock", go_errno_text(errno));
    }
    if (::fcntl(kReadyFd, F_GETFD) < 0) {
        return fail(kReadyFd, "handover-ready", go_errno_text(errno));
    }
    for (int fd = kControlFd; fd <= kReadyFd; ++fd) {
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    Inherited inh;
    inh.control = kControlFd;
    inh.control_lock = kControlLockFd;
    inh.plugin = kPluginFd;
    inh.plugin_lock = kPluginLockFd;
    inh.ready = kReadyFd;
    return std::optional<Inherited> {std::move(inh)};
}

std::expected<int, std::string> dup_listener(int fd, std::string_view name) {
    const int dup = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (dup < 0) {
        return std::unexpected("dup " + std::string(name) + " listener: " + go_errno_text(errno));
    }
    return dup;
}

std::expected<void, std::string> sd_notify(std::string_view state) {
    const std::string path = sysx::get_env("NOTIFY_SOCKET");
    if (path.empty()) {
        return {};
    }
    sockaddr_un addr {};
    socklen_t len = 0;
    std::string error;
    if (!fill_unix_addr(path, addr, len, error)) {
        return std::unexpected(error);
    }
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return std::unexpected("notify " + path + ": socket: " + go_errno_text(errno));
    }
    if (!send_unix(fd, state, nullptr, addr, len, error, path + " \"" + std::string(state) + "\"")) {
        ::close(fd);
        return std::unexpected(error);
    }
    int pipes[2] = {-1, -1};
    if (::pipe2(pipes, O_CLOEXEC | O_NONBLOCK) != 0) {
        ::close(fd);
        return std::unexpected(std::string("pipe: ") + go_errno_text(errno));
    }
    if (!send_unix(fd, "BARRIER=1", &pipes[1], addr, len, error, path + " BARRIER=1")) {
        ::close(pipes[0]);
        ::close(pipes[1]);
        ::close(fd);
        return std::unexpected(error);
    }
    ::close(pipes[1]);
    ::close(fd);
    pollfd pfd {};
    pfd.fd = pipes[0];
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 30000);
    if (pr == 0) {
        ::close(pipes[0]);
        return std::unexpected("notify: systemd did not confirm \"" + std::string(state) + "\" within 30s");
    }
    char one = 0;
    const ssize_t n = ::read(pipes[0], &one, 1);
    ::close(pipes[0]);
    if (n < 0 && errno != EAGAIN) {
        return std::unexpected("notify: " + go_errno_text(errno));
    }
    return {};
}

std::expected<void, std::string> report_ready(ovl::sys::UniqueFd ready, std::string_view control_path) {
    const std::string pid_body = std::to_string(sysx::get_pid()) + "\n";
    if (auto wrote = atomic_write(std::string(control_path) + ".pid", pid_body); !wrote) {
        std::fprintf(stderr, "daemon: pid file not written: a handover cannot find this daemon: %s\n",
                     wrote.error().to_string().c_str());
    }
    const std::string state = "MAINPID=" + std::to_string(sysx::get_pid()) + "\nREADY=1";
    if (auto noted = sd_notify(state); !noted) {
        std::fprintf(stderr, "systemd notification failed: %s\n", noted.error().c_str());
    }
    // READY is the last owner of the descriptor: it closes on return, on the
    // failure path and the success path alike, and the caller has no copy to
    // close again.
    if (!write_all(ready, "ready\n")) {
        const std::string why = go_errno_text(errno);
        return std::unexpected("daemon: handover: readiness not reported; the predecessor keeps serving and stops this daemon: " +
                               why);
    }
    return {};
}

std::expected<Successor, StartFailure> start_successor(const StartRequest &request) {
    auto fail = [](std::string error, int pid = 0, std::string exe = {}) {
        return std::unexpected(StartFailure {std::move(error), pid, std::move(exe)});
    };
    if (request.path.empty() || request.path.front() != '/') {
        return fail("the daemon was started as " + ws::go_quote(request.path) +
                    ", not by an absolute path (PREFIX/current/workspaced), so the new release cannot be found");
    }
    if (auto checked = check_release(request.path); !checked) {
        return fail(checked.error());
    }
    auto control = dup_listener(request.control_fd, "control");
    if (!control) {
        return fail(control.error());
    }
    auto plugin = dup_listener(request.plugin_fd, "plugin");
    if (!plugin) {
        ::close(*control);
        return fail(plugin.error());
    }
    const int lock_dup = ::fcntl(request.control_lock_fd, F_DUPFD_CLOEXEC, 0);
    const int plugin_lock_dup = ::fcntl(request.plugin_lock_fd, F_DUPFD_CLOEXEC, 0);
    int ready[2] = {-1, -1};
    if (lock_dup < 0 || plugin_lock_dup < 0 || ::pipe2(ready, O_CLOEXEC) != 0) {
        ::close(*control);
        ::close(*plugin);
        if (lock_dup >= 0) {
            ::close(lock_dup);
        }
        if (plugin_lock_dup >= 0) {
            ::close(plugin_lock_dup);
        }
        return fail(std::string("pipe: ") + go_errno_text(errno));
    }
    // Built before fork: the child of a multithreaded server may only call
    // async-signal-safe functions before exec (a worker can hold the malloc lock).
    std::vector<std::string> env_store;
    for (char **env = environ; env != nullptr && *env != nullptr; ++env) {
        const std::string entry = *env;
        if (entry.starts_with(std::string(kEnv) + "=")) {
            continue;
        }
        env_store.push_back(entry);
    }
    env_store.push_back(std::string(kEnv) + "=1");
    std::vector<char *> envp;
    envp.reserve(env_store.size() + 1);
    for (std::string &entry : env_store) {
        envp.push_back(entry.data());
    }
    envp.push_back(nullptr);
    std::vector<char *> argv;
    argv.push_back(const_cast<char *>(request.path.c_str()));
    for (const std::string &arg : request.args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(*control);
        ::close(*plugin);
        ::close(lock_dup);
        ::close(plugin_lock_dup);
        ::close(ready[0]);
        ::close(ready[1]);
        return fail("start " + request.path + ": " + go_errno_text(errno));
    }
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, 0);
        ::setsid();
        ::close(ready[0]);
        int fds[5] = {*control, lock_dup, *plugin, plugin_lock_dup, ready[1]};
        place_fds(fds);
        const int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            if (devnull != STDIN_FILENO) {
                ::close(devnull);
            }
        }
        ::execve(request.path.c_str(), argv.data(), envp.data());
        _exit(127);
    }
    ::close(*control);
    ::close(*plugin);
    ::close(lock_dup);
    ::close(plugin_lock_dup);
    ::close(ready[1]);
    char exe_buf[PATH_MAX];
    const std::string link = "/proc/" + std::to_string(pid) + "/exe";
    std::string exe;
    const ssize_t nexe = ::readlink(link.c_str(), exe_buf, sizeof exe_buf - 1);
    if (nexe > 0) {
        exe_buf[nexe] = '\0';
        exe = exe_buf;
    }
    std::string line;
    const int timeout_ms = request.ready_timeout_seconds * 1000;
    const auto started = std::chrono::steady_clock::now();
    bool timed_out = false;
    while (line.find('\n') == std::string::npos) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
        const int left = timeout_ms - static_cast<int>(elapsed.count());
        if (left <= 0) {
            timed_out = true;
            break;
        }
        pollfd pfd {};
        pfd.fd = ready[0];
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, left);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            timed_out = true;
            break;
        }
        char buf[256];
        const ssize_t n = ::read(ready[0], buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        line.append(buf, static_cast<std::size_t>(n));
    }
    ::close(ready[0]);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.pop_back();
    }
    if (line == "ready") {
        std::thread([pid] {
            int status = 0;
            ::waitpid(pid, &status, 0);
        }).detach();
        return Successor {pid, exe};
    }
    if (timed_out) {
        ::kill(pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        return fail("new daemon pid " + std::to_string(pid) + " (" + exe + ") did not accept within " +
                        go_duration(request.ready_timeout_seconds) + "; killed",
                    pid, exe);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return fail("new daemon pid " + std::to_string(pid) + " (" + exe + ") exited before it accepted: " +
                    child_status_text(status) + " (its log is above)",
                pid, exe);
}

namespace {

struct HeldFds {
    int control_lock = -1;
    int plugin = -1;
    int plugin_lock = -1;
    HeldFds() = default;
    HeldFds(const HeldFds &) = delete;
    HeldFds &operator=(const HeldFds &) = delete;
    HeldFds(HeldFds &&other) noexcept
        : control_lock(other.control_lock), plugin(other.plugin), plugin_lock(other.plugin_lock) {
        other.control_lock = other.plugin = other.plugin_lock = -1;
    }
    HeldFds &operator=(HeldFds &&other) noexcept {
        if (this != &other) {
            release();
            control_lock = other.control_lock;
            plugin = other.plugin;
            plugin_lock = other.plugin_lock;
            other.control_lock = other.plugin = other.plugin_lock = -1;
        }
        return *this;
    }
    ~HeldFds() { release(); }
    void release() noexcept {
        close_fd(control_lock);
        close_fd(plugin);
        close_fd(plugin_lock);
    }
};
static_assert(!std::is_copy_constructible_v<HeldFds>);
static_assert(std::is_move_constructible_v<HeldFds>);

void answer(int fd, std::string_view refusal = {}) {
    timeval tv {};
    tv.tv_sec = 5;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    const std::string line = read_line(fd);
    if (line.empty()) {
        return;
    }
    const ws::control::Reply body = refusal.empty()
                                        ? ws::control::Reply{}
                                        : ws::control::Reply{75, std::string(refusal), {}, {}};
    const std::string reply = ws::control::marshal_reply(body) + "\n";
    write_all(fd, reply);
}

} // namespace

int serve(const ServeOptions &options) {
    if (options.socket_path.empty() || options.socket_path.front() != '/') {
        std::fprintf(stderr, "handover: refusing a socket path that is not absolute: %s\n", options.socket_path.c_str());
        return 2;
    }
    if (ws::control::is_live_socket(options.socket_path)) {
        std::fprintf(stderr, "handover: refusing to bind the live service socket %s\n",
                     std::string(ws::control::kLiveSocket).c_str());
        return 2;
    }
    std::string state_refusal;
    if (!options.state_path.empty()) {
        ws::Layout state_layout;
        state_layout.state = options.state_path;
        if (auto migrated = ws::migrate_state(state_layout); !migrated) {
            state_refusal = migrated.error();
        }
    }
    ovl::sys::ignore_sigpipe();
    // Go starts signal.Notify before it creates either listener: an HUP that
    // arrives as soon as the socket appears is ignored, not the default exit.
    SignalPipe stop_pipe;
    stop_pipe.make(SignalPipe::Role::Stop);
    SignalPipe handover_pipe;
    handover_pipe.make(SignalPipe::Role::Handover);
    if (stop_pipe.read_end() < 0 || handover_pipe.read_end() < 0) {
        std::fprintf(stderr, "handover: pipe: %s\n", go_errno_text(errno).c_str());
        return 1;
    }
    struct sigaction action {};
    action.sa_handler = on_signal;
    ::sigaction(SIGTERM, &action, nullptr);
    ::sigaction(SIGINT, &action, nullptr);
    ::sigaction(SIGHUP, &action, nullptr);
    ::sigaction(SIGUSR2, &action, nullptr);
    auto inherited = take_inherited();
    if (!inherited) {
        std::fprintf(stderr, "%s\n", inherited.error().c_str());
        return 1;
    }
    HeldFds held;
    // The listener is this local's alone; close_listen() is its only closer and
    // resets it to -1, so no path can close the number twice or close it and
    // leave the variable naming it.
    int listen_fd = -1;
    // close, not shutdown: the successor holds a dup of the same open file
    // description, and shutdown would stop its accept too (Go's listener.Close
    // only closes this process's descriptor).
    auto close_listen = [&] {
        if (listen_fd >= 0) {
            ::close(listen_fd);
            listen_fd = -1;
        }
    };
    // The inherited ready pipe, owned here until report_ready takes it by
    // value; never closed in this function.
    ovl::sys::UniqueFd ready_fd;
    const bool successor = inherited->has_value();
    if (successor) {
        Inherited inh = std::move(**inherited);
        listen_fd = inh.control;
        held.control_lock = inh.control_lock;
        held.plugin = inh.plugin;
        held.plugin_lock = inh.plugin_lock;
        ready_fd.reset(inh.ready);
        inh.control = inh.control_lock = inh.plugin = inh.plugin_lock = inh.ready = -1;
        const int flags = ::fcntl(listen_fd, F_GETFL);
        if (flags >= 0) {
            ::fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);
        }
        if (::flock(held.control_lock, LOCK_EX | LOCK_NB) != 0) {
            std::fprintf(stderr, "daemon: another daemon holds %s.lock: %s\n", options.socket_path.c_str(),
                         go_errno_text(errno).c_str());
            return 1;
        }
    } else {
        const std::string lock_path = options.socket_path + ".lock";
        held.control_lock = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (held.control_lock < 0) {
            std::fprintf(stderr, "daemon: open control lock: open %s: %s\n", lock_path.c_str(), go_errno_text(errno).c_str());
            return 1;
        }
        if (::flock(held.control_lock, LOCK_EX | LOCK_NB) != 0) {
            const ws::Holders holders = ws::lock_holders(held.control_lock);
            const std::string pids = !holders.why.empty() ? holders.why : (holders.pids.empty() ? "none-visible" : holders.pids);
            std::fprintf(stderr, "daemon: another daemon holds %s (pids %s): %s\n", lock_path.c_str(), pids.c_str(),
                         go_errno_text(errno).c_str());
            return 1;
        }
        std::string error;
        listen_fd = bind_listener(options.socket_path, error);
        if (listen_fd < 0) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        const std::string plugin_path = options.socket_path + ".plugin";
        held.plugin = bind_listener(plugin_path, error);
        if (held.plugin < 0) {
            std::fprintf(stderr, "%s\n", error.c_str());
            close_listen();
            return 1;
        }
        const std::string plugin_lock = plugin_path + ".lock";
        held.plugin_lock = ::open(plugin_lock.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (held.plugin_lock < 0 || ::flock(held.plugin_lock, LOCK_EX | LOCK_NB) != 0) {
            std::fprintf(stderr, "handover: plugin lock %s: %s\n", plugin_lock.c_str(), go_errno_text(errno).c_str());
            close_listen();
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
    if (successor) {
        if (auto reported = report_ready(std::move(ready_fd), options.socket_path); !reported) {
            std::fprintf(stderr, "%s\n", reported.error().c_str());
            close_listen();
            return 1;
        }
    }

    const std::string daemon_invocation = new_short_id();
    // Go's per-connection goroutine and its WaitGroup (daemon.go:513-578,
    // 520): each accepted descriptor is owned by the one thread that answers
    // it and closes it, and no other thread holds its number; the drain waits
    // until every such thread has decremented live (running.Wait), then joins
    // them. in_flight is the same count for the record.
    std::atomic<int64_t> in_flight {0};
    std::mutex live_mu;
    std::condition_variable live_done;
    int live = 0;
    std::vector<std::thread> threads;
    // The single handover thread is joined on every exit path below, never
    // detached, so a failure path cannot leave it using this frame. Go routes
    // SIGUSR2 into handoverRequests, a channel buffered by one (daemon.go:258,
    // 263-269). Keep the same one pending request while this thread runs.
    std::optional<std::thread> handover;
    bool handover_running = false;
    unsigned pending_handover = 0;
    std::atomic<bool> stopping {false};
    auto drain = [&] {
        std::unique_lock lock(live_mu);
        live_done.wait(lock, [&] { return live == 0; });
    };

    for (;;) {
        // The listener goes last: close_listen() puts -1 in pfds[2], and poll
        // skips a negative fd, so the count never changes (the count cannot
        // stay stale the way `listen_fd < 0 ? 2 : 3` could).
        pollfd pfds[3] {};
        pfds[0].fd = stop_pipe.read_end();
        pfds[0].events = POLLIN;
        pfds[1].fd = handover_pipe.read_end();
        pfds[1].events = POLLIN;
        pfds[2].fd = listen_fd;
        pfds[2].events = POLLIN;
        const int pr = ::poll(pfds, 3, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if ((pfds[0].revents & POLLIN) != 0) {
            char bytes[64];
            const ssize_t count = ::read(stop_pipe.read_end(), bytes, sizeof bytes);
            if (count > 0) {
                for (ssize_t i = 0; i < count; ++i) {
                    if (bytes[i] == 3) {
                        log_ignored_hup(daemon_invocation);
                        continue;
                    }
                    if (bytes[i] == 'i' || bytes[i] == 't') {
                        log_stopping(bytes[i], daemon_invocation);
                        stopping.store(true);
                    }
                }
            }
            if (stopping.load()) {
                break;
            }
        }
        if ((pfds[1].revents & POLLIN) != 0) {
            char byte = 0;
            const ssize_t n = ::read(handover_pipe.read_end(), &byte, 1);
            if (n != 1) {
                continue;
            }
            if (byte == 2) {
                // signal.Notify sends SIGUSR2 into handoverRequests with
                // capacity one (daemon.go:258, 263-269). Preserve precisely
                // one request that arrives while its reader is busy.
                pending_handover = 1;
            } else if (byte == 3) {
                if (stopping.load()) {
                    // The record is written; daemon.go:447 closes the listener
                    // only after the successful handover has completed.
                    break;
                }
                if (handover) {
                    handover->join();
                    handover.reset();
                }
                handover_running = false;
            } else {
                continue;
            }
            if (handover_running || pending_handover == 0) {
                continue;
            }
            pending_handover = 0;
            StartRequest request;
            request.path = options.argv.empty() ? std::string() : options.argv[0];
            for (std::size_t i = 1; i < options.argv.size(); ++i) {
                request.args.push_back(options.argv[i]);
            }
            request.control_fd = listen_fd;
            request.control_lock_fd = held.control_lock;
            request.plugin_fd = held.plugin;
            request.plugin_lock_fd = held.plugin_lock;
            // Go runs the handover in its own goroutine (daemon.go:408-461)
            // while the accept loop keeps accepting (daemon.go:513-578), and
            // the loop ends only after the record, when the listener is
            // closed (daemon.go:447, 515-525). A start_successor on this loop
            // instead stops accepting for as long as the successor takes to
            // report ready: a client that connects in that window queues, the
            // successor answers it, and Handover.ZeroCutAndRecord's read
            // deadline expires (4 cut). The thread reads options.argv and the
            // request's numbers, all fixed here, and one handover runs at a
            // time, as Go's single reader of handoverRequests does.
            handover_running = true;
            handover.emplace([&, request] {
                auto started = start_successor(request);
                Record rec;
                rec.old_pid = sysx::get_pid();
                const auto now = sysx::realtime_clock();
                rec.time = rfc3339_nano(now.sec, now.nsec);
                if (!started) {
                    std::fprintf(stderr, "handover failed; this daemon keeps serving: %s\n", started.error().error.c_str());
                    rec.new_pid = started.error().pid;
                    rec.new_exe = started.error().exe;
                    rec.outcome = "failed: " + started.error().error;
                    rec.in_flight = in_flight.load();
                    if (auto wrote = write_record(options.socket_path, rec); !wrote) {
                        std::fprintf(stderr, "handover: write record: %s\n", wrote.error().to_string().c_str());
                    }
                    const std::string pid_body = std::to_string(sysx::get_pid()) + "\n";
                    (void)atomic_write(options.socket_path + ".pid", pid_body);
                    wake_loop();
                    return;
                }
                rec.new_pid = started->pid;
                rec.new_exe = started->exe;
                rec.outcome = "handed over";
                rec.in_flight = in_flight.load();
                // The record is written before the listener closes: a daemon
                // without requests exits right after, and `handover` waits
                // for it (daemon.go:437-447).
                if (auto wrote = write_record(options.socket_path, rec); !wrote) {
                    std::fprintf(stderr, "handover: write record: %s\n", wrote.error().to_string().c_str());
                }
                std::fprintf(stderr, "handed over: no longer accepting; finishing the requests in flight, then exiting\n");
                // stopping makes the accept loop's next poll wake return at
                // once, and it is the loop that closes the listener (this
                // process's descriptor only; the successor holds its own),
                // drains and joins, as Go's loop does.
                stopping.store(true);
                wake_loop();
            });
            continue;
        }
        if (listen_fd < 0 || (pfds[2].revents & POLLIN) == 0) {
            continue;
        }
        const int fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            continue;
        }
        // Counted, created and queued under one lock: the drain, which holds
        // the same lock, sees a connection live before its thread exists, so
        // it can never return while a handler is still about to run. The
        // thread is the only owner of the descriptor; no number is kept
        // anywhere else and nobody else shuts it down (Go waits, it does not
        // interrupt). Its last action makes it not live.
        {
            std::lock_guard lock(live_mu);
            ++live;
            in_flight.fetch_add(1);
            std::thread conn([conn = ovl::sys::UniqueFd(fd), &in_flight, &live, &live_mu, &live_done, state_refusal]() mutable {
                answer(conn.as_raw_fd(), state_refusal);
                ::shutdown(conn.as_raw_fd(), SHUT_RDWR);
                conn.reset();
                in_flight.fetch_sub(1);
                {
                    std::lock_guard lock(live_mu);
                    --live;
                }
                live_done.notify_all();
            });
            threads.push_back(std::move(conn));
        }
    }
    stopping.store(true);
    close_listen();
    drain();
    if (handover) {
        handover->join();
    }
    for (std::thread &thread : threads) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    log_stopped(daemon_invocation);
    // The pipes are not closed: they close with this process.
    return 0;
}

void SignalPipe::make(Role role) {
    role_ = role;
    int fds[2] = {-1, -1};
    if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        return;
    }
    read_ = fds[0];
    write_ = fds[1];
    // The number becomes the handler's only after both ends exist and stay
    // open: a signal before this store finds -1 and writes nowhere.
    g_signal_pipe[static_cast<int>(role_)][WRITE].store(write_, std::memory_order_release);
}

SignalPipeLocked::SignalPipeLocked() {
    sigset_t pipe_set {};
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    ::sigprocmask(SIG_BLOCK, &pipe_set, nullptr);
}

SignalPipe::~SignalPipe() {
    // serve()'s pipes live as long as the process and its destructors run on
    // the exit path only; a test's pipe is closed by SignalPipeLocked.
    close();
}

SignalPipeLocked::~SignalPipeLocked() { pipe_.close(); }

void SignalPipeLocked::make(SignalPipe::Role role) { pipe_.make(role); }

void SignalPipe::close() {
    // Test only. A serving process never reaches this: keeping the write end
    // open is what makes the handler safe, so there is no serving-path close.
    if (write_ >= 0) {
        g_signal_pipe[static_cast<int>(role_)][WRITE].store(-1, std::memory_order_release);
        close_fd(write_);
    }
    close_fd(read_);
}

} // namespace ws::handover
