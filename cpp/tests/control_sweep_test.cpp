// SPDX-License-Identifier: GPL-2.0-or-later
//
// The sweep command around the sweep (control_sweep.hpp): the request child
// run as the server runs it, `<control> --request-stub sweep -config FILE ...`
// with the daemon's request environment, against a real store in a temp
// directory. What is checked is the command boundary: the result line, the
// names the plan removes, the exit status, the refusals (the config, the
// command line, the store), the quiet request's silence, and that the sweep
// went through ws::gc_sweep (the removal and the maintenance stamp).

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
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
// environment: the server execs `<self> --request-stub <argv...>` after
// scrub_env, and the testhooks build keeps every variable.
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
        argv_p.push_back(const_cast<char *>("--request-stub"));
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

std::vector<std::pair<std::string, std::string>> daemon_env() {
    return {{"BUILD_SNAPSHOTTER_REQUEST", "0123456789ab"}};
}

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

} // namespace

// The corpus case (tests/protocol/sweep.golden), without the config file:
// nothing to plan from is the command's own refusal, exit 1, with the result
// line Go prints before it.
TEST(ControlSweep, NoRootsIsExitOneWithTheResultLine) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    const ChildRun run = request_child({"sweep", "-config", config}, daemon_env());
    EXPECT_EQ(run.code, 1) << run.err;
    EXPECT_EQ(run.out, "kept=0 eligible=0 removed=0 failed=0 left=0 leases_removed=0 apply=false\n");
    EXPECT_TRUE(contains(run.err, "workspaced: request 0123456789ab (explain: workspaced explain 0123456789ab)\n"))
        << run.err;
    const std::string refusal =
        "msg=\"sweep has no roots (no head, no config protect, no project generation, no arguments); refusing to "
        "reclaim every unleased snapshot without -everything\"";
    EXPECT_TRUE(contains(run.err, refusal)) << run.err;
    EXPECT_TRUE(contains(run.err, " level=ERROR ")) << run.err;
    EXPECT_TRUE(contains(run.err, " component=workspaced op=sweep request=0123456789ab invocation=")) << run.err;
    EXPECT_TRUE(contains(run.err, " exit=1\n")) << run.err;
}

// The socket shape over a store with removable snapshots: the request child
// prints the first batch's plan names before the result line, as Go's daemon
// does for the same request (the w8a Go probe s1_names.sh, socket shape:
// stdout "alpha\nbeta\nkept=1 eligible=2 removed=0 failed=0 left=0
// leases_removed=0 apply=false\n", exit 0), and removes nothing.
TEST(ControlSweep, ADryRunPrintsThePlanNamesThenTheResultLine) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    {
        ws::SnapshotStore store = open_store(dir("root"));
        commit_snapshot(store, "alpha", "");
        commit_snapshot(store, "beta", "");
        commit_snapshot(store, "rootname", "");
        store.close();
    }
    const ChildRun run = request_child({"sweep", "-config", config, "rootname"}, daemon_env());
    EXPECT_EQ(run.code, 0) << run.err;
    EXPECT_EQ(run.out, "alpha\nbeta\nkept=1 eligible=2 removed=0 failed=0 left=0 leases_removed=0 apply=false\n");
    ws::SnapshotStore store = open_store(dir("root"));
    EXPECT_EQ(names_of(store), (std::vector<std::string>{"alpha", "beta", "rootname"}));
    store.close();
}

// A quiet request is told nothing (ops.go:105): no id line, the log line
// still.
TEST(ControlSweep, QuietRequestHasNoIdLine) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    auto env = daemon_env();
    env.emplace_back("BUILD_SNAPSHOTTER_REQUEST_QUIET", "1");
    const ChildRun run = request_child({"sweep", "-config", config}, env);
    EXPECT_EQ(run.code, 1) << run.err;
    EXPECT_FALSE(contains(run.err, "workspaced: request")) << run.err;
    EXPECT_TRUE(contains(run.err, "sweep has no roots")) << run.err;
}

// -apply as the operator's own command line: the plan's names are printed
// first, one per line, then the result line that counts them (main.go:540-545),
// the names are removed leaf-first, and the maintenance stamp is written.
//
// What Go prints for this command line on this store, recorded by the w8a
// Go probe s1_names.sh (direct shape, the same layout, root `rootname` over
// alpha and beta): "alpha\nbeta\nkept=1 eligible=2 removed=2 failed=0 left=0
// leases_removed=0 apply=true\n", exit 0.
TEST(ControlSweep, ApplyPrintsTheNamesThenRemovesThemAndStamps) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    {
        ws::SnapshotStore store = open_store(dir("root"));
        commit_snapshot(store, "alpha", "");
        commit_snapshot(store, "beta", "");
        commit_snapshot(store, "rootname", "");
        store.close();
    }
    const ChildRun run = request_child({"sweep", "-apply", "-config", config, "rootname"}, daemon_env());
    EXPECT_EQ(run.code, 0) << run.err;
    EXPECT_EQ(run.out, "alpha\nbeta\nkept=1 eligible=2 removed=2 failed=0 left=0 leases_removed=0 apply=true\n");
    ws::SnapshotStore store = open_store(dir("root"));
    EXPECT_EQ(names_of(store), (std::vector<std::string>{"rootname"}));
    store.close();
    // `kept` stays: the operator named it as a root.
    const std::string stamp = ws::test::read_file(dir("state/maintenance.stamp"));
    EXPECT_FALSE(stamp.empty()) << "the sweep writes state/maintenance.stamp";
    EXPECT_EQ(stamp.find_first_not_of("0123456789\n"), std::string::npos) << stamp;
    EXPECT_EQ(stamp.back(), '\n') << stamp;
}

// A flag the command does not take is Go's flag refusal and exit 2.
TEST(ControlSweep, UnknownFlagIsExitTwo) {
    ws::test::TempDir dir;
    const std::string config = write_config(dir);
    const ChildRun run = request_child({"sweep", "-verbose", "-config", config}, daemon_env());
    EXPECT_EQ(run.code, 2) << run.err;
    EXPECT_TRUE(contains(run.err, "flag provided but not defined: -verbose\n")) << run.err;
    EXPECT_TRUE(contains(run.err, "usage: workspaced COMMAND")) << run.err;
    // The sentence Go writes there has the program's prefix (an error the
    // command returns is logged as it is; main.go:415): this one names the
    // failure, not the command.
    EXPECT_TRUE(contains(run.err, " level=ERROR msg=\"sweep: flag provided but not defined: -verbose\""))
        << run.err;
    EXPECT_TRUE(contains(run.err, " exit=2\n")) << run.err;
    EXPECT_TRUE(run.out.empty()) << run.out;
}

// No -config and no $BUILD_SNAPSHOTTER_CONFIG is Go's loadConfig usage
// refusal (config.go:243), exit 2.
TEST(ControlSweep, MissingConfigIsExitTwo) {
    ws::test::TempDir dir;
    auto env = daemon_env();
    env.emplace_back("BUILD_SNAPSHOTTER_CONFIG", "");
    const ChildRun run = request_child({"sweep"}, env);
    EXPECT_EQ(run.code, 2) << run.err;
    EXPECT_TRUE(contains(run.err, "msg=\"no config: pass -config or set $BUILD_SNAPSHOTTER_CONFIG (create "
                                  "one with `init`)\""))
        << run.err;
}

// A config key the struct does not have is refused (DisallowUnknownFields),
// and a store that does not open is Go's "open snapshot store" sentence with
// exit 1 and no result line.
TEST(ControlSweep, BadConfigAndUnopenableStoreAreRefused) {
    ws::test::TempDir dir;
    const std::string unknown = write_config(dir, ",\"no_such_key\":1");
    const ChildRun config_run = request_child({"sweep", "-config", unknown}, daemon_env());
    EXPECT_EQ(config_run.code, 2) << config_run.err;
    // slog quotes the sentence, so the inner quotes are backslashed.
    EXPECT_TRUE(contains(config_run.err, "msg=\"config loader: parse " + unknown +
                                             ": json: unknown field \\\"no_such_key\\\"\""))
        << config_run.err;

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
