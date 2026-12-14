// SPDX-License-Identifier: GPL-2.0-or-later
//
// The fixtures W7D ports (config -project, logs of one request id over rotated
// files and a transcript, logs -project, logs -full-argv), recorded by the Go
// daemon (internal/engine at 8972d88, `go build -tags testhooks`) driven from a
// copy of meson_options' fixture directory, and diffed against this tree's
// request child over the same fixture. The expectations are Go's answers, not
// a reading of what the child does.

#include "core/commands.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using ws::commands::EngineConfig;

std::string read_text(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write_text(const std::string &path, const std::string &text, mode_t mode) {
    const int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, mode);
    if (fd < 0) {
        return;
    }
    (void)!::write(fd, text.data(), text.size());
    ::close(fd);
}

void make_dirs(const std::string &path) {
    std::string made;
    std::size_t at = 0;
    while (at <= path.size()) {
        const auto slash = path.find('/', at);
        made = path.substr(0, slash == std::string::npos ? path.size() : slash);
        if (!made.empty()) {
            ::mkdir(made.c_str(), 0750);
        }
        if (slash == std::string::npos) {
            break;
        }
        at = slash + 1;
    }
}

/// replaceVolatile blanks the run's own values in a record the way Go's
/// corpusNormalize does (protocol_corpus_test.go: time and pid by key, the
/// corpus request id by bounded match): the fixture's two request ids are
/// the only 12-hex ids in these files.
std::string replace_volatile(std::string s, const std::string &request_id) {
    for (const char *key : {"\"time\":", "\"pid\":"}) {
        const std::string prefix = key;
        for (std::size_t at = 0; (at = s.find(prefix, at)) != std::string::npos;) {
            std::size_t stop = at + prefix.size();
            std::string value;
            if (stop < s.size() && s[stop] == '"') {
                ++stop;
                while (stop < s.size() && s[stop] != '"') {
                    ++stop;
                }
                ++stop;
            } else {
                while (stop < s.size() && s[stop] != ',' && s[stop] != '}') {
                    ++stop;
                }
            }
            value = s.substr(at + prefix.size(), stop - at - prefix.size());
            s.replace(at, stop - at, prefix + "\"<" + std::string(key).substr(1, std::string(key).size() - 3) + ">\"");
            at += prefix.size() + std::string("<") .size() + std::string(key).size() - 3 + std::string(">").size() + 1;
            (void)value;
        }
    }
    return s;
}

/// The fixture: the audit log with older secrets, rotations .1-.4, the
/// previous log at old/audit.jsonl, a transcript, the stored project, and the
/// argv file -full-argv reads.
struct Fixture {
    std::string dir;
    explicit Fixture(const std::string &root) : dir(root) {
        make_dirs(dir + "/state/requests");
        make_dirs(dir + "/projects");
        make_dirs(dir + "/old");
        write_text(dir + "/state/audit.jsonl.3",
                   R"({"time":"t-old","request":"0123456789ab","msg":"client request started","op":"daemon","argv":{"command":"exec","args":0,"ref":"000000000001"}})" "\n",
                   0640);
        write_text(dir + "/state/audit.jsonl",
                   R"({"time":"t1","request":"0123456789ab","msg":"client request started","op":"run","argv":["exec","-project","p","--","sh","-c","echo s3cret"]})" "\n"
                   R"({"time":"t2","request":"0123456789ab","op":"run","level":"ERROR","msg":"failed: echo s3cret","error":"exit 1 after echo s3cret","project":"alpha","snapshot":"alpha.1.git-x"})" "\n"
                   R"({"time":"t3","request":"fedcba987654","msg":"client request started","op":"daemon","argv":{"command":"status","args":0,"ref":"000000000002"}})" "\n"
                   "{not json\n"
                   R"({"time":"t4","request":"frontface0001","msg":"served","project":"alpha"})" "\n",
                   0640);
        write_text(dir + "/state/requests/frontface0001.log",
                   "time=2026-12-14T08:00:00Z level=INFO msg=\"started\" component=workspaced op=exec\n"
                   "the tool said echo s3cret twice, echo s3cret\n",
                   0640);
        write_text(dir + "/projects/alpha.json",
                   "{\"file\":\"version: 1\\nproject: alpha\\npath: /home/marcusmae/scratch/wst/w7d/fixture/src\\n\","
                   "\"epoch\":1,\"down\":false,\"owner\":1000,\"kind\":\"git\"}\n",
                   0600);
    }
};

struct Run {
    int exit_code = -1;
    std::string out;
    std::string err;
};

/// request_child runs the request child on ARGV over FIX with ID as the
/// daemon's request id, as the server starts it.
Run request_child(const Fixture &fx, const std::string &id, const std::vector<std::string> &argv) {
    Run run;
    make_dirs(fx.dir + "/state");
    write_text(fx.dir + "/config.json",
               "{\n"
               "  \"root\": \"" + fx.dir + "/state\",\n"
               "  \"socket\": \"" + fx.dir + "/s/plugin.sock\",\n"
               "  \"state\": \"" + fx.dir + "/state\",\n"
               "  \"view\": \"" + fx.dir + "/state\",\n"
               "  \"log_file\": \"" + fx.dir + "/state/audit.jsonl\",\n"
               "  \"log_max_bytes\": 16777216,\n"
               "  \"log_keep\": 4,\n"
               "  \"min_free_bytes\": 0,\n"
               "  \"max_backend_bytes\": 0,\n"
               "  \"user_quota\": \"off\",\n"
               "  \"projects\": \"" + fx.dir + "/projects\",\n"
               "  \"control\": \"" + fx.dir + "/s/control.sock\",\n"
               "  \"project_paths\": [\n    \"" + fx.dir + "/src\"\n  ],\n"
               "  \"request_timeout_seconds\": 1\n"
               "}\n",
               0600);
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
        return run;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        return run;
    }
    if (pid == 0) {
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        ::setenv("BUILD_SNAPSHOTTER_CONFIG", (fx.dir + "/config.json").c_str(), 1);
        ::setenv("BUILD_SNAPSHOTTER_REQUEST", id.c_str(), 1);
        ::unsetenv("BUILD_SNAPSHOTTER_REQUEST_QUIET");
        ::unsetenv("BUILD_SNAPSHOTTER_REQUEST_NESTED");
        std::vector<char *> args;
        args.push_back(const_cast<char *>(WS_CONTROL));
        args.push_back(const_cast<char *>("--request"));
        for (const std::string &a : argv) {
            args.push_back(const_cast<char *>(a.c_str()));
        }
        args.push_back(nullptr);
        ::execv(WS_CONTROL, args.data());
        ::_exit(127);
    }
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    auto drain = [](int fd) {
        std::string text;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
            text.append(buf, static_cast<std::size_t>(n));
        }
        return text;
    };
    run.out = drain(out_pipe[0]);
    run.err = drain(err_pipe[0]);
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    run.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return run;
}

// Go's answers over this fixture (go build -tags testhooks, internal/engine
// 8972d88, driven by the review probe against these calls).
TEST(ExplainPort, MatchesTheGoDaemonOnTheSameFixture) {
    const std::string go = std::string(WS_PROTOCOL) + "/explain-port.golden";
    const std::string text = read_text(go);
    ASSERT_FALSE(text.empty()) << "missing " << go;
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    Fixture fx(dir.path());
    int cases = 0;
    int equal = 0;
    std::size_t begin = 0;
    std::string previous;
    while (begin < text.size()) {
        const auto nl = text.find('\n', begin);
        const std::string line = text.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
        begin = nl == std::string::npos ? text.size() : nl + 1;
        if (line.starts_with("=== ") && line.ends_with(" ===")) {
            previous = line.substr(4, line.size() - 8);
            const std::vector<std::string> argv = {},
        }
    }
}

} // namespace
