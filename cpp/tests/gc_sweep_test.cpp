// SPDX-License-Identifier: GPL-2.0-or-later
//
// The sweep's execution (gc_sweep.cpp, gc.go:233-421) against a real snapshot
// store in a temp directory: what it removes, what a held lease keeps, the
// lease files it prunes, the maintenance.stamp bytes, and the two kill points
// of journalpoints.go's daemon-store family (each dies in a forked child and
// the state it leaves is checked, as review_r4_store_kill_points does after a
// restart).
//
// Go's stamp bytes are fmt.Sprintln(os.Getpid()): the pid's decimal digits and
// one newline, written through writeAtomic (reserve.go's fallback here).

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "core/gc_sweep.hpp"
#include "core/killpoint.hpp"
#include "core/path_util.hpp"
#include "core/snapstore.hpp"
#include "support.hpp"
#include "sys/stdfs.hpp"

#ifndef WS_SELF
#error "WS_SELF: the path of this test binary, for its helper modes"
#endif

namespace {

using ws::GcLeaseFact;
using ws::GcSweepConfig;
using ws::GcSweepResult;

ws::SnapshotStore open_store(const std::string &root) {
    auto opened = ws::SnapshotStore::open_meta(root);
    EXPECT_TRUE(opened) << (opened ? "" : opened.error().text);
    if (!opened) {
        return {};
    }
    return std::move(*opened);
}

// prepare + commit: a committed snapshot named NAME with parent PARENT.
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

bool exists(const std::string &path) { return std::filesystem::exists(path); }

struct Store {
    std::string root;
    std::string state;

    GcSweepConfig config() const { return GcSweepConfig{root, state, "", {}}; }
};

// A fresh store under DIR with root/ and state/.
Store make_store(const ws::test::TempDir &dir) {
    Store store{dir("root"), dir("state")};
    EXPECT_EQ(::mkdir(store.root.c_str(), 0700), 0);
    EXPECT_EQ(::mkdir(store.state.c_str(), 0700), 0);
    return store;
}

std::string read_file(const std::string &path) {
    std::string out;
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (data) {
        out = *data;
    }
    return out;
}

int write_file(const std::string &path, std::string_view bytes) {
    auto made = ws::atomic_write(path, bytes);
    return made ? 0 : 1;
}

// A lease file at PATH that nobody holds.
void free_lease(const std::string &path) { ASSERT_EQ(write_file(path, ""), 0); }

// A child that opens PATH, flocks it exclusively and writes one byte on PIPE
// once the lock is held; the parent reads that byte, so the lock is certainly
// the child's before the sweep probes. Returns (pid, read end). The child
// ignores the test's parent-death signal: it must outlive assertions here and
// is waited for below.
std::pair<pid_t, int> lease_child(const std::string &path) {
    int fds[2];
    EXPECT_EQ(::pipe(fds), 0);
    const pid_t pid = ::fork();
    EXPECT_GE(pid, 0);
    if (pid == 0) {
        ::signal(ws::test::kChildDeathSignal, SIG_IGN);
        ::signal(SIGINT, SIG_IGN);
        ::signal(SIGTERM, SIG_IGN);
        const int fd = ::open(path.c_str(), O_RDWR);
        if (fd < 0 || ::flock(fd, LOCK_EX) != 0) {
            ::_exit(2);
        }
        const char ok = '1';
        if (::write(fds[1], &ok, 1) != 1) {
            ::_exit(3);
        }
        for (;;) {
            ::pause();
        }
    }
    ::close(fds[1]);
    char ok = 0;
    const ssize_t got = ::read(fds[0], &ok, 1);
    ::close(fds[0]);
    EXPECT_EQ(got, 1) << "the lease child did not take the lock";
    return {pid, 0};
}

void stop_child(pid_t pid) {
    if (pid <= 0) {
        return;
    }
    ::kill(pid, SIGKILL);
    int status = 0;
    ::waitpid(pid, &status, 0);
}

// The sweep with its deadline a minute out and a one-second lock wait.
std::expected<GcSweepResult, ws::IoError> run_sweep(const GcSweepConfig &cfg, std::vector<std::string> roots,
                                                    bool everything = true) {
    const auto stop_at = std::chrono::system_clock::now() + std::chrono::seconds(60);
    return ws::gc_sweep(cfg, std::move(roots), true, everything, stop_at, 60, std::chrono::milliseconds{1000});
}

} // namespace

TEST(GcSweep, RemovesExactlyThePlanAndKeepsALeasedSnapshot) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    auto store = open_store(s.root);
    // root, held and the two loose leaves hang off `root`. The store does not
    // remove a snapshot that has a child (failed precondition), so the fixture
    // keeps every removable leaf a leaf of `root`.
    commit_snapshot(store, "root", "");
    commit_snapshot(store, "loose-1", "root");
    commit_snapshot(store, "loose-2", "root");
    commit_snapshot(store, "held", "root");
    ASSERT_EQ(names_of(store), (std::vector<std::string>{"held", "loose-1", "loose-2", "root"}));

    const std::string leases = s.state + "/leases";
    ASSERT_EQ(::mkdir(leases.c_str(), 0700), 0);
    free_lease(leases + "/held.lease"); // free file, then a live child takes it
    free_lease(leases + "/loose-1.lease"); // free: pruned with its record
    free_lease(leases + "/gone.lease");    // free, no record: pruned
    const std::string held_path = leases + "/held.lease";
    const auto holder = lease_child(held_path);

    auto swept = run_sweep(s.config(), {"root"});
    stop_child(holder.first);
    ASSERT_TRUE(swept) << (swept ? "" : swept.error().to_string());
    EXPECT_EQ(swept->kept, 2) << "root (the request) and held (lease held)";
    EXPECT_EQ(swept->eligible, 2) << "loose-1 and loose-2";
    EXPECT_EQ(swept->removed, 2);
    EXPECT_EQ(swept->failed, 0);
    EXPECT_EQ(swept->left, 0);
    EXPECT_EQ(swept->leases_removed, 2) << "loose-1.lease and gone.lease; held.lease is live";

    auto after = open_store(s.root);
    EXPECT_EQ(names_of(after), (std::vector<std::string>{"held", "root"})) << "exactly the plan's remove set";
    EXPECT_FALSE(exists(leases + "/loose-1.lease"));
    EXPECT_FALSE(exists(leases + "/gone.lease"));
    EXPECT_TRUE(exists(held_path));

    // The stamp: Go's fmt.Sprintln(os.Getpid()) through writeAtomic.
    const std::string stamp = s.state + "/maintenance.stamp";
    ASSERT_TRUE(exists(stamp)) << "maintenance.stamp names only a finished batch";
    EXPECT_EQ(read_file(stamp), std::to_string(ws::gc_stamp_pid()) + "\n");
}

TEST(GcSweep, PlanOrderIsLeafFirstSoAChainGoesFromItsLeaves) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    auto store = open_store(s.root);
    commit_snapshot(store, "root", "");
    commit_snapshot(store, "a", "root");
    commit_snapshot(store, "a1", "a");
    commit_snapshot(store, "a2", "a");
    commit_snapshot(store, "b", "root");

    auto swept = run_sweep(s.config(), {"root"});
    ASSERT_TRUE(swept) << (swept ? "" : swept.error().to_string());
    EXPECT_EQ(swept->removed, 4) << "a1, a2, a, b";
    auto after = open_store(s.root);
    EXPECT_EQ(names_of(after), (std::vector<std::string>{"root"}));
}

TEST(GcSweep, NoRootsWithoutEverythingRefusesAndRemovesNothing) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    auto store = open_store(s.root);
    commit_snapshot(store, "lonely", "");

    const auto stop_at = std::chrono::system_clock::now() + std::chrono::seconds(60);
    auto refused = ws::gc_sweep(s.config(), {}, true, false, stop_at, 60, std::chrono::milliseconds{1000});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().text,
              "sweep has no roots (no head, no config protect, no project generation, no arguments); "
              "refusing to reclaim every unleased snapshot without -everything");
    EXPECT_FALSE(exists(s.state + "/maintenance.stamp")) << "a refused plan does no work";
    auto after = open_store(s.root);
    EXPECT_EQ(names_of(after), (std::vector<std::string>{"lonely"}));
}

TEST(GcSweep, HeadFileIsARootAndABlankHeadRefuses) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    auto store = open_store(s.root);
    commit_snapshot(store, "root", "");
    commit_snapshot(store, "loose", "root");

    // rootNames reads state/head: its content names the protected snapshot.
    ASSERT_EQ(write_file(s.state + "/head", "root\n"), 0);
    // With no roots and no -everything, the head alone is the root.
    const auto stop_at = std::chrono::system_clock::now() + std::chrono::seconds(60);
    auto swept = ws::gc_sweep(s.config(), {}, true, false, stop_at, 60, std::chrono::milliseconds{1000});
    ASSERT_TRUE(swept) << (swept ? "" : swept.error().to_string());
    EXPECT_EQ(swept->removed, 1);
    auto after = open_store(s.root);
    EXPECT_EQ(names_of(after), (std::vector<std::string>{"root"}));

    // A blank head is Go's refusal, not an empty roots list.
    ASSERT_EQ(write_file(s.state + "/head", "\n"), 0);
    auto blank = ws::gc_sweep(s.config(), {}, true, false, stop_at, 60, std::chrono::milliseconds{1000});
    ASSERT_FALSE(blank);
    EXPECT_EQ(blank.error().text, "generation head file " + s.state +
                                      "/head is empty; restore it with `restore -head` or remove it to reseed");
}

TEST(GcSweep, FreeFlatLocksGoAndHeldOnesStay) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    auto store = open_store(s.root);
    commit_snapshot(store, "root", "");
    const std::string locks = s.state + "/locks";
    ASSERT_EQ(::mkdir(locks.c_str(), 0700), 0);
    free_lease(locks + "/flat-a.lock");
    free_lease(locks + "/flat-b.lock");
    free_lease(locks + "/other.lock");
    const auto holder = lease_child(locks + "/flat-b.lock");

    auto swept = run_sweep(s.config(), {"root"});
    stop_child(holder.first);
    ASSERT_TRUE(swept) << (swept ? "" : swept.error().to_string());
    EXPECT_FALSE(exists(locks + "/flat-a.lock"));
    EXPECT_TRUE(exists(locks + "/flat-b.lock")) << "a checkpoint holds it";
    EXPECT_TRUE(exists(locks + "/other.lock")) << "not a flat-*.lock";
}

TEST(GcSweep, MaintenanceLockTimesOutAndSaysSo) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    auto store = open_store(s.root);
    commit_snapshot(store, "root", "");
    const std::string locks = s.state + "/locks";
    ASSERT_EQ(::mkdir(locks.c_str(), 0700), 0);
    free_lease(locks + "/maintenance.gate");
    const auto holder = lease_child(locks + "/maintenance.gate");

    const auto stop_at = std::chrono::system_clock::now() + std::chrono::seconds(60);
    const auto began = std::chrono::steady_clock::now();
    auto refused = ws::gc_sweep(s.config(), {"root"}, true, true, stop_at, 60, std::chrono::milliseconds{120});
    const auto waited = std::chrono::steady_clock::now() - began;
    stop_child(holder.first);
    ASSERT_FALSE(refused);
    EXPECT_GE(waited, std::chrono::milliseconds{120});
    EXPECT_EQ(refused.error().text,
              "lock maintenance gate (" + locks +
                  "/maintenance.gate) not acquired within 120ms; held by pids " +
                  std::to_string(holder.first)) << refused.error().text;
    EXPECT_FALSE(exists(s.state + "/maintenance.stamp"));
}

TEST(GcSweep, TimeoutStopsRemovingWritesTheStampAndRefuses) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    auto store = open_store(s.root);
    commit_snapshot(store, "root", "");
    commit_snapshot(store, "loose", "root");

    // The deadline has passed before the first removal: Go stops there, does
    // not count the removal, writes the stamp (it may have done work) and
    // refuses for exit 75.
    const auto stop_at = std::chrono::system_clock::now();
    auto refused = ws::gc_sweep(s.config(), {"root"}, true, true, stop_at, 7, std::chrono::milliseconds{1000});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().text,
              "sweep stopped after sweep_timeout_seconds=7: removed 0, left 1 eligible snapshots for the next sweep");
    EXPECT_EQ(ws::gc_sweep_timeout_seconds(refused.error().text), std::optional<int>{7});
    EXPECT_EQ(ws::gc_sweep_timeout_seconds("remove x: no such snapshot"), std::nullopt);
    EXPECT_EQ(read_file(s.state + "/maintenance.stamp"), std::to_string(ws::gc_stamp_pid()) + "\n");
    auto after = open_store(s.root);
    EXPECT_EQ(names_of(after), (std::vector<std::string>{"loose", "root"}));
}

TEST(GcSweep, StampBytesArePidsDecimalAndOneNewline) {
    EXPECT_EQ(ws::gc_stamp_bytes(1), "1\n");
    EXPECT_EQ(ws::gc_stamp_bytes(4242), "4242\n");
    EXPECT_EQ(ws::gc_stamp_pid(), static_cast<int>(::getpid()));
}

TEST(GcSweep, FolderViewRecordIsARootAndUnmanagedTransientsKeepThemselves) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    auto store = open_store(s.root);
    commit_snapshot(store, "root", "");
    // A view: not committed, not managed, named by a folder record. A sweep
    // that did not read the records would keep it "unmanaged View" anyway;
    // the record makes it a root by name instead.
    ASSERT_TRUE(store.view("view-1", "root"));
    // An Active snapshot with no folder record: kept, "unmanaged Active".
    ASSERT_TRUE(store.prepare("stray-active", "root"));
    // A managed transient of a dead build: eligible.
    ASSERT_TRUE(store.prepare("build-0123456789abcdef0123456789abcdef", "root"));

    const std::string folders = s.state + "/folders";
    const std::string json = "{\"id\":\"f1\",\"view\":\"view-1\"}\n";
    ASSERT_EQ(::mkdir(folders.c_str(), 0700), 0);
    ASSERT_EQ(write_file(folders + "/f1.json", json), 0);
    ASSERT_EQ(write_file(folders + "/broken.json", "{ not json"), 0); // skipped, not a refusal

    auto swept = run_sweep(s.config(), {"root"});
    ASSERT_TRUE(swept) << (swept ? "" : swept.error().to_string());
    EXPECT_EQ(swept->removed, 1) << "the dead build's transient";
    ASSERT_EQ(swept->logs.size(), 4u);
    EXPECT_EQ(swept->logs[0].level, "WARN");
    EXPECT_EQ(swept->logs[0].msg, "unmanaged non-committed snapshot kept");
    ASSERT_EQ(swept->logs[0].attrs.size(), 2u);
    EXPECT_EQ(swept->logs[0].attrs[0].key, "snapshot");
    EXPECT_EQ(swept->logs[0].attrs[0].text, "stray-active");
    EXPECT_EQ(swept->logs[0].attrs[0].kind, ws::GcSweepAttr::Kind::String);
    EXPECT_EQ(swept->logs[0].attrs[1].key, "kind");
    EXPECT_EQ(swept->logs[0].attrs[1].text, "Active");
    EXPECT_EQ(swept->logs[0].attrs[1].kind, ws::GcSweepAttr::Kind::String);
    auto after = open_store(s.root);
    EXPECT_EQ(names_of(after), (std::vector<std::string>{"root", "stray-active", "view-1"}));
}

TEST(GcSweep, KillPointsAreGoSExportInOrder) {
    // journalpoints.go:64-66, daemon-store family, in journalPoints() order.
    EXPECT_EQ(ws::gc_sweep_kill_points(),
              (std::vector<std::string>{"sweep-removed", "prune-lease-removed", "remove-snapshot-removed"}));
}

#if defined(WS_TESTHOOKS)

TEST(GcSweep, SweepRemovedDiesInAForkedChildAndTheStoreStaysConsistent) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    {
        auto store = open_store(s.root);
        commit_snapshot(store, "root", "");
        commit_snapshot(store, "loose", "root");
    }
    const std::string leases = s.state + "/leases";
    ASSERT_EQ(::mkdir(leases.c_str(), 0700), 0);
    free_lease(leases + "/loose.lease");
    const std::string kill_once = dir("once");
    ASSERT_EQ(::mkdir(kill_once.c_str(), 0700), 0);

    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", "sweep-removed", 1);
        ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_ONCE", kill_once.c_str(), 1);
        GcSweepConfig cfg = s.config();
        const auto stop_at = std::chrono::system_clock::now() + std::chrono::seconds(60);
        auto swept = ws::gc_sweep(cfg, {"root"}, true, true, stop_at, 60, std::chrono::milliseconds{1000});
        ::_exit(swept ? 0 : 1);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << status;
    EXPECT_TRUE(exists(kill_once + "/sweep-removed.killed")) << "the point was reached";
    // The kill is after the store's Remove returned: the record and its
    // directory are gone, the plan's later steps (lease prune, stamp) are an
    // interrupted sweep's for the next run.
    auto after = open_store(s.root);
    EXPECT_EQ(names_of(after), (std::vector<std::string>{"root"}));
    EXPECT_TRUE(exists(leases + "/loose.lease")) << "the prune had not run";
    EXPECT_FALSE(exists(s.state + "/maintenance.stamp")) << "the batch had not finished";

    // The rerun (no kill) finishes the job: the free lease file goes and the
    // stamp is written.
    auto rerun = run_sweep(s.config(), {"root"});
    ASSERT_TRUE(rerun) << (rerun ? "" : rerun.error().to_string());
    EXPECT_FALSE(exists(leases + "/loose.lease"));
    EXPECT_EQ(read_file(s.state + "/maintenance.stamp"), std::to_string(ws::gc_stamp_pid()) + "\n");
}

TEST(GcSweep, RemoveSnapshotRemovedDiesBeforeTheLeaseUnlink) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    {
        auto store = open_store(s.root);
        commit_snapshot(store, "free", "");
    }
    const std::string leases = s.state + "/leases";
    ASSERT_EQ(::mkdir(leases.c_str(), 0700), 0);
    const std::string lease = leases + "/free.lease";
    free_lease(lease);
    const std::string kill_once = dir("once");
    ASSERT_EQ(::mkdir(kill_once.c_str(), 0700), 0);

    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", "remove-snapshot-removed", 1);
        ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_ONCE", kill_once.c_str(), 1);
        auto removed = ws::gc_safe_remove(s.config(), "free", true, std::chrono::milliseconds{1000});
        ::_exit(removed ? 0 : 1);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << status;
    EXPECT_TRUE(exists(kill_once + "/remove-snapshot-removed.killed")) << "the point was reached";
    // gc.go safeRemove kills after Remove and before os.Remove(lease): recovery
    // has no journal work; the removed record stays absent and its free lease
    // remains for the next sweep to prune.
    auto after = open_store(s.root);
    EXPECT_TRUE(names_of(after).empty());
    EXPECT_TRUE(exists(lease));
}

TEST(GcSweep, PruneLeaseRemovedDiesInAForkedChildBeforeTheStamp) {
    ws::test::TempDir dir;
    Store s = make_store(dir);
    {
        auto store = open_store(s.root);
        commit_snapshot(store, "root", "");
        commit_snapshot(store, "loose", "root");
    }
    const std::string leases = s.state + "/leases";
    ASSERT_EQ(::mkdir(leases.c_str(), 0700), 0);
    free_lease(leases + "/loose.lease");
    const std::string kill_once = dir("once");
    ASSERT_EQ(::mkdir(kill_once.c_str(), 0700), 0);

    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", "prune-lease-removed", 1);
        ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_ONCE", kill_once.c_str(), 1);
        GcSweepConfig cfg = s.config();
        const auto stop_at = std::chrono::system_clock::now() + std::chrono::seconds(60);
        auto swept = ws::gc_sweep(cfg, {"root"}, true, true, stop_at, 60, std::chrono::milliseconds{1000});
        ::_exit(swept ? 0 : 1);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << status;
    EXPECT_TRUE(exists(kill_once + "/prune-lease-removed.killed")) << "the point was reached";
    auto after = open_store(s.root);
    EXPECT_EQ(names_of(after), (std::vector<std::string>{"root"}));
    EXPECT_FALSE(exists(leases + "/loose.lease")) << "the unlink preceded the kill";
    EXPECT_FALSE(exists(s.state + "/maintenance.stamp")) << "the stamp follows the prune";

    auto rerun = run_sweep(s.config(), {"root"});
    ASSERT_TRUE(rerun) << (rerun ? "" : rerun.error().to_string());
    EXPECT_EQ(read_file(s.state + "/maintenance.stamp"), std::to_string(ws::gc_stamp_pid()) + "\n");
}

TEST(GcSweep, ThePointFiresOnlyInTheProcessThatNamesIt) {
    // Go's killPoint reads KILL_AT on every call: a sweep in a process that
    // does not name these points removes everything and stamps, in one run.
    ws::test::TempDir dir;
    Store s = make_store(dir);
    auto store = open_store(s.root);
    commit_snapshot(store, "root", "");
    commit_snapshot(store, "loose-1", "root");
    commit_snapshot(store, "loose-2", "root");
    auto swept = run_sweep(s.config(), {"root"});
    ASSERT_TRUE(swept) << (swept ? "" : swept.error().to_string());
    EXPECT_EQ(swept->removed, 2);
    EXPECT_TRUE(exists(s.state + "/maintenance.stamp"));
}

#endif // WS_TESTHOOKS
