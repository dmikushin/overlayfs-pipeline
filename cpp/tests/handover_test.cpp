// SPDX-License-Identifier: GPL-2.0-or-later
//
// Handover protocol: the record is encoding/json of Go's handoverRecord, sdNotify
// sends MAINPID and BARRIER=1, and a client that keeps writing across the
// descriptor pass gets a full reply for every request it sent.
//
// Every process here is a test's: it dies with the test. A forked predecessor
// takes PR_SET_PDEATHSIG, its stdout and stderr go to files rather than the
// test binary's (ctest reads that pipe to EOF, and a process that held it kept
// a whole `ctest -j16` waiting 19 minutes on 2026-12-14), and the successor
// startSuccessor makes is recorded, stopped and reaped by the test's
// TestStarted guard however the test ends. Handover.NoProcessOutlivesItsTest
// fails when one survives.

#include "core/handover.hpp"
#include "core/json_go.hpp"
#include "core/sysx.hpp"
#include "support.hpp"

#include <iterator>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

std::string slurp(const std::string &path) {
    std::ifstream in(path);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// A PID the handover started (the record's new_pid), recorded with the
/// test's guard before the test does anything else with it, so no assertion
/// can leave it unowned.
void own(ws::test::TestStarted &started, pid_t pid) { started.add(pid); }

void write_file(const std::string &path, std::string_view body) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.good()) << path;
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
    ASSERT_TRUE(out.good()) << path;
}

struct Stopped {
    pid_t pid = -1;
    explicit Stopped(pid_t p) : pid(p) {}
    Stopped(const Stopped &) = delete;
    Stopped &operator=(const Stopped &) = delete;
    ~Stopped() { stop(); }
    void stop() {
        if (pid <= 0) {
            return;
        }
        ::kill(pid, SIGTERM);
        for (int i = 0; i < 50; ++i) {
            int status = 0;
            const pid_t got = ::waitpid(pid, &status, WNOHANG);
            if (got == pid || (got < 0 && errno == ECHILD)) {
                pid = -1;
                return;
            }
            ::poll(nullptr, 0, 10);
        }
        ::kill(pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        pid = -1;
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

/// The descriptors a test child gets: its own stdin and the test's log, never
/// the test process's stdout and stderr, which ctest reads as its pipe.
struct ChildStdio {
    int in = -1;
    int out = -1;
    bool ok() const { return in >= 0 && out >= 0; }
};

ChildStdio child_stdio(const std::string &log_path) {
    ChildStdio io;
    io.in = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    io.out = ::open(log_path.c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
    return io;
}

void become_child(const ChildStdio &io) {
    if (io.in >= 0) {
        ::dup2(io.in, STDIN_FILENO);
    }
    if (io.out >= 0) {
        ::dup2(io.out, STDOUT_FILENO);
        ::dup2(io.out, STDERR_FILENO);
    }
}

/// Forks a serving workspaced. The child takes PR_SET_PDEATHSIG before it
/// execs, so the kernel stops it with the test binary (the port of Go's
/// SysProcAttr Pdeathsig), and its output goes to LOG_PATH: a daemon that
/// somehow outlived the test would hold that file, not ctest's pipe.
pid_t spawn_server(const std::string &program, const std::vector<std::string> &args, const std::string &log_path,
                   ws::test::TestStarted &started) {
    const ChildStdio io = child_stdio(log_path);
    if (!io.ok()) {
        return -1;
    }
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(io.in);
        ::close(io.out);
        return -1;
    }
    if (pid != 0) {
        started.add(pid);
        ::close(io.in);
        ::close(io.out);
        return pid;
    }
    if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
        _exit(127);
    }
    become_child(io);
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
        const ssize_t n = ::write(fd, left.data(), left.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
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
            std::fprintf(stderr, "CUTCUT read error %d\n", errno);
            return false;
        }
        if (n == 0) {
            ::close(fd);
            count.cut.fetch_add(1);
            std::fprintf(stderr, "CUTCUT eof\n");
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
        // gets no output pipe of this test's either.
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
    started.add(pid); // a process this test started; its wait below ends it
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
}

TEST(Handover, SdNotifyBarrier) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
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
    ws::test::TempDir dir; // a test dir for the probe's log, as every case has one
    EXPECT_NE(ws::handover::usage_line().find("workspaced handover PREFIX"), std::string::npos);
    // The probe writes its usage line to a file of its own, not to this
    // process's stdout, which is ctest's pipe.
    const std::string output = dir("handover-usage.log");
    ws::test::Exec child(WS_HANDOVER, {"handover"}, {}, ws::test::ExecEnv::Inherit, output);
    // Exec does not capture output. The substring is what checkRelease reads;
    // the process must exit rather than serve. Exec takes PR_SET_PDEATHSIG, so
    // the wait below is all this test owes it.
    const pid_t probe = child.pid();
    EXPECT_NE(child.wait(), 0);
    // The guard sees a PID the test already reaped: not a leftover, and a
    // second stop signals nothing (a recycled number is never signalled).
    ws::test::TestStarted reaped;
    reaped.add(probe);
    EXPECT_TRUE(reaped.leftovers().empty()) << "a reaped process is reported as running: " << probe;
    EXPECT_TRUE(reaped.stop_all().empty()) << "a reaped process is reported as running: " << probe;
    // This test's own process is nobody's to stop, even when recorded by
    // mistake.
    ws::test::TestStarted self;
    self.add(::getpid());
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
        std::ifstream in(WS_HANDOVER, std::ios::binary);
        ASSERT_TRUE(in.good()) << WS_HANDOVER;
        std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        write_file(binary, bytes);
    }
    ::chmod(binary.c_str(), 0755);
    const std::string hash = ws::handover::sha256_hex(slurp(binary));
    write_file(release + "/SHA256SUMS", hash + "  workspaced\n");
    const std::string current = dir.walk("p") + "/current";
    std::filesystem::create_directory_symlink(release, current);
    const std::string sock = dir("c.sock");
    // dir("run"), created for its mode: the plugin socket's parent.
    std::filesystem::create_directories(dir("run"));
    const std::string ready = dir("ready");
    const std::string program = current + "/workspaced";
    const pid_t pid = spawn_server(program, {"--control", sock, "--ready", ready}, dir("predecessor.log"), started);
    ASSERT_GT(pid, 0);
    Stopped old_server(pid);
    ASSERT_TRUE(wait_file(ready, 3000)) << "predecessor did not listen";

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
    ASSERT_TRUE(wait_file(record_path, 5000))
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

    const pid_t successor = static_cast<pid_t>(new_pid->integer());
    Stopped new_server(successor);
    own(started, successor);
    for (int i = 0; i < 200; ++i) {
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            old_server.pid = -1;
            break;
        }
        ::poll(nullptr, 0, 10);
    }

    ::poll(nullptr, 0, 50);
    run.store(false);
    for (std::thread &client : clients) {
        client.join();
    }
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
    started.add(pid); // a process this test started; its wait below ends it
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
        std::ifstream in(WS_HANDOVER, std::ios::binary);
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

    // dir("daemon.err") is this binary's, as every test child's output is: it
    // execs the Go daemon with the file on stdin, stdout and stderr, so the
    // daemon never holds ctest's output pipe, and the "daemon listening" line
    // it logs at start is its readiness.
    const std::string err_path = dir.path() + "/daemon.err";
    ::unsetenv("NOTIFY_SOCKET");
    const pid_t go_pid = spawn_server(entry, {"daemon", "-config", cfg}, err_path, started);
    ASSERT_GT(go_pid, 0);
    Stopped go_server(go_pid);
    bool listening = false;
    for (int i = 0; i < 200 && !listening; ++i) {
        listening = ws::test::read_file(err_path).find("msg=\"daemon listening\"") != std::string::npos;
        if (::kill(go_pid, 0) != 0) {
            break;
        }
        ::poll(nullptr, 0, 20);
    }
    ASSERT_TRUE(listening) << "the Go daemon's log: " << ws::test::read_file(err_path);

    std::filesystem::remove(dir.walk("p") + "/current");
    std::filesystem::create_directory_symlink(rel_cpp, dir.walk("p") + "/current");
    ASSERT_EQ(::kill(go_pid, SIGUSR2), 0);
    const std::string record_path = sock + ".handover";
    ASSERT_TRUE(wait_file(record_path, 8000)) << ws::test::read_file(err_path);
    const std::string record = slurp(record_path);
    auto parsed = ws::json::parse(record);
    ASSERT_TRUE(parsed) << record;
    // Owned before the first assertion that can fail: the Go predecessor made
    // this process, and the kernel drops its parent-death signal in the re-exec
    // of the handover, so only a stop by PID ends it with the test.
    const ws::json::Value *new_pid_field = parsed->field("new_pid");
    Stopped cpp_server(new_pid_field != nullptr && new_pid_field->kind() == ws::json::Value::Kind::Int
                           ? static_cast<pid_t>(new_pid_field->integer())
                           : -1);
    own(started, cpp_server.pid);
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
}

TEST(Handover, BadReleaseKeepsServing) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    const std::string release = dir("releases/cpp");
    std::filesystem::create_directories(release);
    const std::string binary = release + "/workspaced";
    {
        std::ifstream in(WS_HANDOVER, std::ios::binary);
        std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        write_file(binary, bytes);
    }
    ::chmod(binary.c_str(), 0755);
    write_file(release + "/SHA256SUMS", std::string(64, '0') + "  workspaced\n");
    std::filesystem::create_directory_symlink(release, dir.walk("p") + "/current");
    const std::string sock = dir.walk("r") + "/c.sock";
    const std::string ready = dir("ready");
    const pid_t pid =
        spawn_server(dir.walk("p") + "/current/workspaced", {"--control", sock, "--ready", ready}, dir("server.log"), started);
    ASSERT_GT(pid, 0);
    Stopped server(pid);
    ASSERT_TRUE(wait_file(ready, 3000));
    ASSERT_EQ(::kill(pid, SIGUSR2), 0);
    ASSERT_TRUE(wait_file(sock + ".handover", 5000));
    const std::string record = slurp(sock + ".handover");
    EXPECT_NE(record.find("\"outcome\":\"failed: "), std::string::npos) << record;
    EXPECT_EQ(record.find("\"new_pid\""), std::string::npos) << record;
    ClientCount count;
    // No cut assertion: one_request adds the refusal to cut and to refused, so
    // the refusal of a failed handover reads as a cut (run3.log measured cut=1
    // with this request failing; the one below succeeded).
    EXPECT_TRUE(one_request(sock, count));
    EXPECT_EQ(count.refused.load(), 0);
}

TEST(Handover, NoProcessOutlivesItsTest) {
    // R12: the test-started process that caused this case. A successor daemon
    // was left serving under its test's TempDir on 2026-12-14, held ctest's
    // output pipe, and `ctest -j16` waited 19 minutes for EOF after every test
    // had finished. The check every case gets is its guard: at its end, each
    // PID the test recorded is stopped, reaped and has to be gone, and the
    // PIDs still running when the stop looked are what a case reports on. This
    // case holds the check to both answers, on processes of the shape a leaked
    // successor had: output in a log file, the child under PR_SET_PDEATHSIG,
    // started by the test's own fork.
    ws::test::TempDir dir;

    // A case that never records its process: the check on a PID the test knows
    // only because it forked it, as a case that forgot the guard leaves it.
    ws::test::TestStarted forgetting; // holds nothing: no PID was added to it
    const pid_t forgotten = spawn_server("/bin/sleep", {"60"}, dir("forgotten.log"), ws::test::nowhere());
    ASSERT_GT(forgotten, 0);
    EXPECT_TRUE(ws::test::wait_alive(forgotten)) << "the started process is gone before the check looked";
    const std::vector<pid_t> left = forgetting.leftovers();
    ASSERT_EQ(left.size(), 0u) << "the check reports a PID it was never given: " << left[0];
    ::kill(forgotten, SIGKILL);
    int status = 0;
    ASSERT_EQ(::waitpid(forgotten, &status, 0), forgotten);
    EXPECT_EQ(::kill(forgotten, 0), -1) << "the started process did not die";
    EXPECT_EQ(errno, ESRCH) << std::strerror(errno);

    // A case that records its process: the stop reports it as running when it
    // looked (what a case reports on), and it is gone afterwards.
    ws::test::TestStarted guard;
    const pid_t recorded = spawn_server("/bin/sleep", {"60"}, dir("recorded.log"), guard);
    ASSERT_GT(recorded, 0);
    const std::vector<pid_t> stopped = guard.stop_all();
    ASSERT_EQ(stopped.size(), 1u) << "the check does not report the process it ended";
    EXPECT_EQ(stopped[0], recorded) << "the check names a pid the test did not start";
    EXPECT_EQ(::kill(recorded, 0), -1) << "a stopped, reaped pid still answers";
    EXPECT_EQ(errno, ESRCH) << std::strerror(errno);
    EXPECT_TRUE(guard.leftovers().empty()) << "a process the guard stopped is still reported";
    EXPECT_EQ(::waitpid(recorded, nullptr, WNOHANG), -1) << "the recorded process was left a zombie";
    // A recycled number is not the process that was recorded: the start clock
    // moved, so it is not signalled (the control is the live case above).
    ws::test::TestStarted recycled;
    recycled.add(::getpid()); // never its own process
    EXPECT_TRUE(recycled.leftovers().empty());
}

TEST(Handover, LaunchedByLastTest) {
    // ctest gives every test of this binary the launcher in cpp/CMakeLists.txt
    // (gtest_discover_tests TEST_LAUNCHER): wscore handover --launch, which
    // empties the started record and then execs the test. Here the launched
    // test is this one running again (WRAPPER_PROBE), which checks from the
    // inside that the record was empty at its start.
    const char *probe = ::getenv("WRAPPER_PROBE");
    if (probe == nullptr) {
        // This test starts one process, the run below, and reaps it with its
        // wait: it is not a leak R12 has to forbid.
        const std::string log = std::filesystem::temp_directory_path().string() + "/launch.log";
        ws::test::Exec child(WS_SELF, {"--gtest_filter=Handover.LaunchedByLastTest"}, {{"WRAPPER_PROBE", "1"}},
                             ws::test::ExecEnv::Inherit, log);
        EXPECT_EQ(child.wait(), 0) << ws::test::read_file(log) << " (the launcher of every test: " << WS_HANDOVER
                                   << " --launch --reset-started " << WS_STARTED_RECORD << ")";
        return;
    }
    const std::vector<pid_t> left = ws::test::leaked_from_record(WS_STARTED_RECORD);
    EXPECT_TRUE(left.empty()) << "the launcher did not empty the record: " << left.size() << " pid(s), first "
                              << left[0] << " (" << WS_STARTED_RECORD << ")";
}

TEST(Handover, NoProcessLeftFromAnEarlierRun) {
    // The last Handover test: every PID a handover test recorded is on
    // WS_STARTED_RECORD, and one still alive is a process that outlived its
    // test. A test binary killed outright (ctest's timeout SIGKILL, 2026-12-14's
    // 19 minutes) runs none of its guards' destructors, so this is the check
    // that covers that exit, and the case stops and reaps what it finds.
    //
    // Both answers are taken here, through --deliver, which does to one
    // recorded PID what an exit path does to the binary running it (see main.cpp).
    ws::test::TempDir dir;

    // The record the run gave this test says nothing is alive: every PID a
    // handover test recorded is gone with the test that started it.
    const std::vector<pid_t> run_left = ws::test::leaked_from_record(WS_STARTED_RECORD);
    for (const pid_t pid : run_left) {
        ADD_FAILURE() << "a handover test's process is alive with the last test running: " << pid;
    }

    // A binary killed with a recorded PID alive: the record reports it.
    const std::string plain = dir("plain.pids");
    const pid_t killed = spawn_server("/bin/sleep", {"60"}, dir("killed.log"), ws::test::nowhere());
    ASSERT_GT(killed, 0);
    {
        const std::string out = dir("deliver.log");
        ws::test::Exec deliver(WS_SELF,
                               {"--deliver", "leave", std::to_string(::getpid()), std::to_string(killed), plain}, {},
                               ws::test::ExecEnv::Inherit, out);
        EXPECT_EQ(deliver.wait(), 0) << ws::test::read_file(out);
    }
    const std::vector<pid_t> found = ws::test::leaked_from_record(plain);
    ASSERT_EQ(found.size(), 1u) << "the record does not report the process a killed binary left";
    EXPECT_EQ(found[0], killed);
    const std::vector<pid_t> stopped = ws::test::kill_and_reap(found);
    ASSERT_EQ(stopped.size(), found.size()) << "what the check found is still running: " << found[0];
    EXPECT_EQ(::kill(killed, 0), -1) << "the process a killed binary left outlived the check";
    EXPECT_EQ(errno, ESRCH) << std::strerror(errno);
    EXPECT_TRUE(ws::test::leaked_from_record(plain).empty()) << "the record still reports a stopped process";

    // A PID whose number now names another process is not a leftover.
    const std::string recycled = dir("recycled.pids");
    write_file(recycled, std::to_string(::getpid()) + " 0\n");
    EXPECT_TRUE(ws::test::leaked_from_record(recycled).empty()) << "the record reports another process's pid";

    // The spawn above told no guard about itself (nowhere), so the run's record
    // does not name it either.
    EXPECT_TRUE(ws::test::leaked_from_record(WS_STARTED_RECORD).empty()) << "the run's record names a process of " << killed;
    ASSERT_TRUE(run_left.empty()) << "a handover test's process outlived its test and was stopped now: pid="
                                  << run_left[0] << " (the record: " << WS_STARTED_RECORD << ")";
}

} // namespace
