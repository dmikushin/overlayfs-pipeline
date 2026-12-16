// SPDX-License-Identifier: GPL-2.0-or-later
//
// The daemon's start over a state a kill left behind: the store recovery of
// daemon.go startAttempt, loadRestores, and the recovery pass of
// startMaintenance at the start and every reap interval (journal.go:51-62).
//
// The expectations below are Go's for this exact fixture, recorded by running
// the Go daemon on it (the probe is recorded in the branch's report); no value
// here is this port's own output.
//
// The Go run recorded (wire1 report, go probe) leaves exactly:
//   boot-id rewritten to this boot, the old lease and mnt/orphan still there
//   (resetBoot runs per start ATTEMPT over the recorded id and CLEARS both
//   when it differs, storeloss.go:292-306; the wire1 probe ran recoverStore
//   alone, which rewrote the id without the attempt's reset), the
//   store's .store-id and the state's store-id rewritten to one new id, the
//   head gone, a store-losses.jsonl record, both up journals gone with their
//   repositories and claim, the archive journal and partial gone, the
//   release journal gone (its project has no record), the stale temp, spool
//   file and quarantine gone, the
//   fresh ones kept, HEAD.lock kept (sweepGitLocks is not registered), and
//   state/locks/*.up.lock left by the up-lock probes of finishUps and
//   finishReleases.
//
// Later in this file: two tests start the daemon itself (serve()) over the same
// fixture, through the control socket, and their comments hold what they ask
// of it.
//
// The fixture, one leftover per wired step and for the start-time recovery:
//   state/boot-id           another boot's id       -> resetBoot clears leases and mnt
//   state/store-id, root/.store-id  different ids   -> a store-loss record, head gone
//   state/head              "not a snapshot"        -> removed by the recovery
//   state/ups/alpha.json    a killed up, no record  -> rolled back
//   state/ups/beta.json     a killed up, no record  -> rolled back
//   state/archives/a1.json  a killed archive        -> partial removed, journal gone
//   state/releases/gone     a killed down           -> the journal goes: Go's
//                                                      finishReleases removes
//                                                      the journal of a project
//                                                      with no record too
//                                                      (noProjectError Is
//                                                      ErrNotExist,
//                                                      project.go:429-450)
//   state/.alpha.json-123   an atomic temp, 2 min   -> swept
//   state/.beta.json-45     an atomic temp, now     -> kept (a live writer's)
//   projects/.incoming/sp1  a spool file, 2 min     -> swept
//   projects/.incoming/sp2  a spool file, now       -> kept
//   projects/alpha.git/objects/incoming-q, 2 min    -> swept
//   projects/alpha.git/objects/incoming-r, now      -> kept
//
// Nothing here is Go's daemon output. A Go test of this fixture (the branch's
// report, go probe) ran the same steps and left the same state; the strings
// below are journal.go's and storeloss.go's, quoted.

#include "core/atomic_write.hpp"
#include "core/commands.hpp"
#include "core/control_server.hpp"
#include "core/git_source.hpp"
#include "core/gc_plan.hpp"
#include "core/identity.hpp"
#include "core/journal.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/snapstore.hpp"
#include "core/project.hpp"
#include "core/overlay_base.hpp"
#include "core/runtime_state.hpp"
#include "core/folder_restore_state.hpp"
#include "core/journal_folder.hpp"
#include "core/store_loss.hpp"
#include "corpus_config.hpp"
#include "server.hpp"
#include "support.hpp"
#include "sys/stdfs.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <cctype>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr time_t kPast = 120;

std::string normalize_startgate(std::string text) {
    const std::string prefix = "workspaced daemon: not serving since ";
    if (text.starts_with(prefix)) {
        const std::size_t end = text.find(": store recovery:", prefix.size());
        if (end != std::string::npos) {
            text.replace(prefix.size(), end - prefix.size(), "<time>");
        }
    }
    return text;
}

std::string reaper_golden() { return ws::test::read_file(std::string(WS_PROTOCOL) + "/reaper.golden"); }

std::string normalize_reaper_records(std::string_view text) {
    std::string normalized;
    std::size_t begin = 0;
    while (begin < text.size()) {
        const std::size_t end = text.find('\n', begin);
        const std::string_view line = text.substr(begin, end == std::string_view::npos ? text.size() - begin : end - begin);
        const std::size_t snapshot = line.find("msg=\"reaper: removed abandoned transient snapshot\"");
        if (snapshot != std::string_view::npos) {
            const std::size_t value = line.find(" snapshot=", snapshot);
            if (value != std::string_view::npos) {
                normalized += "time=<time> level=INFO msg=reaper-removed";
                normalized.append(line.substr(value));
                normalized.push_back('\n');
            }
        }
        const std::size_t finished = line.find("msg=\"reaper: run finished\"");
        if (finished != std::string_view::npos) {
            const std::size_t snapshots = line.find(" snapshots=", finished);
            const std::size_t seconds = line.find(" seconds=", snapshots);
            if (snapshots != std::string_view::npos && seconds != std::string_view::npos &&
                line.substr(snapshots).find(" removed=1 ") != std::string_view::npos) {
                normalized += "time=<time> level=INFO msg=reaper-finished";
                normalized.append(line.substr(snapshots, seconds - snapshots));
                normalized += " seconds=<seconds>\n";
            }
        }
        if (end == std::string_view::npos) {
            break;
        }
        begin = end + 1;
    }
    return normalized;
}

ws::json::Value startgate_oracle(const char *name) {
    const std::string path = std::string(WS_PROTOCOL) + "/startgate/" + name + ".json";
    const auto parsed = ws::json::parse(ws::test::read_file(path));
    EXPECT_TRUE(parsed) << path;
    return parsed ? *parsed : ws::json::Value::null();
}

std::string oracle_string(const ws::json::Value &value, std::string_view key) {
    const ws::json::Value *field = value.field(key);
    EXPECT_NE(field, nullptr) << key;
    EXPECT_TRUE(field != nullptr && field->kind() == ws::json::Value::Kind::String) << key;
    return field != nullptr && field->kind() == ws::json::Value::Kind::String ? field->str() : std::string();
}

int oracle_int(const ws::json::Value &value, std::string_view key) {
    const ws::json::Value *field = value.field(key);
    EXPECT_NE(field, nullptr) << key;
    EXPECT_TRUE(field != nullptr && field->kind() == ws::json::Value::Kind::Int) << key;
    return field != nullptr && field->kind() == ws::json::Value::Kind::Int ? static_cast<int>(field->integer()) : -1;
}

// One whole stderr of the daemon, emptied after each phase so one phase's
// records are read alone. Open before the fork, so the daemon's fd is this
// file's and a read sees every byte already written (a file the daemon kept
// open, not a pipe a test must not let fill).
class Log {
public:
    explicit Log(const std::string &path) : path_(path) {
        fd_ = ::open(path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    }
    ~Log() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    Log(const Log &) = delete;
    Log &operator=(const Log &) = delete;
    int fd() const { return fd_; }
    // The bytes written since the last call, and nothing before it.
    std::string take() {
        if (fd_ < 0) {
            return {};
        }
        struct stat st {};
        if (::fstat(fd_, &st) != 0) {
            return {};
        }
        std::string out(static_cast<std::size_t>(st.st_size) - offset_, '\0');
        if (!out.empty()) {
            const ssize_t n = ::pread(fd_, out.data(), out.size(), static_cast<off_t>(offset_));
            out.resize(n > 0 ? static_cast<std::size_t>(n) : 0u);
        }
        offset_ += out.size();
        return out;
    }
    const std::string &path() const { return path_; }

private:
    std::string path_;
    int fd_ = -1;
    std::size_t offset_ = 0;
};

// A daemon of THIS build (WS_CONTROL's serve()), forked with its stdout and
// stderr on LOG, the way a test starts every process it owns. It is stopped by
// PID when the object goes away, however the test ends.
class Started {
public:
    Started() = default;
    ~Started() { stop(); }
    Started(const Started &) = delete;
    Started &operator=(const Started &) = delete;

    // ARGV names the server's flags; the process is done once READY exists and
    // the socket answers a connect.
    bool start(const std::vector<std::string> &flags, Log &log, const std::string &ready, bool wait_ready = true) {
        const pid_t parent = ::getpid();
        const pid_t pid = ::fork();
        if (pid < 0) {
            return false;
        }
        if (pid == 0) {
            // SIGTERM as StatusParity's server takes it: this process handles
            // it, so a killed test still reaps the daemon.
            if (!ws::test::set_parent_death_signal(SIGTERM) || ::getppid() != parent) {
                ::_exit(127);
            }
            ::dup2(log.fd(), STDOUT_FILENO);
            ::dup2(log.fd(), STDERR_FILENO);
            std::vector<char *> argv;
            argv.push_back(const_cast<char *>(WS_CONTROL));
            for (const std::string &flag : flags) {
                argv.push_back(const_cast<char *>(flag.c_str()));
            }
            argv.push_back(nullptr);
            ::execv(WS_CONTROL, argv.data());
            ::_exit(127);
        }
        pid_ = pid;
        if (!wait_ready) {
            return true;
        }
        for (int i = 0; i < 2000; ++i) {
            if (::access(ready.c_str(), R_OK) == 0) {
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
        if (pid_ <= 0) {
            return;
        }
        ::kill(pid_, SIGTERM);
        int status = 0;
        for (int i = 0; i < 100; ++i) {
            if (::waitpid(pid_, &status, WNOHANG) == pid_) {
                pid_ = -1;
                return;
            }
            ::usleep(5000);
        }
        ::kill(pid_, SIGKILL);
        ::waitpid(pid_, nullptr, 0);
        pid_ = -1;
    }

    pid_t pid() const { return pid_; }
    void forget() { pid_ = -1; }

private:
    pid_t pid_ = -1;
};

// One request over the control socket with the three descriptors on files: the
// reply's exit, or -1 when the reply is not a JSON object with one. ARGV is
// the request's command line.
struct SocketReply {
    int exit = -1;
    std::string error;
};

SocketReply request_reply(const std::string &socket, const std::string &dir, const std::vector<std::string> &request_argv) {
    SocketReply reply;
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (socket.size() >= sizeof addr.sun_path) {
        return reply;
    }
    std::memcpy(addr.sun_path, socket.data(), socket.size());
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return reply;
    }
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return reply;
    }
    std::string line = "{\"argv\":[";
    for (std::size_t i = 0; i < request_argv.size(); ++i) {
        if (i != 0) {
            line.push_back(',');
        }
        line += "\"" + request_argv[i] + "\"";
    }
    line += "]}\n";
    std::vector<int> rights;
    for (const char *name : {"stdin", "stdout", "stderr"}) {
        rights.push_back(::open((dir + "/reply-" + name).c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600));
    }
    iovec iov {};
    iov.iov_base = const_cast<char *>(line.data());
    iov.iov_len = line.size();
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    std::vector<char> control(CMSG_SPACE(rights.size() * sizeof(int)));
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
    cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(rights.size() * sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), rights.data(), rights.size() * sizeof(int));
    if (::sendmsg(fd, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(line.size())) {
        char bytes[4096] {};
        const ssize_t n = ::read(fd, bytes, sizeof bytes);
        if (n <= 0) {
            ::close(fd);
            for (int file : rights) {
                ::close(file);
            }
            return reply;
        }
        auto parsed = ws::json::parse(std::string_view(bytes, static_cast<std::size_t>(n)));
        if (parsed && parsed->is_object()) {
            if (const auto *code = parsed->field("exit"); code != nullptr) {
                reply.exit = static_cast<int>(code->integer());
            }
            if (const auto *error = parsed->field("error"); error != nullptr && error->kind() == ws::json::Value::Kind::String) {
                reply.error = error->str();
            }
        }
    }
    ::close(fd);
    for (int file : rights) {
        ::close(file);
    }
    return reply;
}

int request_exit(const std::string &socket, const std::string &dir, const std::vector<std::string> &request_argv) {
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (socket.size() >= sizeof addr.sun_path) {
        return -1;
    }
    std::memcpy(addr.sun_path, socket.data(), socket.size());
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    std::string argv_json = "[";
    for (std::size_t i = 0; i < request_argv.size(); ++i) {
        if (i != 0) {
            argv_json += ",";
        }
        argv_json += "\"" + request_argv[i] + "\"";
    }
    argv_json += "]";
    const std::string line = "{\"argv\":" + argv_json + "}\n";
    std::vector<int> rights;
    for (const char *name : {"stdin", "stdout", "stderr"}) {
        rights.push_back(::open((dir + "/1-" + name).c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600));
    }
    iovec iov {};
    iov.iov_base = const_cast<char *>(line.data());
    iov.iov_len = line.size();
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    std::vector<char> control(CMSG_SPACE(rights.size() * sizeof(int)));
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
    cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(rights.size() * sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), rights.data(), rights.size() * sizeof(int));
    int exit_code = -1;
    if (::sendmsg(fd, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(line.size())) {
        timeval tv {};
        tv.tv_sec = 20;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        std::string wire;
        char buf[4096];
        while (wire.find('\n') == std::string::npos) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0) {
                break;
            }
            wire.append(buf, static_cast<std::size_t>(n));
        }
        auto parsed = ws::json::parse(wire.substr(0, wire.find('\n')));
        if (parsed && parsed->is_object() && parsed->field("exit") != nullptr) {
            exit_code = static_cast<int>(parsed->field("exit")->integer());
        }
    }
    ::close(fd);
    for (int file : rights) {
        ::close(file);
    }
    return exit_code;
}

bool exists(const std::string &path) {
    struct stat st {};
    return ::lstat(path.c_str(), &st) == 0;
}

void mkdirs(const std::string &path) { ::mkdir(path.c_str(), 0700); }

// Replace the JSON value of KEY with VALUE, leaving every other byte of the
// fixture document unchanged. VALUE is either the numeric reap/lock value or
// the quoted user_quota value of one loader-refusal case.
std::string replace_value(std::string doc, const std::string &key, const std::string &value) {
    const std::string prefix = "\"" + key + "\":";
    const auto at = doc.rfind(prefix);
    if (at == std::string::npos) {
        return {};
    }
    const auto begin = doc.find_first_not_of(" \t\n\r", at + prefix.size());
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = doc.find_first_of(",}", begin);
    if (end == std::string::npos) {
        return {};
    }
    doc.replace(begin, end - begin, value);
    return doc;
}

void put(const std::string &path, const std::string &bytes, time_t age = 0) {
    const int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;
    }
    (void)::write(fd, bytes.data(), bytes.size());
    ::close(fd);
    if (age > 0) {
        // Access and change times move with the mtime: the atomic-temp sweep
        // reads the whole change time (mtime and ctime), and a ctime left at
        // the present would make the 2-minute-old temp a fresh file.
        const struct timespec times[2] = {{::time(nullptr) - age, 0}, {::time(nullptr) - age, 0}};
        ::utimensat(AT_FDCWD, path.c_str(), times, 0);
    }
}

// A repository as `git init` makes one, minus its object database: the
// quarantine sweep lists, and the rollback removes the whole directory.
void git_repo(const std::string &repo) {
    mkdirs(repo);
    mkdirs(repo + "/objects");
    mkdirs(repo + "/objects/pack");
    mkdirs(repo + "/refs");
    mkdirs(repo + "/refs/heads");
    put(repo + "/HEAD", "ref: refs/heads/main\n");
}

struct AuditRecorder final : ws::AuditRecordSink {
    struct Line {
        ws::Level level;
        std::string message;
        std::vector<ws::Attr> attrs;
    };
    std::vector<Line> lines;

    void record(ws::Level level, std::string_view message, std::vector<ws::Attr> attrs) override {
        lines.push_back({level, std::string(message), std::move(attrs)});
    }
};

struct Fixture {
    ws::test::TempDir *dir = nullptr;
    std::string root;
    std::string config;
    std::string state() const { return root + "/state"; }
    std::string projects() const { return root + "/projects"; }
    std::string s(const std::string &rest) const { return root + "/" + rest; }
};

// Writes the whole fixture under DIR and names every leftover it wrote, so a
// test can assert each one is gone (or kept).
//
// BEFORE_START is the state a start attempt finds: no boot id, which is what
// writeDaemonRecord leaves before recoverStore's resetBoot records this boot
// (daemon.go:326's order), so the attempt keeps the leases and mount points it
// cannot know are dead and logs "no boot id recorded". A test that calls
// recoverStore itself gets the fixture as the wire1 probe wrote it — another
// boot's id — and resetBoot then clears the leases and mnt/orphan, as Go does.
Fixture make_fixture(ws::test::TempDir &dir, bool before_start = false) {
    Fixture f;
    f.dir = &dir;
    f.root = dir.path();
    f.config = ws::test::write_corpus_config(f.root);
    // The two log bounds the fixture's audit log writes (Go's setupLogging
    // opens it through openRotatingPath at log_max_bytes, keeping log_keep
    // rotations), and the reap interval a server started over this document
    // needs for its pass (Go's validate refuses a document without them:
    // config.go:346, 355, 399-400; the corpus init writes log_keep and a
    // reap interval, this fixture's write_corpus_config does not).
    {
        std::string doc = ws::test::read_file(f.config);
        const auto at = doc.find("\"log_max_bytes\": 16777216,");
        if (at != std::string::npos) {
            doc.replace(at, std::strlen("\"log_max_bytes\": 16777216,"),
                        "\"log_max_bytes\": 16777216, \"log_keep\": 4, \"reap_interval_seconds\": 60,");
        }
        std::ofstream(f.config, std::ios::binary | std::ios::trunc) << doc;
    }
    const std::string st = f.state();
    const std::string pj = f.projects();
    mkdirs(st + "/ups");
    mkdirs(st + "/archives");
    mkdirs(st + "/releases");
    mkdirs(st + "/claims");
    mkdirs(st + "/leases");
    mkdirs(st + "/mnt");
    mkdirs(pj + "/.incoming");
    if (!before_start) {
        // A state written under another boot (resetBoot's second branch).
        // Its mtime is kPast: resetBoot's guard and the pass's sweeps read a
        // file's age by its mtime AND ctime, and a file written "now" is a
        // live writer's to them (a first run of the socket-level test failed
        // on exactly that: the boot-id was seen as fresh).
        put(st + "/boot-id", "00000000-0000-0000-0000-000000000000\n", kPast);
    }
    // The store's id no longer matches the recorded one: a loss.
    put(st + "/store-id", "11111111111111111111111111111111\n");
    put(f.s("root/.store-id"), "22222222222222222222222222222222\n");
    put(st + "/head", "not a snapshot\n");
    // Another boot's lease and mount point: resetBoot removes both when the
    // recorded id is another boot's, and keeps both at the first start (no id
    // recorded yet).
    put(st + "/leases/orphan.lease", "");
    mkdirs(st + "/mnt/orphan");
    // A killed up of a project with no record: rolled back. Go's
    // beginUpJournal writes the map with its keys sorted (paths, pid,
    // project), which is the shape this file has.
    // Go's claimPath (git_source.go:776): projects/<name>.claim.
    const std::string claim = pj + "/alpha.claim";
    const std::string alpha_paths =
        "{\"paths\":[\"" + pj + "/alpha.git\",\"" + pj + "/alpha.git.new\",\"" + pj + "/alpha.modules\",\"" +
        pj + "/alpha.modules-live\",\"" + claim + "\"],\"pid\":999999,\"project\":\"alpha\"}\n";
    put(st + "/ups/alpha.json", alpha_paths, kPast);
    git_repo(pj + "/alpha.git");
    mkdirs(pj + "/alpha.modules");
    put(claim, "{\"project\":\"alpha\"}\n");
    put(st + "/ups/beta.json",
        "{\"paths\":[\"" + pj + "/beta.git\",\"" + pj + "/beta.git.new\",\"" + pj + "/beta.modules\",\"" + pj +
            "/beta.modules-live\",\"" + pj + "/beta.claim\"],\"pid\":999999,\"project\":\"beta\"}\n",
        kPast);
    git_repo(pj + "/beta.git");
    // A killed archive: finishArchives removes the named partial, then the
    // journal.
    const std::string partial = f.s("output.tar.partial-a1");
    mkdirs(f.s("output.tar"));
    put(partial, "half an archive\n");
    put(st + "/archives/a1.json", "{\"partial\":\"" + partial + "\"}\n", kPast);
    // A killed down of a project with no record (none is written under
    // projects/): Go's finishReleases takes the up lock, loadProject returns
    // noProjectError (Is(ErrNotExist), project.go:429-450), the Down branch is
    // not taken, and the journal is removed (journal.go:361-392).
    put(st + "/releases/gone", "down\n", kPast);
    // writeAtomic temporaries (".<base>-<digits>", the age filter a minute).
    put(st + "/.alpha.json-123", "{\"file\":\"", kPast);
    put(st + "/.beta.json-45", "{\"file\":\"");
    // Spool files: a live spool unlinks its own at once.
    put(pj + "/.incoming/sp1", "pack bytes", kPast);
    put(pj + "/.incoming/sp2", "pack bytes");
    // receiveObjectsFrom quarantines: a killed one and a live one.
    mkdirs(pj + "/alpha.git/objects/incoming-q");
    put(pj + "/alpha.git/objects/incoming-q/tmp_pack_1", "object bytes", kPast);
    mkdirs(pj + "/alpha.git/objects/incoming-r");
    put(pj + "/alpha.git/objects/incoming-r/tmp_pack_1", "object bytes");
    // A lock older than an hour and one younger: sweepGitLocks is not
    // registered here (no C++ counterpart), so both stay.
    put(pj + "/alpha.git/HEAD.lock", "", 2 * 3600);
    // A restore series: loadRestores reads it (the series is resumed with its
    // attempt count), and the file stays.
    mkdirs(st + "/restore");
    put(st + "/restore/gamma.json",
        "{\"since\":\"2026-01-01T00:00:00Z\",\"attempts\":3,\"next\":\"2026-01-01T00:10:00Z\"}\n");
    return f;
}

// The start's store recovery, as the Go probe ran it alone (recoverStore on
// the fixture: the state after it is the report's before.txt/after.txt pair).
TEST(DaemonRecovery, StoreRecoveryLeavesWhatGoLeaves) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir);
    ws::Layout layout;
    layout.root = f.s("root");
    layout.state = f.state();
    layout.projects = f.projects();
    layout.control = f.s("s/control.sock");
    const auto ran = ws::recover_store(layout);
    ASSERT_TRUE(ran) << ran.error().to_string();

    // The store's and the state's ids are one new id (writeStoreID), the old
    // recorded one is replaced, and the head is gone.
    const std::string store_id = ws::read_trim(ws::store_id_path(layout));
    EXPECT_EQ(store_id.size(), 32u);
    EXPECT_EQ(ws::read_trim(ws::recorded_id_path(layout)), store_id);
    EXPECT_FALSE(exists(f.state() + "/head"));
    EXPECT_FALSE(exists(ws::pending_id_path(layout)));
    // One loss record, Go's cause and ids, no projects up.
    const std::string losses = ws::test::read_file(ws::loss_journal_path(layout));
    EXPECT_NE(losses.find("\"cause\":\"store id mismatch\""), std::string::npos) << losses;
    EXPECT_NE(losses.find("\"recorded_id\":\"11111111111111111111111111111111\""), std::string::npos) << losses;
    // The store id the recovery read, as Go's record carries it.
    EXPECT_NE(losses.find("\"store_id\":\"22222222222222222222222222222222\""), std::string::npos) << losses;
    EXPECT_NE(losses.find("\"projects\":[]"), std::string::npos) << losses;
    EXPECT_EQ(static_cast<long>(std::count(losses.begin(), losses.end(), '\n')), 1) << losses;
    // Everything the pass owns is untouched by the start recovery: this is
    // the state the recovery pass test starts the daemon over.
    EXPECT_TRUE(exists(f.state() + "/ups/alpha.json"));
    EXPECT_TRUE(exists(f.state() + "/.alpha.json-123"));
    EXPECT_TRUE(exists(f.projects() + "/.incoming/sp1"));
    EXPECT_TRUE(exists(f.projects() + "/alpha.git/objects/incoming-q"));
    EXPECT_TRUE(exists(f.state() + "/archives/a1.json"));
}

// checkRuntimes' first step: a lease that names no snapshot and is older than
// one minute is dropped; a
// fresh, held, and snapshot-backed lease remain. Go logs the drop to both its
// audit logger and daemon logger. This direct test isolates the ticker step;
// RecoveryRunner wires it on each later reap tick.
TEST(CheckRuntimes, EnforceGitFsyncMatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string root = dir("root");
    const std::string state = dir("state");
    const std::string projects = dir("projects");
    std::filesystem::create_directories(root);
    std::filesystem::create_directories(state);
    std::filesystem::create_directories(projects);
    ASSERT_EQ(::system(("git init -q --bare " + projects + "/base.git").c_str()), 0);
    ASSERT_EQ(::system(("git -C " + projects + "/base.git config core.fsync false").c_str()), 0);
    ws::commands::EngineConfig cfg;
    cfg.root = root;
    cfg.state = state;
    cfg.projects = projects;
    ws::commands::run_check_runtimes(cfg, nullptr);
    const auto got = ws::git_capture({"-C", projects + "/base.git", "config", "--get", "core.fsync"});
    ASSERT_EQ(got.code, 0) << got.err;
    EXPECT_EQ(got.out, std::string(ws::kGitFsync) + "\n");
}

TEST(CheckRuntimes, AdoptionLossMatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string root = dir("root");
    const std::string state = dir("state");
    const std::string projects = dir("projects");
    const std::string landing = dir("landing");
    std::filesystem::create_directories(root);
    std::filesystem::create_directories(state);
    std::filesystem::create_directories(projects);
    ASSERT_EQ(::mkdir(landing.c_str(), 0700), 0);

    ws::commands::EngineConfig cfg;
    cfg.root = root;
    cfg.state = state;
    cfg.projects = projects;
    cfg.socket = dir("run/plugin.sock");
    cfg.project_paths = {dir.path()};
    ws::ProjectConfig project_cfg;
    project_cfg.layout = {root, state, projects, cfg.socket};
    project_cfg.project_paths = cfg.project_paths;
    ws::ProjectRecord project;
    project.name = "lost";
    project.file_text = "version: 1\nproject: lost\npath: " + landing + "\n";
    project.epoch = 4;
    project.kind = "overlay";
    ASSERT_TRUE(ws::save_project_state(project_cfg, project));
    ws::OverlayConfig overlay;
    overlay.layout = project_cfg.layout;
    ws::OverlayVersions versions;
    versions.versions_null = false;
    versions.versions.push_back({4, "lost.4.dir-1", "", 0});
    ASSERT_TRUE(ws::save_overlay_versions(overlay, project.name, versions));
    put(state + "/store-adopt-pending", "2026-12-15T15:00:00Z adoption-1\n");
    put(root + "/.store-id", "cccccccccccccccccccccccccccccccc\n");

    ws::commands::run_check_runtimes(cfg, nullptr);

    auto losses = ws::read_losses(project_cfg.layout);
    ASSERT_TRUE(losses) << losses.error().to_string();
    ASSERT_EQ(losses->size(), 1u);
    EXPECT_EQ(losses->front().time, "2026-12-15T15:00:00Z");
    EXPECT_EQ(losses->front().cause, ws::kLossAdopted);
    EXPECT_EQ(losses->front().store_id, "cccccccccccccccccccccccccccccccc");
    EXPECT_EQ(losses->front().projects, std::vector<std::string>{"lost"});
    EXPECT_EQ(losses->front().adoption, "adoption-1");
    EXPECT_FALSE(exists(state + "/store-adopt-pending"));
}

TEST(CheckRuntimes, ProjectLoopShowsPresentAndMissingRuntimeAsGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string root = dir("root");
    const std::string state = dir("state");
    const std::string projects = dir("projects");
    const std::string present = dir("present");
    ASSERT_EQ(::mkdir(root.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(state.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(projects.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(present.c_str(), 0700), 0);

    ws::commands::EngineConfig cfg;
    cfg.root = root;
    cfg.state = state;
    cfg.projects = projects;
    cfg.socket = dir("run/plugin.sock");
    cfg.project_paths = {dir.path()};
    ws::ProjectConfig project_cfg;
    project_cfg.layout = {root, state, projects, cfg.socket};
    project_cfg.project_paths = cfg.project_paths;

    ws::ProjectRecord up;
    up.name = "present";
    up.kind = "overlay";
    up.epoch = 1;
    up.file_text = "version: 1\nproject: present\npath: " + present + "\nrestart: no\n";
    ASSERT_TRUE(ws::save_project_state(project_cfg, up));
    ws::ProjectRecord missing;
    missing.name = "missing";
    missing.kind = "overlay";
    missing.epoch = 1;
    missing.file_text = "version: 1\nproject: missing\npath: " + dir("gone") + "\n";
    ASSERT_TRUE(ws::save_project_state(project_cfg, missing));

    ws::OverlayConfig overlay;
    overlay.layout = project_cfg.layout;
    ws::OverlayVersions versions;
    versions.versions_null = false;
    versions.versions.push_back({1, "present.1.dir-1", "", 0});
    ASSERT_TRUE(ws::save_overlay_versions(overlay, up.name, versions));
    auto store = ws::SnapshotStore::open_meta(root);
    ASSERT_TRUE(store) << store.error().text;
    ASSERT_TRUE(store->prepare("seed-present", ""));
    ASSERT_TRUE(store->commit("present.1.dir-1", "seed-present"));

    ws::commands::run_check_runtimes(cfg, nullptr);

    const auto shown_up = ws::read_runtime_state(project_cfg.layout, up.name);
    ASSERT_TRUE(shown_up) << shown_up.error().to_string();
    EXPECT_EQ(shown_up->state, "up");
    EXPECT_EQ(shown_up->detail, "");
    // startRestore runs its restore on a thread of its own (Go's goroutine).
    // This process names no executable to run it under, so the start fails at
    // once and the state machine records the failure.
    for (int i = 0; i < 1000; ++i) {
        const auto shown = ws::read_runtime_state(project_cfg.layout, missing.name);
        if (shown && shown->state == "restoring-failed") {
            break;
        }
        ::usleep(1000);
    }
    const auto shown_missing = ws::read_runtime_state(project_cfg.layout, missing.name);
    ASSERT_TRUE(shown_missing) << shown_missing.error().to_string();
    EXPECT_EQ(shown_missing->state, "restoring-failed");
    EXPECT_EQ(shown_missing->detail, "exec: no command");
    const ws::LoadedRestores restores = ws::load_restores(project_cfg.layout);
    ASSERT_EQ(restores.series.size(), 1u);
    EXPECT_EQ(restores.series[0].first, missing.name);
    EXPECT_EQ(restores.series[0].second.attempts, 1);
    EXPECT_EQ(restores.series[0].second.failed, "exec: no command");
}

TEST(CheckRuntimes, RestoreSeriesSurvivesTwoTicksAndForgetsCompletedRuntime) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string root = dir("root");
    const std::string state = dir("state");
    const std::string projects = dir("projects");
    const std::string present = dir("present");
    ASSERT_EQ(::mkdir(root.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(state.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(projects.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(present.c_str(), 0700), 0);

    ws::commands::EngineConfig cfg;
    cfg.root = root;
    cfg.state = state;
    cfg.projects = projects;
    cfg.socket = dir("run/plugin.sock");
    cfg.project_paths = {dir.path()};
    ws::ProjectConfig project_cfg;
    project_cfg.layout = {root, state, projects, cfg.socket};
    project_cfg.project_paths = cfg.project_paths;
    for (const auto &[name, path] : std::vector<std::pair<std::string, std::string>>{{"present", present}, {"missing", dir("gone")}, {"no-restart", dir("no-gone")}}) {
        ws::ProjectRecord record;
        record.name = name;
        record.kind = "overlay";
        record.epoch = 1;
        record.file_text = "version: 1\nproject: " + name + "\npath: " + path + "\n" +
                           (name == "no-restart" ? "restart: no\n" : "");
        ASSERT_TRUE(ws::save_project_state(project_cfg, record));
    }
    ws::OverlayConfig overlay;
    overlay.layout = project_cfg.layout;
    for (const char *name : {"present", "missing", "no-restart"}) {
        ws::OverlayVersions versions;
        versions.versions_null = false;
        versions.versions.push_back({1, std::string(name) + ".1.dir-1", "", 0});
        ASSERT_TRUE(ws::save_overlay_versions(overlay, name, versions));
    }
    auto store = ws::SnapshotStore::open_meta(root);
    ASSERT_TRUE(store) << store.error().text;
    ASSERT_TRUE(store->prepare("seed", ""));
    ASSERT_TRUE(store->commit("present.1.dir-1", "seed"));

    ws::RestoreState complete;
    complete.since = 1000;
    complete.attempts = 2;
    ASSERT_TRUE(ws::persist_restore(project_cfg.layout, "present", &complete));
    ws::RestoreState backed_off;
    backed_off.since = 1000;
    backed_off.attempts = 3;
    backed_off.failed = "boom";
    backed_off.next = 4102444800;
    ASSERT_TRUE(ws::persist_restore(project_cfg.layout, "missing", &backed_off));

    ws::commands::run_check_runtimes(cfg, nullptr);
    EXPECT_FALSE(exists(state + "/restore/present.json"));
    const std::string backed_off_after_first = ws::test::read_file(state + "/restore/missing.json");
    EXPECT_EQ(backed_off_after_first, ws::marshal_restore_record(backed_off));
    const auto no_restart = ws::read_runtime_state(project_cfg.layout, "no-restart");
    ASSERT_TRUE(no_restart) << no_restart.error().to_string();
    EXPECT_EQ(no_restart->state, "down (runtime missing)");
    EXPECT_NE(no_restart->detail.find("restart policy is no"), std::string::npos);

    ws::commands::run_check_runtimes(cfg, nullptr);
    EXPECT_EQ(ws::test::read_file(state + "/restore/missing.json"), backed_off_after_first);
}

TEST(CheckRuntimes, DropStaleLeasesMatchesGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string root = dir("root");
    const std::string state = dir("state");
    ASSERT_EQ(::mkdir(root.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(state.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir((state + "/leases").c_str(), 0700), 0);

    auto store = ws::SnapshotStore::open_meta(root);
    ASSERT_TRUE(store) << store.error().text;
    constexpr std::string_view active = "seed-0123456789abcdef0123456789abcdef";
    constexpr std::string_view committed = "ckpt-0123456789abcdef0123456789abcdef";
    ASSERT_TRUE(store->prepare(active, ""));
    ASSERT_TRUE(store->commit(committed, active));

    const std::string stale = state + "/leases/orphan.lease";
    const std::string fresh = state + "/leases/fresh.lease";
    const std::string live = state + "/leases/" + ws::gc_lease_key(committed) + ".lease";
    const std::string held = state + "/leases/held.lease";
    put(stale, "", 120);
    put(fresh, "");
    put(live, "", 120);
    put(held, "", 120);
    const int held_fd = ::open(held.c_str(), O_RDWR | O_CLOEXEC);
    ASSERT_GE(held_fd, 0);
    ASSERT_EQ(::flock(held_fd, LOCK_EX | LOCK_NB), 0);

    ws::commands::EngineConfig cfg;
    cfg.root = root;
    cfg.state = state;
    AuditRecorder audit;
    ws::commands::run_check_runtimes(cfg, &audit);

    EXPECT_FALSE(exists(stale));
    EXPECT_TRUE(exists(fresh));
    EXPECT_TRUE(exists(live));
    EXPECT_TRUE(exists(held));
    ASSERT_EQ(audit.lines.size(), 1u);
    EXPECT_EQ(audit.lines[0].level, ws::Level::Info);
    EXPECT_EQ(audit.lines[0].message, "stale lease dropped: its snapshot no longer exists");
    ASSERT_EQ(audit.lines[0].attrs.size(), 1u);
    EXPECT_EQ(audit.lines[0].attrs[0].key, "lease");
    EXPECT_EQ(audit.lines[0].attrs[0].text, "orphan");
    ::close(held_fd);
}

TEST(DaemonRecovery, FinishPurgesAndReleasesMatchGoCrashFixtures) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    ws::Layout layout;
    layout.state = dir("state");
    layout.projects = dir("projects");
    const std::string purged = dir("purged");
    std::filesystem::create_directories(purged);
    put(purged + "/left", "crash residue");
    ASSERT_TRUE(ws::write_purge_journal(layout, "purge", {purged}));
    ASSERT_TRUE(ws::write_release_journal(layout, "released"));

    ws::finish_purges(layout);
    ws::finish_releases(layout);

    EXPECT_FALSE(exists(purged));
    EXPECT_FALSE(exists(ws::purge_journal_path(layout, "purge")));
    EXPECT_FALSE(exists(ws::release_journal_path(layout, "released")));
}

TEST(DaemonRecovery, SweepGitLocksRemovesOnlyGoEligibleLocks) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string projects = dir("projects");
    mkdirs(projects);
    git_repo(projects + "/one.git");
    mkdirs(projects + "/one.git/refs/heads");
    put(projects + "/one.git/HEAD.lock", "", 7200);
    put(projects + "/one.git/refs/heads/main.lock", "", 7200);
    put(projects + "/one.git/fresh.lock", "");
    struct stat fresh_stat {};
    ASSERT_EQ(::stat((projects + "/one.git/fresh.lock").c_str(), &fresh_stat), 0);
    ASSERT_GE(fresh_stat.st_mtim.tv_sec, ::time(nullptr) - 1);
    ws::Layout layout;
    layout.projects = projects;
    AuditRecorder audit;
    ws::sweep_git_locks(layout, std::chrono::system_clock::now(), &audit);
    ASSERT_EQ(audit.lines.size(), 2u);
    for (const auto &line : audit.lines) {
        EXPECT_EQ(line.level, ws::Level::Info);
        EXPECT_EQ(line.message, "stale git lock removed");
        ASSERT_EQ(line.attrs.size(), 2u);
        EXPECT_EQ(line.attrs[0].key, "path");
        EXPECT_EQ(line.attrs[1].key, "age_s");
        EXPECT_GE(line.attrs[1].i, 7200);
    }
    EXPECT_FALSE(exists(projects + "/one.git/HEAD.lock"));
    EXPECT_FALSE(exists(projects + "/one.git/refs/heads/main.lock"));
    EXPECT_TRUE(exists(projects + "/one.git/fresh.lock"));
}

TEST(DaemonRecovery, GoldenRecoveryCrashStatesMatchGo) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string state = dir("state");
    const std::string projects = dir("projects");
    std::filesystem::create_directories(projects);
    std::filesystem::create_directories(state + "/mnt");
    std::filesystem::create_directories(state + "/leases/eisdir.lease");
    std::filesystem::create_directories(state + "/mnt/eisdir");
    std::filesystem::create_directories(state + "/folders");
    put(state + "/folders/f1.json", "{}\n");
    git_repo(projects + "/one.git");
    const std::string target = dir("old-target");
    put(target, "", 7200);
    const std::string link = projects + "/one.git/refs/heads/link.lock";
    ASSERT_EQ(::symlink(target.c_str(), link.c_str()), 0) << std::strerror(errno);
    std::filesystem::create_directories(projects + "/p.modules/lib/sub.git/refs/heads");
    put(projects + "/p.modules/lib/sub.git/refs/heads/m.lock", "", 7200);
    const std::string purged = dir("purged");
    mkdirs(purged);
    ws::Layout layout{"", state, projects, ""};
    ASSERT_TRUE(ws::write_purge_journal(layout, "purge", {purged}));

    ws::sweep_mount_points(layout);
    ws::sweep_git_locks(layout, std::chrono::system_clock::now(), nullptr);
    ws::finish_purges(layout);

    const std::string golden = ws::test::read_file(std::string(WS_REPO) + "/tests/recovery/recovery_go.golden");
    EXPECT_NE(golden.find("mnt/eisdir=kept\n"), std::string::npos);
    EXPECT_NE(golden.find("projects/one.git/refs/heads/link.lock=kept\n"), std::string::npos);
    EXPECT_NE(golden.find("projects/p.modules/lib/sub.git/refs/heads/m.lock=gone\n"), std::string::npos);
    EXPECT_NE(golden.find("state/folders/f1.json=kept\n"), std::string::npos);
    EXPECT_NE(golden.find("msg=\"interrupted purge finished\" component=workspaced project=purge\n"), std::string::npos);
    EXPECT_TRUE(exists(state + "/mnt/eisdir"));
    EXPECT_TRUE(exists(projects + "/one.git/refs/heads/link.lock"));
    EXPECT_FALSE(exists(projects + "/p.modules/lib/sub.git/refs/heads/m.lock"));
    EXPECT_TRUE(exists(state + "/folders/f1.json"));
    EXPECT_FALSE(exists(purged));
}

TEST(DaemonRecovery, SweepMountPointsMatchesGoFreeLeaseRule) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string state = dir("state");
    mkdirs(state);
    mkdirs(state + "/mnt");
    mkdirs(state + "/mnt/dead");
    mkdirs(state + "/mnt/live");
    mkdirs(state + "/leases");
    put(state + "/leases/live.lease", "");
    const int held = ::open((state + "/leases/live.lease").c_str(), O_RDWR | O_CLOEXEC);
    ASSERT_GE(held, 0);
    ASSERT_EQ(::flock(held, LOCK_EX | LOCK_NB), 0);
    ws::sweep_mount_points(ws::Layout{"", state, "", ""});
    EXPECT_FALSE(exists(state + "/mnt/dead"));
    EXPECT_TRUE(exists(state + "/mnt/live"));
    ::close(held);
}

// startMaintenance's recovery pass over the same fixture (after the start
// recovery, as the daemon runs it): Go's state after recoveryPass.
TEST(DaemonRecovery, RecoveryPassLeavesWhatGoLeaves) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir);
    ws::Layout layout;
    layout.root = f.s("root");
    layout.state = f.state();
    layout.projects = f.projects();
    layout.control = f.s("s/control.sock");
    ASSERT_TRUE(ws::recover_store(layout));

    ws::commands::EngineConfig cfg;
    cfg.path = f.config;
    cfg.root = layout.root;
    cfg.state = layout.state;
    cfg.projects = layout.projects;
    cfg.socket = layout.control;
    cfg.view = f.s("view");
    cfg.project_paths = {f.projects()};
    cfg.reap_interval_seconds = 60;
    cfg.lock_timeout_seconds = 600;
    ws::commands::run_recovery_pass(cfg, nullptr, true);

    // finishUps: both journals and the five paths each names are gone, the
    // lock file the probe took is left (Go's upLock leaves its lock file).
    for (const char *name : {"alpha", "beta"}) {
        EXPECT_FALSE(exists(f.state() + "/ups/" + name + ".json")) << name;
        EXPECT_FALSE(exists(f.projects() + "/" + name + ".git")) << name;
        EXPECT_FALSE(exists(f.projects() + "/" + name + ".git.new")) << name;
        EXPECT_FALSE(exists(f.projects() + "/" + name + ".modules")) << name;
        EXPECT_FALSE(exists(f.projects() + "/" + name + ".modules-live")) << name;
        EXPECT_TRUE(exists(f.state() + "/locks/project-" + name + ".up.lock")) << name;
    }
    EXPECT_FALSE(exists(f.projects() + "/alpha.claim"));
    EXPECT_TRUE(exists(f.state() + "/locks/project-gone.up.lock"));
    // finishArchives: the partial and its journal.
    EXPECT_FALSE(exists(f.s("output.tar.partial-a1")));
    EXPECT_FALSE(exists(f.state() + "/archives/a1.json"));
    // finishReleases, Go's journal.go:361-392: the project has no record,
    // loadProject's noProjectError Is ErrNotExist (project.go:429-450), so the
    // Down branch is not taken and the journal is removed all the same.
    EXPECT_FALSE(exists(f.state() + "/releases/gone"));
    // sweepAtomicTemps and sweepIncoming: the stale one goes, the fresh one
    // stays.
    EXPECT_FALSE(exists(f.state() + "/.alpha.json-123"));
    EXPECT_TRUE(exists(f.state() + "/.beta.json-45"));
    EXPECT_FALSE(exists(f.projects() + "/.incoming/sp1"));
    EXPECT_TRUE(exists(f.projects() + "/.incoming/sp2"));
    // sweepQuarantines: alpha.git was rolled back, so its quarantines went
    // with it (Go's run: projects/alpha.git absent after the pass).
    EXPECT_FALSE(exists(f.projects() + "/alpha.git"));
    // loadRestores leaves its series.
    EXPECT_TRUE(exists(f.state() + "/restore/gamma.json"));
}

TEST(DaemonRecovery, RecoveryPassReexecsFolderRecoverThroughControlBinary) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir, true);
    {
        // The remove job unit checks fuseBinary before its operation, as
        // Go's folder-job command does; the corpus config leaves it unset and
        // this test's binary has no bin/fuse-overlayfs sibling.
        std::string doc = ws::test::read_file(f.config);
        const std::size_t close = doc.rfind('}');
        if (close != std::string::npos) {
            doc.insert(close, ",\n \"fuse_overlayfs\": \"" + std::string(WS_FUSE_BIN) + "\"\n");
            std::ofstream(f.config, std::ios::binary | std::ios::trunc) << doc;
        }
    }
    mkdirs(f.state() + "/folders");
    // Go's folderRecover reads an actual create journal, so use the same valid
    // record shape rather than a parser refusal from a synthetic byte string.
    ws::FolderRecord interrupted;
    interrupted.id = "interrupted";
    interrupted.project = "gone";
    interrupted.kind = "overlay";
    interrupted.owner_uid = ::geteuid();
    interrupted.owner_gid = ::getegid();
    ASSERT_TRUE(ws::write_folder_create_journal(ws::Layout{f.root, f.state(), f.projects(), f.s("s/control.sock")}, interrupted));
    const std::string sock = f.s("s/control.sock");
    mkdirs(f.s("s"));
    Log log(f.s("server.err"));
    ASSERT_GE(log.fd(), 0);
    ws::PluginServer plugin;
    ASSERT_TRUE(plugin.start(f.s("s/plugin.sock")));
    Started server;
    ASSERT_TRUE(server.start({"--control", sock, "--ready", f.s("ready"), "--config", f.config,
                              "--request-timeout-seconds", "20", "--max-clients", "2", "--max-clients-per-uid", "2",
                              "--read-only-clients", "2", "--cleanup-timeout-seconds", "1"}, log, f.s("ready")))
        << log.take();
    ASSERT_EQ(request_exit(sock, f.root, {"status"}), 0);
    const std::string records = log.take();
    EXPECT_EQ(records.find("folder recovery failed; retried next pass"), std::string::npos) << records;
    EXPECT_FALSE(exists(f.state() + "/folders/interrupted.create"));
    // The Go-recorded recovery pass re-execs `folder -op recover`; its valid
    // create journal is removed by recoverCreate instead of leaving a retry.
    EXPECT_EQ(records.find("folder interrupted:"), std::string::npos) << records;
}

// The start through the socket: wscore_control --config over the fixture
// above, one status request, and the leftovers of the wired steps are gone.
// This is serve()'s wiring of recover_store, load_restores and the first
// recovery pass (daemon.go startAttempt and startMaintenance, before the first
// request), which the two tests above reach only by calling the functions
// themselves. The fixture here is the one a start attempt finds, with no boot
// id (make_fixture's before_start): recoverStore records this boot and keeps
// the old lease and mount point it cannot know are dead ("no boot id
// recorded", storeloss.go:238), as it does at Go's first start.
TEST(DaemonRecovery, EverySuccessfulStartAttemptRefillsTheReserve) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir, true);
    auto cfg = ws::commands::load_serving_config(f.config);
    ASSERT_TRUE(cfg) << cfg.error();
    ASSERT_TRUE(ws::commands::prepare_daemon_record(*cfg)) << "initial reserve failed";
    const std::string spare = f.state() + "/.reserve/spare-0";
    ASSERT_TRUE(exists(spare));
    ASSERT_TRUE(::unlink(spare.c_str()) == 0) << std::strerror(errno);
    ASSERT_FALSE(exists(spare));
    ASSERT_TRUE(ws::commands::prepare_serving(*cfg)) << "retry start reserve refill failed";
    EXPECT_TRUE(exists(spare));
}

TEST(DaemonRecovery, ServeStartSweepsTheLeftoversAndAnswersStatus) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir, true);
    const std::string sock = f.s("s/control.sock");
    mkdirs(f.s("s"));
    Log log(f.s("server.err"));
    ASSERT_GE(log.fd(), 0);
    const std::string ready = f.s("ready");
    ws::PluginServer plugin;
    ASSERT_TRUE(plugin.start(f.s("s/plugin.sock")));
    Started server;
    ASSERT_TRUE(server.start({"--control", sock, "--ready", ready, "--config", f.config, "--request-timeout-seconds", "20",
                              "--max-clients", "2", "--max-clients-per-uid", "2", "--read-only-clients", "2",
                              "--cleanup-timeout-seconds", "1"},
                             log, ready))
        << "the server did not start: " << log.take();
    // The start's own records are on its stderr, where Go's logger writes
    // (ops.go), and none of them is this program's refusal.
    const std::string started = log.take();
    EXPECT_FALSE(started.empty()) << "the start wrote nothing to its stderr";
    EXPECT_EQ(started.find("control: refusing"), std::string::npos) << started;

    ASSERT_EQ(request_exit(sock, f.root, {"status"}), 0);
    // daemon.go startAttempt: the store recovery ran (the state's id is this
    // start's, the fixture's recorded id is replaced), and loadRestores read
    // the series and left it.
    EXPECT_EQ(ws::read_trim(f.state() + "/store-id").size(), 32u);
    EXPECT_NE(ws::read_trim(f.state() + "/store-id"), "11111111111111111111111111111111");
    EXPECT_TRUE(exists(f.state() + "/restore/gamma.json"));
    // The first recovery pass, before the request was served: the stale atomic
    // temp and both up journals are gone, and the fresh temp stays.
    EXPECT_FALSE(exists(f.state() + "/.alpha.json-123"));
    EXPECT_TRUE(exists(f.state() + "/.beta.json-45"));
    EXPECT_FALSE(exists(f.state() + "/ups/alpha.json"));
    EXPECT_FALSE(exists(f.state() + "/ups/beta.json"));
    EXPECT_FALSE(exists(f.projects() + "/.incoming/sp1"));
    // resetBoot records this boot, so it leaves the old lease. recoveryPass's
    // later sweepMountPoints takes the free lease and removes its empty mount.
    EXPECT_TRUE(exists(f.state() + "/leases/orphan.lease"));
    EXPECT_FALSE(exists(f.state() + "/mnt/orphan"));
    // The request left no refusal on the server's stderr: the daemon's start
    // is not the program's refusal stream.
    const std::string served = log.take();
    EXPECT_EQ(served.find("control: refusing"), std::string::npos) << served;
    const pid_t was = server.pid();
    server.stop();
    EXPECT_NE(::kill(was, 0), 0) << "the server outlived its stop";
}

// Go oracle: tests/protocol/record_startgate.py recorded the socket reply of a
// daemon built from this tree. A future state owns the socket but never starts
// recovery, so every request receives 75 with identity.go's exact sentence.
TEST(StateFormat, FutureStateRefusesEverySocketRequestAsGoRecorded) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir, true);
    put(f.state() + "/format_version", "2\n");
    const std::string sock = f.s("s/control.sock");
    mkdirs(f.s("s"));
    Log log(f.s("server.err"));
    const std::string ready = f.s("ready");
    Started server;
    ASSERT_TRUE(server.start({"--control", sock, "--ready", ready, "--config", f.config, "--request-timeout-seconds", "5"},
                             log, ready, false));
    SocketReply reply;
    for (int i = 0; i < 200; ++i) {
        reply = request_reply(sock, f.root, {"status"});
        if (reply.exit != -1) {
            break;
        }
        ::usleep(5000);
    }
    const ws::json::Value oracle = startgate_oracle("state-format");
    const ws::json::Value *before = oracle.field("before");
    ASSERT_NE(before, nullptr);
    const ws::json::Value *expected_reply = before->field("reply");
    ASSERT_NE(expected_reply, nullptr);
    EXPECT_EQ(reply.exit, oracle_int(*expected_reply, "exit"));
    const std::string expected_error = oracle_string(*expected_reply, "error");
    const std::string release = ws::release_id(WS_RELEASE_COMMIT, WS_RELEASE_DIRTY != 0);
    const std::size_t release_at = expected_error.find("<release>");
    ASSERT_NE(release_at, std::string::npos);
    EXPECT_EQ(reply.error, expected_error.substr(0, release_at) + release + expected_error.substr(release_at + 9));
    EXPECT_FALSE(exists(ready));
    EXPECT_FALSE(exists(f.state() + "/daemon.json"));
}

// A FIFO makes fopen in fs-read block before a descriptor exists. The helper
// owns that blocked call, so serve must bind its listener and refuse requests
// instead of directly rereading format_version at daemon start.
TEST(StateFormat, HungFormatReadIsBoundedThenRefusesEverySocketRequest) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir, true);
    const std::string format = f.state() + "/format_version";
    ASSERT_EQ(::unlink(format.c_str()), 0);
    ASSERT_EQ(::mkfifo(format.c_str(), 0600), 0);
    const std::string sock = f.s("s/control.sock");
    mkdirs(f.s("s"));
    Log log(f.s("server.err"));
    Started server;
    ASSERT_TRUE(server.start({"--control", sock, "--config", f.config, "--request-timeout-seconds", "1"}, log, f.s("ready"), false));
    SocketReply reply;
    for (int i = 0; i < 400; ++i) {
        reply = request_reply(sock, f.root, {"status"});
        if (reply.exit != -1) break;
        ::usleep(5000);
    }
    EXPECT_EQ(reply.exit, 75) << reply.error;
    // Go's boundedFS sentence; the elapsed time is rounded wall clock.
    EXPECT_TRUE(reply.error.starts_with("state format: filesystem unresponsive: read the state format " + format +
                                        " has not returned for "))
        << reply.error;
    EXPECT_TRUE(reply.error.ends_with(" (bound 1s)")) << reply.error;
    EXPECT_FALSE(exists(f.state() + "/daemon.json"));
    struct stat info {};
    ASSERT_EQ(::stat(format.c_str(), &info), 0);
    EXPECT_TRUE(S_ISFIFO(info.st_mode));
}

// Go oracle: tests/protocol/record_startgate.py makes root a file, records the
// initial 75 "starting since" reply, replaces it with a directory, then records
// an exit-0 request. The C++ server must keep its listener while retrying.
// Go's refuseAll starts one capped goroutine per accepted peer. The first
// connection receives its reply but stays idle; a second must still receive its
// own refusal rather than waiting for the first one's request timeout.
TEST(StateFormat, IdleRefusedClientDoesNotBlockAnotherRefusal) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir, true);
    std::string doc = ws::test::read_file(f.config);
    doc = replace_value(doc, "max_clients", "2");
    ASSERT_FALSE(doc.empty());
    put(f.config, doc);
    put(f.state() + "/format_version", "2\n");
    const std::string sock = f.s("s/control.sock");
    mkdirs(f.s("s"));
    Log log(f.s("server.err"));
    const std::string ready = f.s("ready");
    Started server;
    ASSERT_TRUE(server.start({"--control", sock, "--ready", ready, "--config", f.config, "--request-timeout-seconds", "5"},
                             log, ready, false));
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    ASSERT_LT(sock.size(), sizeof addr.sun_path);
    std::memcpy(addr.sun_path, sock.data(), sock.size());
    int idle = -1;
    for (int i = 0; i < 200; ++i) {
        idle = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        ASSERT_GE(idle, 0);
        if (::connect(idle, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0) {
            break;
        }
        ::close(idle);
        idle = -1;
        ::usleep(5000);
    }
    ASSERT_GE(idle, 0);
    char first[256] {};
    ASSERT_GT(::read(idle, first, sizeof first), 0);
    // Go's signal goroutine logs SIGHUP but does not cancel refuseAll: it
    // continues to own the listener and refuses the next client.
    ASSERT_EQ(::kill(server.pid(), SIGHUP), 0) << std::strerror(errno);
    const SocketReply next = request_reply(sock, f.root, {"status"});
    EXPECT_EQ(next.exit, 75);
    EXPECT_NE(next.error.find("state format 2 is not supported by this release"), std::string::npos) << next.error;
    ::close(idle);
}

TEST(StateFormat, SigtermWithIdleRefusalExitsPromptly) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir, true);
    put(f.state() + "/format_version", "2\n");
    const std::string sock = f.s("s/control.sock");
    mkdirs(f.s("s"));
    Log log(f.s("server.err"));
    Started server;
    ASSERT_TRUE(server.start({"--control", sock, "--config", f.config, "--request-timeout-seconds", "5"}, log, f.s("ready"), false));
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    ASSERT_LT(sock.size(), sizeof addr.sun_path);
    std::memcpy(addr.sun_path, sock.data(), sock.size());
    int idle = -1;
    for (int i = 0; i < 200; ++i) {
        idle = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        ASSERT_GE(idle, 0);
        if (::connect(idle, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0) {
            break;
        }
        ::close(idle);
        idle = -1;
        ::usleep(5000);
    }
    ASSERT_GE(idle, 0);
    char reply[256] {};
    ASSERT_GT(::read(idle, reply, sizeof reply), 0);
    ASSERT_EQ(::kill(server.pid(), SIGTERM), 0) << std::strerror(errno);
    int status = 0;
    bool exited = false;
    for (int i = 0; i < 100; ++i) {
        if (::waitpid(server.pid(), &status, WNOHANG) == server.pid()) {
            exited = true;
            break;
        }
        ::usleep(5000);
    }
    ::close(idle);
    ASSERT_TRUE(exited) << "SIGTERM waited for an idle refusal worker";
    EXPECT_EQ(status, 0);
    server.forget();
}

TEST(StartGate, FailedStartRefusesThenOpensAfterTheNextReap) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir, true);
    // The Go recorder's fixture has an empty state. Remove this file's broad
    // recovery fixture so this test isolates runStart's failing store root and
    // its next reap attempt rather than waiting on unrelated recovery journals.
    std::filesystem::remove_all(f.state());
    ASSERT_TRUE(::mkdir(f.state().c_str(), 0700) == 0) << std::strerror(errno);
    std::filesystem::remove_all(f.s("root"));
    put(f.s("root"), "not a directory\n");
    std::string doc = ws::test::read_file(f.config);
    doc = replace_value(doc, "reap_interval_seconds", "1");
    ASSERT_FALSE(doc.empty());
    put(f.config, doc);
    const std::string sock = f.s("s/control.sock");
    mkdirs(f.s("s"));
    Log log(f.s("server.err"));
    const std::string ready = f.s("ready");
    Started server;
    ASSERT_TRUE(server.start({"--control", sock, "--ready", ready, "--config", f.config, "--request-timeout-seconds", "5"},
                             log, ready, false));
    // Race only after listen_socket has bound the path, the same boundary as
    // startrace: a signal before exec would exercise the test child's default
    // disposition rather than the daemon handler.
    bool bound = false;
    for (int i = 0; i < 200; ++i) {
        if (::access(sock.c_str(), F_OK) == 0) {
            bound = true;
            break;
        }
        ::usleep(5000);
    }
    ASSERT_TRUE(bound);
    // HUP races the initial start attempt before the test waits for its first
    // refusal. The old shared-pipe implementation stopped the starter here;
    // Go's signal goroutine leaves runStart alive.
    for (int i = 0; i < 50; ++i) {
        ASSERT_EQ(::kill(server.pid(), SIGHUP), 0) << std::strerror(errno);
    }
    // startGate has four states. The recorded oracle is the initial running
    // attempt, but its scheduling is deliberately unconstrained by Go. Wait
    // for the deterministic state after this failed attempt instead: Go
    // runStart arms this exact cause until the next reap retry.
    SocketReply before;
    for (int i = 0; i < 200; ++i) {
        before = request_reply(sock, f.root, {"status"});
        if (before.exit == 75 &&
            before.error.find(": store recovery: mkdir " + f.s("root") + ": not a directory;") != std::string::npos) {
            break;
        }
        ::usleep(5000);
    }
    ASSERT_EQ(before.exit, 75) << "reply error=" << before.error << "\nserver log:\n" << log.take();
    const ws::json::Value oracle = startgate_oracle("start-gate");
    const ws::json::Value *before_oracle = oracle.field("before");
    ASSERT_NE(before_oracle, nullptr);
    const ws::json::Value *expected_reply = before_oracle->field("reply");
    ASSERT_NE(expected_reply, nullptr);
    EXPECT_EQ(before.exit, oracle_int(*expected_reply, "exit"));
    std::string expected_before = oracle_string(*expected_reply, "error");
    const std::size_t time_at = expected_before.find("<time>");
    ASSERT_NE(time_at, std::string::npos);
    expected_before.replace(time_at, 6, "<time>");
    const std::string recorded_root = "<work>/start-gate";
    const std::size_t work_at = expected_before.find(recorded_root);
    ASSERT_NE(work_at, std::string::npos);
    expected_before.replace(work_at, recorded_root.size(), dir.path());
    EXPECT_EQ(normalize_startgate(before.error), expected_before)
        << "reply error=" << before.error << "\nserver log:\n" << log.take();
    // The main signal loop must consume HUP without cancelling the start
    // attempt; the repaired root's next attempt still writes readiness.
    for (int i = 0; i < 50; ++i) {
        ASSERT_EQ(::kill(server.pid(), SIGHUP), 0) << std::strerror(errno);
    }
    ASSERT_TRUE(::unlink(f.s("root").c_str()) == 0) << std::strerror(errno);
    ASSERT_TRUE(::mkdir(f.s("root").c_str(), 0700) == 0) << std::strerror(errno);
    SocketReply after;
    for (int i = 0; i < 400; ++i) {
        after = request_reply(sock, f.root, {"status"});
        if (after.exit == 0) {
            break;
        }
        ::usleep(5000);
    }
    ASSERT_EQ(after.exit, 0) << "reply error=" << after.error << "\nserver log:\n" << log.take();
    EXPECT_TRUE(exists(ready));
}

// Go's reaper starts with a one-slot kick, accepts post-request kicks without
// blocking a handler, and receives periodic ticks independently.  Each fixture
// is injected only after the preceding removal; the fourth assertion therefore
// proves a later interval pass, rather than reusing the request kick.
TEST(Reaper, ServeRemovesAbandonedSnapshotsAtStartRequestAndInterval) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir, true);
    std::string doc = ws::test::read_file(f.config);
    ASSERT_FALSE(doc.empty());
    doc = replace_value(std::move(doc), "reap_interval_seconds", "1");
    ASSERT_FALSE(doc.empty());
    std::ofstream(f.config, std::ios::binary | std::ios::trunc) << doc;
    auto store = ws::SnapshotStore::open_meta(f.s("root"));
    ASSERT_TRUE(store) << store.error().text;
    const std::string at_start = "build-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    ASSERT_TRUE(store->prepare(at_start, ""));
    store->close();
    store = std::unexpected(ws::SnapError{});
    mkdirs(f.state() + "/leases");
    const std::string sock = f.s("s/reaper.sock");
    mkdirs(f.s("s"));
    Log log(f.s("reaper.err"));
    ASSERT_GE(log.fd(), 0);
    const std::string ready = f.s("reaper.ready");
    ws::PluginServer plugin;
    ASSERT_TRUE(plugin.start(f.s("s/plugin.sock")));
    Started server;
    ASSERT_TRUE(server.start({"--control", sock, "--ready", ready, "--config", f.config, "--request-timeout-seconds", "20",
                              "--max-clients", "2", "--max-clients-per-uid", "2", "--read-only-clients", "2",
                              "--cleanup-timeout-seconds", "1"},
                             log, ready))
        << log.take();
    auto absent = [&](const std::string &name) {
        auto opened = ws::SnapshotStore::open_meta(f.s("root"));
        if (!opened) {
            ADD_FAILURE() << opened.error().text;
            return false;
        }
        const auto result = opened->stat(name);
        opened->close();
        return !result;
    };
    auto wait_absent = [&](const std::string &name, const char *phase) {
        for (int i = 0; i < 600; ++i) {
            if (absent(name)) {
                return true;
            }
            ::usleep(5000);
        }
        ADD_FAILURE() << phase << " did not remove " << name << "\n" << log.take();
        return false;
    };
    auto wait_golden = [&] {
        for (int i = 0; i < 600; ++i) {
            const std::string records = ws::test::read_file(f.s("reaper.err"));
            if (normalize_reaper_records(records) == reaper_golden()) {
                return true;
            }
            ::usleep(5000);
        }
        ADD_FAILURE() << "reaper did not finish Go's three fixture passes\n" << log.take();
        return false;
    };
    ASSERT_TRUE(wait_absent(at_start, "start kick"));

    auto add = [&](const std::string &name) {
        auto opened = ws::SnapshotStore::open_meta(f.s("root"));
        ASSERT_TRUE(opened) << opened.error().text;
        ASSERT_TRUE(opened->prepare(name, ""));
        opened->close();
    };
    const std::string after_request = "ckpt-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    add(after_request);
    ASSERT_EQ(request_exit(sock, f.root, {"status"}), 0);
    ASSERT_TRUE(wait_absent(after_request, "request kick"));

    // The first interval after the request can coincide with its kick.  Wait it
    // out before injecting the third fixture, then assert a fourth pass removes
    // it. This is the reviewer probe's fourth-pass condition.
    ::usleep(2200000);
    const std::string after_interval = "arch-cccccccccccccccccccccccccccccccc";
    add(after_interval);
    ASSERT_TRUE(wait_absent(after_interval, "later interval"));
    ASSERT_TRUE(wait_golden());
    const std::string records = ws::test::read_file(f.s("reaper.err"));
    EXPECT_EQ(normalize_reaper_records(records), reaper_golden()) << records;
}

// loadConfig runs before Go creates the daemon, so every validate refusal exits
// 1 on stderr before a control socket exists. The three values below were
// measured against the Go daemon in wire2r: reap_interval_seconds=0,
// lock_timeout_seconds=0, and user_quota=sometimes.
TEST(DaemonRecovery, LoaderRefusalsExitBeforeListeningAndRunNoRecoveryPass) {
    struct Case {
        const char *name;
        const char *key;
        const char *value;
        const char *reason;
    };
    const std::vector<Case> cases{{"reap-zero", "reap_interval_seconds", "0", "reap_interval_seconds must be at least 1"},
                                  {"lock-zero", "lock_timeout_seconds", "0", "lock_timeout_seconds must be at least 1"},
                                  {"quota-sometimes", "user_quota", "\"sometimes\"",
                                   "user_quota must be auto, required or off, got \\\"sometimes\\\""}};
    for (const Case &c : cases) {
        SCOPED_TRACE(c.name);
        ws::test::TempDir dir;
        ASSERT_FALSE(dir.path().empty());
        const Fixture f = make_fixture(dir);
        const std::string doc = replace_value(ws::test::read_file(f.config), c.key, c.value);
        ASSERT_FALSE(doc.empty());
        const std::string config = f.s(std::string("config-") + c.name + ".json");
        put(config, doc);
        const std::string sock = f.s("s/control.sock");
        mkdirs(f.s("s"));
        Log log(f.s(std::string(c.name) + ".err"));
        ASSERT_GE(log.fd(), 0);
        const std::string ready = f.s(std::string("ready-") + c.name);
        Started server;
        EXPECT_FALSE(server.start({"--control", sock, "--ready", ready, "--config", config, "--request-timeout-seconds", "20"},
                                  log, ready));
        const std::string started = log.take();
        EXPECT_NE(started.find("level=ERROR "), std::string::npos) << started;
        EXPECT_NE(started.find("component=workspaced exit=1"), std::string::npos) << started;
        EXPECT_NE(started.find(c.reason), std::string::npos) << started;
        EXPECT_EQ(static_cast<int>(std::count(started.begin(), started.end(), '\n')), 1) << started;
        EXPECT_FALSE(exists(ready));
        EXPECT_FALSE(exists(sock));
        EXPECT_EQ(request_exit(sock, f.root, {"status"}), -1);
        // No start pass ran: every leftover the pass owns remains.
        EXPECT_TRUE(exists(f.state() + "/.alpha.json-123"));
        EXPECT_TRUE(exists(f.state() + "/ups/alpha.json"));
        EXPECT_TRUE(exists(f.state() + "/ups/beta.json"));
        EXPECT_TRUE(exists(f.state() + "/archives/a1.json"));
        EXPECT_TRUE(exists(f.state() + "/releases/gone"));
        EXPECT_TRUE(exists(f.projects() + "/.incoming/sp1"));
        server.stop();
    }
}

} // namespace
