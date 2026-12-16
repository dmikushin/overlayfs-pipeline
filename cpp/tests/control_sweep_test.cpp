// SPDX-License-Identifier: GPL-2.0-or-later
//
// The sweep command around the sweep (control_sweep.hpp): the request child
// run as the server runs it, `<control> --request-stub sweep -config FILE ...`
// with the daemon's request environment, against a real store in a temp
// directory. What is checked is the command boundary: the result line, the
// names the plan removes, the exit status, the refusals (the config, the
// command line, the store), the quiet request's silence, and that the sweep
// went through ws::gc_sweep (the removal, the lease prune, the maintenance
// stamp).
//
// Every expected line below is Go's own output for the same command, recorded
// on this host by the w8a5 probe (/home/marcusmae/scratch/wst/w8a5/goprobe/
// f2_sweep.sh, f3_order.sh; Go built from this tree). The expected text is
// Go's with time, invocation and pid folded to <time>, <invocation> and <pid>
// -- the fold the recorder applied to its own Go lines, applied by fold()
// below to the child's line the same way, so the two are compared as Go
// wrote them and not as this build does.

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <thread>
#include <fstream>
#include <string>
#include <vector>

#include "core/snapstore.hpp"
#include "support.hpp"

#ifndef WS_CONTROL
#error "WS_CONTROL: the path of the wscore_control binary, for its request child"
#endif

namespace {

struct ChildRun {
    int code = -1;
    std::string out;
    std::string err;
};

// The control binary's request child with ENV added to this process's
// environment. It uses Go's supervisor command shape, `<self> COMMAND -config
// FILE ARGV...`, so this checks control_main's adapter keeps COMMAND before
// request_main parses the command flags.
ChildRun request_child(const std::vector<std::string> &argv, const std::vector<std::pair<std::string, std::string>> &env) {
    ChildRun run;
    ws::test::TempDir dir;
    const std::string out_path = dir("stdout");
    const std::string err_path = dir("stderr");
    const int out = ::open(out_path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    const int err = ::open(err_path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() != parent) {
            ::_exit(127);
        }
        ::dup2(out, STDOUT_FILENO);
        ::dup2(err, STDERR_FILENO);
        for (const auto &kv : env) {
            ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
        }
        std::vector<char *> argv_p;
        argv_p.push_back(const_cast<char *>(WS_CONTROL));
        for (const std::string &a : argv) {
            argv_p.push_back(const_cast<char *>(a.c_str()));
        }
        argv_p.push_back(nullptr);
        ::execv(WS_CONTROL, argv_p.data());
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    ::close(out);
    ::close(err);
    run.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    run.out = ws::test::read_file(out_path);
    run.err = ws::test::read_file(err_path);
    return run;
}

// One line with its volatile values folded, as the Go probe folded its own
// lines: the record's time= token to time=<time>, invocation= to
// <invocation> and pid= to <pid>. Everything else stays the bytes written.
std::string fold(std::string line) {
    const auto fold_token = [&line](const std::string &key, const std::string &to) {
        for (std::size_t k = line.find(key); k != std::string::npos; k = line.find(key, k + to.size())) {
            const std::size_t stop = line.find(' ', k);
            line.replace(k, (stop == std::string::npos ? line.size() : stop) - k, to);
        }
    };
    fold_token("time=", "time=<time>");
    fold_token("invocation=", "invocation=<invocation>");
    fold_token("pid=", "pid=<pid>");
    return line;
}

// stderr split into lines, each folded. A trailing newline makes no empty
// last line (the probes compared the lines Go wrote, the newline apart).
std::vector<std::string> lines_of(const std::string &stderr) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at < stderr.size();) {
        const std::size_t nl = stderr.find('\n', at);
        const std::size_t end = nl == std::string::npos ? stderr.size() : nl;
        out.push_back(fold(stderr.substr(at, end - at)));
        at = end + 1;
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> daemon_env() {
    return {{"BUILD_SNAPSHOTTER_REQUEST", "0123456789ab"}};
}

// The id line the daemon's setupLogging writes for a request that names one
// (ops.go:99-107): Go's own line, measured (w8a5 probe f2_sweep.sh), with the
// id the request has.
constexpr const char *kIdLine = "workspaced: request 0123456789ab (explain: workspaced explain 0123456789ab)";

// A config valid for Go's loader as well as this one (config.go:300-417): the
// keys the sweep reads, and the ones validate requires, which Go refuses at
// their zero (measured: the w8a Go probe s9_config.py's "all-missing" case
// names lock_timeout_seconds and sweep_timeout_seconds). A fixture missing
// one of these is a config Go refuses and this loader refuses too.
std::string write_config(const ws::test::TempDir &dir, std::string_view extra = {}) {
    const std::string root = dir.path();
    const std::string path = root + "/config.json";
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << "{\"root\":\"" << root << "/root\",\"socket\":\"" << root << "/s/plugin.sock\",\"state\":\"" << root
         << "/state\",\"view\":\"" << root << "/view\",\"log_file\":\"" << root << "/audit.jsonl\",\"projects\":\""
         << root << "/projects\",\"project_paths\":[\"" << root << "/src\"],\"control\":\"" << root
         << "/s/control.sock\",\"lock_timeout_seconds\":600,\"sweep_timeout_seconds\":60,\"log_max_bytes\":4096,"
         << "\"log_keep\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,"
         << "\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,"
         << "\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":2" << extra << "}\n";
    return path;
}

bool contains(const std::string &haystack, const std::string &needle) {
    return haystack.find(needle) != std::string::npos;
}

// Go's dial(cfg) probes a real plugin before sweep: after connecting it writes
// readinessProbe and accepts the plugin's "ok\n" readiness reply. The sweep
// fixture owns a metadata store directly, so it provides precisely that
// readiness endpoint without starting a daemon or touching a live socket.
class ReadyPlugin {
public:
    explicit ReadyPlugin(const std::string &path) : path_(path), fd_(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        EXPECT_GE(fd_, 0);
        std::filesystem::create_directories(std::filesystem::path(path).parent_path());
        sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        EXPECT_LT(path.size(), sizeof addr.sun_path);
        std::memcpy(addr.sun_path, path.data(), path.size());
        EXPECT_EQ(::bind(fd_, reinterpret_cast<const sockaddr *>(&addr), sizeof addr), 0) << std::strerror(errno);
        EXPECT_EQ(::listen(fd_, 1), 0) << std::strerror(errno);
        thread_ = std::thread([this] {
            const int peer = ::accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
            if (peer < 0) return;
            std::array<char, 256> bytes {};
            (void)::read(peer, bytes.data(), bytes.size());
            static constexpr char reply[] = "ok\n";
            (void)::write(peer, reply, sizeof(reply) - 1);
            ::close(peer);
        });
    }

    ~ReadyPlugin() {
        if (fd_ >= 0) ::close(fd_);
        if (thread_.joinable()) thread_.join();
        (void)::unlink(path_.c_str());
    }

private:
    std::string path_;
    int fd_ = -1;
    std::thread thread_;
};

void commit_snapshot(ws::SnapshotStore &store, const std::string &name, const std::string &parent) {
    const std::string active = name + "-active";
    if (auto prepared = store.prepare(active, parent); !prepared) {
        ADD_FAILURE() << "prepare " << name << ": " << prepared.error().text;
        return;
    }
    if (auto committed = store.commit(name, active); !committed) {
        ADD_FAILURE() << "commit " << name << ": " << committed.error().text;
    }
}

// The lease file Go's daemon keeps for a snapshot (gc.go:125-142's
// <state>/leases/<key>.lease), empty, as `serve` leaves it: the w8a5 probe's
// store has one per snapshot (pop/state/leases/{alpha,beta,rootname}.lease)
// and Go's -apply over it removes the two of the removed tree
// (leases_removed=2, f2_sweep.sh). This store writes none of its own, so the
// fixture lays them out.
void lease_file(const ws::test::TempDir &dir, const std::string &key) {
    std::filesystem::create_directories(dir("state/leases"));
    std::ofstream file(dir("state/leases/" + key + ".lease"), std::ios::binary | std::ios::trunc);
}

std::vector<std::string> lease_names(const ws::test::TempDir &dir) {
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(dir("state/leases"), ec)) {
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::vector<std::string> names_of(ws::SnapshotStore &store) {
    std::vector<std::string> names;
    auto walked = store.walk([&](const ws::SnapInfo &info) -> std::expected<void, ws::SnapError> {
        names.push_back(info.name);
        return {};
    });
    EXPECT_TRUE(walked) << (walked ? "" : walked.error().text);
    std::sort(names.begin(), names.end());
    return names;
}

ws::SnapshotStore open_store(const std::string &root) {
    auto opened = ws::SnapshotStore::open_meta(root);
    EXPECT_TRUE(opened) << (opened ? "" : opened.error().text);
    return opened ? std::move(*opened) : ws::SnapshotStore{};
}

// The store the w8a5 probe swept: rootname over alpha and beta, each over the
// empty parent, the three lease files beside it (f2_sweep.sh's `pop`).
void populate(const ws::test::TempDir &dir) {
    ws::SnapshotStore store = open_store(dir("root"));
    commit_snapshot(store, "alpha", "");
    commit_snapshot(store, "beta", "");
    commit_snapshot(store, "rootname", "");
    store.close();
    for (const char *key : {"alpha", "beta", "rootname"}) {
        lease_file(dir, key);
    }
}

} // namespace

// The corpus case (tests/protocol/sweep.golden), without the config file:
// nothing to plan from is the command's own refusal, exit 1, with the result
// line Go prints before it.
// Go probe4's orphan fixture: planSweep logs each unmanaged snapshot as it
// encounters it, then refuses when protecting an unmanaged active reaches its
// missing parent. Its WARN records precede the request error on both stderr
// and audit; a result-only plan would lose them on the refusal path.
TEST(ControlSweepGoValues, AnUnmanagedSnapshotWarningPrecedesItsPlanRefusal) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    ReadyPlugin plugin(dir("s/plugin.sock"));
    {
        ws::SnapshotStore store = open_store(dir("root"));
        commit_snapshot(store, "free", "");
        ASSERT_TRUE(store.prepare("stray-active", "free"));
        store.close();
    }
    const std::string metadata = dir("root/metadata.db");
    std::string bytes = ws::test::read_file(metadata);
    ASSERT_NE(bytes.find("\"parent\":\"free\""), std::string::npos);
    bytes.replace(bytes.find("\"parent\":\"free\""), std::string("\"parent\":\"free\"").size(),
                  "\"parent\":\"gone\"");
    std::ofstream(metadata, std::ios::binary | std::ios::trunc) << bytes;

    const ChildRun run = request_child({"sweep", "-apply", "-config", config, "free"}, daemon_env());
    EXPECT_EQ(run.code, 1) << run.err;
    EXPECT_EQ(run.out, "kept=0 eligible=0 removed=0 failed=0 left=0 leases_removed=0 apply=true\n");
    EXPECT_EQ(lines_of(run.err),
              (std::vector<std::string>{
                  kIdLine,
                  "time=<time> level=WARN msg=\"unmanaged non-committed snapshot kept\" component=workspaced op=sweep "
                  "request=0123456789ab invocation=<invocation> pid=<pid> snapshot=stray-active kind=Active",
                  "time=<time> level=ERROR msg=\"protected snapshot or ancestor \\\"gone\\\" is missing; refusing deletion\" "
                  "component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=1"}))
        << run.err;
}

TEST(ControlSweepGoValues, NoRootsIsExitOneWithTheResultLine) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    const ChildRun run = request_child({"sweep", "-config", config}, daemon_env());
    EXPECT_EQ(run.code, 1) << run.err;
    EXPECT_EQ(run.out, "kept=0 eligible=0 removed=0 failed=0 left=0 leases_removed=0 apply=false\n");
    EXPECT_TRUE(contains(run.err, std::string(kIdLine) + "\n")) << run.err;
    const std::string refusal =
        "msg=\"sweep has no roots (no head, no config protect, no project generation, no arguments); refusing to "
        "reclaim every unleased snapshot without -everything\"";
    EXPECT_TRUE(contains(run.err, refusal)) << run.err;
    EXPECT_TRUE(contains(run.err, " level=ERROR ")) << run.err;
    EXPECT_TRUE(contains(run.err, " component=workspaced op=sweep request=0123456789ab invocation=")) << run.err;
    EXPECT_TRUE(contains(run.err, " exit=1\n")) << run.err;
}

// A dry run over the probe's store: the request child prints the first
// batch's plan names before the result line and removes nothing. Go's own
// output for these two lines over this store is the w8a5 probe's
// socket-dry / operator-dry rows (f2_sweep.sh): "alpha\nbeta\nkept=1
// eligible=2 removed=0 failed=0 left=0 leases_removed=0 apply=false", exit 0,
// the id line, then "sweep planned" and "sweep finished" on stderr.
TEST(ControlSweepGoValues, ADryRunPrintsThePlanNamesThenTheResultLine) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    populate(dir);
    ReadyPlugin plugin(dir("s/plugin.sock"));
    const ChildRun run = request_child({"sweep", "-config", config, "rootname"}, daemon_env());
    EXPECT_EQ(run.code, 0) << run.err;
    EXPECT_EQ(run.out, "alpha\nbeta\nkept=1 eligible=2 removed=0 failed=0 left=0 leases_removed=0 apply=false\n");
    // The whole of stderr: Go writes these three lines and no other (w8a5
    // probe f2_sweep.sh, operator-dry, Go's record with its time, invocation
    // and pid folded by the recorder).
    EXPECT_EQ(lines_of(run.err),
              (std::vector<std::string>{
                  kIdLine,
                  "time=<time> level=INFO msg=\"sweep planned\" component=workspaced op=sweep "
                  "request=0123456789ab invocation=<invocation> pid=<pid> roots=rootname kept=1 eligible=2 "
                  "apply=false",
                  "time=<time> level=INFO msg=\"sweep finished\" component=workspaced op=sweep "
                  "request=0123456789ab invocation=<invocation> pid=<pid> kept=1 eligible=2 removed=0 failed=0 "
                  "leases_removed=0 apply=false"}))
        << run.err;
    ws::SnapshotStore store = open_store(dir("root"));
    EXPECT_EQ(names_of(store), (std::vector<std::string>{"alpha", "beta", "rootname"}));
    store.close();
    // A dry run prunes nothing: all three lease files stay.
    EXPECT_EQ(lease_names(dir), (std::vector<std::string>{"alpha.lease", "beta.lease", "rootname.lease"}));
}

// A quiet request is told nothing (ops.go:105): no id line, the log line
// still (w8a5 probe f2_sweep.sh's socket-quiet row: records equal to the
// naming request's, the id line absent).
TEST(ControlSweepGoValues, QuietRequestHasNoIdLine) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    auto env = daemon_env();
    env.emplace_back("BUILD_SNAPSHOTTER_REQUEST_QUIET", "1");
    const ChildRun run = request_child({"sweep", "-config", config}, env);
    EXPECT_EQ(run.code, 1) << run.err;
    EXPECT_FALSE(contains(run.err, "workspaced: request")) << run.err;
    EXPECT_TRUE(contains(run.err, "sweep has no roots")) << run.err;
    EXPECT_TRUE(contains(run.err, " op=sweep request=0123456789ab invocation=")) << run.err;
}

// -apply: the plan's names are printed first, one per line, then the result
// line that counts them (main.go:540-545), the names are removed leaf-first,
// the removed tree's lease files are pruned and the maintenance stamp is
// written.
//
// Go's own output over the probe's store (w8a5 probe f2_sweep.sh,
// operator-apply): stdout "alpha\nbeta\nkept=1 eligible=2 removed=2 failed=0
// left=0 leases_removed=2 apply=true\n", and stderr the id line, "sweep
// planned", one "snapshot removed" per name in removal order, and "sweep
// finished".
TEST(ControlSweepGoValues, ApplyPrintsTheNamesThenRemovesThemAndStamps) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    populate(dir);
    ReadyPlugin plugin(dir("s/plugin.sock"));
    const ChildRun run = request_child({"sweep", "-apply", "-config", config, "rootname"}, daemon_env());
    EXPECT_EQ(run.code, 0) << run.err;
    EXPECT_EQ(run.out, "alpha\nbeta\nkept=1 eligible=2 removed=2 failed=0 left=0 leases_removed=2 apply=true\n");
    EXPECT_EQ(lines_of(run.err),
              (std::vector<std::string>{
                  kIdLine,
                  "time=<time> level=INFO msg=\"sweep planned\" component=workspaced op=sweep "
                  "request=0123456789ab invocation=<invocation> pid=<pid> roots=rootname kept=1 eligible=2 "
                  "apply=true",
                  "time=<time> level=INFO msg=\"snapshot removed\" component=workspaced op=sweep "
                  "request=0123456789ab invocation=<invocation> pid=<pid> snapshot=alpha kind=Committed parent=\"\"",
                  "time=<time> level=INFO msg=\"snapshot removed\" component=workspaced op=sweep "
                  "request=0123456789ab invocation=<invocation> pid=<pid> snapshot=beta kind=Committed parent=\"\"",
                  "time=<time> level=INFO msg=\"sweep finished\" component=workspaced op=sweep "
                  "request=0123456789ab invocation=<invocation> pid=<pid> kept=1 eligible=2 removed=2 failed=0 "
                  "leases_removed=2 apply=true"}))
        << run.err;
    ws::SnapshotStore store = open_store(dir("root"));
    EXPECT_EQ(names_of(store), (std::vector<std::string>{"rootname"}));
    store.close();
    // `kept` stays, and its lease with it: the operator named it as a root.
    EXPECT_EQ(lease_names(dir), (std::vector<std::string>{"rootname.lease"}));
    const std::string stamp = ws::test::read_file(dir("state/maintenance.stamp"));
    EXPECT_FALSE(stamp.empty()) << "the sweep writes state/maintenance.stamp";
    EXPECT_EQ(stamp.find_first_not_of("0123456789\n"), std::string::npos) << stamp;
    EXPECT_EQ(stamp.back(), '\n') << stamp;
}

// A flag the command does not take is Go's flag refusal and exit 2: the
// flag package's own line, then the command's usage as it prints it ("Usage
// of sweep:" and its three flags), then the error logged as it is (no
// command prefix; main.go:350-354, 415). The refusal happens before
// setupLogging (main.go:386), so there is no id line and the record carries
// no op, request, invocation or pid: Go's own output on this host for the
// same command at the top of a daemon request (w8a5 probe f3_order.sh,
// flag-unknown-top) is exactly these bytes, on stderr, nothing on stdout.
TEST(ControlSweepGoValues, UnknownFlagIsExitTwo) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    const ChildRun run = request_child({"sweep", "-verbose", "-config", config}, daemon_env());
    EXPECT_EQ(run.code, 2) << run.err;
    EXPECT_EQ(run.out, "") << run.out;
    EXPECT_EQ(lines_of(run.err),
              (std::vector<std::string>{
                  "flag provided but not defined: -verbose",
                  "Usage of sweep:",
                  "  -apply",
                  "    \tperform removals; without it only the plan is printed",
                  "  -config string",
                  "    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)",
                  "  -everything",
                  "    \tallow a sweep with no roots at all",
                  "time=<time> level=ERROR msg=\"flag provided but not defined: -verbose\" component=workspaced "
                  "exit=2"}))
        << run.err;
}

// -h and -help are flag.ErrHelp: the usage alone, once, and exit 0 (the
// dispatch returns nil on ErrHelp, main.go:350-353). The usage is printed
// before setupLogging, so no id line precedes it: Go's own output on this
// host at the top of a daemon request for `sweep -h -config FILE` is the
// usage on stderr, nothing on stdout, exit 0 (w8a5 probe f3_order.sh,
// help-h-top).
TEST(ControlSweepGoValues, HelpPrintsTheUsageOnceAndExitsZero) {
    for (const char *flag : {"-h", "-help"}) {
        ws::test::TempDir dir;
        const std::string config = write_config(dir);
        const ChildRun run = request_child({"sweep", flag, "-config", config}, daemon_env());
        EXPECT_EQ(run.code, 0) << flag << ": " << run.err;
        EXPECT_EQ(run.out, "") << flag << run.out;
        EXPECT_EQ(run.err,
                  "Usage of sweep:\n"
                  "  -apply\n"
                  "    \tperform removals; without it only the plan is printed\n"
                  "  -config string\n"
                  "    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
                  "  -everything\n"
                  "    \tallow a sweep with no roots at all\n")
            << flag;
    }
}

// No -config and no $BUILD_SNAPSHOTTER_CONFIG is Go's loadConfig usage
// refusal (config.go:243), exit 2, recorded before setupLogging, so no id
// line and no op/request/invocation/pid. (Go's dispatch has one earlier gate:
// a client command with none named is the workspace program's, main.go:238-246.
// This case is the operator's own `sweep` with the flag and the variable both
// absent but the daemon's request context present, which is the config
// loader's own refusal; the gate's sentence is not exercised here.)
TEST(ControlSweepGoValues, MissingConfigIsExitTwo) {
    ws::test::TempDir dir;
    auto env = daemon_env();
    env.emplace_back("BUILD_SNAPSHOTTER_CONFIG", "");
    const ChildRun run = request_child({"sweep"}, env);
    EXPECT_EQ(run.code, 2) << run.err;
    EXPECT_TRUE(contains(run.err, "msg=\"no config: pass -config or set $BUILD_SNAPSHOTTER_CONFIG (create "
                                  "one with `init`)\""))
        << run.err;
    EXPECT_FALSE(contains(run.err, "workspaced: request")) << run.err;
}

// A store that does not open is Go's "open snapshot store" sentence with
// exit 1 and no result line. A config key the struct does not have is the
// config loader's refusal, exit 1 (ControlSweep.ConfigRefusalsAreGoS, from
// the Go probe).
TEST(ControlSweepGoValues, UnopenableStoreIsRefused) {
    ws::test::TempDir store_dir;
    std::ofstream file(store_dir("root"), std::ios::binary | std::ios::trunc);
    file << "not a directory\n";
    file.close();
    const std::string config = write_config(store_dir);
    const ChildRun store_run = request_child({"sweep", "-config", config}, daemon_env());
    EXPECT_EQ(store_run.code, 1) << store_run.err;
    EXPECT_TRUE(contains(store_run.err, "open snapshot store " + store_dir("root") + ": ")) << store_run.err;
    EXPECT_TRUE(store_run.out.empty()) << store_run.out;
}
