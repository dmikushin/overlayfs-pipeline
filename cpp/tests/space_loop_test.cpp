// SPDX-License-Identifier: GPL-2.0-or-later
//
// The space loop: space_loop_start's folder booking, space_loop_once's
// published view (its keys and values, and the bytes publish wrote), the view
// read back by a real control server's status, status's memory_limit_bytes
// only when the view carries a cap, setupJobCgroups' delegation sentence
// (the check only), and spaceSampleInterval's tick in SpaceLoopRunner.
//
// The expectations of the fixture's values are Go's: the probe in
// ~/scratch/overlayfs-pipeline/probe/w9f is a copy of internal/engine that runs
// Go's own startSpaceLoop on the same fixture and writes the comparison to
// ~/scratch/wst/w9f/probe/w9h-*.log; it has no C++ in it.

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "core/commands.hpp"
#include "core/json_go.hpp"
#include "core/space_ledger.hpp"
#include "core/space_loop.hpp"
#include "core/space_sample.hpp"
#include "server.hpp"
#include "support.hpp"

namespace {

namespace fs = std::filesystem;
using ws::commands::EngineConfig;
using ws::SpaceLoopInputs;
using ws::SpaceLoopOnce;
using ws::SpaceLoopState;

std::string read_text(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_text(const std::string &path, const std::string &text) {
    std::filesystem::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

std::string folder_record(const std::string &id, const std::string &project, uint64_t cap) {
    return "{\"id\":\"" + id + "\",\"project\":\"" + project + "\",\"owner_uid\":1000,\"owner_gid\":1000,"
           "\"generation\":\"alpha.3.git-" + std::string(40, 'a') +
           "\",\"lowers\":[],\"view\":\"\",\"views\":1,\"mount\":\"/home/marcusmae/f/" + id +
           "\",\"parent\":\"\",\"path_in_container\":\"/w\",\"store\":\"/home/marcusmae/f/store/" + id +
           "\",\"max_upper_bytes\":" + std::to_string(cap) + ",\"trash_max_bytes\":0,"
           "\"created\":\"2026-12-16T00:00:00Z\",\"git\":{\"repo\":\"r\",\"base\":\"b\"}}\n";
}

// The fixture, laid out as probe/w9f/w9f_probe.py lays it out: a store, its
// state with four folder records (two that load, one of the old format, one
// torn), a project that loads, the store's filesystem, and a sampler that
// answers Go's stat, statfs and clock on a host this test does not have.
struct Fixture {
    std::string root;
    SpaceLoopInputs inputs;
    ws::Sampler sampler;

    std::string config() const { return root + "/config.json"; }
};

std::string config_doc(const std::string &d, uint64_t service_memory_max_bytes) {
    return "{\"root\":\"" + d + "/store\",\"socket\":\"" + d + "/s/plugin.sock\",\"control\":\"" + d +
           "/s/control.sock\",\"state\":\"" + d + "/state\",\"view\":\"" + d + "/view\",\"projects\":\"" + d +
           "/projects\",\"log_file\":\"" + d + "/audit.jsonl\",\"user_quota\":\"off\",\"min_free_bytes\":0,"
           "\"max_backend_bytes\":0,\"project_paths\":[\"" + d +
           "/src\"],\"log_max_bytes\":16777216,\"log_keep\":4,\"checkpoint_depth\":2,\"maintenance_every\":1,"
           "\"maintenance_min_interval_seconds\":3600,\"lock_timeout_seconds\":5,\"publication_wait_seconds\":5,"
           "\"max_clients\":8,\"sweep_timeout_seconds\":5,\"reap_interval_seconds\":3600,"
           "\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":1,\"service_memory_max_bytes\":" +
           std::to_string(service_memory_max_bytes) + "}\n";
}

Fixture make_fixture(const ws::test::TempDir &dir, uint64_t service_memory_max_bytes = 65536) {
    Fixture f;
    f.root = dir.path();
    for (const std::string &sub : {"store", "state/folders", "view", "projects", "src/alpha", "s"}) {
        fs::create_directories(fs::path(f.root) / sub);
    }
    write_text(f.root + "/projects/alpha.json",
               "{\"file\":\"version: 1\\nproject: alpha\\npath: " + f.root +
                   "/src/alpha\\n\",\"epoch\":3,\"down\":false}\n");
    write_text(f.root + "/state/folders/f1.json", folder_record("f1", "alpha", uint64_t{1} << 30));
    write_text(f.root + "/state/folders/f2.json", folder_record("f2", "alpha", 0));
    // The getters of a record that predates this release's format (loadFolder
    // refuses it, so startSpaceLoop skips it), and a torn one.
    write_text(f.root + "/state/folders/old.json",
               "{\"id\":\"old\",\"project\":\"alpha\",\"kind\":\"git\",\"max_upper_bytes\":4096}\n");
    write_text(f.root + "/state/folders/broken.json", "{not json\n");
    write_text(f.config(), config_doc(f.root, service_memory_max_bytes));
    f.inputs.root = f.root + "/store";
    f.inputs.engine_paths = {f.root + "/store", f.root + "/state", f.root + "/projects"};
    f.inputs.quota.user_quota = "off";
    f.inputs.service_cgroup = f.root + "/sys/fs/cgroup/svc.scope";
    f.inputs.folder_state_dir = f.root + "/state/folders";
    f.sampler = ws::Sampler::on_this_host();
    f.sampler.clock = [] { return int64_t{1737000000}; };
    f.sampler.statfs = [](std::string_view) {
        ws::FsView v;
        v.size = uint64_t{1000} << 30;
        v.free = uint64_t{600} << 30;
        v.inodes = 1'000'000;
        v.free_inodes = 900'000;
        return v;
    };
    return f;
}

const std::vector<std::string> &view_keys() {
    static const std::vector<std::string> keys = {
        "at",                   "cgroup_delegation", "daemon_memory_current", "daemon_memory_max",
        "fds",                  "filesystems",       "fuse_mount_max",        "fuse_mounts",
        "jobs",                 "mem_headroom",      "mem_source",            "mem_total",
        "memory_short",         "procs",             "psi_cpu_some_avg10",    "psi_memory_some_avg10",
        "reclaim_episodes",     "reclaim_running",   "swap_used"};
    return keys;
}

std::vector<std::string> object_keys(const ws::json::Value &v) {
    std::vector<std::string> keys;
    for (const auto &[key, value] : v.object()) {
        keys.push_back(key);
    }
    return keys;
}

} // namespace

TEST(SpaceLoop, StartBooksTheFoldersThatLoad) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    EXPECT_EQ(state.delegation, "ok"); // inputs.delegation_error is empty
    EXPECT_FALSE(state.running);
    EXPECT_EQ(state.episodes, 0u);
    // Go's bookFolder: two records load, the old-format one and the torn one
    // are skipped, each at max(its cap, 1), on the store's device, "folder
    // cap", created, admitted.
    ASSERT_EQ(state.ledger.live.size(), 2u);
    const uint64_t dev = f.sampler.stat_device(f.root + "/store").value_or(0);
    EXPECT_EQ(state.ledger.live[0].id, 1u);
    EXPECT_EQ(state.ledger.live[0].kind, "folder");
    EXPECT_EQ(state.ledger.live[0].project, "alpha");
    EXPECT_EQ(state.ledger.live[0].key, "f1");
    EXPECT_EQ(state.ledger.live[0].reserve, uint64_t{1} << 30);
    EXPECT_EQ(state.ledger.live[0].basis, "folder cap");
    EXPECT_TRUE(state.ledger.live[0].created);
    EXPECT_EQ(state.ledger.live[0].dev, dev);
    EXPECT_EQ(state.ledger.live[1].id, 2u);
    EXPECT_EQ(state.ledger.live[1].key, "f2");
    EXPECT_EQ(state.ledger.live[1].reserve, 1u); // max(0, 1)
    EXPECT_TRUE(state.ledger.queue.empty());
}

TEST(SpaceLoop, StartSaysWhyTheLeafIsNotCapped) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    f.inputs.delegation_error = "per-job cgroups unavailable under /svc: the memory controller is not delegated";
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    EXPECT_EQ(state.delegation,
              "cgroup delegation missing: the unit needs Delegate=yes: per-job cgroups unavailable under /svc: the "
              "memory controller is not delegated");
}

TEST(SpaceLoop, OneIterationPublishesTheView) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    const std::string path = f.root + "/state/space.json";
    auto once = ws::space_loop_once(state, f.inputs, f.sampler, path);
    ASSERT_TRUE(once.has_value());
    EXPECT_FALSE(once->short_now);
    EXPECT_EQ(read_text(path), once->view) << "publish writes exactly the bytes it returns";
    EXPECT_TRUE(once->view.ends_with("\n"));
    // Go's spaceSample{At: time.Now()} through view's time.RFC3339.
    EXPECT_EQ(once->sample.at, "2025-01-16T04:00:00Z");

    auto parsed = ws::parse_space_view(once->view);
    ASSERT_TRUE(parsed.has_value()) << once->view;
    EXPECT_EQ(object_keys(*parsed), view_keys());
    EXPECT_EQ(parsed->field("cgroup_delegation")->str(), "ok");
    EXPECT_EQ(parsed->field("reclaim_running")->boolean(), false);
    EXPECT_EQ(parsed->field("reclaim_episodes")->number_text(), "0");
    // The store's filesystem, as the sampler's statfs answered it.
    const ws::json::Value &fsv = parsed->field("filesystems")->array().at(0);
    EXPECT_EQ(object_keys(fsv),
              (std::vector<std::string>{"paths", "size", "free", "inodes", "free_inodes", "low", "high", "e",
                                        "low_inodes", "high_inodes", "e_inodes", "reserved_q", "quota",
                                        "quota_limit", "quota_used", "error"}));
    EXPECT_EQ(fsv.field("size")->number_text(), std::to_string(uint64_t{1000} << 30));
    EXPECT_EQ(fsv.field("paths")->array().at(0).str(), f.root + "/store");
    // 10 % of 1000 GiB, high twice it, e half; the folders' caps booked on it.
    EXPECT_EQ(fsv.field("low")->number_text(), std::to_string(uint64_t{100} << 30));
    EXPECT_EQ(fsv.field("high")->number_text(), std::to_string(uint64_t{200} << 30));
    EXPECT_EQ(fsv.field("e")->number_text(), std::to_string(uint64_t{50} << 30));
    EXPECT_EQ(fsv.field("reserved_q")->number_text(), std::to_string((uint64_t{1} << 30) + 1));
    const ws::json::Value &jobs = *parsed->field("jobs");
    ASSERT_EQ(jobs.array().size(), 2u);
    EXPECT_EQ(object_keys(jobs.array()[0]),
              (std::vector<std::string>{"kind", "project", "key", "basis", "reserve", "upper", "booked",
                                        "admitted"}));
    EXPECT_EQ(jobs.array()[0].field("project")->str(), "alpha");
    EXPECT_EQ(jobs.array()[0].field("key")->str(), "f1");
    EXPECT_EQ(jobs.array()[0].field("reserve")->number_text(), "1073741824");
    EXPECT_EQ(jobs.array()[0].field("booked")->number_text(), "1073741824");
    EXPECT_EQ(jobs.array()[0].field("basis")->str(), "folder cap");
    EXPECT_EQ(jobs.array()[0].field("admitted")->boolean(), true);
    EXPECT_EQ(jobs.array()[1].field("key")->str(), "f2");
    EXPECT_EQ(jobs.array()[1].field("reserve")->number_text(), "1");
    // The second iteration rewrites its document, as Go's tick does.
    write_text(path, "stale\n");
    auto again = ws::space_loop_once(state, f.inputs, f.sampler, path);
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(read_text(path), again->view);
    EXPECT_NE(again->view, "stale\n");
}

// status reads what this module published: a real server for the fixture's
// config, started from WS_CONTROL, answers status -json, and its "space" is
// the document on disk with memory_limit_bytes beside it.
TEST(SpaceLoop, PublishedViewRoundTripsThroughStatus) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    auto once = ws::space_loop_once(state, f.inputs, f.sampler, f.root + "/state/space.json");
    ASSERT_TRUE(once.has_value());
    auto published = ws::parse_space_view(once->view);
    ASSERT_TRUE(published.has_value());

    ws::Server server(dir.path());
    ASSERT_TRUE(server.start(f.config())) << server.log();
    const ws::Reply reply = server.request({"status", "-json"});
    ASSERT_TRUE(reply.fail.empty()) << reply.fail;
    ASSERT_EQ(reply.exit, 0) << reply.stderr_text;
    auto doc = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(doc.has_value()) << reply.stdout_text;
    const ws::json::Value *space = doc->field("space");
    ASSERT_NE(space, nullptr);
    EXPECT_EQ(space->dump(), published->dump());
    ASSERT_NE(doc->field("memory_limit_bytes"), nullptr);
    EXPECT_EQ(doc->field("memory_limit_bytes")->number_text(),
              published->field("daemon_memory_max")->number_text());
    ASSERT_NE(doc->field("memory_current_bytes"), nullptr);
    EXPECT_EQ(doc->field("memory_current_bytes")->dump(),
              published->field("daemon_memory_current")->dump());
}

TEST(SpaceLoop, ViewWithoutACapCarriesNoMemoryLimitInStatus) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    write_text(f.root + "/state/space.json",
               "{\"at\":\"2025-01-16T04:00:00Z\",\"daemon_memory_current\":1024,\"reclaim_running\":false}\n");
    ws::Server server(dir.path());
    ASSERT_TRUE(server.start(f.config())) << server.log();
    const ws::Reply reply = server.request({"status", "-json"});
    ASSERT_TRUE(reply.fail.empty()) << reply.fail;
    ASSERT_EQ(reply.exit, 0) << reply.stderr_text;
    auto doc = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(doc.has_value());
    ASSERT_NE(doc->field("space"), nullptr);
    // status.go:111-114: no daemon_memory_max, no memory_limit_bytes and no
    // memory_current_bytes.
    EXPECT_EQ(doc->field("memory_limit_bytes"), nullptr);
    EXPECT_EQ(doc->field("memory_current_bytes"), nullptr);
}

// setupJobCgroups' refusal (jobcgroup.go:35-88, the check only) on a fixture
// cgroup tree: the sentences are Go's, computed by setupJobCgroupsProbe in
// probe/w9f/internal/engine (the same function with the two paths replaced)
// and recorded in probe/w9f/EXPECTATIONS.md with the tree it ran on.
namespace {

std::string cgroup_world(const ws::test::TempDir &dir, const std::string &rel, const std::string &text) {
    const std::string path = dir.path() + "/cgroup/" + rel;
    write_text(path, text);
    return path;
}

SpaceLoopInputs delegation_inputs(const ws::test::TempDir &dir) {
    SpaceLoopInputs in;
    in.cgroup_root = dir.path() + "/cgroup";
    in.proc_self_cgroup = cgroup_world(dir, "proc/self/cgroup", "");
    write_text(in.proc_self_cgroup, "0::/user.slice/user@1000.service/scope.scope\n");
    return in;
}

} // namespace

TEST(SpaceLoop, DelegationSaysTheMemoryControllerIsMissingBeforeTheLeaf) {
    ws::test::TempDir dir;
    SpaceLoopInputs in = delegation_inputs(dir);
    cgroup_world(dir, "user.slice/user@1000.service/scope.scope/cgroup.controllers", "cgroup pids\n");
    cgroup_world(dir, "user.slice/user@1000.service/scope.scope/cgroup.procs", "1 2 3\n");
    // jobcgroup.go:48-54 comes first: no memory controller, no pid sentence.
    EXPECT_EQ(ws::setup_job_cgroups_error(in),
              "per-job cgroups unavailable under /user.slice/user@1000.service/scope.scope: the memory controller is "
              "not delegated (cgroup.controllers: \"cgroup pids\"); run the daemon in a delegated cgroup of its own "
              "(systemd Delegate=yes)");
}

TEST(SpaceLoop, DelegationNamesThePidsTheCgroupAlsoHolds) {
    ws::test::TempDir dir;
    SpaceLoopInputs in = delegation_inputs(dir);
    cgroup_world(dir, "user.slice/user@1000.service/scope.scope/cgroup.controllers", "cgroup memory pids\n");
    // This process among the scope's pids; Go names every OTHER pid, in file
    // order, joined by ",".
    cgroup_world(dir, "user.slice/user@1000.service/scope.scope/cgroup.procs",
                 " 100\n" + std::to_string(::getpid()) + " 101\t102\n");
    EXPECT_EQ(ws::setup_job_cgroups_error(in),
              "per-job cgroups unavailable under /user.slice/user@1000.service/scope.scope: the cgroup also holds "
              "pids 100,101,102; run the daemon in a delegated cgroup of its own (systemd Delegate=yes)");
}

TEST(SpaceLoop, DelegationOfADaemonCgroupNamesTheServiceFile) {
    ws::test::TempDir dir;
    SpaceLoopInputs in = delegation_inputs(dir);
    write_text(in.proc_self_cgroup, "0::/svc/daemon\n");
    EXPECT_EQ(ws::setup_job_cgroups_error(in),
              "per-job cgroups unavailable under /svc: open /svc/cgroup.controllers: no such file or directory; "
              "run the daemon in a delegated cgroup of its own (systemd Delegate=yes)");
}

TEST(SpaceLoop, DelegationLeavesAMemoryDelegatedLeafOfThisProcessToTheUnit) {
    ws::test::TempDir dir;
    SpaceLoopInputs in = delegation_inputs(dir);
    write_text(in.proc_self_cgroup, "0::/svc\n");
    cgroup_world(dir, "svc/cgroup.controllers", "cpuset cpu io memory pids\n");
    // The only pid is this one: Go would move into <service>/daemon, a write
    // this program does not make, and say why.
    cgroup_world(dir, "svc/cgroup.procs", std::to_string(::getpid()) + "\n");
    EXPECT_EQ(ws::setup_job_cgroups_error(in),
              "per-job cgroups unavailable under /svc: the daemon is not its own leaf: /svc is not a \"daemon\" "
              "cgroup, and this program does not move itself into <service>/daemon; run the daemon in a delegated "
              "cgroup of its own (systemd Delegate=yes)");
}

// spaceLedger.loop's ticker arm: one iteration per spaceSampleInterval, the
// first one interval after the start (time.NewTicker fires first after S, not
// at once), and stop() returns the thread before the next tick.
TEST(SpaceLoop, TheTickerRunsOneIterationPerInterval) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    const std::string path = f.root + "/state/space.json";
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    auto first = ws::space_loop_once(state, f.inputs, f.sampler, path);
    ASSERT_TRUE(first.has_value());
    ws::SpaceLoopRunner runner(state, f.inputs, f.sampler, path);
    runner.start();
    const char *held = "held by the test\n";
    write_text(path, held);
    const auto started = std::chrono::steady_clock::now();
    ASSERT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(5));
    // The first tick is one interval away.
    EXPECT_EQ(read_text(path), held);
    for (int i = 0; i < 400 && read_text(path) == held; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    const auto waited = std::chrono::steady_clock::now() - started;
    EXPECT_EQ(read_text(path), first->view) << "the tick published the same view";
    EXPECT_GE(waited, std::chrono::milliseconds(4800));
    EXPECT_LT(waited, std::chrono::seconds(9));
    runner.stop(); // joins: a second stop is a no-op, and the destructor too
    runner.stop();
}
