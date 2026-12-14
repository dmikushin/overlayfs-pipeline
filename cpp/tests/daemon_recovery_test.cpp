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
//   (resetBoot runs per start ATTEMPT; recoverStore was run alone here), the
//   store's .store-id and the state's store-id rewritten to one new id, the
//   head gone, a store-losses.jsonl record, both up journals gone with their
//   repositories and claim, the archive journal and partial gone, the
//   release journal gone (its project has no record), the stale temp, spool
//   file and quarantine gone, the
//   fresh ones kept, HEAD.lock kept (sweepGitLocks is not registered), and
//   state/locks/*.up.lock left by the up-lock probes of finishUps and
//   finishReleases.
//
// Lines: one whole stderr of the daemon, emptied after each phase so one
// phase's records are read alone. Open before the fork, so the daemon's fd is
// this file's and a read sees every byte already written (a file the daemon
// kept open, not a pipe a test must not let fill).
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

std::vector<std::string> lines_of(const std::string &text) {
    std::vector<std::string> out;
    std::string::size_type begin = 0;
    while (begin < text.size()) {
        const auto nl = text.find('\n', begin);
        if (nl == std::string::npos) {
            out.push_back(text.substr(begin));
            break;
        }
        out.push_back(text.substr(begin, nl - begin));
        begin = nl + 1;
    }
    return out;
}

std::string join(const std::vector<std::string> &lines, std::string_view sep) {
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i != 0) {
            out += sep;
        }
        out += lines[i];
    }
    return out;
}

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
    bool start(const std::vector<std::string> &flags, Log &log, const std::string &ready) {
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

private:
    pid_t pid_ = -1;
};

// One request over the control socket with the three descriptors on files: the
// reply's exit, or -1 when the reply is not a JSON object with one. ARGV is
// the request's command line.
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
    if (::sendmsg(fd, &msg, 0) == static_cast<ssize_t>(line.size())) {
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
#include "core/journal.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/store_loss.hpp"
#include "corpus_config.hpp"
#include "support.hpp"
#include "sys/stdfs.hpp"

#include <fcntl.h>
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
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr time_t kPast = 120;

bool exists(const std::string &path) {
    struct stat st {};
    return ::lstat(path.c_str(), &st) == 0;
}

void mkdirs(const std::string &path) { ::mkdir(path.c_str(), 0700); }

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
Fixture make_fixture(ws::test::TempDir &dir) {
    Fixture f;
    f.dir = &dir;
    f.root = dir.path();
    f.config = ws::test::write_corpus_config(f.root);
    const std::string st = f.state();
    const std::string pj = f.projects();
    mkdirs(st + "/ups");
    mkdirs(st + "/archives");
    mkdirs(st + "/releases");
    mkdirs(st + "/claims");
    mkdirs(st + "/leases");
    mkdirs(st + "/mnt");
    mkdirs(pj + "/.incoming");
    // A state written under another boot (resetBoot's first branch).
    put(st + "/boot-id", "00000000-0000-0000-0000-000000000000\n");
    // The store's id no longer matches the recorded one: a loss.
    put(st + "/store-id", "11111111111111111111111111111111\n");
    put(f.s("root/.store-id"), "22222222222222222222222222222222\n");
    put(st + "/head", "not a snapshot\n");
    // resetBoot removes every lease and mount point of the old boot.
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

// The start through the socket: wscore_control --config over the fixture
// above, one status request, and the leftovers of the wired steps are gone.
// This is serve()'s wiring of recover_store, load_restores and the first
// recovery pass (daemon.go startAttempt and startMaintenance, before the first
// request), which the two tests above reach only by calling the functions
// themselves. The socket starts the daemon here as Go's does: recoverStore
// marks the first boot, so the fixture's old lease and mount point stay
// (resetBoot keeps them under "no boot id recorded", storeloss.go:238), and
// the pass sweeps the store-loss journal it wrote.
TEST(DaemonRecovery, ServeStartSweepsTheLeftoversAndAnswersStatus) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir);
    const std::string sock = f.s("s/control.sock");
    mkdirs(f.s("s"));
    Log log(f.s("server.err"));
    ASSERT_GE(log.fd(), 0);
    const std::string ready = f.s("ready");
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
    // The boot and store decisions of a first start over another boot's
    // state: the old lease and mount point are kept, because the recovery
    // recorded this boot rather than clearing the previous one.
    EXPECT_TRUE(exists(f.state() + "/leases/orphan.lease"));
    EXPECT_TRUE(exists(f.state() + "/mnt/orphan"));
    // The request left no refusal on the server's stderr: the daemon's start
    // is not the program's refusal stream.
    const std::string served = log.take();
    EXPECT_EQ(served.find("control: refusing"), std::string::npos) << served;
    const pid_t was = server.pid();
    server.stop();
    EXPECT_NE(::kill(was, 0), 0) << "the server outlived its stop";
}

// reap_interval_seconds below 1 is a document Go's loader refuses: validate
// says "reap_interval_seconds must be at least 1" (config.go:399-400), and
// Go's start loads the document with loadConfig before it serves (main.go:366),
// so its daemon exits 1 and writes the loader's record on stderr; no recovery
// pass runs. This server keeps serving (the corpus's refused-document
// contract) and therefore runs NO pass either, since a pass on a 0-second
// interval is a wakeup storm and Go has no ticker on that document (measured:
// 0 s wait_for ~1M wakeups/s).
TEST(DaemonRecovery, ReapIntervalBelowOneRunsNoRecoveryPass) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const Fixture f = make_fixture(dir);
    const std::string body = ws::test::read_file(f.config);
    std::string doc = body;
    const auto at = doc.find("\"reap_interval_seconds\": 3600");
    ASSERT_NE(at, std::string::npos) << doc;
    doc.replace(at, std::strlen("\"reap_interval_seconds\": 3600"), "\"reap_interval_seconds\": 0");
    const std::string zero = f.s("config-zero.json");
    put(zero, doc);
    const std::string sock = f.s("s/control.sock");
    mkdirs(f.s("s"));
    Log log(f.s("zero.err"));
    ASSERT_GE(log.fd(), 0);
    const std::string ready = f.s("ready-zero");
    Started server;
    ASSERT_TRUE(server.start({"--control", sock, "--ready", ready, "--config", zero, "--request-timeout-seconds", "20"},
                             log, ready))
        << "the server did not start: " << log.take();
    // A status request: the request child reads this document, finds the
    // loader's refusal in it, and answers exit 1 with the record on the
    // request's stderr; the server relays that code.
    EXPECT_EQ(request_exit(sock, f.root, {"status"}), 1);
    // Go's sentence is the start's record, as Go's own log carries it: the
    // loader refuses the document before any pass could run.
    const std::string started = log.take();
    EXPECT_NE(started.find("reap_interval_seconds must be at least 1"), std::string::npos) << started;
    // No pass ran: every leftover the pass owns is still there (the store
    // recovery still runs, at startAttempt, before the loader's refusal
    // matters; its own journalling is not asserted here).
    EXPECT_TRUE(exists(f.state() + "/.alpha.json-123"));
    EXPECT_TRUE(exists(f.state() + "/ups/alpha.json"));
    EXPECT_TRUE(exists(f.state() + "/ups/beta.json"));
    EXPECT_TRUE(exists(f.state() + "/archives/a1.json"));
    EXPECT_TRUE(exists(f.state() + "/releases/gone"));
    EXPECT_TRUE(exists(f.projects() + "/.incoming/sp1"));
    server.stop();
}

} // namespace
