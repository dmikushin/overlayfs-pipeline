// SPDX-License-Identifier: GPL-2.0-or-later
//
// O2's behaviours (internal/engine/overlay_folder_test.go) and the R4 trash
// classifier matrix (class_test.go TestTrashClassifierClasses). Tick decisions
// use an injected clock so a git folder and an overlay folder of the same
// stamp take the branches folderTickOne / folderTickAfter take.

#include "core/folder_fuse.hpp"
#include "core/folder_repo.hpp"
#include "core/folder_tick.hpp"
#include "core/overlay_folder.hpp"
#include "core/reaper.hpp"
#include "core/sysx.hpp"

#include "support.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "sys/process.hpp"
#include "sys/stdfs.hpp"
#include "sys/xattr.hpp"

#ifndef WS_FUSE_BIN
#error "WS_FUSE_BIN"
#endif
#ifndef WS_FOLDER_FUSE_WORK
#error "WS_FOLDER_FUSE_WORK"
#endif

namespace {

const char *kFuseBin = WS_FUSE_BIN;
const char *kScratch = WS_FOLDER_FUSE_WORK;

void write_file(const std::string &path, const std::string &body) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out) << path;
    out << body;
}

int git_run(const std::vector<std::string> &args) {
    auto child = ws::sysx::spawn_piped_session("git", args, {}, "/");
    if (!child) {
        return 127;
    }
    child->stdin_write.reset();
    (void)ovl::sys::stdfs::read_to_end(child->stdout_read);
    (void)ovl::sys::stdfs::read_to_end(child->stderr_read);
    auto status = ovl::sys::wait(child->pid);
    return status ? *status : 127;
}

ws::Layout layout_of(const std::string &root) {
    ws::Layout layout;
    layout.root = root + "/root";
    layout.state = root + "/state";
    layout.projects = root + "/projects";
    std::filesystem::create_directories(layout.root);
    std::filesystem::create_directories(ws::folder_state_dir(layout));
    std::filesystem::create_directories(layout.state + "/locks");
    std::filesystem::create_directories(layout.projects);
    return layout;
}

ws::LifecycleWorld world_of(const ws::Layout &layout) {
    ws::LifecycleWorld world;
    world.layout = layout;
    world.fuse_bin = kFuseBin;
    world.lock_timeout = std::chrono::milliseconds{0};
    world.lease_idle_seconds = 300;
    world.check_linger = false;
    return world;
}

ws::FolderRecord overlay_record(const std::string &store) {
    ws::FolderRecord record;
    record.id = "o";
    record.project = "p";
    record.kind = "overlay";
    record.store = store;
    record.generation = "p.1.dir-1";
    record.lowers = {store + "/../lower"};
    record.views = 1;
    record.view = "folder-o-1";
    return record;
}

std::int64_t proc_start_of(const std::string &stat_path) {
    std::ifstream in(stat_path);
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto paren = data.rfind(')');
    EXPECT_NE(paren, std::string::npos) << stat_path;
    std::istringstream rest(data.substr(paren == std::string::npos ? 0 : paren + 1));
    std::string field;
    for (int i = 0; i < 20; ++i) {
        EXPECT_TRUE(static_cast<bool>(rest >> field)) << stat_path;
    }
    return field.empty() ? 0 : std::stoll(field);
}

struct MountStop {
    std::optional<ws::SupervisedMount> mounted;
    std::string root;
    ~MountStop() {
        if (mounted) {
            auto stopped = ws::stop_folder_mount(*mounted);
            if (!stopped) {
                ADD_FAILURE() << "teardown stop failed: " << stopped.error().to_string();
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

std::string trash_class(const std::string &trash) {
    std::error_code ec;
    if (!std::filesystem::is_directory(trash, ec)) {
        return {};
    }
    std::string first;
    bool pending = false;
    bool any = false;
    for (const auto &entry : std::filesystem::directory_iterator(trash, ec)) {
        any = true;
        std::array<std::uint8_t, 64> buf{};
        auto got = ovl::sys::lgetxattr(entry.path().string(), "user.trash.class", buf);
        if (!got || *got == 0) {
            pending = true;
            continue;
        }
        if (first.empty()) {
            first.assign(reinterpret_cast<const char *>(buf.data()), *got);
            while (!first.empty() && first.back() == '\0') {
                first.pop_back();
            }
        }
    }
    if (!any || pending) {
        return {};
    }
    return first;
}

std::string classify_until(const std::string &trash, int probes) {
    std::string got;
    for (int i = 0; i < probes; ++i) {
        got = trash_class(trash);
        if (!got.empty()) {
            return got;
        }
        ::usleep(20000);
    }
    return got;
}

} // namespace

TEST(OverlayFolder, ClassifierOptionsNameAMissingStoreGitDir) {
    ws::test::TempDir dir;
    const std::string store = dir.path() + "/store";
    std::filesystem::create_directories(store);
    ws::FolderRecord record = overlay_record(store);
    record.git = ws::FolderGit{};
    const std::string opts = ws::overlay_classifier_options(record);
    const auto at = opts.find(",git_dir=");
    ASSERT_NE(at, std::string::npos) << opts;
    std::string git_dir = opts.substr(at + std::string(",git_dir=").size());
    const auto comma = git_dir.find(',');
    ASSERT_NE(comma, std::string::npos);
    git_dir = git_dir.substr(0, comma);
    EXPECT_FALSE(std::filesystem::exists(git_dir)) << git_dir;
    EXPECT_EQ(git_dir.rfind(store, 0), 0u) << git_dir << " not inside " << store;
    EXPECT_NE(opts.find(",git_refs=HEAD"), std::string::npos) << opts;
    ws::FolderMountRequest request;
    request.id = record.id;
    request.store = store;
    request.lowers = {dir.path() + "/lower"};
    request.mountpoint = dir.path() + "/mnt";
    EXPECT_NE(ws::folder_mount_options(request).find(opts), std::string::npos);
}

TEST(OverlayFolder, StampIsTheUpperOnly) {
    ws::test::TempDir dir;
    const std::string upper = dir.path() + "/upper";
    std::filesystem::create_directories(upper);
    const std::string file = upper + "/f";
    write_file(file, "a\n");
    ws::FolderRecord record;
    record.id = "o";
    record.store = dir.path();
    record.kind = "overlay";
    const std::int64_t first = ws::overlay_stamp(record);
    EXPECT_NE(first, 0);
    const std::int64_t later = first + 2'000'000'000LL;
    struct timespec times[2] = {};
    times[0].tv_sec = later / 1000000000LL;
    times[0].tv_nsec = later % 1000000000LL;
    times[1] = times[0];
    ASSERT_EQ(::utimensat(AT_FDCWD, file.c_str(), times, 0), 0);
    const std::int64_t again = ws::overlay_stamp(record);
    EXPECT_GT(again, first) << first << " then " << again;
}

TEST(OverlayFolder, TickOfALostStoreIsNeitherRestoredNorLost) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    ws::LifecycleWorld world = world_of(layout);
    ws::FolderRecord record = overlay_record(layout.root + "/folders/o");
    record.lowers = {layout.root + "/versions/p/1"};
    std::filesystem::create_directories(record.lowers[0]);
    ASSERT_TRUE(ws::save_folder(layout, record)) << "save";
    const ws::FolderRecord before = record;
    auto entry = ws::folder_tick_one(world, "o", 24, 0);
    ASSERT_TRUE(entry) << entry.error().to_string();
    EXPECT_TRUE(entry->present);
    EXPECT_EQ(entry->text.count("restored"), 0u);
    EXPECT_EQ(entry->text.count("lost"), 0u);
    EXPECT_FALSE(entry->has_restored);
    EXPECT_FALSE(entry->has_lost);
    EXPECT_EQ(entry->text["kind"], "overlay");
    EXPECT_EQ(entry->text["restore"].find("deferred:"), 0u) << entry->text["restore"];
    EXPECT_NE(entry->text["restore"].find("O4"), std::string::npos);
    auto after = ws::load_folder(layout, "o");
    ASSERT_TRUE(after);
    EXPECT_FALSE(after->lost);
    EXPECT_FALSE(after->restored);
    EXPECT_EQ(after->generation, before.generation);
    EXPECT_FALSE(after->git);
}

TEST(OverlayFolder, AgentGitRequestsAreRefusedByKind) {
    ws::FolderRecord record;
    record.id = "o";
    record.project = "p";
    record.kind = "overlay";
    record.store = "/no/such";
    for (const char *op : {"sync", "explain"}) {
        auto refused = ws::overlay_agent_git_request(record, op);
        ASSERT_FALSE(refused) << op;
        const std::string text = refused.error().to_string();
        EXPECT_NE(text.find("overlay"), std::string::npos) << text;
        EXPECT_NE(text.find("needs a repository"), std::string::npos) << text;
    }
    for (const char *op : {"status", "ls", "undelete"}) {
        auto allowed = ws::overlay_agent_git_request(record, op);
        EXPECT_TRUE(allowed) << op << " " << (allowed ? "" : allowed.error().to_string());
    }
}

TEST(OverlayFolder, PrepareReportsAndMakesTheStoreDirs) {
    ws::test::TempDir dir;
    ws::FolderRecord record;
    record.id = "o";
    record.kind = "overlay";
    record.store = dir.path() + "/store";
    record.parent = dir.path() + "/folders/o";
    record.mount = record.parent + "/tree";
    record.owner_uid = static_cast<int>(::getuid());
    std::filesystem::create_directories(dir.path() + "/folders");
    std::filesystem::create_directories(record.store);
    auto report = ws::overlay_prepare(record);
    ASSERT_TRUE(report) << report.error().to_string();
    EXPECT_EQ(*report, "{\"mode\":\"prepare\",\"written\":[]}\n");
    for (const char *name : {"upper", "work", "trash"}) {
        EXPECT_TRUE(std::filesystem::is_directory(record.store + "/" + name));
    }
    EXPECT_TRUE(std::filesystem::is_directory(record.mount));
}

TEST(OverlayFolder, ServiceGitDirMakesAPlantedRepositoryPrecious) {
    if (!std::filesystem::is_regular_file(kFuseBin)) {
        FAIL() << "pinned fork binary missing at " << kFuseBin;
    }
    std::filesystem::create_directories(kScratch);
    MountStop guard;
    guard.root = std::string(kScratch) + "/w6a-service-" + std::to_string(::getpid());
    std::filesystem::remove_all(guard.root);
    const std::string repo = guard.root + "/client-repo";
    ASSERT_EQ(git_run({"init", "-q", repo}), 0);
    ASSERT_EQ(git_run({"-C", repo, "config", "user.name", "x"}), 0);
    ASSERT_EQ(git_run({"-C", repo, "config", "user.email", "x@x"}), 0);
    write_file(repo + "/f", "secret\n");
    ASSERT_EQ(git_run({"-C", repo, "add", "f"}), 0);
    ASSERT_EQ(git_run({"-C", repo, "commit", "-qm", "c"}), 0);
    const std::string lower = guard.root + "/lower";
    const std::string store = guard.root + "/store";
    const std::string mnt = guard.root + "/mnt";
    for (const std::string &d : {lower, store + "/upper", store + "/work", store + "/trash", mnt}) {
        std::filesystem::create_directories(d);
    }
    ws::FolderMountRequest request;
    request.id = "o";
    request.store = store;
    request.lowers = {lower};
    request.mountpoint = mnt;
    request.owner_uid = static_cast<int>(::getuid());
    request.owner_gid = static_cast<int>(::getgid());
    request.trash_max_bytes = 1048576;
    auto started = ws::start_folder_mount(kFuseBin, request);
    if (!started) {
        const std::string why = started.error().to_string();
        if (why.find("Operation not permitted") != std::string::npos || why.find("Permission denied") != std::string::npos) {
            GTEST_SKIP() << why;
        }
        FAIL() << why;
    }
    guard.mounted = *started;
    write_file(mnt + "/.git", "gitdir: " + repo + "/.git\n");
    write_file(mnt + "/f", "secret\n");
    ASSERT_EQ(::unlink((mnt + "/f").c_str()), 0);
    EXPECT_EQ(classify_until(store + "/trash", 100), "precious");
}

TEST(OverlayFolder, TrashClassifierMatrixMatchesTheFork) {
    if (!std::filesystem::is_regular_file(kFuseBin)) {
        FAIL() << "pinned fork binary missing at " << kFuseBin;
    }
    std::filesystem::create_directories(kScratch);
    const std::string root = std::string(kScratch) + "/w6a-class-" + std::to_string(::getpid());
    std::filesystem::remove_all(root);
    const std::string repo = root + "/client-repo";
    ASSERT_EQ(git_run({"init", "-q", repo}), 0);
    ASSERT_EQ(git_run({"-C", repo, "config", "user.name", "x"}), 0);
    ASSERT_EQ(git_run({"-C", repo, "config", "user.email", "x@x"}), 0);
    write_file(repo + "/f", "secret\n");
    ASSERT_EQ(git_run({"-C", repo, "add", "f"}), 0);
    ASSERT_EQ(git_run({"-C", repo, "commit", "-qm", "c"}), 0);
    const std::string empty = root + "/not-a-repo";
    std::filesystem::create_directories(empty);

    struct Case {
        const char *label;
        std::string extra;
        std::string want;
    };
    const std::vector<Case> cases = {
        {"no-git_dir", "", "in-git"},
        {"nonexistent-git_dir", ",git_dir=" + root + "/no-gitdir", "precious"},
        {"existing-dir-without-repository", ",git_dir=" + empty, ""},
    };
    int probes_that_classified = 5;
    for (const Case &c : cases) {
        MountStop guard;
        guard.root = root + "/" + c.label;
        std::filesystem::create_directories(guard.root);
        const std::string lower = guard.root + "/lower";
        const std::string upper = guard.root + "/upper";
        const std::string work = guard.root + "/work";
        const std::string trash = guard.root + "/trash";
        const std::string mnt = guard.root + "/mnt";
        const std::string store = guard.root + "/store";
        for (const std::string &d : {lower, upper, work, trash, mnt, store}) {
            std::filesystem::create_directories(d);
        }
        const std::string opts = "lowerdir=" + lower + ",upperdir=" + upper + ",workdir=" + work + ",trash=" + trash +
                                 ",trash_max=1048576,lockfile=" + store + "/lock" + c.extra;
        auto ran = ws::spawn_scrubbed({kFuseBin, "-o", opts, mnt});
        ASSERT_TRUE(ran) << c.label << " " << ran.error().to_string();
        if (ran->exit_code != 0) {
            const std::string why = ran->err + ran->out;
            if (why.find("Operation not permitted") != std::string::npos ||
                why.find("Permission denied") != std::string::npos) {
                GTEST_SKIP() << "FUSE mount not permitted: " << why;
            }
            FAIL() << c.label << " exit " << ran->exit_code << " " << why;
        }
        const std::vector<pid_t> holders = ws::processes_holding(store + "/lock.alive");
        ASSERT_EQ(holders.size(), 1u) << c.label;
        ws::SupervisedMount mount;
        mount.pid = holders[0];
        mount.start_ticks = static_cast<std::uint64_t>(proc_start_of("/proc/" + std::to_string(holders[0]) + "/stat"));
        mount.lockfile = store + "/lock";
        mount.mountpoint = mnt;
        mount.binary = kFuseBin;
        guard.mounted = mount;
        write_file(mnt + "/.git", "gitdir: " + repo + "/.git\n");
        write_file(mnt + "/f", "secret\n");
        ASSERT_EQ(::unlink((mnt + "/f").c_str()), 0) << c.label;
        if (c.want.empty()) {
            bool saw_entry = false;
            bool saw_class = false;
            for (int i = 0; i < probes_that_classified; ++i) {
                std::error_code ec;
                for (const auto &entry : std::filesystem::directory_iterator(trash, ec)) {
                    (void)entry;
                    saw_entry = true;
                }
                if (!trash_class(trash).empty()) {
                    saw_class = true;
                    break;
                }
                ::usleep(20000);
            }
            EXPECT_TRUE(saw_entry) << c.label << " left no trash entry";
            EXPECT_FALSE(saw_class) << c.label << " classed an entry; the fork retries a failed classification";
        } else {
            const std::string got = classify_until(trash, 100);
            if (c.label == std::string("no-git_dir") && !got.empty()) {
                probes_that_classified = 5;
            }
            EXPECT_EQ(got, c.want) << c.label;
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FolderTick, DecisionsMatchGoOnTheSameClock) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    ws::LifecycleWorld world = world_of(layout);
    const std::string store = layout.root + "/folders/g";
    std::filesystem::create_directories(store + "/upper");
    write_file(store + "/upper/f", "a\n");

    ws::FolderRecord git;
    git.id = "g";
    git.project = "p";
    git.kind = "git";
    git.store = store;
    git.git = ws::FolderGit{};
    git.git->repo = dir.path() + "/repo";
    git.git->shadow = ws::FolderShadow{};
    git.git->shadow->commit = "abc";
    git.git->shadow->clean = true;
    git.git->shadow->stamp = INT64_C(0x7fffffffffffffff);
    ASSERT_TRUE(ws::save_folder(layout, git));

    const std::int64_t stamp = ws::folder_stamp(git);
    ASSERT_GT(stamp, 0);
    const double hours = 24;
    const std::int64_t fresh = stamp + 3'600'000'000'000LL;
    const std::int64_t idle_now = stamp + 25LL * 3'600'000'000'000LL;
    EXPECT_LT(ws::idle_hours(stamp, fresh), hours);
    EXPECT_GE(ws::idle_hours(stamp, idle_now), hours);

    auto fresh_entry = ws::folder_tick_one(world, "g", hours, fresh);
    ASSERT_TRUE(fresh_entry) << fresh_entry.error().to_string();
    EXPECT_TRUE(fresh_entry->present);
    EXPECT_TRUE(fresh_entry->has_idle);
    EXPECT_EQ(fresh_entry->text.count("reap"), 0u);
    EXPECT_EQ(fresh_entry->text.count("shadow"), 0u);

    git.git->waiting = ws::FolderWaiting{};
    git.git->waiting->reason = "objects not delivered";
    git.git->waiting->stamp = stamp;
    ASSERT_TRUE(ws::save_folder(layout, git));
    auto kept = ws::folder_tick_one(world, "g", hours, idle_now);
    ASSERT_TRUE(kept) << kept.error().to_string();
    EXPECT_NE(kept->text["reap"].find("kept: it waits for its next request"), std::string::npos) << kept->text["reap"];

    ASSERT_TRUE(ws::save_folder(layout, git));
    auto never = ws::folder_tick_one(world, "g", 0, idle_now);
    ASSERT_TRUE(never) << never.error().to_string();
    EXPECT_EQ(never->text.count("reap"), 0u) << never->text["reap"];

    git.git->waiting.reset();
    git.lease = ws::FolderLease{};
    git.lease->pid = ::getpid();
    git.lease->start = proc_start_of("/proc/self/stat");
    git.lease->uid = ::getuid();
    git.lease->label = "agent";
    git.lease->at = "now";
    const ws::sysx::Realtime wall = ws::sysx::realtime_clock();
    git.lease->renewed = wall.sec * 1000000000LL + wall.nsec;
    ASSERT_TRUE(ws::save_folder(layout, git));
    auto leased = ws::folder_tick_one(world, "g", hours, idle_now);
    ASSERT_TRUE(leased) << leased.error().to_string();
    EXPECT_EQ(leased->text["reap"].find("kept: leased by pid "), 0u) << leased->text["reap"];
    EXPECT_NE(leased->text["lease"].find("label \"agent\""), std::string::npos) << leased->text["lease"];

    ws::FolderRecord overlay = overlay_record(layout.root + "/folders/o");
    overlay.lowers = {store + "/upper"};
    std::filesystem::create_directories(overlay.store + "/upper");
    write_file(overlay.store + "/upper/f", "a\n");
    ASSERT_TRUE(ws::save_folder(layout, overlay));
    auto overlay_idle = ws::folder_tick_one(world, "o", hours, idle_now);
    ASSERT_TRUE(overlay_idle) << overlay_idle.error().to_string();
    EXPECT_FALSE(overlay_idle->present) << "an overlay folder with a store is not reaped (7ea5363)";
    auto still = ws::load_folder(layout, "o");
    ASSERT_TRUE(still);
    EXPECT_EQ(still->kind, "overlay");
}

TEST(FolderTick, ReapsACleanIdleGitFolderAndNotAnOverlay) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    ws::LifecycleWorld world = world_of(layout);
    world.take_shadow = [](ws::FolderRecord &) -> std::expected<void, ws::IoError> { return {}; };
    const std::string store = layout.root + "/folders/g";
    std::filesystem::create_directories(store + "/upper");
    write_file(store + "/upper/f", "a\n");
    ws::FolderRecord git;
    git.id = "g";
    git.project = "p";
    git.kind = "git";
    git.store = store;
    git.git = ws::FolderGit{};
    git.git->repo = dir.path() + "/no-repo";
    git.git->shadow = ws::FolderShadow{};
    git.git->shadow->clean = true;
    git.git->shadow->commit = "abc";
    git.git->shadow->stamp = INT64_C(0x7fffffffffffffff);
    ASSERT_TRUE(ws::save_folder(layout, git));
    const std::int64_t stamp = ws::folder_stamp(git);
    const std::int64_t idle_now = stamp + 25LL * 3'600'000'000'000LL;
    auto reaped = ws::folder_tick_one(world, "g", 24, idle_now);
    ASSERT_TRUE(reaped) << reaped.error().to_string();
    EXPECT_EQ(reaped->text["reap"], "removed");
    auto gone = ws::load_folder(layout, "g");
    EXPECT_FALSE(gone);
}

TEST(FolderTick, BusyPendingAndRecordedLoss) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    ws::LifecycleWorld world = world_of(layout);
    ws::FolderRecord git;
    git.id = "g";
    git.kind = "git";
    git.store = dir.path() + "/store";
    git.git = ws::FolderGit{};
    git.git->repo = dir.path() + "/repo";
    git.pending = ws::FolderPending{};
    git.pending->op = "rechain";
    std::filesystem::create_directories(git.store + "/upper");
    ASSERT_TRUE(ws::save_folder(layout, git));
    auto busy = ws::folder_tick_one(world, "g", 24, 1);
    ASSERT_TRUE(busy);
    EXPECT_NE(busy->text["busy"].find("a rechain is unfinished"), std::string::npos) << busy->text["busy"];

    git.pending.reset();
    git.lost = ws::FolderLost{};
    git.lost->reason = "no usable shadow";
    ASSERT_TRUE(ws::save_folder(layout, git));
    auto lost = ws::folder_tick_one(world, "g", 24, 1);
    ASSERT_TRUE(lost);
    EXPECT_EQ(lost->text["lost"], "no usable shadow");
}

TEST(FolderTick, DeliveredMarkerMovesTheStamp) {
    ws::test::TempDir dir;
    ws::FolderRecord git;
    git.id = "g";
    git.kind = "git";
    git.store = dir.path() + "/store";
    git.git = ws::FolderGit{};
    git.git->repo = dir.path() + "/folders/g/repo";
    std::filesystem::create_directories(git.store + "/upper");
    std::filesystem::create_directories(git.git->repo);
    const std::int64_t before = ws::folder_stamp(git);
    const std::string marker = ws::shadow_repo(git) + "/overlayfs-pipeline-delivered";
    write_file(marker, "pack\n");
    const std::int64_t later = before + 5'000'000'000LL;
    struct timespec times[2] = {};
    times[0].tv_sec = later / 1000000000LL;
    times[1].tv_sec = times[0].tv_sec;
    ASSERT_EQ(::utimensat(AT_FDCWD, marker.c_str(), times, 0), 0);
    EXPECT_GT(ws::folder_stamp(git), before);
}
