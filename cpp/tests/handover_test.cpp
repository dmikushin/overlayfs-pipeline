// SPDX-License-Identifier: GPL-2.0-or-later
//
// Handover protocol: the record is encoding/json of Go's handoverRecord, sdNotify
// sends MAINPID and BARRIER=1, and a client that keeps writing across the
// descriptor pass gets a full reply for every request it sent.
//
// Every process here is a test's: it dies with the test. A forked predecessor
// takes PR_SET_PDEATHSIG and its stdout and stderr go to a file in the test's
// TempDir, never the test binary's (ctest reads that pipe to EOF, and a process
// that held it kept a whole `ctest -j16` waiting 19 minutes on 2026-12-14); the
// successor a handover starts is the record's new_pid, recorded with the test's
// TestStarted guard before the test does anything else; and the guard kills and
// reaps every recorded PID however the case ends.
// Handover.NoProcessOutlivesItsTest shows that leak check catching, and not
// inventing, a successor.

#include "core/handover.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"
#include "corpus_config.hpp"
#include "support.hpp"

#include <iterator>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string slurp(const std::string &path) {
    std::ifstream in(path);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_file(const std::string &path, std::string_view body) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.good()) << path;
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
    ASSERT_TRUE(out.good()) << path;
}

/// Reports a leak a case's guard still holds, and the case does not cover:
/// the guard cannot fail the test it unwinds (gtest may already have
/// reported), so a case asks it for its leftovers before it ends.
#define EXPECT_NO_LEAK(started)                                                                                     \
    do {                                                                                                            \
        const std::vector<pid_t> left = (started).leftover();                                                       \
        EXPECT_TRUE(left.empty()) << "a process this test started outlived its guard: " << left[0];                 \
    } while (false)

/// Stops a server by hand, before the end of a case: SIGTERM, then SIGKILL
/// after 500 ms to PID's process GROUP (spawn_server's child is the group
/// leader of its own session), so a handover successor the server forked is
/// signalled by the same stop as the server that started it. A child of this
/// process is reaped by waitpid; one it did not fork answers ECHILD and is
/// reaped by its own parent, which is then gone. stop() returns whether PID
/// was still running when it looked.
struct Stopped {
    pid_t pid = -1;
    explicit Stopped(pid_t p) : pid(p) {}
    Stopped(const Stopped &) = delete;
    Stopped &operator=(const Stopped &) = delete;
    ~Stopped() { stop(); }
    bool stop() {
        if (pid <= 0) {
            return false;
        }
        const bool was_running = ws::test::alive(pid) && ws::test::process_state(pid) != 'Z';
        ::kill(-pid, SIGTERM);
        for (int i = 0; i < 50; ++i) {
            int status = 0;
            const pid_t got = ::waitpid(pid, &status, WNOHANG);
            if (got == pid || (got < 0 && errno == ECHILD && !ws::test::alive(pid))) {
                pid = -1;
                return was_running;
            }
            ::poll(nullptr, 0, 10);
        }
        ::kill(-pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        pid = -1;
        return was_running;
    }
};

bool wait_file(const std::string &path, int ms) {
    for (int left = ms; left > 0; left -= 10) {
        if (::access(path.c_str(), R_OK) == 0) {
            return true;
        }
        ::poll(nullptr, 0, 10);
    }
    return ::access(path.c_str(), R_OK) == 0;
}

/// Forks a serving workspaced. The child takes PR_SET_PDEATHSIG before it
/// execs, so the kernel stops it with the test binary, and its stdin, stdout
/// and stderr are LOG_PATH: a daemon that somehow outlived the test would hold
/// that file, not ctest's pipe. The PID is recorded with STARTED before this
/// returns, so no assertion can leave the process unowned.
pid_t spawn_server(const std::string &program, const std::vector<std::string> &args, const std::string &log_path,
                   ws::test::TestStarted &started) {
    const int in = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    const int out = ::open(log_path.c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
    if (in < 0 || out < 0) {
        if (in >= 0) {
            ::close(in);
        }
        if (out >= 0) {
            ::close(out);
        }
        return -1;
    }
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(in);
        ::close(out);
        return -1;
    }
    if (pid != 0) {
        ::close(in);
        ::close(out);
        started.add(pid);
        return pid;
    }
    if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
        _exit(127);
    }
    // Own session, so this pid is its own process group: STOPPED stops the
    // group, the handover's re-exec of a successor included.
    ::setsid();
    ::dup2(in, STDIN_FILENO);
    ::dup2(out, STDOUT_FILENO);
    ::dup2(out, STDERR_FILENO);
    ::unsetenv("NOTIFY_SOCKET");
    ::unsetenv("OVERLAYFS_PIPELINE_HANDOVER");
    std::vector<char *> argv;
    argv.push_back(const_cast<char *>(program.c_str()));
    for (const std::string &arg : args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);
    ::execv(program.c_str(), argv.data());
    _exit(127);
}

struct ClientCount {
    std::atomic<int> sent {0};
    std::atomic<int> replied {0};
    std::atomic<int> refused {0};
    std::atomic<int> cut {0};
};

bool one_request(const std::string &path, ClientCount &count) {
    count.sent.fetch_add(1);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        count.cut.fetch_add(1);
        return false;
    }
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) {
        ::close(fd);
        count.cut.fetch_add(1);
        return false;
    }
    std::memcpy(addr.sun_path, path.data(), path.size());
    const socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
    const int flags = ::fcntl(fd, F_GETFL);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    const int rc = ::connect(fd, reinterpret_cast<sockaddr *>(&addr), len);
    if (rc != 0 && errno != EINPROGRESS) {
        const int err = errno;
        ::close(fd);
        if (err == ECONNREFUSED) {
            count.refused.fetch_add(1);
        } else {
            count.cut.fetch_add(1);
        }
        return false;
    }
    pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLOUT;
    const int pr = ::poll(&pfd, 1, 2000);
    if (pr <= 0) {
        ::close(fd);
        count.cut.fetch_add(1);
        return false;
    }
    int soerr = 0;
    socklen_t sl = sizeof soerr;
    ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
    if (soerr != 0) {
        ::close(fd);
        if (soerr == ECONNREFUSED) {
            count.refused.fetch_add(1);
        } else {
            count.cut.fetch_add(1);
        }
        return false;
    }
    ::fcntl(fd, F_SETFL, flags);
    const char req[] = "{\"argv\":[\"status\"]}\n";
    std::string_view left(req, sizeof req - 1);
    while (!left.empty()) {
        // As Go's client (daemon.go ~1593-1598): EPIPE/ECONNRESET means a
        // daemon at its connection cap answered and closed before reading;
        // its answer is still to be read below. MSG_NOSIGNAL keeps the
        // process-wide SIGPIPE disposition unchanged.
        const ssize_t n = ::send(fd, left.data(), left.size(), MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EPIPE || errno == ECONNRESET) {
                break;
            }
            ::close(fd);
            count.cut.fetch_add(1);
            return false;
        }
        left.remove_prefix(static_cast<std::size_t>(n));
    }
    std::string got;
    char buf[256];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (got.find('\n') == std::string::npos) {
        if (std::chrono::steady_clock::now() > deadline) {
            ::close(fd);
            count.cut.fetch_add(1);
            return false;
        }
        pollfd rp {};
        rp.fd = fd;
        rp.events = POLLIN;
        const int rr = ::poll(&rp, 1, 200);
        if (rr < 0 && errno == EINTR) {
            continue;
        }
        if (rr <= 0) {
            continue;
        }
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue; // the reader's own non-blocking flag; the deadline above ends the wait
            }
            ::close(fd);
            count.cut.fetch_add(1);
            return false;
        }
        if (n == 0) {
            ::close(fd);
            count.cut.fetch_add(1);
            return false;
        }
        got.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    if (got.find("\"exit\":") == std::string::npos) {
        count.cut.fetch_add(1);
        return false;
    }
    count.replied.fetch_add(1);
    return true;
}

std::string go_marshal(const std::string &dir, const std::string &fields_go, ws::test::TestStarted &started) {
    const std::string src = dir + "/marshal.go";
    write_file(src, "package main\n"
                    "import (\n\"encoding/json\"\n\"fmt\"\n\"os\"\n)\n"
                    "type handoverRecord struct {\n"
                    "OldPID int `json:\"old_pid\"`\n"
                    "NewPID int `json:\"new_pid,omitempty\"`\n"
                    "NewExe string `json:\"new_exe,omitempty\"`\n"
                    "InFlight int64 `json:\"in_flight\"`\n"
                    "Outcome string `json:\"outcome\"`\n"
                    "Time string `json:\"time\"`\n"
                    "}\n"
                    "func main() {\n"
                    "rec := handoverRecord{" +
                    fields_go +
                    "}\n"
                    "data, err := json.Marshal(rec)\n"
                    "if err != nil { fmt.Fprintln(os.Stderr, err); os.Exit(1) }\n"
                    "os.Stdout.Write(append(data, '\\n'))\n"
                    "}\n");
    int pipefd[2] = {-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        return {};
    }
    ::setenv("GO111MODULE", "on", 1);
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        // A failing assertion below is in the child's copy of this test body,
        // and it must not reach the parent's guard: _exit ends the copy whole.
        if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
            _exit(127);
        }
        ::dup2(pipefd[1], STDOUT_FILENO);
        // `go run` leaves the compiled program behind as an exec'd child: it
        // does not get the test's stderr either.
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
        }
        char arg0[] = "go";
        char arg1[] = "run";
        char *argv[] = {arg0, arg1, const_cast<char *>(src.c_str()), nullptr};
        ::execvp("go", argv);
        _exit(127);
    }
    started.add(pid); // reaped by the wait below, and by the guard if it is not
    ::close(pipefd[1]);
    std::string out;
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(pipefd[0], buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipefd[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return {};
    }
    return out;
}

TEST(Handover, Sha256KnownVectors) {
    EXPECT_EQ(ws::handover::sha256_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(ws::handover::sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(Handover, RecordMatchesGo) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    ws::handover::Record rec;
    rec.old_pid = 12;
    rec.new_pid = 34;
    rec.new_exe = "/abs/exe";
    rec.in_flight = 0;
    rec.outcome = "handed over";
    rec.time = "2020-01-02T03:04:05.000000006Z";
    const std::string body = ws::handover::record_body(rec) + "\n";
    const std::string want = "{\"old_pid\":12,\"new_pid\":34,\"new_exe\":\"/abs/exe\",\"in_flight\":0,"
                             "\"outcome\":\"handed over\",\"time\":\"2020-01-02T03:04:05.000000006Z\"}\n";
    EXPECT_EQ(body, want);
    const std::string go = go_marshal(dir.path(), "OldPID: 12, NewPID: 34, NewExe: \"/abs/exe\", InFlight: 0, "
                                                  "Outcome: \"handed over\", Time: \"2020-01-02T03:04:05.000000006Z\"",
                                      started);
    ASSERT_FALSE(go.empty()) << "go run did not marshal the record";
    EXPECT_EQ(body, go);

    ws::handover::Record failed;
    failed.old_pid = 7;
    failed.in_flight = 2;
    failed.outcome = "failed: release missing";
    failed.time = "2020-01-02T03:04:05Z";
    const std::string failed_body = ws::handover::record_body(failed) + "\n";
    const std::string failed_want = "{\"old_pid\":7,\"in_flight\":2,\"outcome\":\"failed: release missing\","
                                    "\"time\":\"2020-01-02T03:04:05Z\"}\n";
    EXPECT_EQ(failed_body, failed_want);
    const std::string go_failed = go_marshal(dir.path(), "OldPID: 7, InFlight: 2, Outcome: \"failed: release missing\", "
                                                         "Time: \"2020-01-02T03:04:05Z\"",
                                             started);
    ASSERT_FALSE(go_failed.empty());
    EXPECT_EQ(failed_body, go_failed);
    EXPECT_NO_LEAK(started);
}

TEST(Handover, SdNotifyBarrier) {
    ws::test::TempDir dir;
    const std::string sock = dir("notify.sock");
    const int lfd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(lfd, 0);
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock.data(), sock.size());
    const socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sock.size() + 1);
    ASSERT_EQ(::bind(lfd, reinterpret_cast<sockaddr *>(&addr), len), 0) << std::strerror(errno);
    const std::string saved = ws::sysx::get_env("NOTIFY_SOCKET");
    ::setenv("NOTIFY_SOCKET", sock.c_str(), 1);
    std::atomic<int> messages {0};
    std::atomic<bool> saw_main {false};
    std::atomic<bool> saw_barrier {false};
    std::thread reader([&] {
        for (int i = 0; i < 2; ++i) {
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
            char buf[256];
            iovec iov {};
            iov.iov_base = buf;
            iov.iov_len = sizeof buf;
            msghdr msg {};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = control;
            msg.msg_controllen = sizeof control;
            const ssize_t n = ::recvmsg(lfd, &msg, 0);
            if (n < 0) {
                break;
            }
            const std::string payload(buf, static_cast<std::size_t>(n));
            messages.fetch_add(1);
            if (payload == "MAINPID=42\nREADY=1") {
                saw_main.store(true);
            }
            if (payload == "BARRIER=1") {
                saw_barrier.store(true);
                for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
                    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                        int passed = -1;
                        std::memcpy(&passed, CMSG_DATA(cmsg), sizeof passed);
                        if (passed >= 0) {
                            ::close(passed);
                        }
                    }
                }
            }
        }
    });
    auto noted = ws::handover::sd_notify("MAINPID=42\nREADY=1");
    reader.join();
    ::close(lfd);
    if (saved.empty()) {
        ::unsetenv("NOTIFY_SOCKET");
    } else {
        ::setenv("NOTIFY_SOCKET", saved.c_str(), 1);
    }
    ASSERT_TRUE(noted) << noted.error();
    EXPECT_TRUE(saw_main.load());
    EXPECT_TRUE(saw_barrier.load());
    EXPECT_EQ(messages.load(), 2);

    ::unsetenv("NOTIFY_SOCKET");
    EXPECT_TRUE(ws::handover::sd_notify("READY=1"));
    if (!saved.empty()) {
        ::setenv("NOTIFY_SOCKET", saved.c_str(), 1);
    }
}

TEST(Handover, UsageLine) {
    ws::test::TempDir dir; // the probe's log, as every case has a dir
    EXPECT_NE(ws::handover::usage_line().find("workspaced handover PREFIX"), std::string::npos);
    // The probe writes its usage line to a file of this test's TempDir, not to
    // this process's stdout, which ctest reads as its pipe.
    const std::string output = dir("handover-usage.log");
    ws::test::Exec child(WS_CONTROL, {"handover"}, {}, ws::test::ExecEnv::Inherit, output);
    const pid_t probe = child.pid();
    // Exec does not capture output. The substring is what checkRelease reads;
    // the process must exit rather than serve. Exec takes PR_SET_PDEATHSIG and
    // the wait below reaps it.
    EXPECT_NE(child.wait(), 0);
    ws::test::TestStarted started;
    started.add(probe);
    // The guard is given a PID the test already reaped: not a leftover, and it
    // signals nothing (a recycled number is never signalled either).
    EXPECT_TRUE(started.leftover().empty()) << "a reaped process is reported as running: " << probe;
    EXPECT_TRUE(started.stop_all().empty()) << "a reaped process is reported as running: " << probe;
    // This test's own process is nobody's to stop, even when recorded by mistake.
    ws::test::TestStarted self;
    EXPECT_FALSE(self.add(::getpid()));
    EXPECT_TRUE(self.stop_all().empty());
    EXPECT_EQ(::kill(::getpid(), 0), 0) << "a guard signalled this test's own process";
}

TEST(Handover, ZeroCutAndRecord) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    const std::string release = dir("releases/cpp");
    std::filesystem::create_directories(release);
    const std::string binary = release + "/workspaced";
    {
        std::ifstream in(WS_CONTROL, std::ios::binary);
        ASSERT_TRUE(in.good()) << WS_CONTROL;
        std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        write_file(binary, bytes);
    }
    ::chmod(binary.c_str(), 0755);
    const std::string hash = ws::handover::sha256_hex(slurp(binary));
    write_file(release + "/SHA256SUMS", hash + "  workspaced\n");
    const std::string current = dir.walk("p") + "/current";
    std::filesystem::create_directory_symlink(release, current);
    const std::string sock = dir("c.sock");
    const std::string config = ws::test::write_corpus_config(dir.path());
    ASSERT_FALSE(config.empty());
    // dir("run"), created for its mode: the plugin socket's parent.
    std::filesystem::create_directories(dir("run"));
    const std::string ready = dir("ready");
    const std::string program = current + "/workspaced";
    const pid_t pid = spawn_server(program, {"--control", sock, "--ready", ready, "--config", config}, dir("predecessor.log"), started);
    ASSERT_GT(pid, 0);
    Stopped old_server(pid);
    ASSERT_TRUE(wait_file(ready, 60000)) << "predecessor did not listen: " << slurp(dir("predecessor.log"));

    ClientCount count;
    std::atomic<bool> run {true};
    std::vector<std::thread> clients;
    for (int i = 0; i < 4; ++i) {
        clients.emplace_back([&] {
            while (run.load()) {
                one_request(sock, count);
            }
        });
    }
    while (count.replied.load() < 20) {
        ::poll(nullptr, 0, 5);
        ASSERT_LT(count.sent.load(), 100000) << "clients made no progress";
    }
    ASSERT_EQ(::kill(pid, SIGUSR2), 0) << std::strerror(errno);
    const std::string record_path = sock + ".handover";
    ASSERT_TRUE(wait_file(record_path, 60000))
        << "no handover record; the predecessor's log is in " << dir("predecessor.log") << ": "
        << slurp(dir("predecessor.log"));
    const std::string record = slurp(record_path);
    auto parsed = ws::json::parse(record);
    ASSERT_TRUE(parsed) << parsed.error() << " body=" << record;
    ASSERT_TRUE(parsed->is_object());
    const ws::json::Value *outcome = parsed->field("outcome");
    ASSERT_NE(outcome, nullptr);
    EXPECT_EQ(outcome->str(), "handed over") << record;
    const ws::json::Value *old_pid = parsed->field("old_pid");
    const ws::json::Value *new_pid = parsed->field("new_pid");
    const ws::json::Value *in_flight = parsed->field("in_flight");
    const ws::json::Value *time = parsed->field("time");
    const ws::json::Value *exe = parsed->field("new_exe");
    ASSERT_NE(old_pid, nullptr);
    ASSERT_NE(new_pid, nullptr);
    ASSERT_NE(in_flight, nullptr);
    ASSERT_NE(time, nullptr);
    ASSERT_NE(exe, nullptr);
    EXPECT_EQ(old_pid->integer(), pid);
    EXPECT_GT(new_pid->integer(), 0);
    EXPECT_FALSE(exe->str().empty());
    EXPECT_EQ(exe->str().front(), '/');
    EXPECT_NE(time->str().find('T'), std::string::npos);
    EXPECT_EQ(record.back(), '\n');
    EXPECT_EQ(record.substr(0, std::string("{\"old_pid\":").size()), "{\"old_pid\":");

    // The successor is the handover's new_pid, and it is recorded with the
    // guard before the first assertion that can fail on it: the predecessor
    // started it, so this test's waitpid cannot reap it, and it is the guard's
    // kill(pid, 0) until ESRCH that ends it with the test.
    const pid_t successor = static_cast<pid_t>(new_pid->integer());
    ASSERT_TRUE(started.add(successor)) << "the handover's successor is not running: " << successor << " " << record;
    Stopped new_server(successor);

    ::poll(nullptr, 0, 50);
    run.store(false);
    for (std::thread &client : clients) {
        client.join();
    }
    bool old_exited = false;
    for (int i = 0; i < 6000; ++i) {
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            old_server.pid = -1;
            old_exited = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            break;
        }
        ::poll(nullptr, 0, 10);
    }
    EXPECT_TRUE(old_exited) << "the predecessor did not drain and join its connection threads: " << pid;
    const int sent = count.sent.load();
    const int replied = count.replied.load();
    const int refused = count.refused.load();
    const int cut = count.cut.load();
    std::cout << "handover-cut-requests=" << (refused + cut) << "/" << sent << " replied=" << replied << "\n";
    EXPECT_GT(sent, 20);
    EXPECT_EQ(refused, 0);
    EXPECT_EQ(cut, 0);
    EXPECT_EQ(replied, sent);

    ASSERT_TRUE(one_request(sock, count));
    // The successor answered after the record: the case ends with it stopped,
    // as a test ends every process it started (the guard's stops come later,
    // for what an assertion before this line left).
    new_server.stop();
    EXPECT_TRUE(ws::test::gone_within(successor, std::chrono::seconds(2)))
        << "the successor was still a process after its stop: " << successor;
    EXPECT_NO_LEAK(started);
}

struct Captured {
    int status = -1;
    std::string out;
};

Captured run_in(const std::string &cwd, const std::vector<std::string> &args, ws::test::TestStarted &started) {
    int pipefd[2] = {-1, -1};
    Captured cap;
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        cap.status = 127;
        return cap;
    }
    ::setenv("GO111MODULE", "on", 1);
    ::unsetenv("NOTIFY_SOCKET");
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        // A failing assertion below is in the child's copy of this test body,
        // and it must not reach the parent's guard: _exit ends the copy whole.
        if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
            _exit(127);
        }
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        if (!cwd.empty()) {
            ::chdir(cwd.c_str());
        }
        std::vector<char *> argv;
        for (const std::string &arg : args) {
            argv.push_back(const_cast<char *>(arg.c_str()));
        }
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        _exit(127);
    }
    started.add(pid); // reaped by the wait below, and by the guard if it is not
    ::close(pipefd[1]);
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(pipefd[0], buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        cap.out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipefd[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    cap.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return cap;
}

TEST(Handover, GoDaemonHandsToCpp) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    const std::string go_bin = dir("go-workspaced");
    const Captured built =
        run_in(WS_REPO, {"go", "build", "-tags", "testhooks", "-o", go_bin, "./cmd/workspaced"}, started);
    ASSERT_EQ(built.status, 0) << built.out;

    const std::string rel_go = dir("prefix/releases/go");
    const std::string rel_cpp = dir("prefix/releases/cpp");
    std::filesystem::create_directories(rel_go);
    std::filesystem::create_directories(rel_cpp);
    std::filesystem::copy_file(go_bin, rel_go + "/workspaced");
    ::chmod((rel_go + "/workspaced").c_str(), 0755);
    {
        std::ifstream in(WS_CONTROL, std::ios::binary);
        ASSERT_TRUE(in.good());
        write_file(rel_cpp + "/workspaced", std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
    }
    ::chmod((rel_cpp + "/workspaced").c_str(), 0755);
    write_file(rel_cpp + "/SHA256SUMS", ws::handover::sha256_hex(slurp(rel_cpp + "/workspaced")) + "  workspaced\n");
    write_file(rel_go + "/SHA256SUMS", ws::handover::sha256_hex(slurp(rel_go + "/workspaced")) + "  workspaced\n");
    std::filesystem::create_directory_symlink(rel_go, dir.walk("p") + "/current");

    const std::string cfg = dir("pipeline.json");
    const std::string sock = dir.walk("r") + "/c.sock";
    std::filesystem::create_directories(dir("state"));
    std::filesystem::create_directories(dir("view"));
    std::filesystem::create_directories(dir("backend"));
    std::filesystem::create_directories(dir("log"));
    ::chmod(dir("run").c_str(), 0700);
    // dir("run"), created for its mode: the plugin socket's parent.
    const std::string entry = dir.walk("p") + "/current/workspaced";
    const Captured init = run_in(dir.path(), {entry, "init", "-config", cfg, "-root", dir("backend"), "-socket", dir("run/plugin.sock"),
                                              "-state", dir("state"), "-view", dir("view"), "-log-file", dir("log/audit.jsonl"),
                                              "-min-free-bytes", "1048576", "-lock-timeout", "5", "-control", sock},
                                 started);
    ASSERT_EQ(init.status, 0) << init.out;

    // dir("daemon.err") is this binary's, as every test child's output is: the
    // file holds its stdin, stdout and stderr, so the daemon never holds
    // ctest's output pipe.
    //
    // A started Go daemon logs both "serving" from internal/engine/main.go:851
    // and "daemon listening" from internal/engine/daemon.go:797. The test
    // waits for the latter because the handover goroutine requires its plugin
    // server to have started successfully.
    const std::string err_path = dir.path() + "/daemon.err";
    ::unsetenv("NOTIFY_SOCKET");
    const pid_t go_pid = spawn_server(entry, {"daemon", "-config", cfg}, err_path, started);
    ASSERT_GT(go_pid, 0);
    Stopped go_server(go_pid);
    // The readiness this test needs is "the daemon process runs and its control
    // socket is open", which is what it then signals. Its first line is Go's
    // "control socket open; refusing requests until the start completes"
    // (daemon.go:404), logged before the start attempt, so no request of this
    // test reaches the Go daemon: the only one it sends comes after the record,
    // to the C++ successor.
    bool bound = false;
    for (int i = 0; i < 300 && !bound; ++i) {
        bound = ws::test::read_file(err_path).find("msg=\"control socket open") != std::string::npos;
        if (::kill(go_pid, 0) != 0) {
            break;
        }
        ::poll(nullptr, 0, 20);
    }
    ASSERT_TRUE(bound) << "the Go daemon's log: " << ws::test::read_file(err_path);
    // And its start must have finished: runStart starts as the goroutine that
    // runs next after the line above (daemon.go:406), and Go's handover
    // goroutine refuses with "this daemon's plugin server is not running (its
    // start has not succeeded)" (daemon.go:420) if SIGUSR2 wins that race.
    // Measured under a full ctest -j16 alongside: the record said
    // outcome="failed: ... its start has not succeeded" and this test failed.
    // So this waits for msg="daemon listening" (daemon.go:797), the line a
    // start that succeeded logs; a start attempt that was still running logs
    // no earlier line that says the same.
    bool started_up = false;
    for (int i = 0; i < 1500 && !started_up; ++i) {
        started_up = ws::test::read_file(err_path).find("msg=\"daemon listening\"") != std::string::npos;
        if (::kill(go_pid, 0) != 0) {
            break;
        }
        ::poll(nullptr, 0, 20);
    }
    ASSERT_TRUE(started_up) << "the Go daemon's log: " << ws::test::read_file(err_path);

    std::filesystem::remove(dir.walk("p") + "/current");
    std::filesystem::create_directory_symlink(rel_cpp, dir.walk("p") + "/current");
    ASSERT_EQ(::kill(go_pid, SIGUSR2), 0);
    // The handover point: Go logs it when its handover goroutine takes the
    // request (daemon.go:415), before startSuccessor dups the listener.
    bool requested = false;
    for (int i = 0; i < 200 && !requested; ++i) {
        requested = ws::test::read_file(err_path).find("msg=\"handover requested") != std::string::npos;
        if (::kill(go_pid, 0) != 0) {
            break;
        }
        ::poll(nullptr, 0, 20);
    }
    ASSERT_TRUE(requested) << "the Go daemon's log: " << ws::test::read_file(err_path);
    const std::string record_path = sock + ".handover";
    ASSERT_TRUE(wait_file(record_path, 8000)) << ws::test::read_file(err_path);
    const std::string record = slurp(record_path);
    auto parsed = ws::json::parse(record);
    ASSERT_TRUE(parsed) << record;
    // Recorded before the first assertion that can fail: the Go predecessor
    // made this process, and the kernel drops its parent-death signal in the
    // re-exec of the handover, so only a stop by PID ends it with the test.
    const ws::json::Value *new_pid_field = parsed->field("new_pid");
    ASSERT_TRUE(new_pid_field != nullptr && new_pid_field->kind() == ws::json::Value::Kind::Int) << record;
    const pid_t cpp_pid = static_cast<pid_t>(new_pid_field->integer());
    ASSERT_TRUE(started.add(cpp_pid)) << "the handover's successor is not running: " << cpp_pid << " " << record;
    Stopped cpp_server(cpp_pid);
    ASSERT_EQ(parsed->field("outcome")->str(), "handed over") << record;
    ASSERT_EQ(parsed->field("old_pid")->integer(), go_pid);
    const std::string exe = parsed->field("new_exe")->str();
    EXPECT_EQ(exe, rel_cpp + "/workspaced") << record;
    for (int i = 0; i < 200; ++i) {
        int status = 0;
        if (::waitpid(go_pid, &status, WNOHANG) == go_pid) {
            go_server.pid = -1;
            EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << status;
            break;
        }
        ::poll(nullptr, 0, 10);
    }
    ASSERT_LT(go_server.pid, 0) << "Go predecessor did not exit after handover\n" << ws::test::read_file(err_path);

    ClientCount count;
    ASSERT_TRUE(one_request(sock, count)) << "C++ successor did not answer";
    EXPECT_EQ(count.cut.load(), 0);
    EXPECT_EQ(count.refused.load(), 0);
    std::cout << "go-to-cpp=yes handover-cut-requests=0/1\n";
    // The predecessor is stopped and reaped before the leak check looks: a
    // case that stops its processes itself does not leave the check to a
    // destructor that has not run yet.
    EXPECT_EQ(go_server.stop(), false) << "the Go predecessor was running after its exit: " << go_pid;
    EXPECT_EQ(cpp_server.stop(), true) << "the C++ successor was not running: " << cpp_pid;
    EXPECT_NO_LEAK(started);
}

} // namespace

namespace {

// The two pipes a signal handler writes to, and the slots it reads them from
// ---------------------------------------------------------------------------

// This file's global pipe pair. make() is what serve() calls; close() is the
// test's, serve() never closes its own. The object blocks SIGPIPE (see its
// constructor), which costs nothing here: no write in these tests is sent to
// a pipe another process holds.
ws::handover::SignalPipeLocked &locked_signal_pipe() {
    static ws::handover::SignalPipeLocked locked;
    return locked;
}

TEST(Handover, ReportReadyOwnsTheDescriptor) {
    ws::test::TempDir dir;
    const std::string control = dir("control.sock");
    int pipefd[2] = {-1, -1};
    ASSERT_EQ(::pipe2(pipefd, O_CLOEXEC), 0) << std::strerror(errno);
    const int write_end = pipefd[1];
    // -1 writes nowhere: write_all fails at once and report_ready reports it
    // without closing a descriptor it does not own (7, kReadyFd, is not one of
    // this process's here, and a second close of it would be invisible).
    {
        auto reported = ws::handover::report_ready(ovl::sys::UniqueFd {-1}, control);
        ASSERT_FALSE(reported);
        EXPECT_NE(reported.error().find("readiness not reported"), std::string::npos) << reported.error();
    }
    // The success path: report_ready owns the descriptor it was handed and
    // closes it on return, so a caller that kept the number (serve() did, as
    // ready_fd, until it set -1 afterwards) names nothing any more.
    {
        auto reported = ws::handover::report_ready(ovl::sys::UniqueFd {write_end}, control);
        ASSERT_TRUE(reported) << reported.error();
    }
    EXPECT_EQ(::fcntl(write_end, F_GETFD), -1) << "report_ready returned without closing the ready descriptor";
    EXPECT_EQ(errno, EBADF);
    char got[16] = {};
    const ssize_t n = ::read(pipefd[0], got, sizeof got);
    ASSERT_EQ(n, 6) << std::strerror(errno);
    EXPECT_EQ(std::string(got, static_cast<std::size_t>(n)), "ready\n");
    EXPECT_EQ(::read(pipefd[0], got, sizeof got), 0) << "the write end is still open after report_ready";
    ::close(pipefd[0]);
}

TEST(Handover, SignalPipeHandlerAfterClose) {
    ws::handover::SignalPipeLocked &locked = locked_signal_pipe();
    locked.make(ws::handover::SignalPipe::Role::Stop);
    ws::handover::SignalPipe &stop = locked.pipe();
    ASSERT_GE(stop.write_end(), 0) << std::strerror(errno);
    const int old_write = stop.write_end();
    // A second pipe, made before the close, carries the child's answer: the
    // handler's pipe is the one under test and is not used for anything else.
    int report[2] = {-1, -1};
    ASSERT_EQ(::pipe2(report, O_CLOEXEC), 0);
    const pid_t probe = ::fork();
    ASSERT_GE(probe, 0);
    if (probe == 0) {
        ::close(report[0]);
        // The child closes the handler's write end and writes to the number:
        // EBADF, because this child made it single-process. A SIGPIPE could
        // only come from a number another process still holds.
        ::close(old_write);
        char answer = 'o';
        const ssize_t wrote = ::write(old_write, "x", 1);
        if (wrote == -1 && errno == EBADF) {
            answer = 'a';
        }
        (void)::write(report[1], &answer, 1);
        _exit(0);
    }
    ::close(report[1]);
    ::close(old_write);
    char refused = 0;
    ASSERT_EQ(::read(report[0], &refused, 1), 1) << std::strerror(errno);
    ASSERT_EQ(::waitpid(probe, nullptr, 0), probe);
    ::close(report[0]);
    ASSERT_EQ(refused, 'a') << "a closed number took a write (got '" << refused << "')";
    // What the handler reads after a close: -1 before the ends go, so a signal
    // after it writes nothing.
    stop.close();
    EXPECT_EQ(ws::handover::g_signal_pipe[0][ws::handover::SignalPipe::WRITE].load(), -1)
        << "the handler's slot still names the closed number";
}

TEST(Handover, SignalPipeCloseUnderOrphanWrite) {
    ws::handover::SignalPipeLocked &locked = locked_signal_pipe();
    locked.make(ws::handover::SignalPipe::Role::Stop);
    ws::handover::SignalPipe &stop = locked.pipe();
    ASSERT_GE(stop.write_end(), 0) << std::strerror(errno);
    // A second holder of the write end carries one byte while this process
    // still has the read end, so the byte arrives through it: a real sender,
    // not a copy this process alone owns.
    const pid_t probe = ::fork();
    ASSERT_GE(probe, 0);
    if (probe == 0) {
        const ssize_t n = ::write(stop.write_end(), "x", 1);
        _exit(n == 1 ? 0 : 1);
    }
    // O_NONBLOCK: wait for the byte rather than race the holder's write.
    pollfd ready {};
    ready.fd = stop.read_end();
    ready.events = POLLIN;
    ASSERT_EQ(::poll(&ready, 1, 5000), 1) << std::strerror(errno);
    char byte = 0;
    const ssize_t got = ::read(stop.read_end(), &byte, 1);
    int status = 0;
    ASSERT_EQ(::waitpid(probe, &status, 0), probe);
    ASSERT_EQ(got, 1) << std::strerror(errno);
    EXPECT_EQ(byte, 'x');
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << "the holder could not write";
    // close() clears the slot before it closes the ends, and leaves the
    // holder nowhere to write: it fails instead of signalling anybody.
    stop.close();
    EXPECT_EQ(ws::handover::g_signal_pipe[0][ws::handover::SignalPipe::WRITE].load(), -1);
}

TEST(Handover, BadReleaseKeepsServing) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    const std::string release = dir("releases/cpp");
    std::filesystem::create_directories(release);
    const std::string binary = release + "/workspaced";
    {
        std::ifstream in(WS_CONTROL, std::ios::binary);
        std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        write_file(binary, bytes);
    }
    ::chmod(binary.c_str(), 0755);
    // Keep the first handover in check_release while SIGUSR2 is sent again.
    // Its reader holds this FIFO's inode; replacing the pathname before closing
    // the writer makes the first attempt consume the bad checksum and the
    // buffered retry consume the good regular file.
    const std::string sums = release + "/SHA256SUMS";
    ASSERT_EQ(::mkfifo(sums.c_str(), 0600), 0) << std::strerror(errno);
    std::filesystem::create_directory_symlink(release, dir.walk("p") + "/current");
    // dir("run"), created for its mode: the plugin socket's parent.
    std::filesystem::create_directories(dir("run"));
    const std::string sock = dir.walk("r") + "/c.sock";
    const std::string config = ws::test::write_corpus_config(dir.path());
    ASSERT_FALSE(config.empty());
    const std::string ready = dir("ready");
    const pid_t pid = spawn_server(dir.walk("p") + "/current/workspaced",
                                   {"--control", sock, "--ready", ready, "--config", config}, dir("server.log"), started);
    ASSERT_GT(pid, 0);
    Stopped server(pid);
    ASSERT_TRUE(wait_file(ready, 60000)) << slurp(dir("server.log"));
    ASSERT_EQ(::kill(pid, SIGUSR2), 0);
    // Wait until the first handover is inside check_release, then queue its
    // one permitted retry before its failure record can exist.
    int fifo_writer = -1;
    for (int i = 0; i < 500 && fifo_writer < 0; ++i) {
        fifo_writer = ::open(sums.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (fifo_writer < 0 && errno == ENXIO) {
            ::poll(nullptr, 0, 10);
            continue;
        }
    }
    ASSERT_GE(fifo_writer, 0) << std::strerror(errno);
    ASSERT_EQ(::kill(pid, SIGUSR2), 0);
    ASSERT_EQ(::write(fifo_writer, std::string(64, '0').data(), 64), 64) << std::strerror(errno);
    ASSERT_EQ(::unlink(sums.c_str()), 0) << std::strerror(errno);
    write_file(sums, ws::handover::sha256_hex(slurp(binary)) + "  workspaced\n");
    ASSERT_EQ(::close(fifo_writer), 0) << std::strerror(errno);
    // The failure record is the completion barrier: only after it exists may
    // the C++ accept loop observe and start the queued retry.
    ASSERT_TRUE(wait_file(sock + ".handover", 60000)) << slurp(dir("server.log"));

    std::string repaired_record;
    bool retried = false;
    for (int i = 0; i < 6000 && !retried; ++i) {
        if (::access((sock + ".handover").c_str(), R_OK) == 0) {
            repaired_record = slurp(sock + ".handover");
            auto record = ws::json::parse(repaired_record);
            retried = record && record->is_object() && record->field("outcome") != nullptr &&
                      record->field("outcome")->str() == "handed over";
        }
        if (!retried) {
            ::poll(nullptr, 0, 10);
        }
    }
    ASSERT_TRUE(retried) << slurp(dir("server.log")) << " record=" << repaired_record;
    auto repaired = ws::json::parse(repaired_record);
    ASSERT_TRUE(repaired) << repaired.error() << " body=" << repaired_record;
    ASSERT_TRUE(repaired->is_object());
    EXPECT_NE(slurp(dir("server.log")).find("handover failed; this daemon keeps serving"), std::string::npos)
        << "the first handover did not fail";
    const ws::json::Value *new_pid = repaired->field("new_pid");
    ASSERT_TRUE(new_pid != nullptr && new_pid->kind() == ws::json::Value::Kind::Int) << repaired_record;
    const pid_t successor = static_cast<pid_t>(new_pid->integer());
    ASSERT_TRUE(started.add(successor)) << "the repaired handover successor is not running: " << successor;
    Stopped new_server(successor);
    bool predecessor_exited = false;
    for (int i = 0; i < 6000; ++i) {
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            server.pid = -1;
            predecessor_exited = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            break;
        }
        ::poll(nullptr, 0, 10);
    }
    ASSERT_TRUE(predecessor_exited) << "predecessor did not exit after repaired handover\n" << slurp(dir("server.log"));
    ClientCount successor_count;
    EXPECT_TRUE(one_request(sock, successor_count)) << "successor did not serve after repaired handover";
    EXPECT_EQ(successor_count.refused.load(), 0);
    EXPECT_EQ(new_server.stop(), true) << "the repaired handover successor was not running: " << successor;
    EXPECT_EQ(server.stop(), false) << "the predecessor was running after successful handover: " << pid;
    EXPECT_NO_LEAK(started);
}

TEST(Handover, SignalLogsMatchGoDaemonRecorder) {
    // daemon.go:245-275 is the oracle. Record Go and C++ from fresh but
    // identical corpus configs, then compare every slog record after masking
    // only values allocated by an invocation or this host.
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    const std::string go_bin = dir("go-workspaced");
    const Captured built = run_in(WS_REPO, {"go", "build", "-o", go_bin, "./cmd/workspaced"}, started);
    ASSERT_EQ(built.status, 0) << built.out;

    const auto records = [](const std::string &log) {
        std::vector<std::string> lines;
        std::size_t begin = 0;
        while (begin < log.size()) {
            const std::size_t end = log.find('\n', begin);
            std::string line = log.substr(begin, end - begin);
            if (line.starts_with("time=")) lines.push_back(std::move(line));
            if (end == std::string::npos) break;
            begin = end + 1;
        }
        return lines;
    };
    const auto mask = [](std::string line) {
        const auto replace_value = [&line](std::string_view key, std::string_view value) {
            for (std::size_t begin = line.find(key); begin != std::string::npos; begin = line.find(key, begin + key.size())) {
                std::size_t end = begin + key.size();
                if (end < line.size() && line[end] == '\"') {
                    ++end;
                    while (end < line.size() && line[end] != '\"') ++end;
                    if (end < line.size()) ++end;
                } else {
                    end = line.find(' ', end);
                    if (end == std::string::npos) end = line.size();
                }
                line.replace(begin, end - begin, std::string(key) + std::string(value));
            }
        };
        const std::size_t time_end = line.find(' ');
        if (time_end != std::string::npos) line.replace(0, time_end, "time=<time>");
        replace_value("invocation=", "<invocation>");
        replace_value("pid=", "<pid>");
        replace_value("boot_id=", "<boot_id>");
        replace_value("seconds=", "<seconds>");
        replace_value("error=", "<error>");
        replace_value("control=", "<control>");
        replace_value("root=", "<root>");
        replace_value("socket=", "<socket>");
        return line;
    };
    const auto exercise = [&](bool go, int signal, const std::string &name) -> std::vector<std::string> {
        const std::string root = dir.walk(name);
        const std::string config = ws::test::write_corpus_config(root);
        if (config.empty()) {
            ADD_FAILURE() << "cannot write config";
            return {};
        }
        const std::string log = dir(name + ".log");
        const std::string ready = dir(name + ".ready");
        const pid_t pid = go ? spawn_server(go_bin, {"daemon", "-config", config}, log, started)
                             : spawn_server(WS_CONTROL, {"--control", root + "/c.sock", "--config", config, "--ready", ready}, log, started);
        if (pid <= 0) {
            ADD_FAILURE() << "cannot start daemon";
            return {};
        }
        const std::string ready_text = go ? "daemon listening" : "serving\n";
        for (int i = 0; i < 6000 && (go ? slurp(log).find(ready_text) == std::string::npos : ::access(ready.c_str(), R_OK) != 0); ++i) {
            ::poll(nullptr, 0, 10);
        }
        if (go ? slurp(log).find(ready_text) == std::string::npos : ::access(ready.c_str(), R_OK) != 0) {
            ADD_FAILURE() << slurp(log);
            ::kill(pid, SIGTERM);
            return {};
        }
        if (::kill(pid, SIGHUP) != 0) {
            ADD_FAILURE() << std::strerror(errno);
            return {};
        }
        for (int i = 0; i < 100 && slurp(log).find("SIGHUP ignored") == std::string::npos; ++i) ::poll(nullptr, 0, 10);
        if (::kill(pid, signal) != 0) {
            ADD_FAILURE() << std::strerror(errno);
            return {};
        }
        int status = 0;
        for (int i = 0; i < 200 && ::waitpid(pid, &status, WNOHANG) != pid; ++i) ::poll(nullptr, 0, 10);
        if (ws::test::alive(pid)) {
            ADD_FAILURE() << slurp(log);
            return {};
        }
        std::vector<std::string> out = records(slurp(log));
        for (std::string &line : out) line = mask(std::move(line));
        // Go writes these records from several goroutines (the signal
        // goroutine's "daemon stopping", daemon()'s deferred "daemon stopped",
        // the reaper's "reaper: run finished" vs "daemon listening"); their
        // interleaving is not Go behaviour to pin. Compare the set of records
        // with multiplicity: every Go record and no other.
        std::sort(out.begin(), out.end());
        return out;
    };
    for (const auto &[signal, name] : std::vector<std::pair<int, std::string>>{{SIGTERM, "term"}, {SIGINT, "int"}}) {
        const std::vector<std::string> go = exercise(true, signal, "go-" + name);
        const std::vector<std::string> cpp = exercise(false, signal, "cpp-" + name);
        EXPECT_EQ(cpp, go);
    }
    EXPECT_NO_LEAK(started);
}

TEST(Handover, NoProcessOutlivesItsTest) {
    // R12: a handover test left its successor daemon serving on 2026-12-14; it
    // held ctest's output pipe and `ctest -j16` waited 19 minutes for EOF after
    // every test had finished. The check every case gets is its TestStarted
    // guard: each PID is recorded before the case does anything else with it,
    // and at its end it is killed and reaped however the case ends. This case
    // holds that check to both answers, on processes of the shape the leaked
    // successor had: forked by the test, output in a file of the TempDir, the
    // child under PR_SET_PDEATHSIG.
    ws::test::TempDir dir;
    const std::string log = dir("control.log");

    // The two /proc reads the decision rests on, against the process that is
    // certainly running: this one. A PID that is gone has neither a state nor
    // a start clock (below, once one is gone).
    EXPECT_NE(ws::test::process_state(::getpid()), 'Z');
    EXPECT_GT(ws::test::proc_stat_field(::getpid(), 22), 0);

    // A guard that was given its successor, and one that was not: the control
    // is the second, because nothing but the record can know of a process the
    // test forked for nobody. If the second ever reports, the check invents
    // leaks, and its answer to the first proves nothing.
    ws::test::TestStarted recorded;
    const pid_t recorded_pid = spawn_server("/bin/sleep", {"60"}, log, recorded);
    ASSERT_GT(recorded_pid, 0);
    // A guard stops whatever of its own it finds at its end, in any order: a
    // case that stops its processes by hand stops the unowned one first.
    ws::test::TestStarted forgetting;
    const pid_t unowned = spawn_server("/bin/sleep", {"60"}, log, ws::test::nowhere());
    ASSERT_GT(unowned, 0);
    for (int i = 0; i < 200 && !ws::test::alive(unowned); ++i) {
        ::poll(nullptr, 0, 10); // a fresh child may need a scheduling round to be seen
    }
    EXPECT_TRUE(ws::test::alive(unowned)) << "the unrecorded successor is gone before the check looked";
    const std::vector<pid_t> invented = forgetting.leftover();
    EXPECT_TRUE(invented.empty()) << "the check reports a PID it was never given: " << invented[0];
    // The answer that matters: the recorded successor is the leak the check
    // names, by its PID.
    const std::vector<pid_t> found = recorded.leftover();
    ASSERT_EQ(found.size(), 1u) << "the check does not report the process it was given";
    EXPECT_EQ(found[0], recorded_pid) << "the check names a pid the test did not start";

    // The stop ends it and reaps it (waitpid for this test's child), and the
    // next look finds nothing.
    const std::vector<pid_t> stopped = recorded.stop_all();
    ASSERT_EQ(stopped.size(), 1u) << "the check does not report the process it ended";
    EXPECT_EQ(stopped[0], recorded_pid);
    EXPECT_TRUE(recorded.leftover().empty()) << "a process the guard stopped is still reported";
    // Reaped by the stop: a reaped PID answers ESRCH and waitpid has nothing
    // left to collect. A PID that is merely dead would answer 0 here.
    EXPECT_EQ(::waitpid(recorded_pid, nullptr, WNOHANG), -1) << "the recorded process was left a zombie";
    EXPECT_EQ(errno, ECHILD) << std::strerror(errno);
    EXPECT_EQ(::kill(recorded_pid, 0), -1) << "a stopped, reaped pid still answers";
    EXPECT_EQ(errno, ESRCH) << std::strerror(errno);
    // A number that now names another process is not the recorded one: this
    // test's own process is alive and is never signalled.
    ws::test::TestStarted recycled;
    EXPECT_FALSE(recycled.add(::getpid())) << "the guard recorded the test's own process";
    EXPECT_TRUE(recycled.leftover().empty());

    // The unrecorded successor is the test's to stop by hand: leaving it would
    // be the very leak this case forbids.
    EXPECT_TRUE(ws::test::alive(unowned)) << "the unrecorded successor is gone before the test stopped it";
    EXPECT_EQ(::kill(unowned, SIGKILL), 0);
    int status = 0;
    ASSERT_EQ(::waitpid(unowned, &status, 0), unowned);
    EXPECT_EQ(::kill(unowned, 0), -1) << "the unrecorded successor did not die";
    EXPECT_EQ(errno, ESRCH) << std::strerror(errno);
    EXPECT_EQ(ws::test::process_state(unowned), '?') << "a reaped pid still has a /proc state";
    EXPECT_EQ(ws::test::proc_stat_field(unowned, 22), 0) << "a reaped pid still has a start clock";
}

TEST(Handover, DurationTextMatchesRecordedGo) {
    // cpp/tests/goldens/go_duration.golden is tests/go_duration_recorder/main.go
    // run under Go 1.27: time.Duration.String for each nanosecond value. The
    // handover bounds (handover.go:58, :375) are 120s and 150s.
    std::ifstream corpus(std::string(WS_CPP_GOLDENS) + "/go_duration.golden");
    ASSERT_TRUE(corpus) << WS_CPP_GOLDENS;
    std::map<int64_t, std::string> recorded;
    std::string row;
    while (std::getline(corpus, row)) {
        const std::size_t tab = row.find('\t');
        ASSERT_NE(tab, std::string::npos) << row;
        recorded[std::stoll(row.substr(0, tab))] = row.substr(tab + 1);
    }
    ASSERT_GE(recorded.size(), 20u);
    for (const auto &[ns, text] : recorded) {
        EXPECT_EQ(ws::go_duration_text(ns), text) << "ns=" << ns;
    }
    const int64_t ready = static_cast<int64_t>(ws::handover::kReadyTimeoutSeconds) * 1000000000LL;
    const int64_t outcome = ready + 30 * 1000000000LL;
    ASSERT_TRUE(recorded.contains(ready)) << ready;
    ASSERT_TRUE(recorded.contains(outcome)) << outcome;
    EXPECT_EQ(ws::go_duration_text(ready), recorded.at(ready));
    EXPECT_EQ(ws::go_duration_text(outcome), recorded.at(outcome));
}

} // namespace
