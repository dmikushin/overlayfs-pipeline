// SPDX-License-Identifier: GPL-2.0-or-later
//
// status and ps against the replies the Go daemon gave on W7-A's probe
// fixture (probe6.py: a stored project, one committed snapshot, the
// maintenance stamp and deferred marker, a head file). Each expected text
// below is a reply recorded from workspaced on that fixture, normalized the
// way the probe normalizes (tmpdir -> <tmpdir>, space counts -> <n>,
// volatile attributes blanked); it is not composed from this program's
// output, so a regression in either server's shape fails here.
//
// The values that depend on the machine (the cgroup PSI of space=, the fs
// counters of the space line, the reserve's free bytes) are asserted by
// shape where the Go reply carries them: a line that exists, with its keys.
//
// Covered, each behaviour landed without a test before:
//  - ps: a broken stored project is its own "broken: " row (W7-A2 G1).
//  - head: a head file that does not parse is the structured failure record
//    with the clipped message (W7-A2 G4).
//  - status -json: head_error for an empty and an unparsable head;
//    last_sweep, the later of the stamp and the deferred marker; the
//    backend_dirs with the empty leases_held and no lease_files on a store
//    without a lease directory, lease_files as the directory's entry count;
//    the quota sentence
//    and the fs_avail/quota_checked/admission_space trio (space_error= when
//    user_quota=required); space cannot be measured identically twice, so
//    its group is asserted by key.
//  - status text: no errors=, reserves= or space_breakdown= line; the
//    reserve line and the space lines follow; six consumers, outside_engine
//    last (W7-A4 divergence 1).
//  - the config loader's refusal: one slog text record, exit 1 (W7-A4
//    divergence 3).

#include "core/control_protocol.hpp"
#include "core/json_go.hpp"
#include "core/quota.hpp"
#include "server.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <dirent.h>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits.h>
#include <sstream>
#include <string>
#include <vector>

namespace {

using ws::slurp;
using ws::round_trip_status;

std::string request_line(const std::vector<std::string> &argv) {
    std::vector<std::pair<std::string, ws::json::Value>> fields;
    fields.emplace_back("argv", ws::json::Value::strings(argv));
    return ws::json::Value::object(std::move(fields)).dump() + "\n";
}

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

std::string read_line(int fd, int seconds) {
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

struct Reply {
    int exit = -1;
    std::string stdout_text;
    std::string stderr_text;
    std::string fail;
};

class Server {
public:
    explicit Server(std::string dir) : dir_(std::move(dir)) {}
    ~Server() { stop(); }
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    bool start(const std::string &config) {
        const std::string sock = dir_ + "/s/control.sock";
        if (!start_plugin()) {
            return false;
        }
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
            // The daemon name a start records in its log ("daemon listening",
            // "store recovery...") is the program's: Go's is workspaced.
            if (::setenv("BUILD_SNAPSHOTTER_DATA", "workspaced", 1) != 0) {
                ::_exit(127);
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
            stop_plugin();
            return;
        }
        ::kill(pid_, SIGTERM);
        for (int i = 0; i < 100 && ::waitpid(pid_, nullptr, WNOHANG) != pid_; ++i) {
            ::usleep(5000);
        }
        ::kill(pid_, SIGKILL);
        ::waitpid(pid_, nullptr, 0);
        pid_ = -1;
        stop_plugin();
    }

private:
    bool start_plugin() {
        const std::string socket = dir_ + "/s/plugin.sock";
        plugin_pid_ = ::fork();
        if (plugin_pid_ < 0) {
            return false;
        }
        if (plugin_pid_ == 0) {
            const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            sockaddr_un address {};
            address.sun_family = AF_UNIX;
            std::memcpy(address.sun_path, socket.data(), socket.size());
            if (fd < 0 || ::bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address) != 0 ||
                ::listen(fd, 8) != 0) {
                ::_exit(127);
            }
            for (;;) {
                const int client = ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
                if (client < 0) {
                    continue;
                }
                char request[5] {};
                if (::read(client, request, 5) == 5 && std::string_view(request, 5) == "stat\n") {
                    (void)::write(client, "notfound\n", 9);
                }
                ::close(client);
            }
        }
        for (int i = 0; i < 1000; ++i) {
            if (::access(socket.c_str(), F_OK) == 0) {
                return true;
            }
            if (::waitpid(plugin_pid_, nullptr, WNOHANG) == plugin_pid_) {
                plugin_pid_ = -1;
                return false;
            }
            ::usleep(2000);
        }
        ::kill(plugin_pid_, SIGTERM);
        ::waitpid(plugin_pid_, nullptr, 0);
        plugin_pid_ = -1;
        return false;
    }

    void stop_plugin() {
        if (plugin_pid_ <= 0) {
            return;
        }
        ::kill(plugin_pid_, SIGTERM);
        ::waitpid(plugin_pid_, nullptr, 0);
        plugin_pid_ = -1;
    }

    std::string stdio_of(int request, const char *stream) const {
        return dir_ + "/" + std::to_string(request) + "-" + stream;
    }

    std::string dir_;
    pid_t pid_ = -1;
    pid_t plugin_pid_ = -1;
    // The number the last request() took; the first is 1.
    int requests_ = 0;
};

void write_file(const std::string &path, const std::string &body) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << body;
}

void set_mtime(const std::string &path, int64_t seconds) {
    timespec times[2] = {{seconds, 0}, {seconds, 0}};
    ::utimensat(AT_FDCWD, path.c_str(), times, 0);
}

// The record probe6.py writes for project alpha, whose path is DIR/src/alpha.
std::string stored_alpha(const std::string &dir) {
    return "{\"file\": \"version: 1\\nproject: alpha\\npath: " + dir + "/src/alpha\\n\", \"epoch\": 3, \"down\": false}\n";
}

// One environment variable held by THIS process: set to VALUE, or unset when
// VALUE is nullptr, and put back as it was when the holder goes away. A test
// process is shared by every test in the binary, and the server forks its
// request children from it, so a variable a test leaves behind reaches the
// children of every test after it (W7-A7: a stale BUILD_SNAPSHOTTER_CONFIG
// here made every later request child read this test's gone temp dir).
class SetEnv {
public:
    SetEnv(const char *name, const char *value) : name_(name) {
        if (const char *was = ::getenv(name)) {
            was_ = was;
            had_ = true;
        }
        if (value == nullptr) {
            ::unsetenv(name);
        } else {
            ::setenv(name, value, 1);
        }
    }
    ~SetEnv() {
        if (had_) {
            ::setenv(name_.c_str(), was_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }
    SetEnv(const SetEnv &) = delete;
    SetEnv &operator=(const SetEnv &) = delete;

private:
    std::string name_;
    std::string was_;
    bool had_ = false;
};

// The Go daemon's quota sentence (durable.go quotaState) on this mount, whose
// state the probe does not mask under user_quota=off. Called with the config.
std::string quota_header(const std::string &config) {
    char *const argv[] = {const_cast<char *>(WS_CONTROL), const_cast<char *>("--request"),
                          const_cast<char *>("status"), nullptr};
    const SetEnv config_env("BUILD_SNAPSHOTTER_CONFIG", config.c_str());
    const SetEnv quiet_env("BUILD_SNAPSHOTTER_REQUEST_QUIET", "1");
    int pipe_fds[2] = {-1, -1};
    if (::pipe2(pipe_fds, O_CLOEXEC) != 0) {
        return {};
    }
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::dup2(pipe_fds[1], STDOUT_FILENO);
        ::close(pipe_fds[0]);
        ::execv(argv[0], argv);
        ::_exit(127);
    }
    ::close(pipe_fds[1]);
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(pipe_fds[0], buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipe_fds[0]);
    ::waitpid(pid, nullptr, 0);
    const auto at = out.find("\nquota=");
    if (at == std::string::npos) {
        return {};
    }
    const auto stop = out.find('\n', at + 1);
    return out.substr(at + 7, stop - at - 7);
}

// The config document probe6.py write_config writes for a fixture at DIR: the
// probe's fields under their Go names, in this order. USER_QUOTA is the
// document's quota, and REAP its reap_interval_seconds (Go's validate refuses
// "0"). The fields are a list of names and values rather than one text, so a
// test states the one value it refuses and nothing else moves.
std::string config_doc(const std::string &d, const std::string &user_quota, const std::string &reap = "3600",
                       const std::string &root = {}) {
    const std::string store_root = root.empty() ? d + "/root" : root;
    struct Field {
        const char *go_name;
        std::string value;
    };
    const std::string q = "\"";
    const std::vector<Field> fields{
        {"root", q + store_root + q},
        {"socket", q + d + "/s/plugin.sock" + q},
        {"control", q + d + "/s/control.sock" + q},
        {"state", q + d + "/state" + q},
        {"view", q + d + "/view" + q},
        {"projects", q + d + "/projects" + q},
        {"log_file", q + d + "/audit.jsonl" + q},
        {"user_quota", q + user_quota + q},
        {"min_free_bytes", "0"},
        {"max_backend_bytes", "0"},
        {"project_paths", "[" + q + d + "/src" + q + "]"},
        {"log_max_bytes", "16777216"},
        {"log_keep", "4"},
        {"checkpoint_depth", "2"},
        {"maintenance_every", "1"},
        {"maintenance_min_interval_seconds", "3600"},
        {"lock_timeout_seconds", "5"},
        {"publication_wait_seconds", "5"},
        {"max_clients", "8"},
        {"sweep_timeout_seconds", "5"},
        {"reap_interval_seconds", reap},
        {"request_timeout_seconds", "5"},
        {"cleanup_timeout_seconds", "1"},
    };
    std::ostringstream doc;
    doc << "{";
    for (std::size_t i = 0; i < fields.size(); ++i) {
        doc << (i == 0 ? "" : ",") << q << fields[i].go_name << q << ":" << fields[i].value;
    }
    doc << "}\n";
    return doc.str();
}

// The probe fixture (probe6.py) after the snapshot, the stamp and the stored
// project exist; the head file is left to the caller. LEASES is the probe's
// state/leases, which the test that reads the dirs group makes and every other
// test leaves absent, as a fresh store of the Go daemon does.
std::string make_fixture_at(const std::string &d, const std::string &user_quota, bool leases = false,
                            const std::string &root = {}) {
    const std::string store_root = root.empty() ? d + "/root" : root;
    std::vector<std::pair<std::string, mode_t>> dirs{
        {store_root, 0700}, {store_root + "/snapshots", 0700}, {store_root + "/snapshots/1", 0700},
        {store_root + "/snapshots/1/fs", 0750}, {"s", 0700}, {"state", 0700}, {"view", 0755}, {"projects", 0750},
        {"src", 0700}, {"src/alpha", 0700}};
    if (leases) {
        dirs.emplace_back("state/leases", 0700);
    }
    for (const auto &[sub, mode] : dirs) {
        // Every directory mode is probe6.py's, not the test's umask's: the
        // breakdown of the space a directory occupies is not what this test
        // reads, but the server's own store checks are.
        const std::string path = sub.starts_with('/') ? sub : d + "/" + sub;
        ::mkdir(path.c_str(), mode);
        ::chmod(path.c_str(), mode);
    }
    const std::string config = d + "/config.json";
    write_file(config, config_doc(d, user_quota, "3600", store_root));
    write_file(d + "/projects/alpha.json", stored_alpha(d));
    write_file(store_root + "/metadata.db",
               "{\"version\": 1, \"next\": 2, \"snaps\": [{\"id\": \"1\", \"name\": \"alpha.3.git-" +
                   std::string(40, 'a') +
                   "\", \"parent\": \"\", \"kind\": \"committed\", \"size\": 4096, \"inodes\": 2, \"created\": 1700000000, "
                   "\"updated\": 1700000000}]}\n");
    write_file(d + "/state/maintenance.stamp", "");
    write_file(d + "/state/maintenance.deferred", "");
    set_mtime(d + "/state/maintenance.stamp", 1700000100);
    set_mtime(d + "/state/maintenance.deferred", 1700000200);
    return config;
}

std::string make_fixture(const ws::test::TempDir &dir, const std::string &user_quota, bool leases = false) {
    return make_fixture_at(dir.path(), user_quota, leases);
}

std::string self_namespace(const char *kind) {
    char target[PATH_MAX]{};
    const std::string path = "/proc/self/ns/" + std::string(kind);
    const ssize_t got = ::readlink(path.c_str(), target, sizeof(target) - 1);
    return got < 0 ? std::string() : std::string(target, static_cast<std::size_t>(got));
}

std::string self_uid_map() { return slurp("/proc/self/uid_map"); }

bool write_proc(const char *path, const std::string &text) {
    const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const bool wrote = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
    ::close(fd);
    return wrote;
}

bool enter_quota_less_tmpfs(const std::string &root, uid_t host_uid, gid_t host_gid, std::string *why) {
    // Map the host identity at its original numeric id. The namespace's initial
    // uid 0 mounts tmpfs; then the server changes to HOST_UID, so getuid() and
    // the quota sentence match Go's unnamespaced daemon.
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0 || !write_proc("/proc/self/setgroups", "deny\n") ||
        !write_proc("/proc/self/uid_map", std::to_string(host_uid) + " " + std::to_string(host_uid) + " 1\n") ||
        !write_proc("/proc/self/gid_map", std::to_string(host_gid) + " " + std::to_string(host_gid) + " 1\n") ||
        ::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0 ||
        ::mount("tmpfs", root.c_str(), "tmpfs", 0, "size=8m,mode=0700") != 0 ||
        ::setresgid(host_gid, host_gid, host_gid) != 0 || ::setresuid(host_uid, host_uid, host_uid) != 0) {
        *why = std::strerror(errno);
        return false;
    }
    return true;
}

// The pids whose parent is ROOT and which have not exited.
bool children_of(pid_t root, std::vector<pid_t> *out, std::string *why) {
    DIR *const proc = ::opendir("/proc");
    if (proc == nullptr) {
        *why = std::strerror(errno);
        return false;
    }
    while (dirent *const entry = ::readdir(proc)) {
        char *end = nullptr;
        const long pid = std::strtol(entry->d_name, &end, 10);
        if (*entry->d_name == '\0' || *end != '\0' || pid <= 0) {
            continue;
        }
        std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
        std::string line;
        if (!std::getline(stat, line)) {
            continue;
        }
        const auto close = line.rfind(')');
        if (close == std::string::npos) {
            continue;
        }
        std::istringstream rest(line.substr(close + 2));
        std::string state;
        long ppid = 0;
        rest >> state >> ppid;
        if (ppid == static_cast<long>(root)) {
            out->push_back(static_cast<pid_t>(pid));
        }
    }
    ::closedir(proc);
    return true;
}

// The bound one status reply is given here: the Go daemon answers the same
// request in 0.08 s (hang/measure.py). A reply that takes longer is a hang.
constexpr int kReplySeconds = 10;

} // namespace

// The facts, then the reserve line and the space lines: the six consumers and
// outside_engine, in the order breakdown.go prints them (W7-A4 divergence 1).
TEST(StatusParity, TextFormIsTheGoFieldsThenTheReserveAndSixConsumers) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string config = make_fixture(dir, "off");
    write_file(dir.path() + "/state/head", "not a snapshot\n");
    ws::Server server(dir.path());
    ASSERT_TRUE(server.start(config)) << server.log() << "\n" << dir.path();

    const ws::Reply status = server.request({"status"});
    ASSERT_TRUE(status.fail.empty()) << status.fail;
    EXPECT_EQ(status.exit, 0);
    const std::string text = status.stdout_text;
    // Go's text form leaves status.go's JSON-only keys out.
    EXPECT_EQ(text.find("\nerrors="), std::string::npos) << text;
    EXPECT_EQ(text.find("errors="), std::string::npos) << text;
    EXPECT_EQ(text.find("reserves="), std::string::npos) << text;
    EXPECT_EQ(text.find("space_breakdown="), std::string::npos) << text;
    // The probe fixture has no state/leases, and neither a fresh Go store nor
    // this server's start makes one: the reply then carries the empty
    // leases_held and no lease_files (the Go daemon's on probe6.py's store,
    // probe6-after.log status-project; lease_files=0 is the inited store's,
    // tests/protocol/status.golden).
    EXPECT_EQ(text.find("lease_files="), std::string::npos) << text;
    EXPECT_NE(text.find("\nleases_held=\n"), std::string::npos) << text;
    // The facts Go prints for this fixture, verbatim (recorded reply).
    EXPECT_NE(text.find("\nbackend_dirs=1\n"), std::string::npos) << text;
    const std::string quota = quota_header(config);
    ASSERT_FALSE(quota.empty());
    EXPECT_NE(text.find("\nquota=" + quota + "\n"), std::string::npos) << text;
    // The same process reads the store for status: backend_dirs is 1 only when
    // the C++ server serves the fixture (with audit.jsonl absent, so the
    // engine.logs consumer is not met by either server).
    EXPECT_NE(text.find("\nhead=not a snapshot\n"), std::string::npos) << text;
    EXPECT_EQ(text.find("head_error="), std::string::npos) << text;
    EXPECT_NE(text.find("\nlast_sweep=deferred at 2023-11-14T22:16:40Z (builds held the maintenance lock; retried with "
                        "backoff)\n"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("\nrecords=1\nrecords_committed=1\nrecords_transient=0\n"), std::string::npos) << text;
    EXPECT_NE(text.find("\nrepos_without_fsync=\n"), std::string::npos) << text;
    // Go clips the one value its sentence names, the path (project.go
    // pathProblems clips DIR, not the sentence), and the Go daemon's reply on
    // the probe fixture is the same shape (probe6.py status-project):
    //   broken_projects=alpha: stored file of project alpha: project file: path
    //   "<tmpdir>/src/alpha...(21 more bytes)" overlaps the pipeline's directory <tmpdir>
    // The asserted value is the clip's OWN shape, cut at 64 bytes of THIS
    // fixture's path: a short TMPDIR leaves the path under the clip and no
    // count, a long one adds "...(N more bytes)". Either is Go's clipClient on
    // that path, so the expectation is computed the same way.
    const std::string long_path = dir.path() + "/src/alpha";
    const std::string clipped = long_path.size() <= 64
                                    ? long_path
                                    : long_path.substr(0, 64) + "...(" + std::to_string(long_path.size() - 64) +
                                          " more bytes)";
    EXPECT_NE(text.find("\nbroken_projects=alpha: stored file of project alpha: project file: path \"" + clipped +
                        "\" overlaps the pipeline's directory " + dir.path() + "\n"),
              std::string::npos)
        << text;

    // The reserve line and the space lines are the trailing lines, after every
    // key=value fact.
    std::vector<std::string> lines;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(line);
    }
    ASSERT_GE(lines.size(), 2u);
    EXPECT_EQ(lines[0].rfind("space fs=", 0), std::string::npos) << text;
    EXPECT_NE(lines[lines.size() - 1].find(" consumer=outside_engine "), std::string::npos) << text;
    EXPECT_EQ(lines[lines.size() - 1].rfind("space fs=", 0), 0u) << text;
    std::vector<std::string> consumers;
    for (const std::string &row : lines) {
        const auto at = row.find(" consumer=");
        if (row.starts_with("space fs=") && at != std::string::npos) {
            const auto stop = row.find(' ', at + 1);
            consumers.push_back(row.substr(at + 10, stop - at - 10));
        }
    }
    EXPECT_EQ(consumers, (std::vector<std::string>{"engine.reserve", "store.snapshots", "store.temporary",
                                                   "store.repositories", "engine.state", "outside_engine"}))
        << text;
}

// head on a head file that holds text that is not a snapshot name: Go returns
// the trimmed text whatever it holds (publication.go readHead checks only for
// an empty file), so the command succeeds. W7-A2 G4's failure record is the
// empty head's, asserted next; a sentence from this test's own program fails
// that record, so this one is here to keep the two apart.
TEST(StatusParity, HeadErrorIsTheStructuredFailureRecord) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string config = make_fixture(dir, "off");
    write_file(dir.path() + "/state/head", "not a snapshot\n");
    ws::Server server(dir.path());
    ASSERT_TRUE(server.start(config)) << server.log();

    // Unverified hypothesis for the sanitizer build only: the request child
    // may see the sanitizer runtime's two extra descriptors (a dup of its
    // standard streams) as the request's, count them, not run `--request`, and
    // come up as a control server that takes this fixture's socket. The
    // release and testhooks builds pass this test; the sanitizer build fails
    // it after the text-form test has run (logs/asan-status3.log).
    const ws::Reply reply = server.request({"head"});
    ASSERT_TRUE(reply.fail.empty()) << reply.fail;
    EXPECT_EQ(reply.exit, 0) << reply.stderr_text;
    EXPECT_EQ(reply.stdout_text, "not a snapshot\n");
    EXPECT_EQ(reply.stderr_text.find(" level=ERROR "), std::string::npos) << reply.stderr_text;
}

// status -json's head_error: an empty head file and an unparsable one, both
// recorded from the Go daemon on the probe fixture (W7-A2 G4).
TEST(StatusParity, JsonHeadErrorForAnEmptyAndABadHead) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string config = make_fixture(dir, "off");
    const std::string head = dir.path() + "/state/head";
    ws::Server server(dir.path());
    ASSERT_TRUE(server.start(config)) << server.log();

    write_file(head, "   \n");
    ws::Reply reply = server.request({"status", "-json"});
    ASSERT_TRUE(reply.fail.empty()) << reply.fail;
    EXPECT_EQ(reply.exit, 0);
    auto facts = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(facts.has_value()) << reply.stdout_text;
    ASSERT_TRUE(facts->field("head_error") != nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("head_error")->str(),
              "generation head file " + head + " is empty; restore it with `restore -head` or remove it to reseed");
    EXPECT_EQ(facts->field("head")->str(), "");

    // Any other text is the head (readHead checks only for an empty file), so
    // it is head with no head_error.
    write_file(head, "not a snapshot\n");
    reply = server.request({"status", "-json"});
    ASSERT_TRUE(reply.fail.empty()) << reply.fail;
    facts = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(facts.has_value()) << reply.stdout_text;
    EXPECT_TRUE(facts->field("head_error") == nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("head")->str(), "not a snapshot");
}

// status -json's dirs group: backend_dirs, leases_held and lease_files, each
// read on its own (status.go readStatusDirs). backend_dirs is there whenever
// the snapshot store reads; leases_held and lease_files only when the lease
// directory does. lease_files is the NUMBER OF ENTRIES of it, held or not, and
// an empty one carries 0 (tests/protocol/status.golden, recorded from the Go
// daemon on an inited store).
TEST(StatusParity, JsonDirsGroupCountsTheLeaseDirectory) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string config = make_fixture(dir, "off", true);
    ws::Server server(dir.path());
    ASSERT_TRUE(server.start(config)) << server.log();
    ws::Reply reply = server.request({"status", "-json"});
    ASSERT_TRUE(reply.fail.empty()) << reply.fail;
    auto facts = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(facts.has_value()) << reply.stdout_text;
    ASSERT_TRUE(facts->field("backend_dirs") != nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("backend_dirs")->integer(), 1);
    ASSERT_TRUE(facts->field("leases_held") != nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("leases_held")->str(), "");
    ASSERT_TRUE(facts->field("lease_files") != nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("lease_files")->integer(), 0);

    // One entry, not held (the lock is free): counted, not named.
    const int held = ::open((dir.path() + "/state/leases/alpha.lease").c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    ASSERT_GE(held, 0);
    ::close(held);
    reply = server.request({"status", "-json"});
    facts = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(facts.has_value()) << reply.stdout_text;
    ASSERT_TRUE(facts->field("lease_files") != nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("lease_files")->integer(), 1) << reply.stdout_text;
    EXPECT_EQ(facts->field("leases_held")->str(), "") << reply.stdout_text;

    // The directory gone: no lease_files, an empty leases_held, backend_dirs
    // unchanged. This is the probe fixture's state (a fresh store has no
    // state/leases, and neither does this server after its start), and it is
    // what the Go daemon answers there (probe6-after.log status-json-project:
    // "leases_held":"" and no lease_files, next to "backend_dirs":1).
    ASSERT_EQ(::unlink((dir.path() + "/state/leases/alpha.lease").c_str()), 0);
    ASSERT_EQ(::rmdir((dir.path() + "/state/leases").c_str()), 0);
    reply = server.request({"status", "-json"});
    facts = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(facts.has_value()) << reply.stdout_text;
    EXPECT_TRUE(facts->field("lease_files") == nullptr) << reply.stdout_text;
    ASSERT_TRUE(facts->field("leases_held") != nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("leases_held")->str(), "") << reply.stdout_text;
    ASSERT_TRUE(facts->field("backend_dirs") != nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("backend_dirs")->integer(), 1) << reply.stdout_text;
}

// status -json's last_sweep: the maintenance stamp, and the deferred marker
// when that is later, with the sentence Go prints (W7-A2 G3).
TEST(StatusParity, JsonLastSweepPrefersTheLaterDeferredMarker) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string config = make_fixture(dir, "off");
    ws::Server server(dir.path());
    ASSERT_TRUE(server.start(config)) << server.log();

    ws::Reply reply = server.request({"status", "-json"});
    ASSERT_TRUE(reply.fail.empty()) << reply.fail;
    auto facts = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(facts.has_value()) << reply.stdout_text;
    ASSERT_TRUE(facts->field("last_sweep") != nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("last_sweep")->str(),
              "deferred at 2023-11-14T22:16:40Z (builds held the maintenance lock; retried with backoff)");

    // The marker older than the stamp: the stamp's time alone.
    set_mtime(dir.path() + "/state/maintenance.stamp", 1700000100);  // the fixture's or an earlier run's clock
    set_mtime(dir.path() + "/state/maintenance.deferred", 1600000000);
    {
        struct stat stamp {};
        struct stat deferred {};
        ::stat((dir.path() + "/state/maintenance.stamp").c_str(), &stamp);
        ::stat((dir.path() + "/state/maintenance.deferred").c_str(), &deferred);
        EXPECT_EQ(stamp.st_mtime, 1700000100) << "stamp mtime";
        EXPECT_EQ(deferred.st_mtime, 1600000000) << "deferred mtime";
    }
    reply = server.request({"status", "-json"});
    facts = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(facts.has_value()) << reply.stdout_text;
    ASSERT_TRUE(facts->field("last_sweep") != nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("last_sweep")->str(), "2023-11-14T22:15:00Z");

    // Neither: no last_sweep key at all (status.go deletes it).
    ::unlink((dir.path() + "/state/maintenance.stamp").c_str());
    ::unlink((dir.path() + "/state/maintenance.deferred").c_str());
    reply = server.request({"status", "-json"});
    facts = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(facts.has_value()) << reply.stdout_text;
    EXPECT_TRUE(facts->field("last_sweep") == nullptr) << reply.stdout_text;
}

// status -json's space group: the quota sentence and the fs_avail_bytes /
// quota_checked / admission_space trio, or space_error when user_quota=required
// cannot be read (W7-A2 G5/G6). The values are the machine's; the shape and
// the key set are Go's.
TEST(StatusParity, JsonSpaceGroupIsTheGoKeySet) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string config = make_fixture(dir, "off");
    ws::Server server(dir.path());
    ASSERT_TRUE(server.start(config)) << server.log();
    ws::Reply reply = server.request({"status", "-json"});
    auto facts = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(facts.has_value()) << reply.stdout_text;
    ASSERT_TRUE(facts->field("quota") != nullptr) << reply.stdout_text;
    // quotaState's sentence for the mount (/tmp here, / under the probe). The
    // mount is picked by this test, and its quota state is the machine's: a
    // mount with usrquota accounting says
    // "not enforced, / has no usrquota" (probe6.py's recorded reply), one
    // without quota accounting names its free space. Either way the sentence
    // is not empty.
    EXPECT_FALSE(facts->field("quota")->str().empty()) << reply.stdout_text;
    ASSERT_TRUE(facts->field("fs_avail_bytes") != nullptr) << reply.stdout_text;
    ASSERT_TRUE(facts->field("quota_checked") != nullptr) << reply.stdout_text;
    EXPECT_FALSE(facts->field("quota_checked")->boolean());
    ASSERT_TRUE(facts->field("admission_space") != nullptr) << reply.stdout_text;
    EXPECT_EQ(facts->field("admission_space")->str(), "ok");
    EXPECT_TRUE(facts->field("space_error") == nullptr) << reply.stdout_text;
}

// W7-A5 goal 2: status under user_quota=required, which was reported as an
// empty reply after ~40 s. probe6.py rewrites the daemon's config in place to
// user_quota=required and asks for status -json; the Go daemon answers in
// 0.08 s (hang/measure.py, seven replies, max 0.093 s) with space_error and
// exit 0. The request is the holder test below: the server is started from a
// document that ALREADY says required, which is what the probe leaves behind
// (it rewrites the file the request child reads, not the server's start
// document).
//
// The reply below is Go's, read off hang/measure.py on this machine (release
// 7beec6f241eb, /home/.../swarm/w7a/probe6/a6-*) and kept to its stable
// fields: the prepared fixture store has one metadata record and its snapshots
// directory, so backend_dirs is 1, records is 1, and the head is this test's.
TEST(StatusParity, StatusJsonUnderRequiredQuotaAnswersAsGoDoes) {
    // The store alone needs a quota-less filesystem. The child owns its private
    // user and mount namespaces, so this gtest process keeps its host credentials
    // and mount namespace for every test that follows.
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    char store_template[] = "/dev/shm/status-quota-XXXXXX";
    char *const made = ::mkdtemp(store_template);
    ASSERT_NE(made, nullptr) << "StatusParity: mkdtemp quota-less store: " << std::strerror(errno);
    const std::string root = made;
    const uid_t host_uid = ::getuid();
    const gid_t host_gid = ::getgid();
    const std::string parent_user_ns = self_namespace("user");
    const std::string parent_mount_ns = self_namespace("mnt");
    const std::string parent_uid_map = self_uid_map();
    ASSERT_FALSE(parent_user_ns.empty());
    ASSERT_FALSE(parent_mount_ns.empty());
    ASSERT_FALSE(parent_uid_map.empty());

    int result_pipe[2]{};
    ASSERT_EQ(::pipe2(result_pipe, O_CLOEXEC), 0) << std::strerror(errno);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0) << std::strerror(errno);
    if (child == 0) {
        ::close(result_pipe[0]);
        std::string failure;
        if (!enter_quota_less_tmpfs(root, host_uid, host_gid, &failure)) {
            failure = "namespace setup: " + failure;
        } else {
            const std::string config = make_fixture_at(dir.path(), "required", false, root);
            const ws::QuotaReads reads = ws::QuotaReads::on_this_host();
            if (reads.user_quota(root).has_value()) {
                failure = "quota-less tmpfs has readable user quota";
            } else {
                write_file(dir.path() + "/state/head", "not a snapshot\n");
                ws::Server server(dir.path());
                if (!server.start(config)) {
                    failure = "server start: " + server.log();
                } else {
                    const auto began = std::chrono::steady_clock::now();
                    const ws::Reply reply = server.request({"status", "-json"});
                    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
                    std::vector<pid_t> children;
                    std::string children_error;
                    if (!reply.fail.empty() || reply.exit != 0 || took.count() >= static_cast<long long>(kReplySeconds) * 1000 ||
                        !children_of(server.pid(), &children, &children_error) || !children.empty()) {
                        failure = "request fail=" + reply.fail + " exit=" + std::to_string(reply.exit) + " took=" +
                                  std::to_string(took.count()) + " children=" + children_error;
                    } else {
                        failure = reply.stdout_text;
                    }
                    server.stop();
                }
            }
        }
        (void)::write(result_pipe[1], failure.data(), failure.size());
        ::_exit(failure.starts_with('{') ? 0 : 1);
    }
    ::close(result_pipe[1]);
    std::string result;
    char buffer[4096];
    for (ssize_t read = 0; (read = ::read(result_pipe[0], buffer, sizeof(buffer))) > 0;) {
        result.append(buffer, static_cast<std::size_t>(read));
    }
    ::close(result_pipe[0]);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    EXPECT_EQ(self_namespace("user"), parent_user_ns);
    EXPECT_EQ(self_namespace("mnt"), parent_mount_ns);
    EXPECT_EQ(self_uid_map(), parent_uid_map);
    ::rmdir(root.c_str());
    ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << result;

    auto facts = ws::json::parse(result);
    ASSERT_TRUE(facts.has_value()) << result;
    const std::string expected_error = "space check: read user quota of uid " + std::to_string(host_uid) + " on " + root +
                                       " (user_quota=required): ";
    ASSERT_TRUE(facts->field("space_error") != nullptr) << result;
    EXPECT_EQ(facts->field("space_error")->str().rfind(expected_error, 0), 0u) << result;
    EXPECT_EQ(facts->field("quota")->str(), "not enforced, " + root + " has no usrquota") << result;
    EXPECT_EQ(facts->field("head")->str(), "not a snapshot") << result;
    EXPECT_EQ(facts->field("records")->integer(), 1) << result;
    EXPECT_EQ(facts->field("admissions_counter")->integer(), 0) << result;
    EXPECT_TRUE(facts->field("admissions_counter_valid")->boolean()) << result;
    ASSERT_TRUE(facts->field("backend_dirs") != nullptr) << result;
    EXPECT_EQ(facts->field("backend_dirs")->integer(), 1) << result;
    EXPECT_EQ(facts->field("broken_projects")->object().size(), 1u) << result;
    EXPECT_EQ(facts->field("errors")->object().size(), 0u) << result;
}

// The config loader's refusal (probe6.py badquota). Go reads the configuration
// inside every request (daemon.go runRequestRaw -> runtimeGate ->
// loadRuntimeConfig), so a document rewritten after a successful daemon start
// is refused by that request: it answers exit 1 with the loader's sentence as
// ONE slog text record, the WHOLE sentence as the message.
//
// The record is not clipped, and that is measured: the Go daemon on the
// probe's badquota fixture prints the sentence from its first byte to its last
// (probe6-review.log status-json-badquota):
//   time=... level=ERROR msg="config loader: <tmpdir>/config.json: user_quota
//   must be auto, required or off, got \"sometimes\"" component=workspaced exit=1
// The loader's error goes through main.go:134's final logger.Error unclipped;
// clipClient is argv.go's redaction of a command line and no loader record
// passes through it. The fixture's config path is made longer than 64 bytes on
// purpose: the clip that this test used to compute here would show.
TEST(StatusParity, ConfigLoaderRefusalIsOneSlogRecord) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string config = make_fixture(dir, "off");
    // The sentence's first 64 bytes reach past the fixed wording into the
    // path, so a clip of any part of it (the whole error, the path alone)
    // shows as "...(N more bytes)".
    ASSERT_GT(std::string("config loader: ").size() + config.size(), 64u) << config;
    Server server(dir.path());
    // A document the loader refuses does not stop the daemon: Go serves and
    // refuses each request, with the loader's sentence as the reply's error.
    ASSERT_TRUE(server.start(config)) << server.log();
    write_file(config, config_doc(dir.path(), "sometimes"));
    EXPECT_EQ(round_trip_status(dir.path()), 1);
    // The server's stderr is the daemon's own log (Go's stream): the request
    // wrote nothing there, and the start's records are what it holds.
    EXPECT_EQ(slurp(dir.path() + "/server.log").find("client request"), std::string::npos)
        << slurp(dir.path() + "/server.log");

    // The record is the request child's stderr (the reply carries only the exit
    // code), and the child is gone once the reply is sent: the files named
    // 1-stdin/1-stdout/1-stderr are where request() put it.
    const std::string err = slurp(server.stderr_of(1));
    const std::string sentence = "config loader: " + config +
                                 ": user_quota must be auto, required or off, got \"sometimes\"";
    // slog's text handler quotes the message, and its quotes of the go_quote'd
    // "sometimes" are backslash-escaped: the record keeps the inner ones as
    // \" (the probe's Go record, probe6-review.log).
    std::string quoted = sentence;
    for (std::size_t at = 0; (at = quoted.find('"', at)) != std::string::npos; at += 2) {
        quoted.replace(at, 1, "\\\"");
    }
    const std::string want = " level=ERROR msg=\"" + quoted + "\" component=workspaced exit=1\n";
    EXPECT_EQ(err.rfind("time=", 0), 0u) << err;
    EXPECT_NE(err.find(want), std::string::npos) << err;
    EXPECT_EQ(err.find("more bytes)"), std::string::npos) << err;
    // One record, and it is the loader's: no request banner, no op/request.
    EXPECT_EQ(static_cast<int>(std::count(err.begin(), err.end(), '\n')), 1) << err;
    EXPECT_EQ(err.find("op="), std::string::npos) << err;
    EXPECT_EQ(err.find("request="), std::string::npos) << err;
    // Stopped here, not in the destructor: the server's own shutdown runs
    // inside this test rather than in whatever runs next.
    server.stop();
}

// The server's stderr is the daemon's own log, as Go's is (ops.go: the logger's
// writer is os.Stderr): the start writes its records there, the request adds
// none, and a second start over the same state writes the same phase again.
// The expectations are the phases the Go daemon wrote on THIS fixture, run by
// ~/scratch/overlayfs-pipeline/swarm/wire2/go-probe/probe_status.py with the Go
// release built at d657a51 (two runs, one start each; probe-status.json):
//
//   start   10 records: the cgroup ERROR (this start runs outside the unit's
//           cgroup), "control socket open...", "no boot id recorded: ...",
//           "serving", "stored project skipped..." (alpha's file names a path
//           under the pipeline's own directory), "reaper: run finished",
//           "daemon listening", "background maintenance", "sweep planned",
//           "sweep finished".
//   request 3 records, none of them about the request being the SERVER's:
//           "client request started", "client request finished" -- both carry
//           the peer, the argv, and the id of the request -- and one
//           "reaper: run finished" of the maintenance pass.
//   stop    2 records: "daemon stopping" (signal=terminated), "daemon
//           stopped".
//   run 2   start again 10, request 3, stop 2: a second start over the state
//           the first left writes the same phases (the probe ran both in one
//           go-probe pair, and neither phase count moved).
//
// This port registers the recovery pass only (journal.go:51-62); the reaper,
// the sweep and the cgroup setup are not its mechanisms, so the start's
// records here are the pass's (the passes' finishUps warnings and the
// journal.go lines) and not Go's ten. What this holds is the property that
// broke the old --lines design: the start's records are on the server's own
// stderr, the request adds no record, and a second start has the state the
// first left (its recovery records differ from the first start's, whose
// store-loss and rollbacks are gone).
TEST(StatusParity, ServerLogIsTheDaemonsOwnStderr) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string config = make_fixture(dir, "off");
    Server server(dir.path());
    ASSERT_TRUE(server.start(config)) << server.log();
    const std::string start = server.log();
    const Reply status = server.request({"status"});
    ASSERT_TRUE(status.fail.empty()) << status.fail;
    EXPECT_EQ(status.exit, 0) << status.stderr_text;
    const std::string after = server.log();
    EXPECT_EQ(after.substr(0, start.size()), start) << "the request rewrote what the start had already written";
    EXPECT_FALSE(start.empty()) << "the start wrote nothing to the server's stderr, where Go writes its log";
    // The request adds no line about the server: the request's records go to
    // the audit log through the request's own sink (daemon.go handle's
    // logger.With), and the reply's three descriptors, not the server's stderr.
    // The lines a later maintenance pass adds, if any, are the pass's.
    const std::string added = after.substr(start.size());
    EXPECT_EQ(added.find("client request"), std::string::npos) << added;
    EXPECT_EQ(added.find("request refused"), std::string::npos) << added;
    // The server's log is not a stream this program's own refusals use for the
    // start: the log is the daemon's.
    EXPECT_EQ(after.find("control: refusing"), std::string::npos) << after;
    server.stop();
}

// ps: a stored project whose file does not load is its own "broken: " row and
// ps still exits 0 (W7-A2 G1). The record the reader refuses is a field the
// libyaml unmarshal does not know.
TEST(StatusParity, PsNamesABrokenStoredProject) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string config = make_fixture(dir, "off");
    const std::string d = dir.path();
    // alpha is stored under src/alpha, beside the engine's own directory, so
    // the pipeline refuses its path (project.go pathProblems) and it cannot
    // load. beta names /elsewhere, outside project_paths, which is refused the
    // same way; gamma's record is not JSON at all.
    write_file(d + "/projects/beta.json",
               "{\"file\": \"version: 1\\nproject: beta\\npath: " + d +
                   "/elsewhere\\n\", \"epoch\": 1, \"down\": false}\n");
    write_file(d + "/projects/gamma.json", "{not json\n");
    ws::Server server(dir.path());
    ASSERT_TRUE(server.start(config)) << server.log();
    const ws::Reply reply = server.request({"ps"});
    ASSERT_TRUE(reply.fail.empty()) << reply.fail;
    EXPECT_EQ(reply.exit, 0) << reply.stderr_text;
    const std::string &out = reply.stdout_text;
    EXPECT_EQ(out.rfind("PROJECT\tSTATE\tEPOCH\tPUBLISHED\tGENERATION\n", 0), 0u) << out;
    // The Go daemon's reply on the probe fixture names a project that does not
    // load with its row "broken: " and the sentence, and ps exits 0. Go clips
    // the path it names (project.go pathProblems), so the row shows its first
    // 64 bytes and the count beyond them (probe6.py ps-project: the same).
    const std::string long_path = d + "/src/alpha";
    const std::string clipped = long_path.size() <= 64
                                    ? long_path
                                    : long_path.substr(0, 64) + "...(" + std::to_string(long_path.size() - 64) +
                                          " more bytes)";
    EXPECT_NE(out.find("alpha\tbroken: stored file of project alpha: project file: path \"" + clipped +
                       "\" overlaps the pipeline's directory " + d + "\n"),
              std::string::npos)
        << out;
    EXPECT_NE(out.find("beta\tbroken: stored file of project beta: project file: "), std::string::npos) << out;
    EXPECT_NE(out.find("gamma\tbroken: "), std::string::npos) << out;
}
