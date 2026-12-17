// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/snapstore_test.go, plus the format-corpus snapshot
// goldens (tests/formats/snapshot-metadata*.golden) and a forked child killed
// at each writeAtomic point save_meta reaches.

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <regex>
#include <string>
#include <thread>

#include "core/archive_admission.hpp"
#include "core/archive_snapshot.hpp"
#include "core/archive_transient.hpp"
#include "core/cancel_context.hpp"
#include "core/commands.hpp"
#include "core/restore_snapshot.hpp"
#include "core/snapstore.hpp"
#include "core/snapshot_chain.hpp"
#include "core/store_loss.hpp"
#include "support.hpp"
#include "sys/stdfs.hpp"

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR: tests/formats of this source tree"
#endif
#ifndef WS_SNAP_HELPER
#error "WS_SNAP_HELPER: the snapshot-store kill helper"
#endif

namespace {

std::string golden_body(const std::string &name) {
    const std::string path = std::string(WS_FORMATS_DIR) + "/" + name + ".golden";
    const std::string raw = ws::test::read_file(path);
    EXPECT_FALSE(raw.empty()) << "missing golden " << path;
    std::string_view rest = raw;
    while (rest.starts_with('#')) {
        const std::size_t nl = rest.find('\n');
        if (nl == std::string_view::npos) {
            return {};
        }
        rest.remove_prefix(nl + 1);
    }
    return std::string(rest);
}

// replaceVolatileKeys for created/updated unixns (format_corpus_norm_test.go).
std::string subst_unixns(const std::string &bytes) {
    static const std::regex re(R"re("((?:created|updated))"\s*:\s*(1[7-9][0-9]{17}))re");
    return std::regex_replace(bytes, re, "\"$1\":<volatile:unixns>");
}

std::string meta_path(const std::string &root) { return root + "/metadata.db"; }

std::string snapstore_go_value(const std::string &key) {
    static const std::string values = ws::test::read_file(std::string(WS_REPO) + "/tests/snapstore/go-values.golden");
    const std::string prefix = key + "=";
    const std::size_t pos = values.find(prefix);
    EXPECT_NE(pos, std::string::npos) << "missing Go-recorded value " << key;
    if (pos == std::string::npos) {
        return {};
    }
    const std::size_t end = values.find('\n', pos);
    return values.substr(pos + prefix.size(), end - pos - prefix.size());
}

void expect_contains(const std::string &text, const std::string &needle) {
    EXPECT_NE(text.find(needle), std::string::npos) << text;
}

struct FaultGuard {
    ws::SnapFaultFn *slot;
    ws::SnapFaultFn previous;
    explicit FaultGuard(ws::SnapFaultFn *slot) : slot(slot), previous(*slot) {}
    ~FaultGuard() { *slot = previous; }
    FaultGuard(const FaultGuard &) = delete;
    FaultGuard &operator=(const FaultGuard &) = delete;
};

ws::SnapshotStore must_open(const std::string &root) {
    auto opened = ws::SnapshotStore::open_meta(root);
    EXPECT_TRUE(opened) << (opened ? "" : opened.error().text);
    if (!opened) {
        return {};
    }
    return std::move(*opened);
}

} // namespace

TEST(Snapstore, PluginOpenDowngradesBootLockAndBlocksSuccessorUntilClose) {
    ws::test::TempDir dir;
    auto first = ws::SnapshotStore::open_plugin(dir.path());
    ASSERT_TRUE(first) << first.error().text;

    const std::string boot = dir.path() + "/boot.lock";
    const int contender = ::open(boot.c_str(), O_RDWR | O_CLOEXEC);
    ASSERT_GE(contender, 0);
    ASSERT_NE(::flock(contender, LOCK_EX | LOCK_NB), 0);
    ASSERT_EQ(errno, EWOULDBLOCK);

    first->close();
    ASSERT_EQ(::flock(contender, LOCK_EX | LOCK_NB), 0);
    ASSERT_EQ(::flock(contender, LOCK_UN), 0);
    ASSERT_EQ(::close(contender), 0);

    auto next = ws::SnapshotStore::open_plugin(dir.path());
    ASSERT_TRUE(next) << next.error().text;
}

TEST(Snapstore, PrepareCommitViewRemove) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    ASSERT_TRUE(store.walk([](const ws::SnapInfo &) -> std::expected<void, ws::SnapError> { return {}; }));
    auto mounts = store.prepare("active", "");
    ASSERT_TRUE(mounts) << mounts.error().text;
    ASSERT_EQ(mounts->size(), 1u);
    EXPECT_EQ((*mounts)[0].type, "bind");
    const std::string opts = [&] {
        std::string joined;
        for (const std::string &opt : (*mounts)[0].options) {
            if (!joined.empty()) {
                joined.push_back(',');
            }
            joined += opt;
        }
        return joined;
    }();
    EXPECT_NE(opts.find("rw"), std::string::npos) << opts;
    ASSERT_TRUE(ovl::sys::stdfs::write(std::string((*mounts)[0].source) + "/a", "x"));
    ASSERT_TRUE(store.commit("root", "active")) << store.commit("root", "active").error().text;
    auto gone = store.stat("active");
    EXPECT_FALSE(gone);
    EXPECT_TRUE(gone.error().is_not_found());
    auto info = store.stat("root");
    ASSERT_TRUE(info) << info.error().text;
    EXPECT_EQ(info->kind, ws::SnapKind::Committed);
    EXPECT_EQ(info->parent, "");
    auto child = store.prepare("child", "root");
    ASSERT_TRUE(child) << child.error().text;
    EXPECT_EQ((*child)[0].type, "overlay");
    std::string joined;
    for (const std::string &opt : (*child)[0].options) {
        if (!joined.empty()) {
            joined.push_back(',');
        }
        joined += opt;
    }
    EXPECT_NE(joined.find("lowerdir="), std::string::npos) << joined;
    EXPECT_NE(joined.find("upperdir="), std::string::npos) << joined;
    EXPECT_NE(joined.find("workdir="), std::string::npos) << joined;
    auto blocked = store.remove("root");
    EXPECT_FALSE(blocked);
    EXPECT_TRUE(blocked.error().is_failed_precondition()) << blocked.error().text;
    auto view = store.view("pin", "root");
    ASSERT_TRUE(view) << view.error().text;
    EXPECT_EQ((*view)[0].type, "bind");
    EXPECT_EQ((*view)[0].source, (*mounts)[0].source);
    ASSERT_TRUE(store.commit("root2", "child")) << store.commit("root2", "child").error().text;
    auto chain = store.view("pin2", "root2");
    ASSERT_TRUE(chain) << chain.error().text;
    EXPECT_EQ((*chain)[0].type, "overlay");
    std::string lowers;
    for (const std::string &opt : (*chain)[0].options) {
        constexpr std::string_view prefix = "lowerdir=";
        if (opt.starts_with(prefix)) {
            lowers = opt.substr(prefix.size());
        }
    }
    int parts = lowers.empty() ? 0 : 1;
    for (char c : lowers) {
        if (c == ':') {
            ++parts;
        }
    }
    EXPECT_EQ(parts, 2) << lowers;
    auto missing = store.remove("missing");
    EXPECT_TRUE(!missing && missing.error().is_not_found());
    ASSERT_TRUE(store.remove("pin"));
    ASSERT_TRUE(store.remove("pin2"));
    ASSERT_TRUE(store.remove("root2"));
    ASSERT_TRUE(store.remove("root"));
    int left = 0;
    ASSERT_TRUE(store.walk([&](const ws::SnapInfo &) -> std::expected<void, ws::SnapError> {
        ++left;
        return {};
    }));
    EXPECT_EQ(left, 0);
}

// A store that committed what its own Prepare created: Prepare names the
// snapshot KEY (the version name the seed prepares with), Commit names it NAME
// (publication.go:  active "build-"+id is prepared, o.name is committed over
// it). Named apart so the commit's already-exists check cannot refuse it.
TEST(Snapstore, PrepareThenCommitUnderAnotherNameIsCommitted) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    auto mounts = store.prepare("active", "");
    ASSERT_TRUE(mounts) << mounts.error().text;
    ASSERT_EQ(mounts->size(), 1u);
    ASSERT_TRUE(ovl::sys::stdfs::write((*mounts)[0].source + "/member", "content"));
    auto committed = store.commit("v1", "active");
    ASSERT_TRUE(committed) << committed.error().text;
    auto gone = store.stat("active");
    EXPECT_FALSE(gone);
    EXPECT_TRUE(gone.error().is_not_found());
    auto info = store.stat("v1");
    ASSERT_TRUE(info) << info.error().text;
    EXPECT_EQ(info->kind, ws::SnapKind::Committed);
    std::vector<std::string> listed;
    ASSERT_TRUE(store.walk([&](const ws::SnapInfo &snap) -> std::expected<void, ws::SnapError> {
        listed.push_back(snap.name + ":" + std::string(ws::snap_kind_label(snap.kind)));
        return {};
    }));
    ASSERT_EQ(listed.size(), 1u);
    EXPECT_EQ(listed[0], "v1:Committed");
}

TEST(SnapshotChain, MatchesGoCheckpointSelectionAndStoredUsage) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    ws::MetaDoc doc;
    doc.snaps_nil = false;
    doc.snaps = {
        {"1", "base", "", "committed", 7, 101, 0, 0},
        {"2", "tip", "base", "committed", 11, 202, 0, 0},
        {"3", "flat-tip", "", "committed", 13, 303, 0, 0},
    };
    ASSERT_TRUE(store.save_doc(doc));

    auto depth = ws::snapshot_depth(store, "tip");
    ASSERT_TRUE(depth) << depth.error().text;
    EXPECT_EQ(depth->source, snapstore_go_value("checkpoint_source"));
    EXPECT_EQ(depth->depth, std::stoi(snapstore_go_value("checkpoint_depth")));

    auto usage = ws::chain_usage(store, "tip");
    ASSERT_TRUE(usage) << usage.error().text;
    EXPECT_EQ(*usage, std::stoull(snapstore_go_value("chain_usage")));

    auto empty = ws::snapshot_depth(store, "");
    ASSERT_TRUE(empty) << empty.error().text;
    EXPECT_EQ(empty->source, snapstore_go_value("empty_source"));
    EXPECT_EQ(empty->depth, std::stoi(snapstore_go_value("empty_depth")));
}

TEST(SnapshotChain, RejectsInvalidCheckpointAndActiveParentLikeGo) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    ws::MetaDoc doc;
    doc.snaps_nil = false;
    doc.snaps = {
        {"1", "base", "", "committed", 1, 1, 0, 0},
        {"2", "tip", "base", "active", 1, 1, 0, 0},
        {"3", "flat-tip", "base", "committed", 1, 1, 0, 0},
    };
    ASSERT_TRUE(store.save_doc(doc));

    auto checkpoint = ws::snapshot_depth(store, "tip");
    ASSERT_FALSE(checkpoint);
    EXPECT_EQ(checkpoint.error().text, snapstore_go_value("invalid_checkpoint"));

    doc.snaps.pop_back();
    ASSERT_TRUE(store.save_doc(doc));
    auto parent = ws::snapshot_depth(store, "tip");
    ASSERT_FALSE(parent);
    EXPECT_EQ(parent.error().text, snapstore_go_value("active_parent"));
}

TEST(RestoreSnapshot, RejectsRelativeInputExistingNameAndShortSpaceLikeGo) {
    ws::test::TempDir dir;
    const ws::Layout layout{dir.path() + "/store", dir.path() + "/state", "", ""};
    auto store = must_open(layout.root);
    const ws::ArchiveAdmissionConfig admission{layout.root, 100, 0};
    const ws::ArchiveHeadroom headroom{1000, false, 0, 0, 0, false};
    auto relative = ws::restore_snapshot(layout, store, admission, headroom, "restored", "in.tar", false, "", std::chrono::milliseconds{100});
    ASSERT_FALSE(relative);
    EXPECT_EQ(relative.error().text, snapstore_go_value("restore_relative"));

    const std::string input = dir.path() + "/in.tar";
    ASSERT_TRUE(ovl::sys::stdfs::write(input, "1234567890"));
    ASSERT_TRUE(store.prepare("active", ""));
    ASSERT_TRUE(store.commit("restored", "active"));
    auto exists = ws::restore_snapshot(layout, store, admission, headroom, "restored", input, false, "", std::chrono::milliseconds{100});
    ASSERT_FALSE(exists);
    EXPECT_EQ(exists.error().text, snapstore_go_value("restore_exists"));

    auto short_space = ws::restore_snapshot(layout, store, {layout.root, 1000, 0}, {100, false, 0, 0, 0, false},
                                                    "other", input, false, "", std::chrono::milliseconds{100});
    ASSERT_FALSE(short_space);
    EXPECT_EQ(short_space.error().text,
              std::regex_replace(snapstore_go_value("restore_short_space"), std::regex("/corpus/store"), layout.root));
}

TEST(ArchiveSnapshot, RejectsRelativeAndExistingOutputLikeGo) {
    ws::test::TempDir dir;
    const ws::Layout layout{dir.path() + "/store", dir.path() + "/state", "", ""};
    auto store = must_open(layout.root);
    const ws::ArchiveAdmissionConfig admission{layout.root, 0, 0};
    const ws::ArchiveHeadroom headroom{UINT64_MAX, false, 0, 0, 0, false};
    auto relative = ws::archive_snapshot(layout, store, admission, headroom, "missing", "out.tar", std::chrono::milliseconds{100});
    ASSERT_FALSE(relative);
    EXPECT_EQ(relative.error().text, snapstore_go_value("archive_relative"));

    const std::string output = dir.path() + "/out.tar";
    ASSERT_TRUE(ovl::sys::stdfs::write(output, "already there"));
    auto exists = ws::archive_snapshot(layout, store, admission, headroom, "missing", output, std::chrono::milliseconds{100});
    ASSERT_FALSE(exists);
    EXPECT_EQ(exists.error().text,
              std::regex_replace(snapstore_go_value("archive_exists"), std::regex("/corpus"), dir.path()));
}

TEST(ArchiveAdmission, MatchesGoHeadroomAndSameFilesystemShortfall) {
    const ws::ArchiveAdmissionConfig cfg{"/backend", 100, 500};
    const ws::ArchiveHeadroom h{80, true, 300, 250, 450, true};
    EXPECT_EQ(ws::archive_available(h), std::stoull(snapstore_go_value("archive_available")));
    EXPECT_EQ(ws::archive_shortfall(h, cfg, 60), snapstore_go_value("archive_shortfall"));
    EXPECT_EQ(ws::archive_space_refusal(h, cfg, 60, true, "/archive", 999), snapstore_go_value("archive_same_fs"));
}

TEST(ArchiveAdmission, MatchesGoDifferentFilesystemRule) {
    const ws::ArchiveAdmissionConfig cfg{"/backend", 1000, 1};
    const ws::ArchiveHeadroom h{0, true, 1, 1, 1, true};
    EXPECT_EQ(ws::archive_space_refusal(h, cfg, 80, false, "/archive", 79), snapstore_go_value("archive_different_fs"));
    EXPECT_EQ(ws::archive_space_refusal(h, cfg, 80, false, "/archive", 80), "");
}

TEST(ArchiveTransient, OwnsLeaseMountpointAndTrackedSnapshots) {
    ws::test::TempDir dir;
    const ws::Layout layout{dir.path() + "/store", dir.path() + "/state", "", ""};
    auto store = must_open(layout.root);
    auto transient = ws::ArchiveTransient::create(layout, store, "arch", std::chrono::milliseconds{100});
    ASSERT_TRUE(transient) << transient.error().text;
    EXPECT_TRUE(std::regex_match(transient->id(), std::regex("arch-[0-9a-f]{32}"))) << transient->id();
    EXPECT_TRUE(ovl::sys::stdfs::path_exists(transient->mountpoint()));
    EXPECT_TRUE(ovl::sys::stdfs::path_exists(layout.state + "/leases/" + transient->id() + ".lease"));

    ASSERT_TRUE(store.prepare(transient->id() + "-root", ""));
    transient->track(transient->id() + "-root");
    transient->close();
    EXPECT_FALSE(store.stat(transient->id() + "-root"));
    EXPECT_FALSE(ovl::sys::stdfs::path_exists(transient->mountpoint()));
    EXPECT_FALSE(ovl::sys::stdfs::path_exists(layout.state + "/leases/" + transient->id() + ".lease"));
}

TEST(ArchiveTransient, ForgetPreservesCommittedSnapshotAndSharedMaintenanceUsesTheGate) {
    ws::test::TempDir dir;
    const ws::Layout layout{dir.path() + "/store", dir.path() + "/state", "", ""};
    auto store = must_open(layout.root);
    auto transient = ws::ArchiveTransient::create(layout, store, "rest", std::chrono::milliseconds{100});
    ASSERT_TRUE(transient) << transient.error().text;
    const std::string active = transient->id() + "-root";
    ASSERT_TRUE(store.prepare(active, ""));
    transient->track(active);
    ASSERT_TRUE(store.commit("restored", active));
    transient->forget(active);
    transient->close();
    EXPECT_TRUE(store.stat("restored"));

    auto first = ws::lock_maintenance_shared(layout, std::chrono::milliseconds{100});
    ASSERT_TRUE(first) << first.error().text;
    auto second = ws::lock_maintenance_shared(layout, std::chrono::milliseconds{100});
    ASSERT_TRUE(second) << second.error().text;
}

TEST(Snapstore, KilledFirstPrepareMarkedOrphanIsCleanedAndIdNotReused) {
    ws::test::TempDir dir;
    {
        auto store = must_open(dir.path());
        store.close();
    }
    ASSERT_TRUE(ovl::sys::stdfs::create_dir_all(dir.path() + "/snapshots/1/fs"));
    ASSERT_TRUE(ovl::sys::stdfs::write(
        meta_path(dir.path()),
        "{\"version\":1,\"next\":1,\"txn\":{\"op\":\"create\",\"id\":\"1\",\"name\":\"killed\",\"kind\":\"active\"}}\n"));
    auto store = must_open(dir.path());
    auto mounts = store.prepare("again", "");
    ASSERT_TRUE(mounts) << mounts.error().text;
    EXPECT_EQ((*mounts)[0].source.find("/snapshots/1/"), std::string::npos) << (*mounts)[0].source;
    EXPECT_FALSE(ovl::sys::stdfs::path_exists(dir.path() + "/snapshots/1"));
}

TEST(Snapstore, OrphanIsCleanedAndNotReused) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    ASSERT_TRUE(ovl::sys::stdfs::create_dir_all(dir.path() + "/snapshots/1/fs"));
    ASSERT_TRUE(ovl::sys::stdfs::write(
        meta_path(dir.path()),
        "{\"version\":1,\"next\":1,\"txn\":{\"op\":\"create\",\"id\":\"1\",\"name\":\"killed\",\"kind\":\"active\"}}\n"));
    ASSERT_TRUE(store.prepare("a", ""));
    ASSERT_TRUE(store.stat("a"));
    auto mounts = store.mounts("a");
    ASSERT_TRUE(mounts) << mounts.error().text;
    EXPECT_EQ((*mounts)[0].source.find("/snapshots/1/"), std::string::npos) << (*mounts)[0].source;
    ASSERT_TRUE(store.cleanup());
    EXPECT_FALSE(ovl::sys::stdfs::path_exists(dir.path() + "/snapshots/1"));
}

TEST(Snapstore, UsageOfActiveWithMissingUpperIsNotCountedAsZero) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    auto mounts = store.prepare("active", "");
    ASSERT_TRUE(mounts) << mounts.error().text;
    auto removed = ovl::sys::stdfs::remove_dir_all((*mounts)[0].source);
    ASSERT_TRUE(removed) << ovl::sys::stdfs::io_error_text(removed.error());
    auto usage = store.usage("active");
    EXPECT_FALSE(usage);
    EXPECT_FALSE(usage.error().is_not_found()) << usage.error().text;
    auto total = ws::backend_usage(store);
    EXPECT_FALSE(total) << (total ? std::to_string(*total) : total.error().text);
}

// Go's diskUsage fails on any walk error (snapstore.go ~752-778); an entry the
// walk cannot read must fail the usage, not be skipped. This guards the
// failed-entry branch with EACCES (tests run as a non-root uid). It does NOT
// pin the removed ENOENT skip: the old code failed on EACCES too, and a
// mid-walk ENOENT cannot be produced deterministically.
TEST(Snapstore, UsageFailsOnAnUnreadableEntryLikeGo) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    auto mounts = store.prepare("active", "");
    ASSERT_TRUE(mounts) << mounts.error().text;
    const std::string secret = (*mounts)[0].source + "/secret";
    ASSERT_EQ(::mkdir(secret.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir((secret + "/inner").c_str(), 0700), 0);
    ASSERT_EQ(::chmod(secret.c_str(), 0), 0);
    auto usage = store.usage("active");
    ::chmod(secret.c_str(), 0700);
    EXPECT_FALSE(usage) << "usage counted past an unreadable directory";
}

// Go's store.Usage against the real store (tests/snapstore/go-values.golden,
// recorded from the real store through record_go_values_test.go): ctx is
// checked at entry ("context deadline exceeded") and per walked entry, but the
// metadata.lock flock is plain. A 1 s readOnly bound with the lock held stays
// blocked past the deadline and answers with the record once the lock frees
// (reviewer probe: blocked past 5 s, then usage={Inodes:0 Size:7} err=<nil>).
// readOnly.bound relabels only an error whose child context has expired, and
// list wraps it (main.go:625-648, gc.go:434).
TEST(Snapstore, UsageWaitsInTheStoreLockAndBoundsOnlyAnExpiredContext) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    auto mounts = store.prepare("active", "");
    ASSERT_TRUE(mounts) << mounts.error().text;
    ASSERT_TRUE(store.commit("blocked", "active"));
    struct Holder {
        int fd = -1;
        ~Holder() {
            if (fd >= 0) {
                ::flock(fd, LOCK_UN);
                ::close(fd);
            }
        }
    } holder;
    holder.fd = ::open((dir.path() + "/metadata.lock").c_str(), O_RDWR | O_CLOEXEC);
    ASSERT_GE(holder.fd, 0);
    ASSERT_EQ(::flock(holder.fd, LOCK_EX | LOCK_NB), 0);

    // An already-expired deadline is Go's store.Usage entry check.
    ws::CancelContext expired;
    expired.has_deadline = true;
    expired.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    auto immediate = store.usage("blocked", &expired);
    ASSERT_FALSE(immediate);
    EXPECT_EQ(immediate.error().text, snapstore_go_value("usage_deadline"));
    EXPECT_EQ(immediate.error().errno_value, ETIMEDOUT);

    // A deadline that passes while usage waits in flock does not end the call:
    // Go checks ctx only at entry and per walked entry, and a committed
    // snapshot's usage never walks, so the record comes back after unlock.
    ws::CancelContext bound;
    bound.has_deadline = true;
    bound.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    std::mutex mu;
    std::condition_variable cv;
    bool finished = false;
    std::expected<ws::SnapUsage, ws::SnapError> blocked = ws::SnapUsage{};
    std::thread worker([&] {
        auto got = store.usage("blocked", &bound);
        std::lock_guard<std::mutex> lock(mu);
        blocked = std::move(got);
        finished = true;
        cv.notify_all();
    });
    {
        std::unique_lock<std::mutex> lock(mu);
        const bool returned_while_locked = cv.wait_for(lock, std::chrono::milliseconds(400), [&] { return finished; });
        EXPECT_FALSE(returned_while_locked) << "usage returned while metadata.lock was held; Go waits in flock";
    }
    EXPECT_TRUE(bound.done()) << "the deadline passed while usage waited";
    ASSERT_EQ(::flock(holder.fd, LOCK_UN), 0);
    ASSERT_EQ(::close(holder.fd), 0);
    holder.fd = -1;
    worker.join();
    ASSERT_TRUE(blocked) << blocked.error().text;
    auto plain = store.usage("blocked");
    ASSERT_TRUE(plain) << plain.error().text;
    EXPECT_EQ(blocked->size, plain->size);
    EXPECT_EQ(blocked->inodes, plain->inodes);

    ws::CancelContext parent;
    parent.has_deadline = true;
    parent.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    auto wrapped = ws::commands::read_only_usage(store, "blocked", 1, &parent);
    ASSERT_FALSE(wrapped);
    EXPECT_EQ(wrapped.error().text, snapstore_go_value("usage_bound"));
    // cmd_list writes "usage of \"NAME\": " before the call's error.
    EXPECT_EQ("usage of \"blocked\": " + wrapped.error().text, snapstore_go_value("list_usage_bound"));
}

TEST(Snapstore, PrepareKeepsDirNamedByDocumentWhenDirSyncFailsAfterRename) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    FaultGuard guard(&ws::snap_fault_after_rename);
    struct Counter {
        static int &slot() {
            static int value = 0;
            return value;
        }
    };
    Counter::slot() = 0;
    ws::snap_fault_after_rename = [](std::string_view path) -> std::string {
        if (path.substr(path.rfind('/') + 1) != "metadata.db") {
            return {};
        }
        int &writes = Counter::slot();
        ++writes;
        if (writes < 2) {
            return {};
        }
        return "probe: directory fsync failed after rename";
    };
    auto prepared = store.prepare("active", "");
    ASSERT_FALSE(prepared);
    expect_contains(prepared.error().text, "fsync failed after rename");
    const std::string doc = ws::test::read_file(meta_path(dir.path()));
    expect_contains(doc, "\"name\":\"active\"");
    EXPECT_TRUE(ovl::sys::stdfs::path_exists(dir.path() + "/snapshots/1/fs"));
}

TEST(Snapstore, PrepareDiscardsDirWhenSaveFailsBeforeRename) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    FaultGuard guard(&ws::snap_fault_before_rename);
    ws::snap_fault_before_rename = [](std::string_view path) -> std::string {
        if (path.substr(path.rfind('/') + 1) == "metadata.db") {
            return "probe: rename not reached";
        }
        return {};
    };
    auto prepared = store.prepare("active", "");
    ASSERT_FALSE(prepared);
    expect_contains(prepared.error().text, "rename not reached");
    const std::string doc = ws::test::read_file(meta_path(dir.path()));
    EXPECT_EQ(doc.find("\"name\":\"active\""), std::string::npos) << doc;
    EXPECT_TRUE(ws::test::list_dir(dir.path() + "/snapshots").empty());
}

TEST(Snapstore, OpenMetaRefusesMissingOrWhitespaceDocumentBesideSnapshots) {
    for (const char *name : {"missing", "whitespace"}) {
        ws::test::TempDir dir;
        {
            auto store = must_open(dir.path());
            ASSERT_TRUE(store.prepare("active", ""));
            ASSERT_TRUE(store.commit("kept", "active"));
            store.close();
        }
        const std::string layer = dir.path() + "/snapshots/1/fs";
        EXPECT_TRUE(ovl::sys::stdfs::path_exists(layer)) << name;
        if (std::string(name) == "missing") {
            ASSERT_TRUE(ovl::sys::stdfs::remove_file(meta_path(dir.path())));
        } else {
            ASSERT_TRUE(ovl::sys::stdfs::write(meta_path(dir.path()), " \n"));
        }
        const std::string before = ws::test::read_file(meta_path(dir.path()));
        const bool missing = !ovl::sys::stdfs::path_exists(meta_path(dir.path()));
        auto opened = ws::SnapshotStore::open_meta(dir.path());
        ASSERT_FALSE(opened) << name;
        expect_contains(opened.error().text, "refusing to");
        auto checked = ws::check_metadata(dir.path());
        EXPECT_FALSE(checked) << name;
        const std::string after = ws::test::read_file(meta_path(dir.path()));
        const bool still_missing = !ovl::sys::stdfs::path_exists(meta_path(dir.path()));
        EXPECT_EQ(missing, still_missing);
        EXPECT_EQ(before, after);
        EXPECT_TRUE(ovl::sys::stdfs::path_exists(layer)) << name;
    }
}

TEST(Snapstore, OpenMetaRefusesVersion1DocumentThatNamesNothing) {
    const std::string docs[] = {
        "{\"version\":1}\n",
        "{\"version\":1,\"next\":0,\"snaps\":[]}\n",
        "{\"version\":1,\"next\":0,\"snaps\":null}\n",
        "{\n  \"version\": 1,\n  \"snaps\": []\n}\n",
    };
    for (const std::string &doc : docs) {
        ws::test::TempDir dir;
        {
            auto store = must_open(dir.path());
            ASSERT_TRUE(store.prepare("active", ""));
            ASSERT_TRUE(store.commit("kept", "active"));
            store.close();
        }
        const std::string layer = dir.path() + "/snapshots/1/fs";
        ASSERT_TRUE(ovl::sys::stdfs::write(layer + "/kept", "x"));
        ASSERT_TRUE(ovl::sys::stdfs::write(meta_path(dir.path()), doc));
        auto opened = ws::SnapshotStore::open_meta(dir.path());
        ASSERT_FALSE(opened) << doc << (opened ? "" : opened.error().text);
        expect_contains(opened.error().text, "refusing to start");
        auto shared = ws::SnapshotStore::open_shared(dir.path());
        ASSERT_FALSE(shared);
        expect_contains(shared.error().text, "refusing to start");
        auto checked = ws::check_metadata(dir.path());
        ASSERT_FALSE(checked);
        expect_contains(checked.error().text, "refusing to start");
        EXPECT_EQ(ws::test::read_file(meta_path(dir.path())), doc);
        EXPECT_TRUE(ovl::sys::stdfs::path_exists(layer + "/kept"));
    }
}

TEST(Snapstore, OpenMetaStillInitsAFreshStoreAndRefusesBolt) {
    ws::test::TempDir fresh;
    {
        auto store = must_open(fresh.path());
        store.close();
    }
    EXPECT_TRUE(ovl::sys::stdfs::path_exists(meta_path(fresh.path())));
    EXPECT_TRUE(ws::test::list_dir(fresh.path() + "/snapshots").empty());

    ws::test::TempDir dir;
    ASSERT_TRUE(ovl::sys::stdfs::create_dir_all(dir.path() + "/snapshots/1/fs"));
    const std::string bolt = "not-a-json-document";
    ASSERT_TRUE(ovl::sys::stdfs::write(meta_path(dir.path()), bolt));
    auto opened = ws::SnapshotStore::open_meta(dir.path());
    ASSERT_FALSE(opened);
    expect_contains(opened.error().text, "refusing to replace");
    EXPECT_EQ(ws::test::read_file(meta_path(dir.path())), bolt);
    EXPECT_TRUE(ovl::sys::stdfs::path_exists(dir.path() + "/snapshots/1"));
}

TEST(Snapstore, WholeBackendLossStillOpensAFreshStore) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.root = dir.path() + "/backend";
    layout.state = dir.path() + "/state";
    layout.projects = dir.path() + "/projects";
    ASSERT_TRUE(ovl::sys::stdfs::create_dir_all(layout.root));
    ASSERT_TRUE(ovl::sys::stdfs::create_dir_all(layout.state));
    ASSERT_TRUE(ovl::sys::stdfs::create_dir_all(layout.projects));
    ASSERT_TRUE(ws::write_store_id(layout));
    ASSERT_TRUE(ovl::sys::stdfs::remove_dir_all(layout.root));
    ASSERT_TRUE(ws::recover_store(layout)) << ws::recover_store(layout).error().to_string();
    const auto trim = [](std::string s) {
        while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) {
            s.pop_back();
        }
        return s;
    };
    const std::string recorded = trim(ws::test::read_file(ws::recorded_id_path(layout)));
    const std::string store_id = trim(ws::test::read_file(ws::store_id_path(layout)));
    EXPECT_FALSE(recorded.empty());
    EXPECT_EQ(recorded, store_id);
    auto store = must_open(layout.root);
    store.close();
    ASSERT_TRUE(store.prepare("again", ""));
}

TEST(Snapstore, MetadataTempInSnapshotsDoesNotWedgeAPublishedStore) {
    ws::test::TempDir dir;
    {
        auto store = must_open(dir.path());
        ASSERT_TRUE(store.prepare("active", ""));
        ASSERT_TRUE(store.commit("kept", "active"));
        store.close();
    }
    const std::string kept = dir.path() + "/snapshots/1/fs/kept";
    ASSERT_TRUE(ovl::sys::stdfs::write(kept, "x"));
    ASSERT_TRUE(ovl::sys::stdfs::write(dir.path() + "/snapshots/.2.preparing-18446744073709551615", "x"));
    const std::string before = ws::test::read_file(meta_path(dir.path()));
    auto opened = ws::SnapshotStore::open_meta(dir.path());
    ASSERT_TRUE(opened) << opened.error().text;
    ASSERT_TRUE(ws::check_metadata(dir.path()));
    EXPECT_EQ(ws::test::read_file(meta_path(dir.path())), before);
    EXPECT_TRUE(ovl::sys::stdfs::path_exists(kept));
}

TEST(Snapstore, PrepareHoldsMetadataLockWhileUnpublished) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    ASSERT_TRUE(store.prepare("base", ""));
    ASSERT_TRUE(store.commit("kept", "base"));
    FaultGuard guard(&ws::snap_fault_after_rename);
    const std::string root = dir.path();
    ws::snap_fault_after_rename = [](std::string_view path) -> std::string {
        if (path.substr(path.rfind('/') + 1) != "metadata.db") {
            return {};
        }
        // The root is recovered from the path: metadata.db's parent.
        const std::string store_root(path.substr(0, path.rfind('/')));
        if (!ws::metadata_lock_busy(store_root)) {
            return "metadata lock was not held";
        }
        return "probe: stop before publish rename";
    };
    (void)root;
    auto prepared = store.prepare("child", "kept");
    ASSERT_FALSE(prepared);
    EXPECT_EQ(prepared.error().text.find("metadata lock was not held"), std::string::npos) << prepared.error().text;
    expect_contains(prepared.error().text, "stop before publish");
    EXPECT_TRUE(ovl::sys::stdfs::path_exists(dir.path() + "/snapshots/1/fs"));
}

TEST(Snapstore, RecoverTxnBumpsNextToTxnId) {
    ws::test::TempDir dir;
    ASSERT_TRUE(ovl::sys::stdfs::create_dir_all(dir.path() + "/snapshots/5/fs"));
    ASSERT_TRUE(ovl::sys::stdfs::write(
        meta_path(dir.path()),
        "{\"version\":1,\"next\":1,\"txn\":{\"op\":\"create\",\"id\":\"5\",\"name\":\"late\",\"kind\":\"active\"}}\n"));
    auto store = must_open(dir.path());
    const std::string raw = ws::test::read_file(meta_path(dir.path()));
    EXPECT_EQ(raw.find("\"txn\""), std::string::npos) << raw;
    expect_contains(raw, "\"next\":5");
    auto mounts = store.prepare("again", "");
    ASSERT_TRUE(mounts) << mounts.error().text;
    EXPECT_EQ((*mounts)[0].source.find("/snapshots/5/"), std::string::npos) << (*mounts)[0].source;
}

TEST(Snapstore, DiscardChmodsMode000Workdir) {
    ws::test::TempDir dir;
    auto store = must_open(dir.path());
    auto mounts = store.prepare("active", "");
    ASSERT_TRUE(mounts) << mounts.error().text;
    const std::string work = dir.path() + "/snapshots/1/work/work";
    ASSERT_EQ(::mkdir(work.c_str(), 0700), 0) << work;
    ASSERT_EQ(::chmod(work.c_str(), 0), 0);
    ASSERT_TRUE(store.remove("active")) << store.remove("active").error().text;
    EXPECT_FALSE(ovl::sys::stdfs::path_exists(dir.path() + "/snapshots/1"));
}

// The modes a probe of the Go store measured on this tree under
// syscall.Umask(0o027) (main.go serviceUmask): withLock on an existing 0755
// root leaves 0755; a created store gives snapshots 0700, snapshots/<id> 0750,
// fs 0750, work 0710.
TEST(Snapstore, DirModesFollowTheDaemonUmaskAndExistingRootKeepsItsMode) {
    struct UmaskGuard {
        mode_t previous;
        explicit UmaskGuard(mode_t mask) : previous(::umask(mask)) {}
        ~UmaskGuard() { ::umask(previous); }
        UmaskGuard(const UmaskGuard &) = delete;
        UmaskGuard &operator=(const UmaskGuard &) = delete;
    } guard(0027);
    const auto mode_of = [](const std::string &path) -> mode_t {
        struct stat st {};
        EXPECT_EQ(::lstat(path.c_str(), &st), 0) << path;
        return st.st_mode & 07777;
    };

    ws::test::TempDir dir;
    const std::string root = dir.path() + "/store";
    ASSERT_EQ(::mkdir(root.c_str(), 0755), 0) << root;
    ASSERT_EQ(::chmod(root.c_str(), 0755), 0);
    auto store = must_open(root);
    EXPECT_EQ(mode_of(root), 0755) << "an existing store root keeps its mode, as Go's withLock does";
    auto mounts = store.prepare("active", "");
    ASSERT_TRUE(mounts) << mounts.error().text;
    EXPECT_EQ(mode_of(root + "/snapshots"), 0700);
    EXPECT_EQ(mode_of(root + "/snapshots/1"), 0750) << "0755 minus umask 0027, as Go's MkdirAll";
    EXPECT_EQ(mode_of(root + "/snapshots/1/fs"), 0750);
    EXPECT_EQ(mode_of(root + "/snapshots/1/work"), 0710) << "0711 minus umask 0027, as Go's Mkdir";
}

TEST(Snapstore, GoldensMatchWriterBytes) {
    {
        ws::test::TempDir dir;
        auto store = must_open(dir.path());
        EXPECT_EQ(ws::test::read_file(meta_path(dir.path())), golden_body("snapshot-metadata-empty"));
    }
    {
        ws::test::TempDir dir;
        auto store = must_open(dir.path());
        ASSERT_TRUE(store.prepare("layer-a", ""));
        ASSERT_TRUE(store.commit("base", "layer-a"));
        ASSERT_TRUE(store.prepare("layer-b", "base"));
        ASSERT_TRUE(store.commit("tip", "layer-b"));
        ASSERT_TRUE(store.view("pin", "tip"));
        EXPECT_EQ(subst_unixns(ws::test::read_file(meta_path(dir.path()))), golden_body("snapshot-metadata"))
            << ws::test::read_file(meta_path(dir.path()));
    }
    {
        ws::test::TempDir dir;
        auto store = must_open(dir.path());
        ASSERT_TRUE(store.prepare("layer-a", ""));
        ASSERT_TRUE(store.commit("base", "layer-a"));
        auto doc = store.read_doc();
        ASSERT_TRUE(doc) << doc.error().text;
        ASSERT_EQ(doc->next, 1) << "alloc_id raises next when the create takes its id";
        doc->next = 2;
        ws::MetaDoc settled = *doc;
        doc->has_txn = true;
        doc->txn = ws::TxnRecord{"create", "2", "doomed", "base", "active"};
        ASSERT_TRUE(store.save_doc(*doc));
        EXPECT_EQ(subst_unixns(ws::test::read_file(meta_path(dir.path()))), golden_body("snapshot-metadata-txn"))
            << ws::test::read_file(meta_path(dir.path()));
        settled.snaps_nil = true;
        settled.snaps.clear();
        settled.has_txn = true;
        settled.txn = ws::TxnRecord{"remove", "1", "", "", ""};
        ASSERT_TRUE(store.save_doc(settled));
        EXPECT_EQ(ws::test::read_file(meta_path(dir.path())), golden_body("snapshot-metadata-txn-remove"))
            << ws::test::read_file(meta_path(dir.path()));
    }
}

#if defined(WS_TESTHOOKS)

TEST(Snapstore, KilledAtEachWritePointConverges) {
    const char *points[] = {"atomic-temp", "atomic-temp:metadata.db"};
    for (const char *point : points) {
        ws::test::TempDir dir;
        {
            auto store = must_open(dir.path());
            store.close();
        }
        ws::test::Exec killed(WS_SNAP_HELPER, {dir.path(), "prepare", "active", ""},
                              {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", point}});
        EXPECT_EQ(killed.wait(), -SIGKILL) << point;
        const std::string doc = ws::test::read_file(meta_path(dir.path()));
        EXPECT_EQ(doc.find("\"name\":\"active\""), std::string::npos) << point << " " << doc;
        auto store = must_open(dir.path());
        auto mounts = store.prepare("again", "");
        ASSERT_TRUE(mounts) << point << " " << mounts.error().text;
        EXPECT_NE((*mounts)[0].source.find("/snapshots/1/"), std::string::npos) << point << " " << (*mounts)[0].source;
        ASSERT_TRUE(store.cleanup());
    }
    ws::test::TempDir dir;
    {
        auto store = must_open(dir.path());
        ASSERT_TRUE(store.prepare("active", ""));
        ASSERT_TRUE(store.commit("kept", "active"));
        store.close();
    }
    const std::string before = ws::test::read_file(meta_path(dir.path()));
    ws::test::Exec killed(WS_SNAP_HELPER, {dir.path(), "remove", "kept"},
                          {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "atomic-temp:metadata.db"}});
    EXPECT_EQ(killed.wait(), -SIGKILL);
    EXPECT_EQ(ws::test::read_file(meta_path(dir.path())), before);
    EXPECT_TRUE(ovl::sys::stdfs::path_exists(dir.path() + "/snapshots/1/fs"));
    auto store = must_open(dir.path());
    ASSERT_TRUE(store.remove("kept"));
    EXPECT_FALSE(ovl::sys::stdfs::path_exists(dir.path() + "/snapshots/1"));
}

#endif
