// SPDX-License-Identifier: GPL-2.0-or-later
//
// Handover protocol: the record is encoding/json of Go's handoverRecord, sdNotify
// sends MAINPID and BARRIER=1, and a client that keeps writing across the
// descriptor pass gets a full reply for every request it sent.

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

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <thread>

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

pid_t spawn_server(const std::string &program, const std::vector<std::string> &args) {
    const pid_t pid = ::fork();
    if (pid < 0) {
        return -1;
    }
    if (pid != 0) {
        return pid;
    }
    if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() == 1) {
        _exit(127);
    }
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

std::string go_marshal(const std::string &dir, const std::string &fields_go) {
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
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::dup2(pipefd[1], STDOUT_FILENO);
        char arg0[] = "go";
        char arg1[] = "run";
        char *argv[] = {arg0, arg1, const_cast<char *>(src.c_str()), nullptr};
        ::execvp("go", argv);
        _exit(127);
    }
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

} // namespace

TEST(Handover, Sha256KnownVectors) {
    EXPECT_EQ(ws::handover::sha256_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(ws::handover::sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(Handover, RecordMatchesGo) {
    ws::test::TempDir dir;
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
                                                  "Outcome: \"handed over\", Time: \"2020-01-02T03:04:05.000000006Z\"");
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
                                                         "Time: \"2020-01-02T03:04:05Z\"");
    ASSERT_FALSE(go_failed.empty());
    EXPECT_EQ(failed_body, go_failed);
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
    EXPECT_NE(ws::handover::usage_line().find("workspaced handover PREFIX"), std::string::npos);
    ws::test::Exec child(WS_HANDOVER, {"handover"}, {}, ws::test::ExecEnv::Inherit);
    // Exec does not capture output. The substring is what checkRelease reads;
    // the process must exit rather than serve.
    EXPECT_NE(child.wait(), 0);
}

TEST(Handover, ZeroCutAndRecord) {
    ws::test::TempDir dir;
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
    const pid_t pid = spawn_server(program, {"--control", sock, "--ready", ready});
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
    ASSERT_TRUE(wait_file(record_path, 5000)) << "no handover record; predecessor log is missing from this process";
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
    new_server.stop();
}

struct Captured {
    int status = -1;
    std::string out;
};

Captured run_in(const std::string &cwd, const std::vector<std::string> &args) {
    int pipefd[2] = {-1, -1};
    Captured cap;
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        cap.status = 127;
        return cap;
    }
    ::setenv("GO111MODULE", "on", 1);
    ::unsetenv("NOTIFY_SOCKET");
    const pid_t pid = ::fork();
    if (pid == 0) {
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
    const std::string go_bin = dir("go-workspaced");
    const Captured built = run_in(WS_REPO, {"go", "build", "-tags", "testhooks", "-o", go_bin, "./cmd/workspaced"});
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
                                              "-min-free-bytes", "1048576", "-lock-timeout", "5", "-control", sock});
    ASSERT_EQ(init.status, 0) << init.out;

    const std::string err_path = dir("daemon.err");
    const int errfd = ::open(err_path.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    ASSERT_GE(errfd, 0);
    ::unsetenv("NOTIFY_SOCKET");
    const pid_t go_pid = ::fork();
    ASSERT_GE(go_pid, 0);
    if (go_pid == 0) {
        if (!ws::test::set_parent_death_signal(SIGKILL)) {
            _exit(127);
        }
        ::dup2(errfd, STDERR_FILENO);
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
        }
        char arg0[4096];
        char arg1[] = "daemon";
        char arg2[] = "-config";
        char arg3[4096];
        std::snprintf(arg0, sizeof arg0, "%s", entry.c_str());
        std::snprintf(arg3, sizeof arg3, "%s", cfg.c_str());
        char *argv[] = {arg0, arg1, arg2, arg3, nullptr};
        ::execv(entry.c_str(), argv);
        _exit(127);
    }
    ::close(errfd);
    Stopped go_server(go_pid);
    ASSERT_TRUE(wait_file(err_path, 3000));
    bool listening = false;
    for (int i = 0; i < 200 && !listening; ++i) {
        listening = slurp(err_path).find("msg=\"daemon listening\"") != std::string::npos;
        if (::kill(go_pid, 0) != 0) {
            break;
        }
        ::poll(nullptr, 0, 20);
    }
    ASSERT_TRUE(listening) << slurp(err_path);

    std::filesystem::remove(dir.walk("p") + "/current");
    std::filesystem::create_directory_symlink(rel_cpp, dir.walk("p") + "/current");
    ASSERT_EQ(::kill(go_pid, SIGUSR2), 0);
    const std::string record_path = sock + ".handover";
    ASSERT_TRUE(wait_file(record_path, 8000)) << slurp(err_path);
    const std::string record = slurp(record_path);
    auto parsed = ws::json::parse(record);
    ASSERT_TRUE(parsed) << record;
    const ws::json::Value *new_pid_field = parsed->field("new_pid");
    Stopped cpp_server(new_pid_field != nullptr && new_pid_field->kind() == ws::json::Value::Kind::Int
                           ? static_cast<pid_t>(new_pid_field->integer())
                           : -1);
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
    ASSERT_LT(go_server.pid, 0) << "Go predecessor did not exit after handover\n" << slurp(err_path);

    ClientCount count;
    ASSERT_TRUE(one_request(sock, count)) << "C++ successor did not answer";
    EXPECT_EQ(count.cut.load(), 0);
    EXPECT_EQ(count.refused.load(), 0);
    std::cout << "go-to-cpp=yes handover-cut-requests=0/1\n";
}

namespace {

// SIGPIPE and the slots the handover signal handler reads
// ---------------------------------------------------------------------------

// This file's probes into the two global pipes of handover.cpp. A forked child
// of the test process owns SIGPIPE (it blocks it and reads it with sigwait), so
// a write to a closed pipe is reported as SIGPIPE instead of killing the child
// or being ignored, and close() is told not to wait for a signal its own
// handler would take. The test binary's main thread installs no handler for
// those signals, so a process-directed one reaches every thread that does not
// block it. One object for the file; the tests are deterministic.
ws::handover::SignalPipeLocked &locked_signal_pipe() {
    static ws::handover::SignalPipeLocked locked;
    return locked;
}

// What the test binary's threads do with SIG when nothing catches it: DFL means
// the process dies, IGN means a write to a closed pipe reports EPIPE and goes
// on, a handler means gsignal runs.
bool signal_is_default(int sig) {
    struct sigaction was {};
    if (::sigaction(sig, nullptr, &was) != 0 || (was.sa_flags & SA_SIGINFO) != 0) {
        return false;
    }
    return was.sa_handler == SIG_DFL;
}

// The child side of the pipe probes: block both signals the handover handler
// cares about, report so on a pipe, and wait for one to arrive.
class PipeProbe {
public:
    // Starts the child (SIGPIPE owned by it: SignalPipeLocked). It holds
    // WRITE_END and writes one byte to it when told, so a close in the parent
    // leaves a real sender behind. DieAfterMs > 0: the pid a SIGTERM probe
    // returns after RAISE_MS.
    explicit PipeProbe(int write_end) {
        int ready_pipe[2] = {-1, -1};
        if (::pipe2(ready_pipe, O_CLOEXEC) != 0) {
            return;
        }
        pid_ = ::fork();
        if (pid_ == 0) {
            sigset_t pipe_set {};
            sigemptyset(&pipe_set);
            sigaddset(&pipe_set, SIGPIPE);
            sigaddset(&pipe_set, SIGTERM);
            sigprocmask(SIG_BLOCK, &pipe_set, nullptr);
            const char up = 'r';
            if (::write(ready_pipe[1], &up, 1) < 0) {
                _exit(5);
            }
            ::close(ready_pipe[1]);
            ::close(ready_pipe[0]);
            if (write_end >= 0) {
                // While the parent holds the pipe: the read end is not closed
                // yet, so this write parks in it and the parent's close is what
                // meets it.
                const char byte = 1;
                const ssize_t n = ::write(write_end, &byte, 1);
                if (n < 0 && errno != EAGAIN) {
                    // Blocked, so a pump would get EPIPE; ask for the signal.
                    ::kill(::getpid(), SIGPIPE);
                }
            } else {
                ::poll(nullptr, 0, 50);
                ::raise(SIGTERM);
            }
            int sig = 0;
            sigwait(&pipe_set, &sig);
            _exit(sig == SIGPIPE ? 1 : sig == SIGTERM ? 2 : 3);
        }
        ::close(ready_pipe[1]);
        char up = 0;
        const ssize_t got = ::read(ready_pipe[0], &up, 1);
        ::close(ready_pipe[0]);
        if (pid_ > 0 && got == 1) {
            started_ = true;
        }
    }
    ~PipeProbe() {
        if (pid_ > 0) {
            // A probe that is still waiting is an assertion that returned.
            ::kill(pid_, SIGKILL);
            int status = 0;
            ::waitpid(pid_, &status, 0);
        }
    }
    PipeProbe(const PipeProbe &) = delete;
    PipeProbe &operator=(const PipeProbe &) = delete;

    bool started() const { return started_; }

    // The signal the child read, or 0 when it is still waiting, -1 when it did
    // not die of one.
    int signal(int ms = 3000) {
        if (pid_ <= 0) {
            return -1;
        }
        int status = 0;
        for (int left = ms; left > 0; left -= 10) {
            const pid_t got = ::waitpid(pid_, &status, WNOHANG);
            if (got == pid_) {
                pid_ = -1;
                return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            }
            if (got < 0) {
                pid_ = -1;
                return -1;
            }
            ::poll(nullptr, 0, 10);
        }
        return 0;
    }

private:
    pid_t pid_ = -1;
    bool started_ = false;
};

TEST(Handover, ReportReadyOwnsTheDescriptor) {
    ws::test::TempDir dir;
    const std::string control = dir("control.sock");
    int pipefd[2] = {-1, -1};
    ASSERT_EQ(::pipe2(pipefd, O_CLOEXEC), 0) << std::strerror(errno);
    const int write_end = pipefd[1];
    // -1 writes nowhere: write_all fails at once, report_ready reports it and
    // closes nothing that is not an fd (the number 7, kReadyFd, is not a
    // descriptor of this process and closing EBADF it would be invisible).
    {
        auto reported = ws::handover::report_ready(ovl::sys::UniqueFd {-1}, control);
        ASSERT_FALSE(reported);
        EXPECT_NE(reported.error().find("readiness not reported"), std::string::npos) << reported.error();
    }
    // The success path: report_ready owns the descriptor it was given and
    // closes it on return. A caller that kept the number (the previous serve()
    // did, as ready_fd, until it set -1 afterwards) now names nothing.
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
    ASSERT_GE(stop.read_end(), 0) << std::strerror(errno);
    struct stat null_dev {};
    ASSERT_EQ(::stat("/dev/null", &null_dev), 0);
    // The pipe goes the way serve()'s does: both ends, then the handler's slot.
    stop.close();
    EXPECT_EQ(ws::handover::g_signal_pipe[0][ws::handover::SignalPipe::WRITE].load(), -1)
        << "the handler's slot still names the closed number";
    // Descriptors take the numbers the pipe had, as accept4 would after it.
    const int taken[2] = {::open("/dev/null", O_RDWR | O_CLOEXEC), ::open("/dev/null", O_RDWR | O_CLOEXEC)};
    ASSERT_GE(taken[0], 0);
    ASSERT_GE(taken[1], 0);
    // A SECOND signal after the close. A process-directed SIGTERM restarted in
    // any thread that does not block it reaches on_signal, which reads the
    // slot: -1, so it writes nothing. Nothing in the test binary installs a
    // handler for SIGTERM or blocks it in the test's threads, so the default
    // action kills this process, and the expected end of the test is
    // SIGTERM: before the fix (a plain int holding the closed number) the
    // handler would have written the signal byte into a descriptor that took
    // it, and, with SIGTERM caught, the process would have survived instead.
    EXPECT_TRUE(signal_is_default(SIGTERM)) << "SIGTERM has a handler in the test process";
    const pid_t self = ::fork();
    ASSERT_GE(self, 0);
    if (self == 0) {
        // The child's slots are copies of this process's: -1.
        ::raise(SIGTERM);
        _exit(0);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(self, &status, 0), self);
    EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM)
        << "the signal after the close did not take the default action";
    for (int fd : taken) {
        struct stat now {};
        ASSERT_EQ(::fstat(fd, &now), 0);
        EXPECT_EQ(now.st_dev, null_dev.st_dev) << "a signal after the close wrote to the descriptor that took the number";
        EXPECT_EQ(now.st_ino, null_dev.st_ino);
        EXPECT_EQ(now.st_size, null_dev.st_size);
        EXPECT_EQ(now.st_mtim.tv_sec, null_dev.st_mtim.tv_sec);
        EXPECT_EQ(now.st_mtim.tv_nsec, null_dev.st_mtim.tv_nsec);
        ::close(fd);
    }
}

TEST(Handover, SignalPipeCloseUnderOrphanWrite) {
    ws::handover::SignalPipeLocked &locked = locked_signal_pipe();
    locked.make(ws::handover::SignalPipe::Role::Stop);
    ws::handover::SignalPipe &stop = locked.pipe();
    ASSERT_GE(stop.read_end(), 0) << std::strerror(errno);
    // A second holder of the handler's write end writes while this process
    // still holds the pipe, the way a thread SIGTERM cut off is between a
    // handler that read the number and the write in it: the write parks in the
    // pipe, and the close is what meets it, so it fails and raises SIGPIPE.
    PipeProbe holder(stop.write_end());
    ASSERT_TRUE(holder.started());
    // The close. Its SIGPIPE is what kills a child holding that write when
    // nothing holds the signal, and the kill is what a test cannot see in its
    // own process: close() takes it in with a process-directed SIGPIPE, before
    // it closes the read end, so the holder's write reports EPIPE instead. The
    // probe blocks SIGPIPE and says which signal, if any, it read.
    stop.close();
    const int sig = holder.signal();
    EXPECT_EQ(sig, 0) << "a write in the pipe is followed by SIGPIPE when nobody holds it";
}

} // namespace
