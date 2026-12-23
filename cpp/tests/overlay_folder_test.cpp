// SPDX-License-Identifier: GPL-2.0-or-later
//
// O2's behaviours (internal/engine/overlay_folder_test.go) and the R4 trash
// classifier matrix (class_test.go TestTrashClassifierClasses). Tick decisions
// use an injected clock so a git folder and an overlay folder of the same
// stamp take the branches folderTickOne / folderTickAfter take.

#include "core/folder_fuse.hpp"
#include "core/folder_repo.hpp"
#include "core/folder_tick.hpp"
#include "core/folder_shadow.hpp"
#include "core/overlay_folder.hpp"
#include "core/overlay_snapshot.hpp"
#include "core/reaper.hpp"
#include "core/snapstore.hpp"
#include "core/sysx.hpp"

#include "support.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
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
    layout.control = root + "/svc/control.sock";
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
    const std::string root = std::filesystem::path(layout.state).parent_path().string();
    const std::string config = root + "/fixture-config.json";
    {
        std::ofstream file(config);
        file << "{\"root\":\"" << layout.root << "\",\"state\":\"" << layout.state << "\",\"view\":\"" << root
             << "/view\",\"projects\":\"" << layout.projects << "\",\"socket\":\"" << root
             << "/svc/plugin.sock\",\"control\":\"" << layout.control << "\",\"log_file\":\"" << root
             << "/audit.jsonl\",\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,"
                "\"maintenance_every\":1,\"lock_timeout_seconds\":1,\"publication_wait_seconds\":1,"
                "\"sweep_timeout_seconds\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,"
                "\"cleanup_timeout_seconds\":1,\"readonly_plugin_timeout_seconds\":1,\"max_clients\":1,"
                "\"user_quota\":\"off\",\"project_paths\":[\"/source\"],\"fuse_overlayfs\":\""
             << kFuseBin << "\"}\n";
    }
    world.config_path = config;
    world.self_path = WS_CONTROL;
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

// A folder whose store went before its first snapshot is marked lost, also when
// a killed restore is pending: every later pass says lost, not busy.
TEST(OverlayFolder, ALostStoreWithoutASnapshotIsLostAndNotBusy) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    ws::LifecycleWorld world = world_of(layout);
    ws::FolderRecord record = overlay_record(layout.root + "/folders/o");
    record.lowers = {layout.root + "/versions/p/1"};
    record.pending = ws::FolderPending{};
    record.pending->op = "restore";
    record.pending->dir = dir.path() + "/gone";
    std::filesystem::create_directories(record.lowers[0]);
    ASSERT_TRUE(ws::save_folder(layout, record));
    ASSERT_TRUE(ws::write_folder_restore_journal(layout, "o", {"its upper is gone", std::nullopt}));
    for (int pass = 0; pass < 2; ++pass) {
        SCOPED_TRACE(pass);
        auto entry = ws::folder_tick_one(world, "o", 24, 0);
        ASSERT_TRUE(entry) << entry.error().to_string();
        EXPECT_EQ(entry->text.count("busy"), 0u);
        auto after = ws::load_folder(layout, "o");
        ASSERT_TRUE(after);
        ASSERT_TRUE(after->lost);
        EXPECT_EQ(after->lost->reason, "no snapshot of its upper was taken before the loss");
        EXPECT_FALSE(after->pending);
        EXPECT_EQ(after->generation, record.generation);
        EXPECT_FALSE(std::filesystem::exists(record.store));
    }
}

// The daemon's pass measures every upper; std::filesystem's recursive iterator
// threw at a directory of mode 000 and took the daemon down.
TEST(OverlayFolder, ADirectoryNobodyMayEnterIsMeasuredReadAndRemoved) {
    ws::test::TempDir dir;
    ws::FolderRecord record = overlay_record(dir.path() + "/store");
    record.lowers = {dir.path() + "/lower"};
    std::filesystem::create_directories(record.lowers[0]);
    const std::string upper = record.store + "/upper";
    write_file(upper + "/shut/in", "in\n");
    write_file(upper + "/z", std::string(8192, 'z'));
    ASSERT_EQ(::chmod((upper + "/shut").c_str(), 0), 0);
    EXPECT_GE(ws::dir_bytes(upper), 8192u);
    EXPECT_NE(ws::overlay_stamp(record), 0);
    auto work = ws::overlay_work(record);
    ASSERT_TRUE(work) << ws::go_error_text(work.error());
    EXPECT_EQ(*work, (std::vector<std::string>{"shut/", "z"}));
    EXPECT_TRUE(ws::overlay_upper_state(upper));
    ASSERT_TRUE(ws::remove_client_tree(record.store));
    EXPECT_FALSE(std::filesystem::exists(record.store));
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
    // Nobody serves it, so its snapshot fails; the reaper needs none and reads the upper.
    EXPECT_TRUE(overlay_idle->present);
    EXPECT_NE(overlay_idle->text["snapshot_error"], "");
    EXPECT_EQ(overlay_idle->text["reap"], "kept: its upper holds changes: f");
    auto still = ws::load_folder(layout, "o");
    ASSERT_TRUE(still);
    EXPECT_EQ(still->kind, "overlay");
}

TEST(FolderTick, ResolvesEachProjectsIdleReapHours) {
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
    git.git->repo = dir.path() + "/no-repo";
    git.git->shadow = ws::FolderShadow{};
    git.git->shadow->clean = true;
    git.git->shadow->commit = "abc";
    git.git->shadow->stamp = INT64_C(0x7fffffffffffffff);
    ASSERT_TRUE(ws::save_folder(layout, git));
    const std::int64_t idle_now = ws::folder_stamp(git) + 25LL * 3'600'000'000'000LL;

    // The resolved project threshold overrides the caller's hours argument.
    std::string seen_project;
    world.idle_hours = [&seen_project](std::string_view project) -> std::expected<double, ws::IoError> {
        seen_project = std::string(project);
        return 48.0;
    };
    auto kept = ws::folder_tick_one(world, "g", 24, idle_now);
    ASSERT_TRUE(kept) << kept.error().to_string();
    EXPECT_EQ(seen_project, "p");
    EXPECT_EQ(kept->text.count("reap"), 0u) << "25 idle hours are below the project's 48";

    world.idle_hours = [](std::string_view) -> std::expected<double, ws::IoError> { return 0.0; };
    auto never = ws::folder_tick_one(world, "g", 24, idle_now);
    ASSERT_TRUE(never) << never.error().to_string();
    EXPECT_EQ(never->text.count("reap"), 0u) << "idle_reap_hours 0 means never reap";

    world.idle_hours = [](std::string_view project) -> std::expected<double, ws::IoError> {
        return std::unexpected(ws::IoError(ENOENT, "project " + std::string(project) + " does not exist on this service"));
    };
    auto failed = ws::folder_tick_one(world, "g", 24, idle_now);
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error().to_string(), "project p does not exist on this service");
    const ws::TickReport report = ws::folder_tick(world, "g", false, 24, idle_now);
    EXPECT_EQ(report.error, "folder g: project p does not exist on this service");
    EXPECT_FALSE(report.error_usage) << "a missing project record is exit 1 in Go";
    EXPECT_NE(report.printed.find("\"error\":\"project p does not exist on this service\""), std::string::npos)
        << report.printed;

    // loadProject's usageError refusals (project file problems, invalid name,
    // no projects dir) keep their class through errors.Join, so Go's tick
    // exits 2.
    world.idle_hours = [](std::string_view) -> std::expected<double, ws::IoError> {
        ws::IoError error(EINVAL, "stored file of project p: project file: version must be 1, got 2");
        error.classification = ws::IoError::Classification::Usage;
        return std::unexpected(std::move(error));
    };
    const ws::TickReport usage = ws::folder_tick(world, "g", false, 24, idle_now);
    EXPECT_TRUE(usage.error_usage);
    EXPECT_EQ(usage.error, "folder g: stored file of project p: project file: version must be 1, got 2");
}

TEST(FolderTick, ReapsACleanIdleGitFolder) {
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
    auto snaps = ws::SnapshotStore::open_shared(layout.root); // the removal drops the view
    ASSERT_TRUE(snaps);
    world.snaps = &*snaps;
    const std::int64_t stamp = ws::folder_stamp(git);
    const std::int64_t idle_now = stamp + 25LL * 3'600'000'000'000LL;
    auto reaped = ws::folder_tick_one(world, "g", 24, idle_now);
    ASSERT_TRUE(reaped) << reaped.error().to_string();
    EXPECT_EQ(reaped->text["reap"], "removed");
    auto gone = ws::load_folder(layout, "g");
    EXPECT_FALSE(gone);
}

// idle_hours is Go's float64 in the printed map and in slog's audit line, so
// its text is encoding/json's. cpp/tests/goldens/idle_reap_probe.go recorded
// what go1.27.1 writes for each value; std::to_string wrote 25.000000 where Go
// writes 25, and 24.999999 where Go writes 24.99999999972222.
TEST(FolderTick, IdleHoursIsEncodingJsonText) {
    const std::string golden = ws::test::read_file(std::string(WS_CPP_GOLDENS) + "/idle-reap.golden");
    ASSERT_FALSE(golden.empty()) << "missing idle-reap.golden";
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    ws::LifecycleWorld world = world_of(layout);
    ws::FolderRecord git;
    git.id = "g";
    git.project = "p";
    git.kind = "git";
    git.store = layout.root + "/folders/g";
    git.git = ws::FolderGit{};
    git.git->repo = dir.path() + "/no-repo";
    git.git->shadow = ws::FolderShadow{};
    git.git->shadow->clean = true;
    git.git->shadow->stamp = INT64_C(0x7fffffffffffffff);
    std::filesystem::create_directories(git.store + "/upper");
    write_file(git.store + "/upper/f", "a\n");
    ASSERT_TRUE(ws::save_folder(layout, git));
    const std::int64_t stamp = ws::folder_stamp(git);
    int checked = 0;
    int slog_checked = 0;
    std::size_t start = 0;
    while (start < golden.size()) {
        std::size_t end = golden.find('\n', start);
        if (end == std::string::npos) {
            end = golden.size();
        }
        const std::string line = golden.substr(start, end - start);
        start = end + 1;
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto sp1 = line.find(' ');
        const auto sp2 = line.find(' ', sp1 + 1);
        ASSERT_NE(sp2, std::string::npos) << line;
        const std::string kind = line.substr(0, sp1);
        const std::uint64_t bits = std::stoull(line.substr(sp1 + 1, sp2 - sp1 - 1), nullptr, 16);
        const std::string want = line.substr(sp2 + 1);
        SCOPED_TRACE(line);
        if (kind == "slog") {
            // The audit line holds idle_hours as KindFloat, and the session
            // renders KindFloat with json_float_text (audit.cpp encode_attr);
            // JsonParityMatchesGoProbe pins that text against json.Marshal.
            const std::string got = ws::json_float_text(std::bit_cast<double>(bits));
            if (want.starts_with("\"!ERROR")) {
                // Measured difference, not equal to Go: Go 1.27 names the value
                // ("+Inf", "-Inf", "NaN"), json_float_text writes the shared
                // text without it. Not this slice's to change; named here so
                // the golden shows it.
                EXPECT_EQ(got, "\"!ERROR:json: unsupported value\"") << "Go writes " << want;
            } else {
                EXPECT_EQ(got, want);
            }
            ++slog_checked;
            continue;
        }
        if (kind == "roundtrip") {
            // The printed line holds the idle after stamp + idle*3.6e12 ns, so
            // this row is what entry_json writes for that start value.
            if (want.starts_with("refused")) {
                continue; // Go's map marshal would fail; the slog rows carry the text
            }
            const double idle = std::bit_cast<double>(bits);
            SCOPED_TRACE(line);
            if (idle == 0) {
                continue; // 0 and -0 both land on a zero stamp, which prints "0" (the slog rows checked -0)
            }
            // idle_hours divides by 3600.0 * 1000000000.0, and 3.6e12 is a
            // different double: the stamp must use the implementation's.
            const std::int64_t now = stamp + static_cast<std::int64_t>(idle * 3600.0 * 1000000000.0);
            // hours 0 is never reap: the entry prints idle, no reaper runs.
            // idle_hours is the entry's last key, so its JSON text ends at "}".
            const ws::TickReport report = ws::folder_tick(world, "g", false, 0, now);
            const std::string field = "\"idle_hours\":" + want + "}";
            EXPECT_NE(report.printed.find(field), std::string::npos) << "want " << field << " in " << report.printed;
            EXPECT_EQ(report.printed.find("\"idle_hours\":\""), std::string::npos)
                << "a quoted idle_hours is a string, not Go's number: " << report.printed;
            ++checked;
            continue;
        }
        ASSERT_EQ(kind, "json") << line;
        if (want.starts_with("refused")) {
            // encoding/json refuses Inf and NaN; json_float_text writes slog's
            // refusal text for them, so folderTick's map marshal would fail in
            // Go and the folder's entry carries no number here either.
            EXPECT_NE(ws::json_float_text(std::bit_cast<double>(bits)).find("!ERROR"), std::string::npos) << line;
            continue;
        }
    }
    // Nonzero roundtrip rows are printed; the zero ones (0 and -0) land on a
    // zero stamp and the slog rows carry their text. Counted from the golden so
    // a new row updates one place.
    int roundtrip_rows = 0;
    for (std::size_t at = golden.find("\nroundtrip "); at != std::string::npos;
         at = golden.find("\nroundtrip ", at + 1)) {
        const auto sp = golden.find(' ', at + 1 + std::string("roundtrip ").size());
        const std::uint64_t bits =
            std::stoull(golden.substr(at + std::string("\nroundtrip ").size(), sp - (at + std::string("\nroundtrip ").size())),
                        nullptr, 16);
        if (bits != 0 && bits != 0x8000000000000000ULL) {
            ++roundtrip_rows;
        }
    }
    EXPECT_GT(roundtrip_rows, 0);
    EXPECT_EQ(checked, roundtrip_rows);
    EXPECT_EQ(slog_checked, 17);
}

// folderTickAfter's lease line: the folder is kept while a live lease holds it,
// and the audit sink hears "leased by ..." with Go's attributes and no project
// (folderReap's lines have one).
struct TickLeaseSink final : ws::AuditRecordSink {
    std::vector<std::pair<std::string, std::vector<ws::Attr>>> calls;
    void record(ws::Level, std::string_view message, std::vector<ws::Attr> attrs) override {
        calls.emplace_back(std::string(message), std::move(attrs));
    }
};

TEST(FolderTick, LeaseKeepIsAudited) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    ws::LifecycleWorld world = world_of(layout);
    TickLeaseSink sink;
    world.audit = &sink;
    ws::FolderRecord git;
    git.id = "g";
    git.project = "p";
    git.kind = "git";
    git.store = layout.root + "/folders/g";
    git.git = ws::FolderGit{};
    git.git->repo = dir.path() + "/no-repo";
    git.git->shadow = ws::FolderShadow{};
    git.git->shadow->clean = true;
    git.git->shadow->stamp = INT64_C(0x7fffffffffffffff);
    git.lease = ws::FolderLease{};
    git.lease->pid = ::getpid();
    git.lease->start = proc_start_of("/proc/self/stat");
    git.lease->uid = ::getuid();
    git.lease->label = "agent";
    git.lease->at = "now";
    const ws::sysx::Realtime wall = ws::sysx::realtime_clock();
    git.lease->renewed = wall.sec * 1000000000LL + wall.nsec;
    std::filesystem::create_directories(git.store + "/upper");
    ASSERT_TRUE(ws::save_folder(layout, git));
    const std::int64_t idle_now = ws::folder_stamp(git) + 25LL * 3'600'000'000'000LL;
    auto leased = ws::folder_tick_one(world, "g", 24, idle_now);
    ASSERT_TRUE(leased) << leased.error().to_string();
    ASSERT_EQ(leased->text.count("reap"), 1u);
    ASSERT_EQ(sink.calls.size(), 1u);
    EXPECT_EQ(sink.calls[0].first, "folder reaper: idle folder kept");
    const std::vector<ws::Attr> &attrs = sink.calls[0].second;
    // Go's lease line (folder_shadow.go:563) carries no shadow, even with one recorded.
    ASSERT_EQ(attrs.size(), 4u);
    EXPECT_EQ(attrs[0].key, "folder");
    EXPECT_EQ(attrs[0].text, "g");
    EXPECT_EQ(attrs[1].key, "idle_hours");
    EXPECT_EQ(attrs[1].kind, ws::Attr::Kind::Float);
    EXPECT_GT(attrs[1].f, 24.0);
    EXPECT_EQ(attrs[2].key, "idle_reap_hours");
    EXPECT_EQ(attrs[2].kind, ws::Attr::Kind::Float);
    EXPECT_EQ(attrs[2].f, 24.0);
    EXPECT_EQ(attrs[3].key, "reason");
    EXPECT_EQ(attrs[3].text, "leased by " + leased->text["lease"]);
    // A fresh folder is not kept and writes nothing.
    auto fresh = ws::folder_tick_one(world, "g", 24, ws::folder_stamp(git));
    ASSERT_TRUE(fresh) << fresh.error().to_string();
    EXPECT_EQ(fresh->text.count("reap"), 0u);
    EXPECT_EQ(sink.calls.size(), 1u);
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
