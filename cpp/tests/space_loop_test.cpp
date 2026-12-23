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

#include <atomic>
#include <chrono>
#include <condition_variable>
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

std::string folder_record(const std::string &id, const std::string &project, uint64_t cap,
                          bool with_git = true) {
    return "{\"id\":\"" + id + "\",\"project\":\"" + project + "\",\"owner_uid\":1000,\"owner_gid\":1000,"
           "\"generation\":\"alpha.3.git-" + std::string(40, 'a') +
           "\",\"lowers\":[],\"view\":\"\",\"views\":1,\"mount\":\"/home/marcusmae/f/" + id +
           "\",\"parent\":\"\",\"path_in_container\":\"/w\",\"store\":\"/home/marcusmae/f/store/" + id +
           "\",\"max_upper_bytes\":" + std::to_string(cap) + ",\"trash_max_bytes\":0,"
           "\"created\":\"2026-12-16T00:00:00Z\",\"git\":" +
           (with_git ? "{\"repo\":\"r\",\"base\":\"b\"}" : "null") + "}\n";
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

Fixture make_fixture(const ws::test::TempDir &dir, uint64_t service_memory_max_bytes = uint64_t{1} << 30) {
    Fixture f;
    f.root = dir.path();
    for (const char *sub : {"store", "state/folders", "view", "projects", "src/alpha"}) {
        fs::create_directories(fs::path(f.root) / sub);
    }
    EXPECT_TRUE(ws::test::make_socket_dir(f.root + "/s"));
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

TEST(SpaceLoop, FolderPassSyncRemovesBookingsWhenNoRecordsRemain) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    ASSERT_EQ(state.ledger.live.size(), 2u);
    ASSERT_EQ(::unlink((f.root + "/state/folders/f1.json").c_str()), 0);
    ASSERT_EQ(::unlink((f.root + "/state/folders/f2.json").c_str()), 0);
    ws::SpaceLoopRunner runner(std::move(state), f.inputs, f.sampler, "");
    runner.sync_folders();
    EXPECT_EQ(runner.live_jobs(), 0u);
}

// Every booking has an id of its own, whoever made it (start, a request, the
// folder pass): folderCreated finds a request's booking by it. With a counter
// each, a created folder's booking stayed "being created" and was never freed.
TEST(SpaceLoop, ACreatedFoldersBookingGoesWithItsRecord) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    ws::SpaceLoopRunner runner(ws::space_loop_start(f.inputs, f.sampler), f.inputs, f.sampler, "");
    runner.sync_folders(); // adds f2's shadow booking
    const std::size_t before = runner.live_jobs();
    ASSERT_GT(before, 0u);
    auto job = runner.admit(nullptr, "folder", "alpha", "new");
    ASSERT_TRUE(job) << job.error();
    runner.folder_created(*job, true);
    const std::string records = f.root + "/state/folders/";
    write_text(records + "new.json", folder_record("new", "alpha", 4096));
    runner.sync_folders();
    EXPECT_GE(runner.live_jobs(), before + 1);
    for (const char *name : {"f1.json", "f2.json", "new.json"}) {
        std::filesystem::remove(records + name);
    }
    runner.sync_folders();
    EXPECT_EQ(runner.live_jobs(), 0u);
}

// Go's syncFolders broadcasts and publishes after every folder pass
// (spaceloop.go syncFolders ends in l.cond.Broadcast(); l.mu.Unlock();
// l.publish()), so a booking a reaped folder dropped is in the status view
// at once rather than after the next 5 s sample.
TEST(SpaceLoop, FolderPassSyncPublishesTheViewImmediately) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    const std::string path = f.root + "/state/space.json";
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    auto before = ws::space_loop_once(state, f.inputs, f.sampler, path);
    ASSERT_TRUE(before.has_value());
    ASSERT_EQ(ws::parse_space_view(before->view)->field("jobs")->array().size(), 2u);
    ASSERT_EQ(::unlink((f.root + "/state/folders/f1.json").c_str()), 0);
    ws::SpaceLoopRunner runner(std::move(state), f.inputs, f.sampler, path);
    runner.sync_folders();
    const std::string published = read_text(path);
    EXPECT_NE(published, before->view) << "sync_folders published a new view without another sample";
    auto parsed = ws::parse_space_view(published);
    ASSERT_TRUE(parsed.has_value()) << published;
    EXPECT_EQ(parsed->field("at")->str(), before->sample.at);
    const ws::json::Value &jobs = *parsed->field("jobs");
    ASSERT_TRUE(jobs.is_array());
    // f1's booking is gone; f2 keeps its booking and gains the shadow
    // repository booking Go's syncFolders adds for a git folder whose shadow
    // no booking covers yet (its record names "repo":"r").
    ASSERT_EQ(jobs.array().size(), 2u);
    bool saw_shadow_booking = false;
    for (const auto &job : jobs.array()) {
        EXPECT_EQ(job.field("Key")->str(), "f2");
        if (job.field("Basis")->str() == "folder shadow cap") saw_shadow_booking = true;
    }
    EXPECT_TRUE(saw_shadow_booking);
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
    // The daemon runs its folder pass at start and sync_folders publishes a
    // view after it (Go spaceloop.go syncFolders). A git record would gain
    // its shadow booking there, so the file read after the status reply
    // could be a newer document than the reply carried; these records carry
    // no git object, so that publish leaves the document byte-identical.
    // The sync publish itself is SpaceLoop.FolderPassSyncPublishesTheViewImmediately.
    write_text(f.root + "/state/folders/f1.json", folder_record("f1", "alpha", uint64_t{1} << 30, false));
    write_text(f.root + "/state/folders/f2.json", folder_record("f2", "alpha", 0, false));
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
TEST(SpaceLoop, ParseSpaceViewDecodesNumbersAsGoFloat64) {
    auto parsed = ws::parse_space_view("{\"zero\":0,\"psi\":0.53,\"whole\":1e3}\n");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->field("zero")->number_text(), "0");
    EXPECT_EQ(parsed->field("psi")->number_text(), "0.53");
    EXPECT_EQ(parsed->field("whole")->number_text(), "1000");
}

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

// spaceLedger.loop's ticker arm follows time.NewTicker's fixed-rate schedule:
// iteration k cannot start before start + k*S. A late observed iteration must
// not move the following deadline, so the second observed iteration can be
// less than S after the first; two completed ticker windows produce two
// iterations. stop() returns the thread.
// Go's time.Ticker retains one tick while its receiver is busy, then drops all
// further missed ticks. A first sample that lasts more than two intervals must
// therefore be followed by exactly one immediate sample, not by two.
TEST(SpaceLoop, TheTickerDropsExtraMissedTicksAfterAnOverrun) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    const std::string path = f.root + "/state/space.json";
    std::atomic<unsigned> samples = 0;
    std::atomic<bool> block_first = false;
    std::mutex started_mu;
    std::condition_variable started;
    bool first_started = false;
    bool second_started = false;
    bool third_started = false;
    bool release_second = false;
    f.sampler.statfs = [&](std::string_view) {
        const unsigned sample = block_first ? samples.fetch_add(1) : 1;
        if (block_first && sample == 0) {
            {
                std::lock_guard lock(started_mu);
                first_started = true;
            }
            started.notify_one();
            std::this_thread::sleep_for(std::chrono::seconds(11));
        } else if (block_first && sample == 1) {
            std::unique_lock lock(started_mu);
            second_started = true;
            started.notify_one();
            started.wait(lock, [&] { return release_second; });
        } else if (block_first && sample == 2) {
            std::lock_guard lock(started_mu);
            third_started = true;
            started.notify_one();
        }
        ws::FsView v;
        v.size = uint64_t{1000} << 30;
        v.free = uint64_t{600} << 30;
        v.inodes = 1'000'000;
        v.free_inodes = 900'000;
        return v;
    };
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    samples = 0; // startSpaceLoop itself sampled while booking the fixture.
    block_first = true;
    ws::SpaceLoopRunner runner(state, f.inputs, f.sampler, path);
    runner.start();
    {
        std::unique_lock lock(started_mu);
        started.wait(lock, [&] { return first_started; });
    }
    {
        std::unique_lock lock(started_mu);
        started.wait(lock, [&] { return second_started; });
        EXPECT_EQ(samples.load(), 2u) << "one buffered tick follows the 11 s overrun";
        release_second = true;
    }
    started.notify_one();
    {
        std::unique_lock lock(started_mu);
        EXPECT_FALSE(started.wait_for(lock, std::chrono::milliseconds(100), [&] { return third_started; }))
            << "only one missed ticker tick is buffered";
    }
    runner.stop();
}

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
    // The polling observer sees writes after their scheduled deadline, hence
    // only lower bounds are portable: tick k comes no earlier than start + k*S
    // (Go's time.Ticker schedule). The overrun test above independently proves
    // that a late iteration cannot create a burst.
    EXPECT_GE(ticks[0], 4800) << log;
    EXPECT_GE(ticks[1], 9800) << log;
}

// spaceloop.go:725-727: when the sampler's sample is short it starts the
// reclaim episode: the steps run in order, stop as soon as HIGH holds, and
// log Go's "reclaim step" and "reclaim finished" records.
TEST(SpaceLoop, ShortSampleRunsReclaimStepsInOrder) {
    ws::test::TempDir dir;
    Fixture f = make_fixture(dir);
    write_text(f.root + "/proc-meminfo",
               "MemTotal:       209715200 kB\nMemAvailable:   157286400 kB\n"
               "SwapTotal:              0 kB\nSwapFree:               0 kB\n");
    f.sampler.paths.proc_meminfo = f.root + "/proc-meminfo";
    f.sampler.paths.proc_pressure_dir = f.root + "/no-pressure";
    f.sampler.paths.proc_self_cgroup = f.root + "/no-cgroup";
    f.sampler.paths.proc_self_mountinfo = f.root + "/no-mountinfo";
    std::atomic<uint64_t> free_bytes{40 * ws::kMib};
    f.sampler.statfs = [&free_bytes](std::string_view) {
        ws::FsView v;
        v.size = uint64_t{1000} << 20;
        v.free = free_bytes.load();
        v.inodes = 100000;
        v.free_inodes = 90000;
        return v;
    };
    const uint64_t after_first = 40 * ws::kMib + uint64_t{2} * 1024 * ws::kMib;
    std::mutex mu;
    std::condition_variable cv;
    bool finished = false;
    std::vector<std::string> order;
    struct LogRecord {
        std::string message;
        std::vector<std::pair<std::string, std::string>> attrs;
    };
    std::vector<LogRecord> logs;
    f.inputs.steps.push_back({"garbage", [&](const ws::CancelContext *) -> std::string {
        {
            std::lock_guard lock(mu);
            order.push_back("garbage");
        }
        free_bytes.fetch_add(uint64_t{2} * 1024 * ws::kMib);
        return {};
    }});
    f.inputs.steps.push_back({"folders", [&](const ws::CancelContext *) -> std::string {
        {
            std::lock_guard lock(mu);
            order.push_back("folders");
        }
        free_bytes.fetch_add(uint64_t{2} * 1024 * ws::kMib);
        return {};
    }});
    f.inputs.log = [&](std::string_view, std::string_view message,
                       const std::vector<std::pair<std::string, std::string>> &attrs) {
        {
            std::lock_guard lock(mu);
            logs.push_back(LogRecord{std::string(message), attrs});
            if (message == "reclaim finished") {
                finished = true;
            }
        }
        cv.notify_all();
    };
    SpaceLoopState state = ws::space_loop_start(f.inputs, f.sampler);
    ws::SpaceLoopRunner runner(std::move(state), f.inputs, f.sampler, f.root + "/state/space.json");
    runner.start();
    {
        std::unique_lock lock(mu);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(8), [&] { return finished; }))
            << "the loop did not run the reclaim episode on a short sample";
    }
    runner.stop();
    ASSERT_EQ(order.size(), 1u);
    EXPECT_EQ(order[0], "garbage") << "the second step must not run once HIGH holds";
    ASSERT_EQ(logs.size(), 2u);
    EXPECT_EQ(logs[0].message, "reclaim step");
    EXPECT_EQ(logs[0].attrs,
              (std::vector<std::pair<std::string, std::string>>{
                  {"step", "garbage"},
                  {"free_before", std::to_string(40 * ws::kMib)},
                  {"free_after", std::to_string(after_first)},
                  {"error", ""}}));
    EXPECT_EQ(logs[1].message, "reclaim finished");
    ASSERT_EQ(logs[1].attrs.size(), 5u);
    EXPECT_EQ(logs[1].attrs[0], (std::pair<std::string, std::string>{"reached_high", "true"}));
    EXPECT_EQ(logs[1].attrs[1], (std::pair<std::string, std::string>{"steps_run", "1"}));
    EXPECT_EQ(logs[1].attrs[2], (std::pair<std::string, std::string>{"free", std::to_string(after_first)}));
    EXPECT_EQ(logs[1].attrs[3].first, "mem_headroom");
    EXPECT_EQ(logs[1].attrs[4].first, "psi_mem_avg10");
}

// The W9G probe's C++ side: space_loop_inputs, space_loop_start and
// space_loop_once on the fixture host w9g_probe.py lays out (the repo's compact
// space-view fixture), writing OUT/cpp.json for the comparison with Go's own
// startSpaceLoop on the same fixture (probe/w9g, a copy of internal/engine in
// ~/scratch/wst/w9g/probe, never the repository).
//
// Nothing here is an entry point of the port made for this test: the sampler's
// EnginePaths selects the fixture host values after the daemon supplied its
// actual cgroup setup result. The C++ side runs in a private mount namespace
// where W9G_DATA is mounted at /etc/overlayfs-pipeline-w9g and the fixture's
// cgroup root at /sys/fs/cgroup -- the same host Go's run sees through
// W9G_ROOT -- and W9G_REAL_PROC is the real /proc, which Go reads for
// /proc/self/cgroup and fd counts.
//
// Not in the suite's default run: a probe harness (like hooks_test.cpp's
// cases), guarded by WS_TESTHOOKS and inert without W9G_MODE=probe.
#ifdef WS_TESTHOOKS
TEST(SpaceLoopProbe, OneIterationOnTheFixturesHost) {
    const char *mode = ::getenv("W9G_MODE");
    if (mode == nullptr || std::string(mode) != "probe") {
        GTEST_SKIP() << "W9G_MODE is not probe: the probe runs only under w9g_probe.py";
    }
    const std::string dir = ::getenv("W9G_FIXTURE") != nullptr ? ::getenv("W9G_FIXTURE") : "";
    const std::string out = ::getenv("W9G_OUT") != nullptr ? ::getenv("W9G_OUT") : "";
    const std::string data = ::getenv("W9G_DATA") != nullptr ? ::getenv("W9G_DATA") : "";
    const std::string real_proc =
        ::getenv("W9G_REAL_PROC") != nullptr ? ::getenv("W9G_REAL_PROC") : data + "/proc";
    ASSERT_FALSE(dir.empty());
    ASSERT_FALSE(out.empty());
    // The fixture's document and Go-recorded cgroup result. setupJobCgroups
    // itself is intentionally not redirected to a fixture: both ports operate
    // on the real transient scope in tests/jobcgroup.
    auto cfg = ws::commands::load_serving_config(dir + "/config.json");
    ASSERT_TRUE(cfg.has_value()) << (cfg ? "" : cfg.error());
    ws::SpaceLoopInputs inputs = ws::commands::space_loop_inputs(
        *cfg, {"/sys/fs/cgroup/user.slice/user@1000.service/w9g.scope", {}});
    // The sampler's reads of the fixture host: its /proc files, and its cgroup
    // tree for the daemon's own memory.max/current.
    ws::Sampler sampler = ws::Sampler::on_this_host();
    sampler.paths.proc_meminfo = data + "/proc/meminfo";
    sampler.paths.proc_pressure_dir = data + "/proc/pressure";
    sampler.paths.cgroup_root = "/sys/fs/cgroup";
    sampler.paths.proc_self_cgroup = data + "/proc/self/cgroup";
    sampler.paths.proc_self_fd = real_proc + "/self/fd";
    sampler.paths.proc_self_mountinfo = data + "/proc/self/mountinfo";
    sampler.paths.fuse_conf = data + "/etc/fuse.conf";
    SpaceLoopState state = ws::space_loop_start(inputs, sampler);
    auto once = ws::space_loop_once(state, inputs, sampler, dir + "/state/space.json");
    ASSERT_TRUE(once.has_value());
    std::vector<std::pair<std::string, ws::json::Value>> rec = {
        {"delegation", ws::json::Value::string(state.delegation)},
        {"service_cgroup", ws::json::Value::string(inputs.service_cgroup)},
        {"delegation_error", ws::json::Value::string(inputs.delegation_error)},
        {"view", ws::json::Value::string(once->view)},
        {"published", ws::json::Value::string(read_text(dir + "/state/space.json"))},
        {"live", ws::json::Value::integer(static_cast<int64_t>(state.ledger.live.size()))},
    };
    write_text(out + "/cpp.json", ws::json::Value::object(std::move(rec)).dump() + "\n");
}
#endif
