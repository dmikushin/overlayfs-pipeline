// SPDX-License-Identifier: GPL-2.0-or-later
//
// The control server's request records (daemon.go handle/runRequest: "client
// request started", the finish record, "client request refused"), and the
// whole of them: the C++ server's audit.jsonl for a request sequence is the
// Go daemon's, line for line, after the volatile values are normalized
// (time, pids, ids, refs) and the daemon's own records (start, stop, the
// reaper) are left out — this slice has no start or maintenance, so it writes
// none of those.

#include "core/audit.hpp"
#include "core/control_client.hpp"
#include "core/control_protocol.hpp"
#include "core/control_server.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;

// fork + execve with exactly ENV (program and arguments from WORDS), PATH
// alone unless ENV says more. The child dies with the test.
pid_t run_process(const std::vector<std::string> &words, const std::vector<std::string> &env,
                  const std::vector<std::pair<int, std::string>> &redirect = {}, const std::string &cwd = "") {
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() == 1) {
            ::_exit(1);
        }
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
            ::_exit(127);
        }
        for (const auto &[fd, path] : redirect) {
            const int file = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
            if (file < 0) {
                ::_exit(127);
            }
            ::dup2(file, fd);
            ::close(file);
        }
        std::vector<char *> argv;
        for (const std::string &w : words) {
            argv.push_back(const_cast<char *>(w.c_str()));
        }
        argv.push_back(nullptr);
        std::vector<char *> envp;
        for (const std::string &e : env) {
            envp.push_back(const_cast<char *>(e.c_str()));
        }
        envp.push_back(nullptr);
        ::execve(argv[0], argv.data(), envp.data());
        ::_exit(127);
    }
    return pid;
}

/// Waits for PID, returning its status or -1 when it did not exit in TIME.
int wait_code(pid_t pid, std::chrono::milliseconds time) {
    const auto deadline = std::chrono::steady_clock::now() + time;
    for (;;) {
        int status = 0;
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid) {
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return -1;
        }
        ::usleep(10000);
    }
}

/// SIGTERM, then SIGKILL after a second; reaped here, so no zombie is left.
void stop_process(pid_t pid) {
    if (pid <= 0) {
        return;
    }
    ::kill(pid, SIGTERM);
    if (wait_code(pid, 1000ms) < 0) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
    }
}

// The C++ server under test, as a child process (the test's death takes it).
class ControlServer {
public:
    ControlServer(std::string dir, std::vector<std::string> extra) : dir_(std::move(dir)), extra_(std::move(extra)) {}
    ~ControlServer() { stop(); }
    ControlServer(const ControlServer &) = delete;
    ControlServer &operator=(const ControlServer &) = delete;

    bool start() {
        ::mkdir((dir_ + "/s").c_str(), 0700);
        std::vector<std::string> words{WS_CONTROL, "--control", sock(), "--ready", dir_ + "/ready",
                                       "--request-timeout-seconds", "5", "--max-clients", "4",
                                       "--max-clients-per-uid", "4", "--read-only-clients", "1",
                                       "--cleanup-timeout-seconds", "1"};
        words.insert(words.end(), extra_.begin(), extra_.end());
        pid_ = run_process(words, {std::string("PATH=") + (std::getenv("PATH") ? std::getenv("PATH") : "")});
        if (pid_ < 0) {
            return false;
        }
        for (int i = 0; i < 400; ++i) {
            if (::access((dir_ + "/ready").c_str(), R_OK) == 0) {
                return true;
            }
            if (::waitpid(pid_, nullptr, WNOHANG) == pid_) {
                pid_ = -1;
                return false;
            }
            ::usleep(5000);
        }
        return false;
    }

    void stop() {
        stop_process(pid_);
        pid_ = -1;
    }

    std::string sock() const { return dir_ + "/s/control.sock"; }

private:
    std::string dir_;
    std::vector<std::string> extra_;
    pid_t pid_ = -1;
};

// ---- the Go daemon, built and started as control_client_test.cpp
// CorpusAgainstGoDaemon does it -------------------------------------------

// A testhooks build of ./cmd/workspaced or ./cmd/workspace from WS_REPO, into
// BIN. The build runs in the module and writes its output to LOG.
bool go_build(const std::string &target, const std::string &bin, const std::string &log) {
    std::vector<std::string> env = {"GO111MODULE=on"};
    for (const char *key : {"PATH", "HOME", "GOCACHE", "GOPATH", "GOROOT", "GOPROXY", "GOSUMDB"}) {
        if (const char *value = std::getenv(key); value != nullptr && value[0] != '\0') {
            env.push_back(std::string(key) + "=" + value);
        }
    }
    const pid_t pid = run_process({"/usr/bin/go", "build", "-tags", "testhooks", "-o", bin, target}, env,
                                  {{STDOUT_FILENO, log}, {STDERR_FILENO, log}}, WS_REPO);
    if (wait_code(pid, 300000ms) != 0) {
        ADD_FAILURE() << "go build " << target << " failed:\n" << ws::test::read_file(log);
        return false;
    }
    return true;
}

// One request, sent and answered; the reply's exit and error.
struct Answer {
    bool replied = false;
    int code = -1;
    std::string error;
    std::string request; ///< the daemon's id for the request (the reply's request)
};

Answer ask(const std::string &sock, const std::vector<std::string> &argv, const std::string &dir, const std::string &tag,
           ws::control::Framing framing = ws::control::Framing::Request) {
    // The address goes on the socket, as the program does it: the descriptor
    // handed to the daemon is this process's, whatever fd number it holds
    // here. ws::control::call dials $kControlEnv, so the path is installed for
    // the call and restored after (the test is single-threaded between calls).
    const char *was = std::getenv(std::string(ws::control::kControlEnv).c_str());
    const std::string saved = was != nullptr ? was : "";
    ::setenv(std::string(ws::control::kControlEnv).c_str(), sock.c_str(), 1);
    struct Restore {
        std::string path;
        std::string saved;
        ~Restore() { ::setenv(path.c_str(), saved.c_str(), 1); }
    } restore{std::string(ws::control::kControlEnv), saved};
    const int in = ::open((dir + "/" + tag + "-stdin").c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    const int out = ::open((dir + "/" + tag + "-stdout").c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    const int err = ::open((dir + "/" + tag + "-stderr").c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    ws::control::Call call;
    call.program = ws::control::Program::Workspace;
    call.deadline = std::chrono::milliseconds(20000);
    call.refusal_fd = -1;
    call.framing = framing;
    call.argv = argv;
    call.stdin_fd = in;
    call.stdout_fd = out;
    call.stderr_fd = err;
    const ws::control::Outcome outcome = ws::control::call(call);
    for (int fd : {in, out, err}) {
        ::close(fd);
    }
    return Answer{outcome.replied, outcome.exit_code, outcome.reply.error, outcome.reply.request};
}

// The sequence both daemons are driven with: a served request; one the server
// refuses because an unknown command is not in requestSchemas; a second served
// request; an `up` the schema refuses for its descriptors (this client sends
// exactly stdin, stdout and stderr, and up takes 1 to 4 more); and a request
// whose line is not JSON, refused before any command is read.
struct Step {
    const char *name;
    std::vector<std::string> argv;
    ws::control::Framing framing = ws::control::Framing::Request;
};

std::vector<Step> sequence() {
    return {{"status", {"status"}},
            {"refuse", {"frobnicate"}},
            {"head", {"head"}},
            {"up-descriptors", {"up"}},
            {"malformed", {}, ws::control::Framing::Malformed}};
}

std::vector<std::string> lines_of(const std::string &data) {
    std::vector<std::string> lines;
    std::size_t at = 0;
    while (at < data.size()) {
        std::size_t end = data.find('\n', at);
        if (end == std::string::npos) {
            end = data.size();
        }
        lines.push_back(data.substr(at, end - at));
        at = end + 1;
    }
    return lines;
}

// The Go daemon in DIR: `init` writes the config and `daemon -config` serves.
// Its gate refuses every request until the start attempt has opened it, so the
// test probes with the Go client (`workspace status`); once the probe answered,
// the audit log is cut, so the probe's own records are not compared (the Go
// daemon's start and stop records are then cut too: this server has no start
// or maintenance, so it writes none of them).
class GoDaemon {
public:
    GoDaemon(std::string dir, std::string workspaced, std::string workspace)
        : dir_(std::move(dir)), workspaced_(std::move(workspaced)), workspace_(std::move(workspace)) {}

    // The probe needs its workspace client outside the module (the test's temp
    // directory), which is why GoDaemon does not build it itself.
    void set_workspace(std::string workspace) { workspace_ = std::move(workspace); }

    ~GoDaemon() { stop(); }
    GoDaemon(const GoDaemon &) = delete;
    GoDaemon &operator=(const GoDaemon &) = delete;

    bool start() {
        const std::vector<std::string> init{
            workspaced_, "init", "-config", dir_ + "/config.json", "-root", dir_ + "/root", "-socket",
            dir_ + "/s/plugin.sock", "-state", dir_ + "/state", "-view", dir_ + "/view", "-projects",
            dir_ + "/projects", "-project-path", dir_ + "/src", "-control", sock(), "-log-file",
            dir_ + "/audit.jsonl", "-user-quota", "off", "-min-free-bytes", "0", "-request-timeout", "5",
            "-cleanup-timeout", "1", "-readonly-plugin-timeout", "5", "-reap-interval", "3600",
            "-maintenance-interval", "3600", "-maintenance-min-interval", "3600", "-max-clients", "4",
            "-max-clients-per-uid", "4", "-read-only-clients", "1"};
        if (wait_code(run_process(init, child_env(), {{STDOUT_FILENO, dir_ + "/init.log"},
                                                      {STDERR_FILENO, dir_ + "/init.log"}}),
                      60000ms) != 0) {
            ADD_FAILURE() << "workspaced init:\n" << ws::test::read_file(dir_ + "/init.log");
            return false;
        }
        ::mkdir((dir_ + "/src").c_str(), 0700);
        ::mkdir((dir_ + "/src/alpha").c_str(), 0700);
        pid_ = run_process({workspaced_, "daemon", "-config", dir_ + "/config.json"}, child_env(),
                           {{STDOUT_FILENO, dir_ + "/daemon.log"}, {STDERR_FILENO, dir_ + "/daemon.log"}});
        if (pid_ < 0) {
            return false;
        }
        // The gate opens only after the start attempt has run, and each probe
        // is a request the daemon must also finish inside that attempt. A
        // probe every 10 ms gave the attempt 3000 requests and it timed out
        // 30 s in ("start attempt timed out"), so the probe is spaced out: the
        // start completes in a few seconds on an idle machine.
        for (int i = 0; i < 240; ++i) {
            if (::waitpid(pid_, nullptr, WNOHANG) == pid_) {
                pid_ = -1;
                ADD_FAILURE() << "the go daemon exited:\n" << ws::test::read_file(dir_ + "/daemon.log");
                return false;
            }
            if (::access(sock().c_str(), R_OK) == 0 &&
                wait_code(run_process({workspace_, "status"}, child_env(),
                                      {{STDOUT_FILENO, dir_ + "/probe.out"}, {STDERR_FILENO, dir_ + "/probe.out"}}),
                          30000ms) == 0) {
                // The probe's own records go to the audit log and the argv file
                // through the daemon's bounded writer: wait for them to land, so
                // the first request this test sends meets a daemon that has
                // finished starting. The probe is not one request (the start
                // gate refuses or holds it until the attempt ends, so the
                // client retries), so a fixed line count is not the end of its
                // records: the wait is for both files to stand still for a
                // stretch longer than the writer's wake-up, and the mark is
                // taken after it, so none of the probe's records is compared.
                auto sizes = [this]() {
                    std::error_code ec;
                    const auto a = std::filesystem::file_size(dir_ + "/audit.jsonl", ec);
                    const auto v = std::filesystem::file_size(dir_ + "/audit-argv.jsonl", ec);
                    return std::pair<std::uintmax_t, std::uintmax_t>{ec ? 0 : a, ec ? 0 : v};
                };
                std::pair<std::uintmax_t, std::uintmax_t> quiet = sizes();
                int steady = 0;
                for (int k = 0; k < 500 && steady < 50; ++k) {
                    ::usleep(10000);
                    const auto now_sizes = sizes();
                    steady = now_sizes == quiet ? steady + 1 : 0;
                    quiet = now_sizes;
                }
                ::usleep(200000);
                skip_audit = std::filesystem::file_size(dir_ + "/audit.jsonl");
                skip_argv = std::filesystem::file_size(dir_ + "/audit-argv.jsonl");
                ready_ = true;
                return true;
            }
            ::usleep(250000);
        }
        ADD_FAILURE() << "the go daemon did not serve:\n" << ws::test::read_file(dir_ + "/daemon.log");
        return false;
    }

    void stop() {
        stop_process(pid_);
        pid_ = -1;
    }

    std::string sock() const { return dir_ + "/s/control.sock"; }

    /// Bytes of each audit file that belong to the daemon before its gate
    /// opened (the probe's records, the start records); a comparison reads the
    /// file from here.
    bool ready() const { return ready_; }
    /// Bytes of each audit file that belong to the daemon before the test's
    /// first request (its start probe's records): a comparison reads from here.
    std::size_t audit_mark() const { return skip_audit; }
    std::size_t argv_mark() const { return skip_argv; }

private:
    std::vector<std::string> child_env() const {
        return {std::string("PATH=") + (std::getenv("PATH") ? std::getenv("PATH") : ""),
                "HOME=" + std::string(std::getenv("HOME") ? std::getenv("HOME") : ""),
                std::string(ws::control::kControlEnv) + "=" + sock()};
    }

    std::string dir_;
    std::string workspaced_;
    std::string workspace_;
    pid_t pid_ = -1;
    bool ready_ = false;
    std::size_t skip_audit = 0;
    std::size_t skip_argv = 0;
};

// ---- normalization ------------------------------------------------------
// The same rule the audit corpus uses (format_corpus_test.go corpusAuditLog,
// replaceVolatileKeys): the value of a keys the writer fills from the clock,
// the pid or newID becomes a placeholder; every other byte stays. request,
// invocation, ref, child, peer_pid, daemon_pid, and the time of a request's
// records are those values.

bool clock_value(std::string_view value) {
    // "YYYY-MM-DDTHH:MM:SS(.fraction)?(Z|+HH:MM|-HH:MM)"
    if (value.size() < 21 || value.front() != '"' || value.back() != '"') {
        return false;
    }
    const std::string_view body = value.substr(1, value.size() - 2);
    const std::size_t t = body.find('T');
    if (t != 10) {
        return false;
    }
    for (std::size_t i = 0; i < body.size(); ++i) {
        if (i == 4 || i == 7) {
            if (body[i] != '-') {
                return false;
            }
        } else if (i == 10) {
            if (body[i] != 'T') {
                return false;
            }
        } else if (i == 13 || i == 16) {
            if (body[i] != ':') {
                return false;
            }
        } else if (body[i] < '0' || body[i] > '9') {
            // a fraction dot, a zone sign, a colon or Z
            if (body[i] != '.' && body[i] != '+' && body[i] != '-' && body[i] != ':' && body[i] != 'Z') {
                return false;
            }
        }
    }
    return true;
}

bool hex_id(std::string_view value) {
    if (value.size() != 14 || value.front() != '"' || value.back() != '"') {
        return false;
    }
    for (std::size_t i = 1; i < 13; ++i) {
        const char c = value[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

bool json_int(std::string_view value) {
    if (value.empty()) {
        return false;
    }
    for (std::size_t i = value[0] == '-' ? 1 : 0; i < value.size(); ++i) {
        if (value[i] < '0' || value[i] > '9') {
            return false;
        }
    }
    return value.size() > (value[0] == '-' ? 1u : 0u);
}

std::string normalize_audit(const std::string &data) {
    static const std::vector<std::pair<std::string, std::string>> keys = {
        {"time", "clock"},       {"pid", "pid"},      {"invocation", "short_id"},
        {"request", "short_id"}, {"ref", "short_id"}, {"child", "pid"},
        {"peer_pid", "pid"},     {"daemon_pid", "pid"}};
    std::string out;
    out.reserve(data.size());
    for (std::size_t i = 0; i < data.size();) {
        if (data[i] != '"') {
            out.push_back(data[i]);
            ++i;
            continue;
        }
        std::size_t j = i + 1;
        while (j < data.size() && data[j] != '"') {
            j += data[j] == '\\' ? 2 : 1;
        }
        if (j >= data.size()) {
            out.append(data, i);
            break;
        }
        const std::string key = data.substr(i + 1, j - i - 1);
        std::size_t k = j + 1;
        if (k >= data.size() || data[k] != ':') {
            out.append(data, i, j - i + 1);
            i = j + 1;
            continue;
        }
        ++k;
        std::string kind;
        for (const auto &[name, how] : keys) {
            if (name == key) {
                kind = how;
            }
        }
        if (kind.empty() || k >= data.size()) {
            out.append(data, i, j - i + 1);
            i = j + 1;
            continue;
        }
        std::size_t vend = k;
        if (data[k] == '"') {
            vend = k + 1;
            while (vend < data.size() && data[vend] != '"') {
                vend += data[vend] == '\\' ? 2 : 1;
            }
            vend = std::min(vend + 1, data.size());
        } else {
            while (vend < data.size() && data[vend] != ',' && data[vend] != '}') {
                ++vend;
            }
        }
        const std::string_view value(data.data() + k, vend - k);
        std::string repl;
        if (kind == "clock" && clock_value(value)) {
            repl = "\"<volatile:clock>\"";
        } else if (kind == "pid" && json_int(value)) {
            repl = "<volatile:pid>";
        } else if (kind == "short_id" && hex_id(value)) {
            repl = "\"<volatile:short_id>\"";
        }
        if (repl.empty()) {
            out.append(data, i, j - i + 1);
            i = j + 1;
            continue;
        }
        out.append(data, i, k - i);
        out += repl;
        i = vend;
    }
    return out;
}

// The daemon's records about requests, normalized, one per line.
std::vector<std::string> request_lines(const std::string &audit) {
    std::vector<std::string> out;
    for (const std::string &line : lines_of(audit)) {
        if (line.find("\"msg\":\"client request") != std::string::npos) {
            out.push_back(normalize_audit(line));
        }
    }
    return out;
}

// DATA from byte FROM on (a file's part written after a mark).
std::string tail_from(const std::string &data, std::size_t from) {
    return from < data.size() ? data.substr(from) : std::string();
}

// ---- tests --------------------------------------------------------------

struct ShapeRecord {
    std::string level;
    std::string msg;
    std::vector<std::pair<std::string, std::string>> fields;
};

// A field value as the recorder's line quoted it: a JSON string back to its
// text; a list "[\"a\",\"b\"]" to "[a,b]"; anything else as it is.
std::string decode_token(const std::string &token) {
    auto unquote = [](const std::string &quoted) {
        if (quoted.size() < 2 || quoted.front() != '"' || quoted.back() != '"') {
            return quoted;
        }
        std::string out;
        for (std::size_t i = 1; i + 1 < quoted.size(); ++i) {
            if (quoted[i] == '\\' && i + 2 < quoted.size()) {
                ++i;
                out.push_back(quoted[i] == 'n' ? '\n' : quoted[i]);
                continue;
            }
            out.push_back(quoted[i]);
        }
        return out;
    };
    if (token.size() >= 3 && token.front() == '[' && token.back() == ']') {
        std::string out = "[";
        std::size_t at = 1;
        bool first = true;
        while (at + 1 < token.size()) {
            while (at + 1 < token.size() && (token[at] == ',' || token[at] == ' ')) {
                ++at;
            }
            if (at + 1 >= token.size()) {
                break;
            }
            std::size_t end = at + 1;
            while (end + 1 < token.size() && token[end] != ',') {
                end += token[end] == '\\' ? 2 : 1;
            }
            if (!first) {
                out.push_back(',');
            }
            first = false;
            out += unquote(token.substr(at, end - at));
            at = end;
        }
        return out + "]";
    }
    return unquote(token);
}

// The record-file hook's lines (ServerOptions::request_audit_record):
// "<level> <msg> key=value ...", one record per line.
std::vector<ShapeRecord> shapes_of(const std::string &data) {
    std::vector<ShapeRecord> out;
    for (const std::string &line : lines_of(data)) {
        ShapeRecord record;
        std::size_t at = line.find(' ');
        record.level = line.substr(0, at);
        ++at;
        const std::size_t tab = line.find('\t');
        record.msg = line.substr(record.level.size() + 1, tab == std::string::npos ? std::string::npos
                                                                                    : tab - record.level.size() - 1);
        at = tab == std::string::npos ? line.size() : tab + 1;
        while (at < line.size() && line[at] == ' ') {
            ++at;
        }
        while (at < line.size()) {
            // A field is key=<token> and fields are separated by one space. A
            // token is a JSON string, a [JSON string,...], or a bare word; each
            // is read whole, whatever spaces or '=' it holds.
            const std::size_t eq = line.find('=', at);
            const std::string key = line.substr(at, eq - at);
            at = eq + 1;
            std::size_t end = at;
            if (at < line.size() && line[at] == '"') {
                end = at + 1;
                while (end < line.size() && line[end] != '"') {
                    end += line[end] == '\\' ? 2 : 1;
                }
                end = std::min(end + 1, line.size());
            } else if (at < line.size() && line[at] == '[') {
                end = at + 1;
                while (end < line.size() && line[end] != ']') {
                    if (line[end] == '"') {
                        ++end;
                        while (end < line.size() && line[end] != '"') {
                            end += line[end] == '\\' ? 2 : 1;
                        }
                    }
                    ++end;
                }
                end = std::min(end + 1, line.size());
            } else {
                end = line.find(' ', at);
                if (end == std::string::npos) {
                    end = line.size();
                }
            }
            record.fields.emplace_back(key, decode_token(line.substr(at, end - at)));
            at = std::min(end + 1, line.size());
        }
        out.push_back(std::move(record));
    }
    return out;
}

// A served request writes "client request started" (INFO, with the child) and
// then "client request finished" (INFO, with exit and supervisor_signal); a
// refused one writes a single "client request refused" (WARN, with exit and
// error). Every record carries the daemon's With attributes, in their order:
// peer_uid, peer_pid, peer_cmdline, request, daemon_pid (daemon.go:1073).
TEST(ControlAudit, StartedFinishedAndRefusedCarryTheDaemonsAttributes) {
    ws::test::TempDir dir;
    ControlServer server(dir.path(), {"--request-audit-record", dir("request-records")});
    ASSERT_TRUE(server.start());
    const Answer served = ask(server.sock(), {"status"}, dir.path(), "a");
    const Answer refused = ask(server.sock(), {"frobnicate"}, dir.path(), "b");
    server.stop();

    EXPECT_TRUE(served.replied) << served.error;
    EXPECT_EQ(served.code, 0);
    EXPECT_TRUE(refused.replied) << refused.error;
    EXPECT_EQ(refused.code, 2);

    const std::vector<ShapeRecord> records = shapes_of(ws::test::read_file(dir("request-records")));
    ASSERT_EQ(records.size(), 3u) << ws::test::read_file(dir("request-records"));
    EXPECT_EQ(records[0].level, "INFO");
    EXPECT_EQ(records[0].msg, "client request started");
    EXPECT_EQ(records[1].level, "INFO");
    EXPECT_EQ(records[1].msg, "client request finished");
    EXPECT_EQ(records[2].level, "WARN");
    EXPECT_EQ(records[2].msg, "client request refused");

    const std::vector<std::string> carrier{"peer_uid", "peer_pid", "peer_cmdline", "request", "daemon_pid"};
    for (const ShapeRecord &record : records) {
        ASSERT_GE(record.fields.size(), carrier.size()) << record.msg;
        for (std::size_t i = 0; i < carrier.size(); ++i) {
            EXPECT_EQ(record.fields[i].first, carrier[i]) << record.msg << " field " << i;
        }
        EXPECT_EQ(record.fields[carrier.size()].first, "argv") << record.msg;
    }
    EXPECT_EQ(records[0].fields[carrier.size()].second, "[status]");
    EXPECT_EQ(records[0].fields.back().first, "child");
    EXPECT_EQ(records[1].fields[carrier.size()].second, "[status]");
    EXPECT_EQ(records[1].fields[carrier.size() + 1].first, "exit");
    EXPECT_EQ(records[1].fields[carrier.size() + 1].second, "0");
    EXPECT_EQ(records[1].fields.back().first, "supervisor_signal");
    EXPECT_EQ(records[2].fields[carrier.size()].second, "[frobnicate]");
    ASSERT_EQ(records[2].fields.size(), carrier.size() + 3);
    EXPECT_EQ(records[2].fields[carrier.size() + 1].first, "exit");
    EXPECT_EQ(records[2].fields[carrier.size() + 1].second, "2");
    EXPECT_EQ(records[2].fields[carrier.size() + 2].first, "error");
}

// The C++ server's audit.jsonl for a request sequence is the Go daemon's,
// line for line, once the volatile values are normalized. The sequence is a
// served request; one the schema refuses; a second served request; a
// descriptor refusal and a malformed line, both recorded as any refusal is;
// both daemons are driven by the same client (this program's workspace client)
// with the same descriptors, and both write their audit log and their argv
// file.
TEST(ControlAudit, TheCppServersAuditLogIsTheGoDaemons) {
    ws::test::TempDir dir;
    const std::string go_src = dir.path();
    const std::string workspaced = go_src + "/workspaced";
    const std::string workspace = go_src + "/workspace";
    ASSERT_TRUE(go_build("./cmd/workspaced", workspaced, go_src + "/go-build-daemon.log"));
    ASSERT_TRUE(go_build("./cmd/workspace", workspace, go_src + "/go-build-client.log"));

    const std::string go_root = go_src + "/go";
    const std::string cpp_root = go_src + "/cpp";
    ::mkdir(go_root.c_str(), 0700);
    ::mkdir(cpp_root.c_str(), 0700);
    ::mkdir((cpp_root + "/s").c_str(), 0700);

    GoDaemon go(go_root, workspaced, workspace);
    ASSERT_TRUE(go.start());

    // No fixed --request-id here: each request must have its own id, as the
    // daemon gives it, or the requests' records share one id.
    ControlServer cpp(cpp_root, {"--log-file", cpp_root + "/audit.jsonl", "--state-dir", cpp_root + "/state"});
    ASSERT_TRUE(cpp.start());

    // The ids the steps' requests got, one per daemon: a step's records are
    // its own request's, wherever in the file they landed (the daemon's start
    // probe can still append a record after the mark).
    std::set<std::string> go_requests;
    std::set<std::string> cpp_requests;
    for (const Step &step : sequence()) {
        const Answer go_answer = ask(go.sock(), step.argv, go_root, step.name, step.framing);
        const Answer cpp_answer = ask(cpp.sock(), step.argv, cpp_root, step.name, step.framing);
        EXPECT_TRUE(go_answer.replied) << step.name;
        EXPECT_TRUE(cpp_answer.replied) << step.name;
        EXPECT_EQ(cpp_answer.code, go_answer.code) << step.name;
        EXPECT_EQ(cpp_answer.error, go_answer.error) << step.name;
        go_requests.insert(go_answer.request);
        cpp_requests.insert(cpp_answer.request);
    }
    // Both stop before their logs are read: the records are then all appended.
    go.stop();
    cpp.stop();

    const std::string go_audit = ws::test::read_file(go_root + "/audit.jsonl");
    const std::string cpp_audit = ws::test::read_file(cpp_root + "/audit.jsonl");
    // From the marks: the daemon's start probe's records, written before the
    // test's first request, are not compared.
    const std::vector<std::string> go_lines = request_lines(tail_from(go_audit, go.audit_mark()));
    const std::vector<std::string> cpp_lines = request_lines(cpp_audit);
    // Two served requests (started and finished each) and three refusals.
    EXPECT_EQ(go_lines.size(), 7u) << go_audit;
    ASSERT_EQ(cpp_lines.size(), go_lines.size()) << "cpp:\n" << cpp_audit << "\ngo:\n" << go_audit;
    for (std::size_t i = 0; i < go_lines.size(); ++i) {
        EXPECT_EQ(cpp_lines[i], go_lines[i]) << "record " << i;
    }

    // A record's field, as the line the comparison used carries it.
    auto field_of = [](const std::string &line, const std::string &key) {
        const std::string head = "\"" + key + "\":\"";
        const std::size_t at = line.find(head);
        if (at == std::string::npos) {
            return std::string();
        }
        const std::size_t begin = at + head.size();
        return line.substr(begin, line.find('"', begin) - begin);
    };

    // The command lines: the same refs, the same keys and the same arguments
    // (each daemon's own ids normalized), from the marks as the records above.
    auto argv_lines = [](const std::string &data, bool normalize) {
        std::vector<std::string> out;
        for (const std::string &line : lines_of(data)) {
            out.push_back(normalize ? normalize_audit(line) : line);
        }
        return out;
    };
    const std::string go_argv_raw =
        tail_from(ws::test::read_file(go_root + "/audit-argv.jsonl"), go.argv_mark());
    const std::string cpp_argv_raw = ws::test::read_file(cpp_root + "/audit-argv.jsonl");
    const std::vector<std::string> go_argv_raw_lines = argv_lines(go_argv_raw, false);
    const std::vector<std::string> cpp_argv_raw_lines = argv_lines(cpp_argv_raw, false);
    const std::vector<std::string> go_argv = argv_lines(go_argv_raw, true);
    const std::vector<std::string> cpp_argv = argv_lines(cpp_argv_raw, true);

    // Every line names the writer's invocation and not the request it is
    // about: Go's requestID, which a daemon takes from its own invocation
    // (ops.go setupLogging). A served request's id differs from the invocation,
    // so the two are told apart on the RAW first record (normalized, both are
    // the short_id placeholder and the comparison above could not see it).
    auto first_request_line = [](const std::string &data) {
        for (const std::string &line : lines_of(data)) {
            if (line.find("\"msg\":\"client request") != std::string::npos) {
                return line;
            }
        }
        return std::string();
    };
    const std::string go_first = first_request_line(tail_from(go_audit, go.audit_mark()));
    const std::string cpp_first = first_request_line(cpp_audit);
    ASSERT_FALSE(go_first.empty());
    ASSERT_FALSE(cpp_first.empty());
    for (const std::string *line : {&go_first, &cpp_first}) {
        const std::string invocation = field_of(*line, "invocation");
        ASSERT_FALSE(invocation.empty()) << *line;
        ASSERT_NE(field_of(*line, "request"), invocation) << "the served request shares the invocation's id: " << *line;
    }
    // The raw file is what this reads: normalization would turn both ids into
    // the same placeholder and the comparison could not fail.
    for (const std::vector<std::string> *raw : {&go_argv_raw_lines, &cpp_argv_raw_lines}) {
        const std::vector<std::string> &lines = *raw;
        ASSERT_FALSE(lines.empty());
        const std::string expected =
            field_of(raw == &go_argv_raw_lines ? go_first : cpp_first, "invocation");
        for (const std::string &line : lines) {
            EXPECT_EQ(field_of(line, "request"), expected) << "argv line names another id:\n" << line;
        }
    }

    // Every ref a record names reaches a line of its daemon's argv file: the
    // file line and the record's group are ONE redaction, so they carry one
    // ref. Go redacts req.Argv once per request; a server that writes the
    // file line under one ref and the group under another (the malformed
    // line's null argv did) leaves a ref that names no line, and
    // `logs -full-argv` cannot find the record's line. Counted per ref, so a
    // server that also wrote the same line twice under the group's ref is
    // seen below as a second line.
    auto refs_in_group = [](const std::string &line, const std::string &key, std::set<std::string> &out) {
        for (std::size_t at = line.find(",\"" + key + "\":{"); at != std::string::npos;
             at = line.find(",\"" + key + "\":{", at + 1)) {
            const std::size_t end = line.find('}', at);
            if (end == std::string::npos) {
                return;
            }
            const std::size_t rf = line.find("\"ref\":\"", at);
            if (rf == std::string::npos || rf > end) {
                return;
            }
            const std::size_t begin = rf + 8;
            out.insert(line.substr(begin, line.find('"', begin) - begin));
        }
    };
    // The refs a daemon's request records name, joined against its argv
    // file: every ref in a record has exactly one line, and every line's ref
    // is in a record.
    auto joined = [&](const std::string &audit, const std::string &argv_raw, const std::set<std::string> &requests,
                      const char *who) {
        std::set<std::string> refs;
        for (const std::string &line : lines_of(audit)) {
            if (line.find("\"msg\":\"client request") != std::string::npos &&
                requests.contains(field_of(line, "request"))) {
                refs_in_group(line, "argv", refs);
                refs_in_group(line, "peer_cmdline", refs);
            }
        }
        std::map<std::string, int> filed;
        for (const std::string &line : lines_of(argv_raw)) {
            const std::string ref = field_of(line, "ref");
            if (ref.empty()) {
                ADD_FAILURE() << who << " argv line has no ref:\n" << line;
                continue;
            }
            ++filed[ref];
        }
        for (const std::string &ref : refs) {
            EXPECT_GE(filed[ref], 1) << who << ": ref " << ref << " is in a record but no argv line";
        }
        // One line per redaction: a ref filed twice is a line written twice.
        for (const auto &[ref, n] : filed) {
            EXPECT_EQ(n, 1) << who << ": ref " << ref << " filed " << n << " times";
            EXPECT_TRUE(refs.contains(ref)) << who << ": argv line " << ref << " is in no record";
        }
        return filed;
    };
    const std::map<std::string, int> go_filed = joined(go_audit, go_argv_raw, go_requests, "go");
    const std::map<std::string, int> cpp_filed = joined(cpp_audit, cpp_argv_raw, cpp_requests, "cpp");
    // 5 requests: one peer_cmdline redaction each, and one argv redaction
    // each (the malformed line's is the null word list, written to the file
    // by the server rather than by record()).
    EXPECT_EQ(go_filed.size(), 10u) << "go refs: " << go_filed.size() << "\n" << go_argv_raw;
    EXPECT_EQ(cpp_filed.size(), go_filed.size()) << "cpp refs: " << cpp_filed.size() << "\n" << cpp_argv_raw;

    // The argv file holds the same records (the same keys, arguments and
    // normalized values), but the two writers interleave when a record's line
    // is appended (Go appends after the audit record of the request; C++
    // appends its batch), which is not part of what either file means: a ref
    // joins an audit record to its line. So both are compared as sets, and
    // the audit log above is the ordered comparison. A line written twice is
    // NOT forgiven: the per-ref counts above see it, as Go writes one line
    // per redaction.
    std::multiset<std::string> cpp_set(cpp_argv.begin(), cpp_argv.end());
    std::multiset<std::string> go_set(go_argv.begin(), go_argv.end());
    EXPECT_EQ(cpp_set.size(), go_set.size()) << "cpp:\n" << ws::test::read_file(cpp_root + "/audit-argv.jsonl")
                                             << "\ngo:\n" << ws::test::read_file(go_root + "/audit-argv.jsonl");
    for (const std::string &line : go_set) {
        EXPECT_TRUE(cpp_set.contains(line)) << "missing from cpp:\n" << line;
    }
    {
        std::multiset<std::string> extra = cpp_set;
        for (const std::string &line : go_set) {
            const auto found = extra.find(line);
            if (found != extra.end()) {
                extra.erase(found);
            }
        }
        EXPECT_TRUE(extra.empty()) << "only in cpp:\n" << (extra.empty() ? "" : *extra.begin());
    }
}
} // namespace
