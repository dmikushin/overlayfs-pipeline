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
#include "core/project.hpp"
#include "core/space_sample.hpp"
#include "server.hpp"
#include "sys/stdfs.hpp"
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
    for (const char *sub : {"store", "state/folders", "view", "projects", "src/alpha", "s"}) {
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
    // jobs: Go's startSpaceLoop in the probe booked the fixture's folders, so
    // this fixture's empty-by-comparison state shows them here instead.
    EXPECT_EQ(parsed->field("reclaim_running")->boolean(), false);
    EXPECT_EQ(parsed->field("reclaim_episodes")->number_text(), "0");
    // The store's filesystem, as the sampler's statfs answered it.
    const ws::json::Value &fsv = parsed->field("filesystems")->array().at(0);
    // A map on Go's side: encoding/json sorts its keys.
    EXPECT_EQ(object_keys(fsv),
              (std::vector<std::string>{"e", "e_inodes", "error", "free", "free_inodes", "high", "high_inodes",
                                        "inodes", "low", "low_inodes", "paths", "quota", "quota_limit",
                                        "quota_used", "reserved_q", "size"}));
    EXPECT_EQ(fsv.field("size")->number_text(), std::to_string(uint64_t{1000} << 30));
    EXPECT_EQ(fsv.field("paths")->array().at(0).str(), f.root + "/store");
    // thresholdsFor(1000 GiB, lowBytesCap 16 GiB): LOW = min(size/10, cap) =
    // 16 GiB, HIGH twice it, e half; inodes: 10 %, doubled, halved.
    EXPECT_EQ(fsv.field("low")->number_text(), std::to_string(uint64_t{16} << 30));
    EXPECT_EQ(fsv.field("high")->number_text(), std::to_string(uint64_t{32} << 30));
    EXPECT_EQ(fsv.field("e")->number_text(), std::to_string(uint64_t{8} << 30));
    EXPECT_EQ(fsv.field("reserved_q")->number_text(), std::to_string((uint64_t{1} << 30) + 1));
    SpaceLoopState bare;
    auto plain = ws::space_loop_once(bare, f.inputs, f.sampler, f.root + "/state/bare.json");
    ASSERT_TRUE(plain.has_value());
    auto bare_view = ws::parse_space_view(plain->view);
    ASSERT_TRUE(bare_view.has_value());
    EXPECT_EQ(bare_view->field("jobs")->kind(), ws::json::Value::Kind::Null);
}

// The published bytes at the sample's clock: jobs is null when nothing is
// booked, an array of Go's jobView field names when something is.
TEST(SpaceLoop, OneIterationWithFoldersBooked) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    ASSERT_EQ(state.ledger.live.size(), 2u);
    auto once = ws::space_loop_once(state, f.inputs, f.sampler, f.root + "/state/space.json");
    ASSERT_TRUE(once.has_value());
    auto parsed = ws::parse_space_view(once->view);
    ASSERT_TRUE(parsed.has_value());
    const ws::json::Value &jobs = *parsed->field("jobs");
    ASSERT_EQ(jobs.array().size(), 2u);
    EXPECT_EQ(object_keys(jobs.array()[0]),
              (std::vector<std::string>{"Kind", "Project", "Key", "Basis", "Reserve", "Upper", "Booked",
                                        "Admitted"}));
    EXPECT_EQ(jobs.array()[0].field("Project")->str(), "alpha");
    EXPECT_EQ(jobs.array()[0].field("Key")->str(), "f1");
    EXPECT_EQ(jobs.array()[0].field("Reserve")->number_text(), "1073741824");
    EXPECT_EQ(jobs.array()[0].field("Basis")->str(), "folder cap");
    EXPECT_EQ(jobs.array()[0].field("Admitted")->boolean(), true);
    EXPECT_EQ(jobs.array()[1].field("Key")->str(), "f2");
    EXPECT_EQ(jobs.array()[1].field("Reserve")->number_text(), "1");
    EXPECT_EQ(jobs.array()[0].field("Booked")->number_text(), "1073741824");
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
    ws::Server server(dir.path());
    ASSERT_TRUE(server.start(f.config())) << server.log();
    const ws::Reply reply = server.request({"status", "-json"});
    ASSERT_TRUE(reply.fail.empty()) << reply.fail;
    ASSERT_EQ(reply.exit, 0) << reply.stderr_text;
    // The server's own start wrote its own document (its sampler, its clock);
    // what status must show is THAT document, so read the file back.
    auto on_disk = ws::parse_space_view(read_text(f.root + "/state/space.json"));
    ASSERT_TRUE(on_disk.has_value()) << read_text(f.root + "/state/space.json");
    auto doc = ws::json::parse(reply.stdout_text);
    ASSERT_TRUE(doc.has_value()) << reply.stdout_text;
    const ws::json::Value *space = doc->field("space");
    ASSERT_NE(space, nullptr);
    EXPECT_EQ(space->dump(), on_disk->dump());
    // The server's start published a view, and status copied the cap it
    // carries (startSpaceLoop's own cap is not ported: the view's is the
    // cgroup's memory.max, 0 on this host, and the key waits for that port).
    EXPECT_NE(on_disk->field("daemon_memory_max"), nullptr);
    ASSERT_NE(doc->field("memory_limit_bytes"), nullptr);
    EXPECT_EQ(doc->field("memory_limit_bytes")->number_text(),
              on_disk->field("daemon_memory_max")->number_text());
    ASSERT_NE(doc->field("memory_current_bytes"), nullptr);
    EXPECT_EQ(doc->field("memory_current_bytes")->dump(), on_disk->field("daemon_memory_current")->dump());
}

// status.go:111-114 on a view with no daemon_memory_max: the key Go leaves
// out of the view (daemonMemMax's omitempty) copies no memory_limit_bytes and
// no memory_current_bytes; the branch, as commands' status runs it.
TEST(SpaceLoop, ViewWithoutACapCarriesNoMemoryLimitInStatus) {
    auto status_facts = [](const std::string &view) {
        std::vector<std::pair<std::string, ws::json::Value>> facts;
        auto parsed = ws::parse_space_view(view);
        EXPECT_TRUE(parsed.has_value());
        if (!parsed) {
            return facts;
        }
        facts.emplace_back("space", *parsed);
        if (const ws::json::Value *limit = parsed->field("daemon_memory_max"); limit != nullptr) {
            facts.emplace_back("memory_limit_bytes", *limit);
            const ws::json::Value *current = parsed->field("daemon_memory_current");
            facts.emplace_back("memory_current_bytes", current != nullptr ? *current : ws::json::Value::null());
        }
        return facts;
    };
    const auto uncapped = status_facts(
        "{\"at\":\"2025-01-16T04:00:00Z\",\"daemon_memory_current\":1024,\"reclaim_running\":false}\n");
    ASSERT_EQ(uncapped.size(), 1u);
    EXPECT_EQ(uncapped[0].first, "space");
    const auto capped = status_facts(
        "{\"at\":\"2025-01-16T04:00:00Z\",\"daemon_memory_current\":1024,\"daemon_memory_max\":65536}\n");
    ASSERT_EQ(capped.size(), 3u);
    EXPECT_EQ(capped[1].second.number_text(), "65536");
    EXPECT_EQ(capped[2].second.number_text(), "1024");
}

// spaceLedger.loop's ticker arm: one iteration per spaceSampleInterval, the
// first one interval after the start (time.NewTicker fires first after S, not
// at once), every interval after that, and stop() returns the thread.
TEST(SpaceLoop, TheTickerRunsOneIterationPerInterval) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    const std::string path = f.root + "/state/space.json";
    // The interval is measured on what the loop does: each iteration rewrites
    // space.json. The runner's own sampler is the real host's (no injected
    // clock here: SpaceLoopRunner takes the sampler it is given, and this
    // one is the fixture's), so the view is masked before comparing.
    write_text(path, "held by the test\n");
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    ws::SpaceLoopRunner runner(state, f.inputs, f.sampler, path);
    const auto started = std::chrono::steady_clock::now();
    runner.start();
    EXPECT_EQ(read_text(path), "held by the test\n") << "the first tick is one interval away";
    std::vector<int64_t> ticks;
    for (int i = 0; i < 1500 && ticks.size() < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (read_text(path) != "held by the test\n") {
            ticks.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                  started)
                                .count());
            write_text(path, "held by the test\n");
        }
    }
    std::string log;
    for (int64_t t : ticks) {
        log += std::to_string(t) + " ";
    }
    runner.stop();
    runner.stop(); // a second stop is a no-op; the destructor's stop too
    ASSERT_EQ(ticks.size(), 2u) << "ticks at ms: " << log;
    EXPECT_GE(ticks[0], 4800) << log;  // 5 s, less the 10 ms granularity
    EXPECT_LT(ticks[0], 7000) << log;
    EXPECT_GE(ticks[1] - ticks[0], 4800) << log; // the next tick is S after the previous
    EXPECT_LT(ticks[1] - ticks[0], 8000) << log;
}

// The W9F probe's C++ side: space_loop_start and space_loop_once on a fixture
// laid out by w9f_probe.py, under the environment it sets (W9F_FIXTURE,
// W9F_OUT, W9F_MODE=probe), writing OUT/cpp.json for the comparison with
// Go's own run (probe/w9f, a copy of internal/engine). Not in the suite's
// default run: a probe harness (like hooks_test.cpp's cases), guarded by
// WS_TESTHOOKS and inert without W9F_MODE=probe.
#ifdef WS_TESTHOOKS
TEST(SpaceLoopProbe, OneIterationOnTheFixturesHost) {
    const char *mode = ::getenv("W9F_MODE");
    if (mode == nullptr || std::string(mode) != "probe") {
        GTEST_SKIP() << "W9F_MODE is not probe: the probe runs only under w9f_probe.py";
    }
    const std::string dir = ::getenv("W9F_FIXTURE") != nullptr ? ::getenv("W9F_FIXTURE") : "";
    const std::string out = ::getenv("W9F_OUT") != nullptr ? ::getenv("W9F_OUT") : "";
    ASSERT_FALSE(dir.empty());
    ASSERT_FALSE(out.empty());
    // The fixture's own document, read the way the daemon reads it (so the
    // project paths and the memory cap are Go's cfg fields).
    auto cfg = ws::commands::load_serving_config(dir + "/config.json");
    ASSERT_TRUE(cfg.has_value()) << (cfg ? "" : cfg.error());
    SpaceLoopInputs inputs;
    // The fixture's /proc and cgroup tree: it stands under an environ­ment
    // root, and only this probe's sampler reads it (no other test and no
    // daemon does; the port reads Go's literal paths).
    const std::string world = ::getenv("W9F_ROOT") != nullptr ? ::getenv("W9F_ROOT") : "";
    auto world_path = [&world](const std::string &p) { return world + p; };
    std::vector<std::string> project_paths;
    if (!cfg->projects.empty()) {
        if (auto listing = ovl::sys::stdfs::read_dir(cfg->projects)) {
            for (const ovl::sys::stdfs::DirEntry &entry : *listing) {
                if (!entry.name.ends_with(".json")) {
                    continue;
                }
                ws::ProjectConfig pcfg;
                pcfg.layout.projects = cfg->projects;
                pcfg.project_paths = project_paths;
                pcfg.config_path = cfg->path;
                auto project = ws::load_project(pcfg, entry.name.substr(0, entry.name.size() - 5));
                if (project && !project->file.path.empty()) {
                    project_paths.push_back(project->file.path);
                }
            }
        }
    }
    inputs.engine_paths =
        ws::engine_paths(cfg->root, cfg->state, cfg->projects, project_paths);
    inputs.root = cfg->root;
    inputs.quota.user_quota = cfg->user_quota;
    inputs.folder_state_dir = cfg->state + "/folders";
    inputs.service_cgroup = "";
    ws::Sampler sampler = ws::Sampler::on_this_host();
    ws::EnginePaths spaths;
    spaths.proc_meminfo = world_path("/proc/meminfo");
    spaths.proc_pressure_dir = world_path("/proc/pressure");
    spaths.cgroup_root = world_path("/sys/fs/cgroup");
    spaths.proc_self_cgroup = world_path("/proc/self/cgroup");
    spaths.proc_self_fd = world_path("/proc/self/fd");
    spaths.proc_self_mountinfo = world_path("/proc/self/mountinfo");
    spaths.fuse_conf = world_path("/etc/fuse.conf");
    sampler.paths = spaths;
    // The check here reads the fixture's cgroup tree, renamed to the root Go
    // names: the probe's world root is a fixture the systemd units around
    // this process do not live in, and Go's run reads it through the strings
    // w9f_env_probe.go replaces. inputs.service_cgroup is Go's package
    // variable: setupJobCgroups' service (the daemon has not moved yet, so
    // <service>/daemon is where it would move to).
    const char *own_file = ::getenv("W9F_OWN_CGROUP_FILE");
    std::string own;
    if (own_file != nullptr) {
        ws::EnginePaths own_paths = spaths;
        own_paths.proc_self_cgroup = own_file;
        own = ws::self_cgroup(own_paths);
    }
    // Go's paths, so that Go's cleanup before a stat and the fixture agree:
    // the fixture's cgroup root is read as /sys/fs/cgroup and its /proc as
    // /proc, through the paths the sampler above was given.
    ws::EnginePaths go_paths0;
    // The delegated service stands under the RUNNING SYSTEM's cgroup path
    // (/sys/fs/cgroup), whose root this program never reads for its own
    // services (Go's filepath.WalkDir over it would leave the fixture), so
    // the services are listed from the fixture's tree and the check gets the
    // name Go's paths carry: the run's root under "/".
    std::string service = ws::commands::probe_containing_service(spaths);
    if (service.size() > world.size()) {
        service = service.substr(world.size());
    } else {
        service = "";
    }
    if (const char *go_root = ::getenv("W9F_GO_CGROUP_ROOT"); go_root != nullptr) {
        go_paths0.cgroup_root = go_root;
    }
    inputs.service_cgroup = service + "/daemon";
    inputs.delegation_error = ws::commands::cgroup_delegation_check_fixture(go_paths0, service, own);
    SpaceLoopState state = ws::space_loop_start(inputs, sampler);
    // space_loop_once with the fixture's sampler (the probe's own).
    ws::SpaceLoopOnce probe_once;
    probe_once.sample = ws::take_space_sample_with(inputs, sampler);
    probe_once.short_now = state.ledger.short_now(probe_once.sample);
    state.ledger.sample = probe_once.sample;
    probe_once.view = ws::space_view_bytes(state.ledger, probe_once.sample.at, state.delegation, state.running,
                                           state.episodes);
    state.ledger.sample = probe_once.sample;
    write_text(cfg->state + "/space.json", probe_once.view);
    auto once = std::optional<ws::SpaceLoopOnce>(std::move(probe_once));
    (void)once;
    auto oncev = *once;
    std::vector<std::pair<std::string, ws::json::Value>> rec = {
        {"delegation", ws::json::Value::string(state.delegation)},
        {"service_cgroup", ws::json::Value::string(inputs.service_cgroup)},
        {"delegation_error", ws::json::Value::string(inputs.delegation_error)},
        {"view", ws::json::Value::string(oncev.view)},
        {"published", ws::json::Value::string(read_text(cfg->state + "/space.json"))},
        {"live", ws::json::Value::integer(static_cast<int64_t>(state.ledger.live.size()))},
    };
    write_text(out + "/cpp.json", ws::json::Value::object(std::move(rec)).dump() + "\n");
}
#endif
